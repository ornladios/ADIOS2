/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "CampaignData.h"
#include "adios2/core/ADIOS.h"
#include "adios2/helper/adiosLog.h"
#include "adios2/helper/adiosSystem.h"
#include <algorithm>
#include <regex>
#ifndef _WIN32
#include <unistd.h>
#endif
#include "adios2/helper/adiosType.h"
#include "adios2/toolkit/transport/OpenFile.h"

#include "adios2/helper/adiosString.h"
#include <filesystem>
#include <memory>
#include <sstream>
#include <unordered_map>

#include <assert.h>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <zlib.h>
#ifdef ADIOS2_CAMPAIGN_HAVE_LZMA
#include <lzma.h>
#endif
#ifdef ADIOS2_CAMPAIGN_HAVE_BZIP2
#include <bzlib.h>
#endif
#ifdef ADIOS2_CAMPAIGN_HAVE_LZ4
#include <lz4frame.h>
#endif
#ifdef ADIOS2_CAMPAIGN_HAVE_ZSTD
#include <zstd.h>
#endif

#ifdef ADIOS2_HAVE_SODIUM
#include <sodium.h>
#include <string.h>
#endif

#include <sqlite3.h>

namespace adios2
{
namespace core
{
namespace engine
{

namespace
{
bool IsUnreserved(const unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '_' || c == '.' || c == '~';
}

std::string EncodeCollectionPath(const std::string &name)
{
    std::string encoded;
    size_t offset = 0;
    while (offset < name.size())
    {
        const auto slash = name.find('/', offset);
        const auto segment =
            name.substr(offset, slash == std::string::npos ? slash : slash - offset);
        if (segment == "." || segment == ".." || segment.find('\0') != std::string::npos)
            throw std::invalid_argument("Invalid Globus collection path segment");
        if (!segment.empty())
        {
            encoded += '/';
            for (const unsigned char c : segment)
            {
                if (IsUnreserved(c))
                    encoded += static_cast<char>(c);
                else
                {
                    constexpr char hex[] = "0123456789ABCDEF";
                    encoded += '%';
                    encoded += hex[c >> 4];
                    encoded += hex[c & 15];
                }
            }
        }
        if (slash == std::string::npos)
            break;
        offset = slash + 1;
    }
    if (encoded.empty())
        throw std::invalid_argument("Globus requires a collection object path");
    return encoded;
}

}

Params PrepareGlobusTransport(const helper::Comm &comm, const std::string &collection,
                              std::string &path, bool bp5)
{
    static const std::regex uuid("[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}");
    if (!std::regex_match(collection, uuid))
        throw std::invalid_argument("Globus requires a canonical collection UUID");
    const auto &hosts = ADIOS::GetHostOptions();
    const auto host = hosts.find(collection);
    if (host == hosts.end())
        throw std::invalid_argument("Missing Globus collection in hosts.yaml: " + collection);
    const auto config =
        std::find_if(host->second.begin(), host->second.end(),
                     [](const HostConfig &c) { return c.protocol == HostAccessProtocol::HTTPS; });
    if (config == host->second.end())
        throw std::invalid_argument("Missing HTTPS access option for Globus collection " +
                                    collection);
    auto endpoint = config->endpoint;
    if (!endpoint.empty() && endpoint.back() == '/')
        endpoint.pop_back();
    static const std::regex origin("https://[a-zA-Z0-9.-]+(:[0-9]{1,5})?");
    if (!std::regex_match(endpoint, origin))
        throw std::invalid_argument("Invalid Globus HTTPS origin in hosts.yaml");
    path = endpoint + EncodeCollectionPath(path);
    Params params{{"library", "https"}, {"ca_file", config->caFile}};
    std::string directory;
    if (!helper::GetEnv("ADIOS2_GLOBUS_RUNTIME_DIR", directory) || directory.empty())
    {
        if (!helper::GetEnv("HOME", directory) || directory.empty())
            throw std::invalid_argument(
                "Set ADIOS2_GLOBUS_RUNTIME_DIR to the credential directory");
        directory += "/.config/hpc-campaign/globus";
    }
    const auto record = directory + "/" + collection + ".json";
    if (std::filesystem::exists(record))
    {
#ifndef _WIN32
        struct stat info
        {
        };
        if (lstat(directory.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) ||
            info.st_uid != geteuid() || (info.st_mode & 077))
            throw std::invalid_argument(
                "Globus credential directory must be private and owner-only");
#endif
        params["credential_file"] = record;
    }
    const auto probePath = bp5 ? path + "/md.idx" : path;
    auto probe = transport::OpenFile(comm, probePath, Mode::Read, params, false);
    if (probe->GetSize() != 0)
    {
        char byte;
        probe->Read(&byte, 1, 0);
    }
    return params;
}

// Own statements even if metadata conversion throws. SQLite is opened
// read-only and held only while loading the index.
class CampaignData::Query
{
public:
    Query(sqlite3 *db, const char *sql) : m_DB(db)
    {
        if (sqlite3_prepare_v2(db, sql, -1, &m_Statement, nullptr) != SQLITE_OK)
        {
            sqlite3_finalize(m_Statement);
            throw std::runtime_error(std::string("CampaignIndex: ") + sqlite3_errmsg(db));
        }
    }
    ~Query() { sqlite3_finalize(m_Statement); }
    Query(const Query &) = delete;
    Query &operator=(const Query &) = delete;
    bool Next()
    {
        const int rc = sqlite3_step(m_Statement);
        if (rc == SQLITE_ROW)
            return true;
        if (rc != SQLITE_DONE)
            throw std::runtime_error(std::string("CampaignIndex: ") + sqlite3_errmsg(m_DB));
        return false;
    }
    std::string Text(int column) const
    {
        const auto p = sqlite3_column_text(m_Statement, column);
        return p ? std::string(reinterpret_cast<const char *>(p),
                               sqlite3_column_bytes(m_Statement, column))
                 : std::string();
    }
    int64_t Integer(int column) const { return sqlite3_column_int64(m_Statement, column); }
    void Select(int64_t series, const std::string &name)
    {
        if (sqlite3_reset(m_Statement) != SQLITE_OK ||
            sqlite3_bind_int64(m_Statement, 1, series) != SQLITE_OK ||
            sqlite3_bind_text(m_Statement, 2, name.data(), static_cast<int>(name.size()),
                              SQLITE_TRANSIENT) != SQLITE_OK)
            throw std::runtime_error(std::string("CampaignIndex: ") + sqlite3_errmsg(m_DB));
    }

private:
    sqlite3 *m_DB;
    sqlite3_stmt *m_Statement = nullptr;
};

namespace
{
// ACX uses the VariableType enumeration in hpc_campaign/types.py. Resolve it
// through variabletypes instead of depending on ADIOS's enum numeric values.
DataType IndexType(std::string name)
{
    if (name == "long_double")
        name = "long double";
    if (name == "float_complex")
        name = "float complex";
    if (name == "double_complex")
        name = "double complex";
    return helper::GetDataTypeFromString(name);
}

} // namespace

std::string CampaignData::ResolvePath(const std::string &name, const std::string &store)
{
    if (!store.empty() && !name.empty() && name.front() != '/' && name.front() != '\\' &&
        !std::filesystem::path(name).is_absolute() && !std::filesystem::exists(name))
    {
        const std::string storedPath = store + PathSeparator + name;
        if (std::filesystem::exists(storedPath))
        {
            return storedPath;
        }
    }
    return name;
}

void CampaignData::StreamIndex(const std::string &path, size_t batchSize,
                               const std::function<void(CampaignIndex &)> &consume)
{
    if (batchSize == 0)
        throw std::invalid_argument("CampaignIndex: batch size must be positive");
    using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
    CampaignIndex index;
    auto flush = [&] {
        consume(index);
        index.variables.clear();
        index.attributes.clear();
    };
    sqlite3 *raw = nullptr;
    const int rc = sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr);
    Database db(raw, sqlite3_close);
    if (rc != SQLITE_OK)
        throw std::runtime_error("CampaignIndex: cannot open " + path + ": " +
                                 (raw ? sqlite3_errmsg(raw) : "SQLite allocation failed"));
    Query info(db.get(), "SELECT id FROM info");
    if (!info.Next() || info.Text(0) != "ACX")
        throw std::runtime_error("CampaignIndex: not an hpc-campaign index: " + path);

