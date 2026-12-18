/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ADIOS2_ENGINE_CAMPAIGNDATA_H_
#define ADIOS2_ENGINE_CAMPAIGNDATA_H_

#include <cstdint>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "adios2/common/ADIOSTypes.h" // HostOptions

namespace adios2
{
namespace helper
{
class Comm;
}

namespace core
{
namespace engine
{

// Validate HTTPS access before opening a campaign replica with embedded metadata.
Params PrepareGlobusTransport(const helper::Comm &comm, const std::string &collection,
                              std::string &path, bool bp5);

struct CampaignHost
{
    std::string hostname;
    std::string longhostname;
    std::string defaultProtocol; // empty, "https", "s3", or "globus"
    std::vector<size_t> dirIdx;  // index in CampaignData.directory global list of dirs
};

struct CampaignDirectory
{
    size_t hostIdx;
    std::string path;
    bool archive; // true if this is on an archival storage
    std::string archiveSystemName;
    std::vector<size_t> archiveIDs;
};

struct CampaignKey
{
    std::string id;
    std::string keyHex; // sodium key in hex format
};

struct CampaignFile
{
    std::string name;
    // size_t datasetIdx; // index of grandparent CampaignDataset in the map
    //  std::vector<size_t> replicaIdxs; // CampaignReplicas using this file in CampaignDataset
    bool compressed;
    uint64_t lengthOriginal;
    uint64_t lengthCompressed;
    int64_t modtime;
    std::string checksum; // SHA1 checksum of file
};

class FileFormat
{
    // See https://stackoverflow.com/questions/21295935/can-a-c-enum-class-have-methods
public:
    enum Value : uint8_t
    {
        Unknown,
        ADIOS,
        HDF5,
        TEXT,
        IMAGE
    };

    FileFormat() = default;
    constexpr FileFormat(Value ff) : value(ff) {}
    FileFormat(const std::string &fmtstr);

    // Prevent usage: if(fileformat)
    explicit operator bool() const = delete;

    // Enables code like
    // 1. ds.format == FileFormat::HDF5
    // 2. switch (ds.format)
    //    {
    //      case FileFormat::HDF5: ...
    constexpr operator Value() const { return value; }