    std::unordered_map<int64_t, DataType> types;
    Query type(db.get(), "SELECT typeid, name FROM variabletypes");
    while (type.Next())
        types.emplace(type.Integer(0), IndexType(type.Text(1)));

    std::unordered_map<int64_t, CampaignIndexEntry> entries;
    std::unordered_map<int64_t, std::string> prefixes;
    Query datasets(db.get(), "SELECT d.datasetid, a.name, d.name, d.dsid, t.name FROM datasets d "
                             "JOIN archives a ON a.archiveid = d.archiveid "
                             "JOIN datasettypes t ON t.typeid = d.type");
    while (datasets.Next())
    {
        prefixes.emplace(datasets.Integer(0), datasets.Text(1) + "/" + datasets.Text(2) + "/");
        entries.emplace(datasets.Integer(0),
                        CampaignIndexEntry{datasets.Text(1), datasets.Integer(3), datasets.Text(2),
                                           "", datasets.Text(4), nullptr});
    }

    // Older ACX indexes have no series tables. Explicit indexes keep physical
    // members in datasets and enumerate each variable's contiguous logical steps.
    std::unordered_map<int64_t, int64_t> series;
    std::unique_ptr<Query> ranges;
    Query tables(db.get(), "SELECT name FROM sqlite_master WHERE type='table' AND name IN "
                           "('timeseries','timeseries_datasets','timeseries_variable_steps')");
    size_t tableCount = 0;
    while (tables.Next())
        ++tableCount;
    if (tableCount && tableCount != 3)
        throw std::runtime_error("CampaignIndex: incomplete time-series schema");
    if (tableCount)
    {
        Query ts(db.get(), "SELECT tsid, datasetid FROM timeseries");
        while (ts.Next())
        {
            if (!entries.count(ts.Integer(1)) ||
                !series.emplace(ts.Integer(1), ts.Integer(0)).second)
                throw std::runtime_error("CampaignIndex: invalid time-series dataset");
        }
        ranges = std::make_unique<Query>(
            db.get(), "SELECT s.datasetid, s.step_start, s.steps FROM timeseries_variable_steps s "
                      "JOIN timeseries_datasets m ON m.tsid=s.tsid AND m.datasetid=s.datasetid "
                      "WHERE s.tsid=? AND s.name=? ORDER BY s.step_start");
    }

    Query vars(db.get(), "SELECT datasetid, name, type, steps, min, max, ndim, shape, value "
                         "FROM variables");
    while (vars.Next())
    {
        const auto &prefix = prefixes.at(vars.Integer(0));
        const std::string name =
            vars.Text(1).empty() ? prefix.substr(0, prefix.size() - 1) : prefix + vars.Text(1);
        auto entry = entries.at(vars.Integer(0));
        entry.name = vars.Text(1);
        const auto type = types.at(vars.Integer(2));
        const auto stepCount = vars.Integer(3);
        if (stepCount < 1)
            throw std::runtime_error("CampaignIndex: invalid steps for " + name);
        const size_t steps = static_cast<size_t>(stepCount);
        const auto ts = series.find(vars.Integer(0));
        if (ts != series.end())
        {
            auto mapping = std::make_shared<std::vector<CampaignIndexStepRange>>();
            ranges->Select(ts->second, entry.name);
            size_t next = 0;
            while (ranges->Next())
            {
                const auto member = entries.find(ranges->Integer(0));
                const auto first = ranges->Integer(1);
                const auto count = ranges->Integer(2);
                if (member == entries.end() || member->second.dataset <= 0 ||
                    member->second.archive != entry.archive ||
                    member->second.format != entry.format || first < 0 ||
                    static_cast<size_t>(first) != next || count <= 0 ||
                    static_cast<uint64_t>(count) > steps - next)
                    throw std::runtime_error(
                        "CampaignIndex: invalid time-series step mapping for " + name);
                mapping->push_back({static_cast<size_t>(member->second.dataset),
                                    member->second.datasetName, next, static_cast<size_t>(count)});
                next += static_cast<size_t>(count);
            }
            if (next != steps)
                throw std::runtime_error("CampaignIndex: incomplete time-series step mapping for " +
                                         name);
            entry.stepRanges = std::move(mapping);
        }
        else if (entry.dataset < 0)
            throw std::runtime_error("CampaignIndex: missing time-series mapping for " + name);
        index.variables.push_back({name, std::move(entry), type, steps, vars.Integer(6),
                                   vars.Text(7), vars.Text(4), vars.Text(5), vars.Text(8)});
        if (index.variables.size() == batchSize)
            flush();
    }
    Query attrs(db.get(), "SELECT datasetid, name, type, value FROM attributes");
    while (attrs.Next())
    {
        index.attributes.push_back({prefixes.at(attrs.Integer(0)) + attrs.Text(1),
                                    types.at(attrs.Integer(2)), attrs.Text(3)});
        if (index.variables.size() + index.attributes.size() == batchSize)
            flush();
    }
    if (!index.variables.empty() || !index.attributes.empty())
        flush();
}

static inline sqlite3 *get_impl(void *v) { return reinterpret_cast<sqlite3 *>(v); }

const std::string hint_text_to_int = "SQL callback convert text to int";

/*
 * Data from processes to be recorded
 */

static int sqlcb_info(void *p, int argc, char **argv, char **azColName)
{
    CampaignData *cdp = reinterpret_cast<CampaignData *>(p);
    cdp->version.versionStr = std::string(argv[0]);

    char rest[32] = {};
    std::sscanf(cdp->version.versionStr.c_str(), "%d.%d%31s", &cdp->version.major,
                &cdp->version.minor, rest);
    if (rest[0])
    {
        sscanf(rest, ".%d%*s", &cdp->version.micro);
    }
    cdp->version.version = double(cdp->version.major);
    if (cdp->version.minor < 10)
        cdp->version.version += double(cdp->version.minor) / 10.0;
    else if (cdp->version.minor < 100)
        cdp->version.version += double(cdp->version.minor) / 100.0;

    return 0;
};

static int sqlcb_key(void *p, int argc, char **argv, char **azColName)
{
    CampaignData *cdp = reinterpret_cast<CampaignData *>(p);
    CampaignKey ck;
    size_t rowid = helper::StringToSizeT(std::string(argv[0]), hint_text_to_int);
    cdp->keyRows[rowid] = cdp->keys.size();
    ck.id = std::string(argv[1]);
    cdp->keys.push_back(ck);
    return 0;
};

static int sqlcb_host(void *p, int argc, char **argv, char **azColName)
{
    CampaignData *cdp = reinterpret_cast<CampaignData *>(p);
    CampaignHost ch;
    size_t rowid = helper::StringToSizeT(std::string(argv[0]), hint_text_to_int);
    cdp->hostRows[rowid] = cdp->hosts.size();
    ch.hostname = std::string(argv[1]);
    if (argv[2])
        ch.longhostname = std::string(argv[2]);
    if (argv[3])
        ch.defaultProtocol = std::string(argv[3]);
    cdp->hosts.push_back(ch);
    return 0;
};

static int sqlcb_directory(void *p, int argc, char **argv, char **azColName)
{
    CampaignData *cdp = reinterpret_cast<CampaignData *>(p);
    CampaignDirectory cd;
    size_t hostid = helper::StringToSizeT(std::string(argv[1]), hint_text_to_int);
    cd.hostIdx = cdp->hostRows.at(hostid);
    size_t rowid = helper::StringToSizeT(std::string(argv[0]), hint_text_to_int);
    cdp->directoryRows[rowid] = cdp->directory.size();
    cd.path = argv[2];
    cd.archive = false;
    cdp->directory.push_back(cd);
    cdp->hosts[cd.hostIdx].dirIdx.push_back(cdp->directory.size() - 1);
    return 0;
};

static int sqlcb_archivedirectory(void *p, int argc, char **argv, char **azColName)
{
    CampaignData *cdp = reinterpret_cast<CampaignData *>(p);
    size_t archiveid = helper::StringToSizeT(std::string(argv[0]), hint_text_to_int);
    size_t dirid = helper::StringToSizeT(std::string(argv[1]), hint_text_to_int);
    size_t dirIdx = cdp->directoryRows.at(dirid);
    cdp->directory[dirIdx].archive = true;
    std::string tarname(argv[2]);
    if (!tarname.empty())
    {
        cdp->tarnames[archiveid] = std::string(argv[2]);
        cdp->directory[dirIdx].archiveIDs.push_back(archiveid);
    }
    cdp->directory[dirIdx].archiveSystemName = std::string(argv[3]);
    return 0;
};

static int sqlcb_timeseries(void *p, int argc, char **argv, char **azColName)
{
    CampaignData *cdp = reinterpret_cast<CampaignData *>(p);
    CampaignTimeSeries cdts;
    cdts.tsid = helper::StringToSizeT(std::string(argv[0]), hint_text_to_int);
    cdts.name = argv[1];
    cdp->timeseries[cdts.tsid] = cdts;
    return 0;
};

static int sqlcb_dataset(void *p, int argc, char **argv, char **azColName)
{
    /*
        0   d.rowid             AS ds_id,
        1   d.name              AS ds_name,
        2   d.uuid              AS ds_uuid,
        3   d.modtime           AS ds_modtime,
        4   d.deltime           AS ds_deltime,
        5   d.fileformat        AS ds_fileformat,
        6   d.tsid              AS ds_tsid,
        7   d.tsorder           AS ds_tsorder,
        8   r.rowid             AS rep_id,
        9   r.hostid            AS hostid,
        10  r.dirid             AS dirid,
        11  r.archiveid         AS archiveid,
        12  r.name              AS rep_name,
        13  r.modtime           AS rep_modtime,
        14  r.deltime           AS rep_deltime,
        15  r.keyid             AS keyid,
        16  r.size              AS rep_size,
        17  rf.fileid           AS repfile_id

        for images only:
        18  res.x               AS res_x,
        19  res.y               AS res_y
    */

    assert(argc > 17 && !strcmp(azColName[17], "repfile_id"));
    CampaignData *cdp = reinterpret_cast<CampaignData *>(p);
    size_t dsid = helper::StringToSizeT(std::string(argv[0]), hint_text_to_int);

    CampaignDataset &cds = cdp->datasets[dsid];
    cds.name = argv[1];
    cds.uuid = std::string(argv[2]);
    // modtime not used, argv[3]
    cds.deleted = (std::strcmp("0", argv[4]) != 0);
    cds.format = FileFormat(std::string(argv[5]));
    cds.tsid = helper::StringToSizeT(std::string(argv[6]), hint_text_to_int);
    cds.tsorder = helper::StringToSizeT(std::string(argv[7]), hint_text_to_int);
    if (cds.tsid)
    {
        cdp->timeseries[cds.tsid].datasets[cds.tsorder] = dsid;
    }

    // replica
    size_t repid = helper::StringToSizeT(std::string(argv[8]), hint_text_to_int);
    CampaignReplica &cdr = cds.replicas[repid];

    size_t hostid = helper::StringToSizeT(std::string(argv[9]), hint_text_to_int);
    size_t dirid = helper::StringToSizeT(std::string(argv[10]), hint_text_to_int);
    size_t archiveid = helper::StringToSizeT(std::string(argv[11]), hint_text_to_int);
    cdr.hostIdx = cdp->hostRows.at(hostid);
    cdr.dirIdx = cdp->directoryRows.at(dirid);
    cdr.datasetIdx = dsid;
    cdr.archiveIdx = archiveid;
    cdr.name = argv[12];
    //  modtime is not used
    cdr.deleted = (std::strcmp("0", argv[14]) != 0);
    cdr.hasKey = false;
    cdr.keyIdx = 0;
    size_t keyid = helper::StringToSizeT(std::string(argv[15]), hint_text_to_int);
    cdr.hasKey = (keyid); // keyid == 0 means there is no key used
    cdr.keyIdx = keyid ? cdp->keyRows.at(keyid) : 0;
    cdr.size = helper::StringTo<uint64_t>(std::string(argv[16]), hint_text_to_int);

    // file
    if (argv[17])
    {
        size_t repfileid = helper::StringToSizeT(std::string(argv[17]), hint_text_to_int);
        cdr.files.push_back(repfileid);
    }

    // resolution
    if (argc > 18)
    {
        cdr.x = helper::StringToSizeT(std::string(argv[18]), hint_text_to_int);
        cdr.y = helper::StringToSizeT(std::string(argv[19]), hint_text_to_int);
    }

    return 0;
};

static int sqlcb_file(void *p, int argc, char **argv, char **azColName)
{
    CampaignData *cdp = reinterpret_cast<CampaignData *>(p);
    CampaignFile cf;
    // cf.datasetIdx = 0; // don't know the parent dataset at this point, later with replicas
    size_t fileid = helper::StringToSizeT(std::string(argv[0]), hint_text_to_int);
    cf.name = std::string(argv[1]);
    int comp = helper::StringTo<int>(std::string(argv[2]), hint_text_to_int);
    cf.compressed = (bool)comp;
    cf.lengthOriginal = helper::StringTo<uint64_t>(std::string(argv[3]), hint_text_to_int);
    cf.lengthCompressed = helper::StringTo<uint64_t>(std::string(argv[4]), hint_text_to_int);
    cf.modtime =
        helper::StringTo<int64_t>(std::string(argv[5]), "SQL callback convert modtime to int");
    cf.checksum = argv[6];
    cdp->files[fileid] = cf;
    return 0;
};

void CampaignData::Open(const std::string path)
{
    sqlite3 *db;
    int rc = sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
    if (rc)
    {
        std::string dbmsg(sqlite3_errmsg(db));
        sqlite3_close(db);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "Open",
                                             "Cannot open database" + path + ": " + dbmsg);
    }
    m_DB = reinterpret_cast<void *>(db);
}

static const char SELECT_DATA_CMD[] = R"SQL_COMMAND(
SELECT
    d.rowid             AS ds_id, 
    d.name              AS ds_name,
    d.uuid              AS ds_uuid,
    d.modtime           AS ds_modtime, 
    d.deltime           AS ds_deltime,
    d.fileformat        AS ds_fileformat,
    d.tsid              AS ds_tsid,
    d.tsorder           AS ds_tsorder,