    std::string ToString();

private:
    Value value;
};

struct CampaignReplica
{
    std::string name;
    size_t hostIdx;
    size_t dirIdx;
    size_t archiveIdx; // > 0 means an archived replica
    size_t datasetIdx; // index of parent CampaignDataset in the map
    bool deleted;
    bool hasKey;
    size_t keyIdx;
    std::string textCompression;
    uint64_t textLength = 0;
    uint64_t size;             // replica size on remote location (may exceed 4 GB on 32-bit)
    std::vector<size_t> files; // file indices in CampaignDataset, ordered by fileid
    // image replicas have resolution information (ds.format == FileFormat::IMAGE)
    size_t x;
    size_t y;
};

// Decode the complete stored representation before applying a byte selection.
std::vector<char> DecodeCampaignText(const CampaignReplica &rep, const std::vector<char> &stored);

struct CampaignDataset
{
    std::string name;
    std::string uuid;
    size_t tsid;    // time series id, 0 = not part of any time series
    size_t tsorder; // order for a time-series, 0..n-1
    FileFormat format;
    bool deleted;
    std::map<size_t, CampaignReplica> replicas; // indexed by replicaID, 1..n, not contiguous
    std::map<size_t, CampaignFile> files;       // indexed by fileID, 1..n, not contiguous
};

struct CampaignTimeSeries
{
    size_t tsid;
    std::string name;
    // map of datasets of a time-series: <tsorder, datasetIdx>
    // indexed by tsorder, 0..n-1, not contiguous
    std::map<size_t, size_t> datasets;
};

struct CampaignVersion
{
    std::string versionStr;
    int major;
    int minor;
    int micro;
    double version;
};

// Metadata loaded from an ACX index. SQLite handles and row decoding stay in
// CampaignData; readers consume these records to define variables/attributes.
struct CampaignIndexStepRange
{
    size_t dataset; // physical dataset rowid in the ACA
    std::string datasetName;
    size_t start; // first logical step of this variable in the member
    size_t steps;
};

struct CampaignIndexEntry
{
    std::string archive;
    int64_t dataset; // ACA dataset rowid, or a negative logical series ID
    std::string datasetName;
    std::string name; // variable name within the dataset (image resolution, or empty for text)
    std::string format;
    // Present only for explicit ACX time series; null retains legacy resolution.
    std::shared_ptr<const std::vector<CampaignIndexStepRange>> stepRanges;
};

struct CampaignIndexVariable
{
    std::string name;
    CampaignIndexEntry source;
    DataType type;
    size_t steps;
    int64_t dimensions;
    std::string shape; // decoded by definition workers, not the SQLite streamer
    std::string minimum;
    std::string maximum;
    std::string value; // JSON scalar metadata
};

struct CampaignIndexAttribute
{
    std::string name;
    DataType type;
    std::string value; // JSON scalar or array
};

struct CampaignIndex
{
    std::vector<CampaignIndexVariable> variables;
    std::vector<CampaignIndexAttribute> attributes;
};

class CampaignData
{
public:
    /* hosts, keys and directories use compact vector indices in this class.
       Map database rowids explicitly: ACA 0.8 merges can leave gaps after
       deletion or allocate new rowids above retired identities.

       Datasets and their replicas are stored in a map, indexed by their
       rowid values (1..n). Deleted items still exists in database but will
       not be added to the map here.

       File's datasetIdx and replicaIdx are 1..n as in the database.

       TimeSeries is a series of Datasets with a given tsid, ordered by tsorder (0..n-1).
    */
    CampaignVersion version;
    std::vector<CampaignHost> hosts;
    std::vector<CampaignKey> keys;
    std::vector<CampaignDirectory> directory;
    std::map<size_t, size_t> hostRows;               // database rowid -> hosts vector index
    std::map<size_t, size_t> directoryRows;          // database rowid -> directory vector index
    std::map<size_t, size_t> keyRows;                // database rowid -> keys vector index
    std::map<size_t, CampaignDataset> datasets;      // indexed by datasetID, 1..n, not contiguous
    std::map<size_t, CampaignTimeSeries> timeseries; // indexed by tsid, 1..n, not contiguous
    std::map<size_t, std::string> tarnames;          // indexed by rowid of archive table
    std::map<size_t, CampaignFile> files;            // indexed by fileid, 1..n, not contiguous

    CampaignData() = default;
    ~CampaignData() { Close(); }

    CampaignData(const CampaignData &) = delete;
    CampaignData &operator=(const CampaignData &) = delete;

    static std::string ResolvePath(const std::string &name, const std::string &store);

    // One read-only SQLite connection, used only by the calling thread. Each
    // callback receives at most batchSize owned rows, variables then attributes.
    // The consumer may swap out the batch; no SQLite column pointers escape.
    static void StreamIndex(const std::string &path, size_t batchSize,
                            const std::function<void(CampaignIndex &)> &consume);

    void Open(const std::string path);
    void ReadDatabase();
    void Close();

    void SaveToFile(const std::string &path, const size_t fileIdx, std::string &keyHex);

    // assumed that memory for data is allocated
    void ReadToMemory(char *data, const size_t fileIdx, std::string &keyHex);

    // return 0 if there is no replica found for 'hostname', otherwise the replica index
    size_t FindReplicaOnHost(const size_t datasetIdx, std::vector<std::string> localHostAliases);

    /* return remote replicas in order of
     * 1. known remote host (has an entry in the hosts config) and not archive directory
     * 2. known s3 host
     * 3. https host
     * 4. other "fs" archive locations on known hosts (but not HPSS, Kronos)
     * 5. unknown hosts (not in hosts config)
     */
    std::vector<size_t> FindRemoteReplicas(const size_t datasetIdx, const HostOptions &hostOptions);

    std::string GetTarIdx(const size_t dsIdx, const size_t repIdx, const FileFormat format);

private:
    class Query;

    void DumpToFileOrMemory(const size_t fileIdx, std::string &keyHex, const std::string &path,
                            char *data);
    void *m_DB = nullptr;
};

} // end namespace engine
} // end namespace core
} // end namespace adios2

#endif /* ADIOS2_ENGINE_CAMPAIGDATA_H_ */