    r.rowid             AS rep_id,
    r.hostid            AS hostid,
    r.dirid             AS dirid,
    r.archiveid         AS archiveid,
    r.name              AS rep_name,
    r.modtime           AS rep_modtime,
    r.deltime           AS rep_deltime,
    r.keyid             AS keyid,
    r.size              AS rep_size,

    rf.fileid           AS repfile_id

FROM dataset AS d
JOIN replica AS r
    ON r.datasetid = d.rowid
LEFT JOIN repfiles AS rf
    ON rf.replicaid = r.rowid
LEFT JOIN accuracy AS acc
    ON acc.replicaid = r.rowid
WHERE (d.fileformat = 'ADIOS' OR d.fileformat = 'HDF5') AND d.deltime = 0 AND r.deltime = 0
ORDER BY d.rowid, r.rowid;
)SQL_COMMAND";

static const char SELECT_IMAGES_CMD[] = R"SQL_COMMAND(
SELECT
    d.rowid             AS ds_id, 
    d.name              AS ds_name,
    d.uuid              AS ds_uuid,
    d.modtime           AS ds_modtime, 
    d.deltime           AS ds_deltime,
    d.fileformat        AS ds_fileformat,
    d.tsid              AS ds_tsid,
    d.tsorder           AS ds_order,

    r.rowid             AS rep_id,
    r.hostid            AS hostid,
    r.dirid             AS dirid,
    r.archiveid         AS archiveid,
    r.name              AS rep_name,
    r.modtime           AS rep_modtime,
    r.deltime           AS rep_deltime,
    r.keyid             AS keyid,
    r.size              AS rep_size,

    rf.fileid           AS repfile_id,

    res.x               AS res_x,
    res.y               AS res_y

FROM dataset AS d
JOIN replica AS r
    ON r.datasetid = d.rowid
LEFT JOIN repfiles AS rf
    ON rf.replicaid = r.rowid
LEFT JOIN resolution AS res
    ON res.replicaid = r.rowid
WHERE d.fileformat = 'IMAGE' AND d.deltime = 0 AND r.deltime = 0
ORDER BY d.rowid, r.rowid;
)SQL_COMMAND";

static const char SELECT_TEXTS_CMD[] = R"SQL_COMMAND(
SELECT
    d.rowid             AS ds_id, 
    d.name              AS ds_name,
    d.uuid              AS ds_uuid,
    d.modtime           AS ds_modtime, 
    d.deltime           AS ds_deltime,
    d.fileformat        AS ds_fileformat,
    d.tsid              AS ds_tsid,
    d.tsorder           AS ds_order,

    r.rowid             AS rep_id,
    r.hostid            AS hostid,
    r.dirid             AS dirid,
    r.archiveid         AS archiveid,
    r.name              AS rep_name,
    r.modtime           AS rep_modtime,
    r.deltime           AS rep_deltime,
    r.keyid             AS keyid,
    r.size              AS rep_size,

    rf.fileid           AS repfile_id

FROM dataset AS d
JOIN replica AS r
    ON r.datasetid = d.rowid
LEFT JOIN repfiles AS rf
    ON rf.replicaid = r.rowid
WHERE d.fileformat = 'TEXT' AND d.deltime = 0 AND r.deltime = 0
ORDER BY d.rowid, r.rowid;
)SQL_COMMAND";

void CampaignData::ReadDatabase()
{
    sqlite3 *db = get_impl(m_DB);
    int rc;
    char *zErrMsg = 0;
    std::string sqlcmd;

    sqlcmd = "SELECT version FROM info";
    rc = sqlite3_exec(db, sqlcmd.c_str(), sqlcb_info, this, &zErrMsg);
    if (rc != SQLITE_OK)
    {
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "ReadCampaignData",
                                             "SQL error on reading 'info' records:" + m);
        sqlite3_free(zErrMsg);
    }

    // 0.8 adds identity/history tables without changing reader-facing tables.
    if (version.versionStr != "0.7" && version.versionStr != "0.8")
    {
        helper::Throw<std::invalid_argument>(
            "Engine", "CampaignReader", "ReadCampaignData",
            "This ADIOS library reads ACA versions 0.7 and 0.8, this file has version " +
                version.versionStr +
                (version.version > 0.8
                     ? ". Use a newer version of the ADIOS library that supports this ACA version."
                     : ". Run 'hpc_campaign <aca> upgrade'"));
    }

    sqlcmd = "SELECT rowid, keyid FROM key ORDER BY rowid";
    rc = sqlite3_exec(db, sqlcmd.c_str(), sqlcb_key, this, &zErrMsg);
    if (rc != SQLITE_OK)
    {
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "ReadCampaignData",
                                             "SQL error on reading 'key' records:" + m);
        sqlite3_free(zErrMsg);
    }

    sqlcmd = "SELECT rowid, hostname, longhostname, default_protocol FROM host ORDER BY rowid";
    rc = sqlite3_exec(db, sqlcmd.c_str(), sqlcb_host, this, &zErrMsg);
    if (rc != SQLITE_OK)
    {
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "ReadCampaignData",
                                             "SQL error on reading 'host' records:" + m);
        sqlite3_free(zErrMsg);
    }

    sqlcmd = "SELECT rowid, hostid, name FROM directory ORDER BY rowid";
    rc = sqlite3_exec(db, sqlcmd.c_str(), sqlcb_directory, this, &zErrMsg);
    if (rc != SQLITE_OK)
    {
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "ReadCampaignData",
                                             "SQL error on reading 'directory' records:" + m);
        sqlite3_free(zErrMsg);
    }

    sqlcmd = "SELECT rowid, dirid, tarname, system FROM archive ORDER BY rowid";
    rc = sqlite3_exec(db, sqlcmd.c_str(), sqlcb_archivedirectory, this, &zErrMsg);
    if (rc != SQLITE_OK)
    {
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "ReadCampaignData",
                                             "SQL error on reading 'archive' directory records:" +
                                                 m);
        sqlite3_free(zErrMsg);
    }

    /* Get time-series */
    sqlcmd = "SELECT tsid, name FROM timeseries ORDER BY tsid";
    rc = sqlite3_exec(db, sqlcmd.c_str(), sqlcb_timeseries, this, &zErrMsg);
    if (rc != SQLITE_OK)
    {
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "ReadCampaignData",
                                             "SQL error on reading 'timeseries' records:" + m);
        sqlite3_free(zErrMsg);
    }

    /* Get files */
    sqlcmd = "SELECT fileid, name, compression, lenorig, lencompressed, modtime, checksum "
             "FROM file";

    rc = sqlite3_exec(db, sqlcmd.c_str(), sqlcb_file, this, &zErrMsg);
    if (rc != SQLITE_OK)
    {
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "ReadCampaignData",
                                             "SQL error on reading 'file' records:" + m);
        sqlite3_free(zErrMsg);
    }

    /* Get ADIOS/HDF5 datasets filtering out the deleted ones */
    rc = sqlite3_exec(db, SELECT_DATA_CMD, sqlcb_dataset, this, &zErrMsg);
    if (rc != SQLITE_OK)
    {
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "ReadCampaignData",
                                             "SQL error on reading ADIOS/HDF5 records:" + m);
        sqlite3_free(zErrMsg);
    }

    /* Get IMAGE datasets filtering out the deleted ones */
    rc = sqlite3_exec(db, SELECT_IMAGES_CMD, sqlcb_dataset, this, &zErrMsg);
    if (rc != SQLITE_OK)
    {
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "ReadCampaignData",
                                             "SQL error on reading IMAGE records:" + m);
        sqlite3_free(zErrMsg);
    }

    /* Get TEXT datasets filtering out the deleted ones */
    rc = sqlite3_exec(db, SELECT_TEXTS_CMD, sqlcb_dataset, this, &zErrMsg);
    if (rc != SQLITE_OK)
    {
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "ReadCampaignData",
                                             "SQL error on reading TEXT records:" + m);
        sqlite3_free(zErrMsg);
    }
    Query table(db, "SELECT name FROM sqlite_master WHERE type='table' AND name='text_storage'");
    if (table.Next())
    {
        Query storage(db, "SELECT replicaid, compression, lenorig FROM text_storage");
        while (storage.Next())
            for (auto &dataset : datasets)
            {
                auto replica = dataset.second.replicas.find(storage.Integer(0));
                if (replica != dataset.second.replicas.end())
                {
                    replica->second.textCompression = storage.Text(1);
                    if (storage.Integer(2) < 0)
                        throw std::runtime_error("Campaign: negative decoded text length");
                    replica->second.textLength = storage.Integer(2);
                }
            }
    }
}

std::vector<char> DecodeCampaignText(const CampaignReplica &rep, const std::vector<char> &stored)
{
    if (rep.textCompression.empty() || rep.textCompression == "none")
        return stored;
    if (rep.textLength >= (std::numeric_limits<size_t>::max)())
        throw std::runtime_error("Campaign: decoded text length is too large");
    // One spare output byte lets decoders consume trailers even for empty text.
    std::vector<char> result(rep.textLength + 1);
    auto invalid = []() {
        throw std::runtime_error("Campaign: invalid compressed text or decoded length mismatch");
    };
    size_t consumed = 0, produced = 0;
    if (rep.textCompression == "gzip")
    {
        z_stream stream{};
        if (inflateInit2(&stream, 15 + 16) != Z_OK)
            invalid();
        struct End
        {
            z_stream *stream;
            ~End() { inflateEnd(stream); }
        } end{&stream};
        int status = Z_OK;
        do
        {
            if (status == Z_STREAM_END && inflateReset2(&stream, 15 + 16) != Z_OK)
                invalid();
            stream.next_in =
                reinterpret_cast<Bytef *>(const_cast<char *>(stored.data() + consumed));
            stream.avail_in = static_cast<uInt>(
                std::min<size_t>(stored.size() - consumed, (std::numeric_limits<uInt>::max)()));
            stream.next_out = reinterpret_cast<Bytef *>(result.data() + produced);
            stream.avail_out = static_cast<uInt>(
                std::min<size_t>(result.size() - produced, (std::numeric_limits<uInt>::max)()));
            const auto in = stream.avail_in, out = stream.avail_out;
            status = inflate(&stream, Z_NO_FLUSH);
            consumed += in - stream.avail_in;
            produced += out - stream.avail_out;
            if ((status != Z_OK && status != Z_STREAM_END) ||
                (in == stream.avail_in && out == stream.avail_out))
                invalid();
        } while (status != Z_STREAM_END || consumed < stored.size());
    }
#ifdef ADIOS2_CAMPAIGN_HAVE_LZMA
    else if (rep.textCompression == "xz")
    {
        lzma_stream stream = LZMA_STREAM_INIT;
        if (lzma_stream_decoder(&stream, UINT64_MAX, LZMA_CONCATENATED) != LZMA_OK)
            invalid();
        struct End
        {
            lzma_stream *stream;
            ~End() { lzma_end(stream); }
        } end{&stream};
        stream.next_in = reinterpret_cast<const uint8_t *>(stored.data());
        stream.avail_in = stored.size();
        stream.next_out = reinterpret_cast<uint8_t *>(result.data());
        stream.avail_out = result.size();
        if (lzma_code(&stream, LZMA_FINISH) != LZMA_STREAM_END)
            invalid();
        consumed = stored.size() - stream.avail_in;
        produced = result.size() - stream.avail_out;
    }
#endif
#ifdef ADIOS2_CAMPAIGN_HAVE_BZIP2
    else if (rep.textCompression == "bzip2")
    {
        bz_stream stream{};
        if (BZ2_bzDecompressInit(&stream, 0, 0) != BZ_OK)
            invalid();
        struct End
        {
            bz_stream *stream;
            ~End() { BZ2_bzDecompressEnd(stream); }
        } end{&stream};
        int status = BZ_OK;
        do
        {
            if (status == BZ_STREAM_END)
            {
                BZ2_bzDecompressEnd(&stream);
                stream = bz_stream{};
                if (BZ2_bzDecompressInit(&stream, 0, 0) != BZ_OK)
                    invalid();
            }
            stream.next_in = const_cast<char *>(stored.data() + consumed);
            stream.avail_in = static_cast<unsigned>(
                std::min<size_t>(stored.size() - consumed, (std::numeric_limits<unsigned>::max)()));
            stream.next_out = result.data() + produced;
            stream.avail_out = static_cast<unsigned>(
                std::min<size_t>(result.size() - produced, (std::numeric_limits<unsigned>::max)()));
            const auto in = stream.avail_in, out = stream.avail_out;
            status = BZ2_bzDecompress(&stream);
            consumed += in - stream.avail_in;
            produced += out - stream.avail_out;
            if ((status != BZ_OK && status != BZ_STREAM_END) ||
                (in == stream.avail_in && out == stream.avail_out))
                invalid();
        } while (status != BZ_STREAM_END || consumed < stored.size());
    }
#endif
#ifdef ADIOS2_CAMPAIGN_HAVE_LZ4
    else if (rep.textCompression == "lz4")
    {
        LZ4F_dctx *context = nullptr;
        if (LZ4F_isError(LZ4F_createDecompressionContext(&context, LZ4F_VERSION)))
            invalid();
        std::unique_ptr<LZ4F_dctx, decltype(&LZ4F_freeDecompressionContext)> owner(
            context, LZ4F_freeDecompressionContext);
        size_t remaining = 1;
        while (consumed < stored.size())
        {
            size_t in = stored.size() - consumed, out = result.size() - produced;
            remaining = LZ4F_decompress(context, result.data() + produced, &out,
                                        stored.data() + consumed, &in, nullptr);
            if (LZ4F_isError(remaining) || (!in && !out))
                invalid();
            consumed += in;
            produced += out;
        }
        if (remaining)
            invalid();
    }
#endif
    else if (rep.textCompression != "zstd")
        throw std::runtime_error(
            "Campaign: unsupported text compression or missing codec library: " +
            rep.textCompression);
    else
    {
#ifdef ADIOS2_CAMPAIGN_HAVE_ZSTD
        std::vector<char> &decoded = result;
        auto context = ZSTD_createDStream();
        if (!context)
            throw std::runtime_error("Campaign: cannot allocate zstd decoder");
        std::unique_ptr<ZSTD_DStream, decltype(&ZSTD_freeDStream)> owner(context, ZSTD_freeDStream);
        ZSTD_initDStream(context);
        ZSTD_inBuffer input{stored.data(), stored.size(), 0};
        ZSTD_outBuffer output{decoded.data(), decoded.size(), 0};
        size_t remaining = 1;
        while (input.pos < input.size)
        {
            auto before = input.pos;
            auto produced = output.pos;
            remaining = ZSTD_decompressStream(context, &output, &input);
            if (ZSTD_isError(remaining) || (before == input.pos && produced == output.pos))
                throw std::runtime_error("Campaign: invalid zstd text or decoded length mismatch");
        }
        if (remaining || output.pos != rep.textLength)
            throw std::runtime_error("Campaign: truncated zstd text or decoded length mismatch");
        decoded.resize(rep.textLength);
        return decoded;
#else
        throw std::runtime_error("Campaign: zstd text requires a build with libzstd");
#endif
    }
    if (consumed != stored.size() || produced != rep.textLength)
        invalid();
    result.resize(rep.textLength);
    return result;
}

static int sqlcb_tarinfo(void *p, int argc, char **argv, char **azColName)
{
    std::stringstream *ss = reinterpret_cast<std::stringstream *>(p);
    *ss << argv[0] << "," << argv[1] << "," << argv[2] << ";";
    return 0;
};

std::string CampaignData::GetTarIdx(const size_t dsIdx, const size_t repIdx,
                                    const FileFormat format)
{
    std::stringstream ss;
    CampaignReplica &rep = datasets[dsIdx].replicas[repIdx];
    std::string taropt;

    /* Get files' offset info for a replica */
    sqlite3 *db = get_impl(m_DB);
    std::string sqlcmd;
    char *zErrMsg;
    sqlcmd = "SELECT filename, offset_data, size FROM archiveidx where archiveid = " +
             std::to_string(rep.archiveIdx) + " AND replicaid = " + std::to_string(repIdx);

    int rc = sqlite3_exec(db, sqlcmd.c_str(), sqlcb_tarinfo, &ss, &zErrMsg);
    if (rc != SQLITE_OK)
    {
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "ReadCampaignData",
                                             "SQL error on reading 'file' records:" + m);
        sqlite3_free(zErrMsg);
    }

    if (format == FileFormat::HDF5)
        return ".h5" + ss.str();
    else
        return ss.str();
}

void CampaignData::Close()
{
    sqlite3 *db = get_impl(m_DB);
    if (db)
    {
        sqlite3_close(db);
        m_DB = nullptr;
    }
}

/* Decompress from in-memory source to file dest until stream ends or EOF.
   inf() returns Z_OK on success, Z_MEM_ERROR if memory could not be
   allocated for processing, Z_DATA_ERROR if the deflate data is
   invalid or incomplete, Z_VERSION_ERROR if the version of zlib.h and
   the version of the library linked do not match, or Z_ERRNO if there
   is an error reading or writing the files.
   http://www.zlib.net/zlib_how.html */
int inflateToFileOrMemory(const unsigned char *source, const size_t blobsize,
                          std::ofstream *destFile, char *destData = nullptr)
{
    constexpr size_t CHUNK = 16777216;
    int ret;
    unsigned have;
    z_stream strm;

    std::vector<unsigned char> out(CHUNK);

    /* allocate inflate state */
    strm.zalloc = Z_NULL;
    strm.zfree = Z_NULL;
    strm.opaque = Z_NULL;
    strm.avail_in = 0;
    strm.next_in = Z_NULL;
    ret = inflateInit(&strm);
    if (ret != Z_OK)
        return ret;

    /* decompress until deflate stream ends or end of file */
    unsigned char *p = const_cast<unsigned char *>(source);
    uInt pos = 0;
    do
    {
        uInt CHUNK_SIZE = static_cast<uInt>(blobsize > CHUNK ? CHUNK : blobsize);
        strm.avail_in = CHUNK_SIZE;

        strm.next_in = p + pos;

        /* run inflate() on input until output buffer not full */
        do
        {
            strm.avail_out = CHUNK;
            strm.next_out = out.data();
            ret = inflate(&strm, Z_NO_FLUSH);
            switch (ret)
            {
            case Z_NEED_DICT:
                ret = Z_DATA_ERROR; /* and fall through */
            case Z_STREAM_ERROR:
            case Z_DATA_ERROR:
            case Z_MEM_ERROR:
                (void)inflateEnd(&strm);
                return ret;
            }
            have = CHUNK - strm.avail_out;
            if (destData)
            {
                memcpy(destData, out.data(), have);
                destData += have;
            }
            else
            {
                destFile->write(reinterpret_cast<char *>(out.data()), have);
                if (destFile->bad())
                {
                    helper::Throw<std::runtime_error>("Core", "Campaign", "Inflate",
                                                      "error writing file ");
                }
            }

        } while (strm.avail_out == 0);
        pos += CHUNK_SIZE;
        /* done when inflate() says it's done */
    } while (ret != Z_STREAM_END);

    /* clean up and return */
    (void)inflateEnd(&strm);
    return ret == Z_STREAM_END ? Z_OK : Z_DATA_ERROR;
}

static int64_t timeToSec(int64_t ct)
{
    int64_t t;
    if (ct > 99999999999999999)
    {
        /* nanosec to sec */
        t = ct / 1000000000;
    }
    else if (ct > 99999999999999)
    {
        /* microsec to sec */
        t = ct / 1000000;
    }
    else if (ct > 99999999999)
    {
        /* millisec to sec */
        t = ct / 1000;
    }
    else
    {
        t = ct;
    }
    return t;
}

static bool isFileNewer(const std::string path, int64_t mtime)
{
    int result;
#ifdef _WIN32
    struct _stat s;
    result = _stat(path.c_str(), &s);
#else
    struct stat s;
    result = stat(path.c_str(), &s);
#endif
    if (result != 0)
    {
        return false;
    }

    int64_t mt = static_cast<int64_t>(s.st_mtime);
    int64_t mtSec = timeToSec(mt);
    int64_t mtimeSec = timeToSec(mtime);

    /*std::cout << "   Stat(" << path << "): size = " << s.st_size
              << " mt = " << mtSec << " mtime = " << mtimeSec << "\n";*/
    return (mtSec > mtimeSec);
}

#ifdef ADIOS2_HAVE_SODIUM
void DecryptData(const unsigned char *encryptedData, size_t lenEncrypted, size_t lenDecrypted,
                 const CampaignFile &bpfile, std::string keystr, unsigned char *decryptedData)
{
    if (sodium_init() < 0)
    {
        helper::Throw<std::runtime_error>("Engine", "CampaignReader", "InitTransports",
                                          "libsodium could not be initialized");
    }
    unsigned char key[crypto_secretbox_KEYBYTES];

    size_t bin_len;
    sodium_hex2bin(key, crypto_secretbox_KEYBYTES, keystr.c_str(), keystr.size(), nullptr, &bin_len,
                   nullptr);

    if (bin_len != crypto_secretbox_KEYBYTES)
    {
        helper::Throw<std::runtime_error>("Engine", "CampaignReader", "InitTransports",
                                          "Decoding hex key string " + keystr + " failed");
    }

    // grab the nonce ptr
    size_t offset = 0;
    const unsigned char *nonce = reinterpret_cast<const unsigned char *>(encryptedData + offset);
    offset += crypto_secretbox_NONCEBYTES;

    // grab the cipher text ptr
    size_t cipherTextSize = lenDecrypted + crypto_secretbox_MACBYTES;
    const unsigned char *cipherText =
        reinterpret_cast<const unsigned char *>(encryptedData + offset);
    offset += cipherTextSize;

    if (offset != lenEncrypted)
    {
        helper::Throw<std::runtime_error>(
            "Engine", "CampaignReader", "InitTransports",
            "Encrypted data size for file " + bpfile.name +
                " in the campaign database does not match expectations");
    }

    // decrypt directly into dataOut buffer
    if (crypto_secretbox_open_easy(decryptedData, cipherText, cipherTextSize, nonce, key) != 0)
    {
        helper::Throw<std::runtime_error>("Engine", "CampaignReader", "InitTransports",
                                          "Encrypted data of file " + bpfile.name +
                                              " in the campaign database could not be decrypted");
    }
}
#endif

void CampaignData::DumpToFileOrMemory(const size_t fileIdx, std::string &keyHex,
                                      const std::string &path, char *data)
{
    CampaignFile &file = files[fileIdx];
    if (!path.empty() && isFileNewer(path, file.modtime))
    {
        // Verify file size matches expected size to detect truncated cache files
        // (e.g. from a process killed mid-write)
        struct stat st;
        if (stat(path.c_str(), &st) == 0 &&
            static_cast<uint64_t>(st.st_size) == file.lengthOriginal)
        {
            return;
        }
    }

    sqlite3 *db = get_impl(m_DB);
    int rc;
    std::string sqlcmd;
    sqlite3_stmt *statement = nullptr;
    sqlcmd = "SELECT data FROM file WHERE fileid = " + std::to_string(fileIdx) + " AND name = '" +
             file.name + "'";
    // std::cout << "SQL statement: " << sqlcmd << "\n";
    rc = sqlite3_prepare_v2(db, sqlcmd.c_str(), static_cast<int>(sqlcmd.size()), &statement, NULL);
    // Keep the blob valid until it has been copied or decompressed, and release
    // the statement on every exit so it cannot prevent the database from closing.
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statementOwner(
        statement, sqlite3_finalize);
    if (rc != SQLITE_OK)
    {
        const char *zErrMsg = sqlite3_errmsg(db);
        std::cout << "SQL error: " << zErrMsg << std::endl;
        std::string m(zErrMsg);
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "SaveToFIle",
                                             "SQL error on reading info records:" + m);
    }

    int result = 0;
    result = sqlite3_step(statement);
    if (result != SQLITE_ROW)
    {
        helper::Throw<std::invalid_argument>("Engine", "CampaignReader", "SaveToFIle",
                                             "Did not find record for :" + file.name);
    }

    int iBlobsize = sqlite3_column_bytes(statement, 0);
    const void *blob = sqlite3_column_blob(statement, 0);

    /*
    std::cout << "-- Retrieved from DB data of " << file.name << " size = " << iBlobsize
              << " compressed = " << file.compressed << " encryption key = " << keyHex
              << " compressed size = " << file.lengthCompressed
              << " original size = " << file.lengthOriginal << " blob = " << blob << "\n";
    */

    size_t blobsize = static_cast<size_t>(iBlobsize);
    void *q = const_cast<void *>(blob);
    bool free_q = false;

#ifdef ADIOS2_HAVE_SODIUM
    if (!keyHex.empty())
    {
        uint64_t decryptedSize = (file.compressed ? file.lengthCompressed : file.lengthOriginal);
        q = malloc(decryptedSize);
        free_q = true;
        DecryptData(static_cast<const unsigned char *>(blob), blobsize, decryptedSize, file, keyHex,
                    static_cast<unsigned char *>(q));
    }
#endif

    if (path.empty())
    {
        // read into memory
        if (file.compressed)
        {
            const unsigned char *ptr = static_cast<const unsigned char *>(q);
            inflateToFileOrMemory(ptr, blobsize, nullptr, data);
        }
        else
        {
            memcpy(data, q, blobsize);
        }
    }
    else
    {
        // Save to File
        std::ofstream f;
        f.rdbuf()->pubsetbuf(0, 0);
        f.open(path, std::ios::out | std::ios::binary);
        if (file.compressed)
        {
            const unsigned char *ptr = static_cast<const unsigned char *>(q);
            inflateToFileOrMemory(ptr, blobsize, &f, nullptr);
        }
        else
        {
            f.write(static_cast<const char *>(q), blobsize);
        }
        f.close();
    }

    if (free_q)
    {
        free(q);
    }
}

void CampaignData::SaveToFile(const std::string &path, const size_t fileIdx, std::string &keyHex)
{
    DumpToFileOrMemory(fileIdx, keyHex, path, nullptr);
}

void CampaignData::ReadToMemory(char *data, const size_t fileIdx, std::string &keyHex)
{
    DumpToFileOrMemory(fileIdx, keyHex, "", data);
}

size_t CampaignData::FindReplicaOnHost(const size_t datasetIdx,
                                       std::vector<std::string> localHostAliases)
{
    for (auto &it : datasets[datasetIdx].replicas)
    {
        auto repIdx = it.first;
        auto &rep = it.second;
        if (rep.deleted)
            continue;
        for (auto &localAlias : localHostAliases)
            if (hosts[rep.hostIdx].hostname == localAlias)
            {
                return repIdx;
            }
    }
    return 0;
}

std::vector<size_t> CampaignData::FindRemoteReplicas(const size_t datasetIdx,
                                                     const HostOptions &hostOptions)
{
    auto lf_KnownHost = [&](const std::string &hostname) -> bool {
        if (hostOptions.find(hostname) != hostOptions.end())
            return true;
        if (hostname == "localhost")
            return true;
        return false;
    };

    std::vector<size_t> replicas;
    // hosts that are known in host config and not archives
    for (auto &it : datasets[datasetIdx].replicas)
    {
        auto &rep = it.second;
        if (rep.deleted)
            continue;
        if (lf_KnownHost(hosts[rep.hostIdx].hostname) && !directory[rep.dirIdx].archive)
        {
            auto repIdx = it.first;
            replicas.push_back(repIdx);
        }
    }
    // "fs" archive locations on known hosts
    for (auto &it : datasets[datasetIdx].replicas)
    {
        auto &rep = it.second;
        if (rep.deleted)
            continue;

        if (lf_KnownHost(hosts[rep.hostIdx].hostname) && directory[rep.dirIdx].archive &&
            directory[rep.dirIdx].archiveSystemName == "fs")
        {
            auto repIdx = it.first;
            replicas.push_back(repIdx);
        }
    }
    // s3 hosts that are known in host config
    for (auto &it : datasets[datasetIdx].replicas)
    {
        auto &rep = it.second;
        if (rep.deleted)
            continue;
        if (lf_KnownHost(hosts[rep.hostIdx].hostname) && directory[rep.dirIdx].archive &&
            hosts[rep.hostIdx].defaultProtocol == "s3")
        {
            auto repIdx = it.first;
            replicas.push_back(repIdx);
        }
    }
    // https hosts
    for (auto &it : datasets[datasetIdx].replicas)
    {
        auto &rep = it.second;
        if (rep.deleted)
            continue;
        if (directory[rep.dirIdx].archive && hosts[rep.hostIdx].defaultProtocol == "https")
        {
            auto repIdx = it.first;
            replicas.push_back(repIdx);
        }
    }
    // Globus collections resolve via their UUID rather than a configured host alias.
    for (auto &it : datasets[datasetIdx].replicas)
    {
        const auto &rep = it.second;
        if (!rep.deleted && directory[rep.dirIdx].archive &&
            hosts[rep.hostIdx].defaultProtocol == "globus")
        {
            replicas.push_back(it.first);
        }
    }
    // unknown, non-archive hosts
    for (auto &it : datasets[datasetIdx].replicas)
    {
        auto &rep = it.second;
        if (rep.deleted)
            continue;
        if (!lf_KnownHost(hosts[rep.hostIdx].hostname) && !directory[rep.dirIdx].archive)
        {
            auto repIdx = it.first;
            replicas.push_back(repIdx);
        }
    }
    // skipping HPSS/KRONOS locations for now
    return replicas;
}

std::string FileFormat::ToString()
{
    switch (value)
    {
    case FileFormat::ADIOS:
        return "ADIOS";
    case FileFormat::HDF5:
        return "HDF5";
    case FileFormat::TEXT:
        return "TEXT";
    case FileFormat::IMAGE:
        return "IMAGE";
    default:
        return "Unknown";
    }
};

FileFormat::FileFormat(const std::string &fmtstr)
{
    if (fmtstr == "ADIOS")
    {
        value = FileFormat::ADIOS;
    }
    else if (fmtstr == "HDF5")
    {
        value = FileFormat::HDF5;
    }
    else if (fmtstr == "TEXT")
    {
        value = FileFormat::TEXT;
    }
    else if (fmtstr == "IMAGE")
    {
        value = FileFormat::IMAGE;
    }
    else
    {
        value = FileFormat::Unknown;
    }
}

} // end namespace engine
} // end namespace core
} // end namespace adios2
