/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FileHTTPS.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <regex>
#include <string_view>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#define open _open
#define fdopen _fdopen
#define close _close
#else
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>

#include "adios2/helper/adiosString.h"
#include "adios2/helper/adiosSystem.h"
#include <filesystem>

namespace adios2
{
namespace transport
{
namespace
{

struct Response
{
    char *buffer;
    size_t remaining;
    std::string contentRange;
};

size_t StoreBody(char *data, size_t size, size_t count, void *context)
{
    auto &response = *static_cast<Response *>(context);
    const auto bytes = size * count;
    if (bytes > response.remaining)
        return 0;
    std::memcpy(response.buffer, data, bytes);
    response.buffer += bytes;
    response.remaining -= bytes;
    return bytes;
}

size_t StoreHeader(char *data, size_t size, size_t count, void *context) noexcept
{
    auto &response = *static_cast<Response *>(context);
    const auto bytes = size * count;
    const std::string_view header(data, bytes);
    constexpr std::string_view name = "content-range:";
    if (header.substr(0, 5) == "HTTP/")
        response.contentRange.clear();
    else if (header.size() >= name.size() &&
             std::equal(name.begin(), name.end(), header.begin(), [](char lower, char input) {
                 return lower == input ||
                        (lower >= 'a' && lower <= 'z' && input == lower - 'a' + 'A');
             }))
    {
        const auto first = header.find_first_not_of(" \t", name.size());
        const auto last = header.find_last_not_of(" \t\r\n");
        try
        {
            if (first != std::string_view::npos && first <= last)
                response.contentRange.assign(header.substr(first, last - first + 1));
        }
        catch (...)
        {
            return 0;
        }
    }
    return bytes;
}

bool MatchesRange(const std::string &value, size_t start, size_t end)
{
    const auto expected = "bytes " + std::to_string(start) + "-" + std::to_string(end) + "/";
    if (value.compare(0, expected.size(), expected) != 0)
        return false;
    const std::string_view total(value.data() + expected.size(), value.size() - expected.size());
    if (total == "*")
        return true;
    size_t length = 0;
    const auto parsed = std::from_chars(total.data(), total.data() + total.size(), length);
    return parsed.ec == std::errc{} && parsed.ptr == total.data() + total.size() && length > end;
}

} // end anonymous namespace

FileHTTPS::FileHTTPS(helper::Comm const &comm) : Transport("File", "HTTPS", comm) {}

[[noreturn]] void FileHTTPS::Fail(const std::string &reason) const
{
    throw std::ios_base::failure("HTTPS object " + m_Name + ": " + reason);
}

FileHTTPS::~FileHTTPS() { Close(); }

void FileHTTPS::SetParameters(const Params &parameters)
{
    helper::SetParameterValue("credential_file", parameters, m_CredentialFile);
    helper::SetParameterValue("ca_file", parameters, m_CaFile);
    helper::SetParameterValue("hostname", parameters, m_Hostname);
    helper::SetParameterValue("path", parameters, m_Path);
    helper::SetParameterValue("cache", parameters, m_CachePath);
    helper::SetParameterValue("filenameintar", parameters, m_FileNameInTar);
    helper::SetParameterValueInt("verbose", parameters, m_Verbose, "");
    std::string recheck = m_RecheckMetadata ? "true" : "false";
    helper::SetParameterValue("recheck_metadata", parameters, recheck);
    m_RecheckMetadata = helper::StringTo<bool>(recheck, "");
}

FileHTTPS::Credential FileHTTPS::LoadCredential() const
{
    if (m_CredentialFile.empty())
        return {};
#ifdef _WIN32
    const int fd = open(m_CredentialFile.c_str(), O_RDONLY | O_BINARY);
#else
    const int fd = open(m_CredentialFile.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
#endif
    if (fd == -1)
        Fail("cannot open HTTPS credential record");
    struct stat info
    {
    };
    std::unique_ptr<FILE, decltype(&fclose)> record(fdopen(fd, "rb"), fclose);
    if (!record)
    {
        close(fd);
        Fail("cannot read the HTTPS runtime record");
    }
    if (fstat(fd, &info) != 0 || (info.st_mode & S_IFMT) != S_IFREG ||
#ifndef _WIN32
        info.st_uid != geteuid() || (info.st_mode & 077) ||
#endif
        info.st_size < 0 || info.st_size > 65536)
        Fail("the HTTPS runtime record must be a private regular file");

    std::string contents(static_cast<size_t>(info.st_size), '\0');
    if (std::fread(contents.data(), 1, contents.size(), record.get()) != contents.size())
        Fail("cannot read the HTTPS runtime record");
    Credential credential;
    try
    {
        const auto json = nlohmann::json::parse(contents);
        credential.origin = json.at("origin").get<std::string>();
        credential.token = json.value("access_token", std::string{});
        credential.expiresAt = json.value("expires_at", int64_t{});
    }
    catch (const nlohmann::json::exception &)
    {
        Fail("invalid HTTPS runtime record");
    }

    static const std::regex bearer("[a-zA-Z0-9._~+/-]+=*");
    if (!credential.token.empty() && !std::regex_match(credential.token, bearer))
        Fail("invalid HTTPS bearer token");
    return credential;
}

void FileHTTPS::Open(const std::string &name, Mode mode, bool, bool)
{
    if (mode != Mode::Read && mode != Mode::ReadRandomAccess)
        Fail("the transport is read-only");
    Close();
    m_Name = name;
    m_OpenMode = mode;
    m_Url = m_Hostname.empty() ? name : "https://" + m_Hostname + m_Path;
    static const std::regex url(
        "(https://(?:\\[[0-9a-fA-F:]+\\]|[a-zA-Z0-9.-]+)(?::[0-9]{1,5})?)(/.*)?");
    std::smatch match;
    if (!std::regex_match(m_Url, match, url))
        Fail("expected an HTTPS URL without user credentials");
    m_Credential = LoadCredential();
    if (!m_Credential.token.empty() && m_Credential.origin != match[1].str())
        Fail("stored token belongs to another HTTPS origin");
    SetUpCache();
    // Keep libcurl initialized for other transports through process shutdown.
    static const CURLcode initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK)
        Fail("could not initialize libcurl");
    m_Handle.reset(curl_easy_init());
    if (!m_Handle)
        Fail("could not allocate an HTTPS connection");
    m_IsOpen = true;
}

void FileHTTPS::Request(char *buffer, size_t size, size_t start)
{
    if (!m_IsOpen)
        Fail("HTTPS object is closed");
    if (!m_Credential.token.empty() && m_Credential.expiresAt <= std::time(nullptr))
        Fail("HTTPS token expired; renew the configured credential record");

    auto *curl = m_Handle.get();
    curl_easy_reset(curl);
    const bool head = buffer == nullptr;
    const auto end = head ? 0 : start + size - 1;
    Response response{buffer, size, {}};
    const auto range = head ? std::string{} : std::to_string(start) + "-" + std::to_string(end);
    const auto set = [this, curl](CURLoption option, auto value) {
        if (curl_easy_setopt(curl, option, value) != CURLE_OK)
            Fail("could not configure an HTTPS request");
    };
    set(CURLOPT_URL, m_Url.c_str());
    set(CURLOPT_FOLLOWLOCATION, 0L);
    set(CURLOPT_ACCEPT_ENCODING, "identity");
    set(CURLOPT_SSL_VERIFYPEER, 1L);
    set(CURLOPT_SSL_VERIFYHOST, 2L);
    std::string caFile = m_CaFile;
    if (caFile.empty())
        helper::GetEnv("SSL_CERT_FILE", caFile);
    if (!caFile.empty())
        set(CURLOPT_CAINFO, caFile.c_str());
    set(CURLOPT_NOSIGNAL, 1L);
    set(CURLOPT_CONNECTTIMEOUT, 15L);
    set(CURLOPT_TIMEOUT, 120L);
    set(CURLOPT_NOBODY, head ? 1L : 0L);
    set(CURLOPT_WRITEFUNCTION, StoreBody);
    set(CURLOPT_WRITEDATA, &response);
    set(CURLOPT_HEADERFUNCTION, StoreHeader);
    set(CURLOPT_HEADERDATA, &response);
    if (!m_Credential.token.empty())
    {
        set(CURLOPT_HTTPAUTH, static_cast<long>(CURLAUTH_BEARER));
        set(CURLOPT_XOAUTH2_BEARER, m_Credential.token.c_str());
    }
    if (!head)
        set(CURLOPT_RANGE, range.c_str());

    const auto result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    if (status >= 300 && status < 400)
        Fail("HTTPS redirected the request; check collection access and log in if required");
    if (status == 401)
        Fail("HTTPS authentication required or expired; renew the configured credentials");
    if (status == 403)
        Fail("HTTPS access denied for the requested object");
    if (!head && status == 200)
        Fail("HTTPS endpoint ignored the byte range request");
    if (status && status != (head ? 200 : 206))
        Fail("HTTPS request failed with HTTP " + std::to_string(status));
    if (result != CURLE_OK)
        Fail(std::string("HTTPS request failed: ") + curl_easy_strerror(result));

    if (!head)
    {
        if (response.remaining != 0 || !MatchesRange(response.contentRange, start, end))
            Fail("HTTPS response did not match the requested byte range");
        return;
    }
    curl_off_t length = -1;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
    if (length < 0 || static_cast<uintmax_t>(length) > MaxSizeT)
        Fail("HTTPS object size is unavailable");
    m_Size = static_cast<size_t>(length);
}

void FileHTTPS::SetUpCache()
{
    if (!m_CachePath.empty())
    {
        std::string path = m_Url;
        if (!m_FileNameInTar.empty())
            path = m_FileNameInTar;

        if (helper::EndsWith(path, "md.idx"))
        {
            m_CachingThisFile = true;
            m_CacheFilePath = m_CachePath + "/md.idx";
        }
        else if (helper::EndsWith(path, "mmd.0"))
        {
            m_CachingThisFile = true;
            m_CacheFilePath = m_CachePath + "/mmd.0";
        }
        else if (helper::EndsWith(path, "md.0"))
        {
            m_CachingThisFile = true;
            m_CacheFilePath = m_CachePath + "/md.0";
        }
    }

    if (m_CachingThisFile)
    {
        if (!m_RecheckMetadata)
        {
            m_CacheFileRead = std::make_unique<FileFStream>(m_Comm);
            try
            {
                m_CacheFileRead->Open(m_CacheFilePath, Mode::Read);
                m_CacheSize = m_CacheFileRead->GetSize();
                m_IsCached = true;
                m_CachingThisFile = false;
                if (m_Verbose > 0)
                {
                    std::cout << "FileHTTPS::SetUpCache: Already cached " << m_CacheFilePath
                              << ", size = " << m_CacheSize << std::endl;
                }
            }
            catch (std::ios_base::failure &)
            {
                m_CacheFileRead.reset();
                m_IsCached = false;
            }
        }
    }
}

void FileHTTPS::CheckCache(const size_t fileSize)
{
    if (m_CachingThisFile)
    {
        /* Check if cache file exists and size equals the cloud version*/
        m_CacheFileRead = std::make_unique<FileFStream>(m_Comm);
        try
        {
            m_CacheFileRead->Open(m_CacheFilePath, Mode::Read);
            size_t cacheSize = m_CacheFileRead->GetSize();
            if (cacheSize >= fileSize)
            {
                m_IsCached = true;
                m_CachingThisFile = false;
                if (m_Verbose > 0)
                {
                    std::cout << "FileHTTPS::CheckCache: Already cached " << m_CacheFilePath
                              << ", full size = " << cacheSize << std::endl;
                }
            }
            else
            {
                std::cout << "FileHTTPS::CheckCache: Partially cached " << m_CacheFilePath
                          << ", cached size = " << cacheSize << " full size = " << fileSize
                          << std::endl;
            }
        }
        catch (std::ios_base::failure &)
        {
            m_CacheFileRead.reset();
        }

        if (m_CachingThisFile)
        {
            /* Create output file for caching this data later */
            const auto lastPathSeparator(m_CacheFilePath.find_last_of(PathSeparator));
            if (lastPathSeparator != std::string::npos)
            {
                const std::string dirpath(m_CacheFilePath.substr(0, lastPathSeparator));
                std::error_code ec;
                std::filesystem::create_directories(dirpath, ec);
                // Cannot call helper::CreateDirectory() on Windows because it confuses it
                // with CreateDirectoryA()
            }
            m_CacheFileWrite = std::make_unique<FileFStream>(m_Comm);
            m_CacheFileWrite->Open(m_CacheFilePath, Mode::Write);
            if (m_Verbose > 0)
            {
                std::cout << "FileHTTPS::CheckCache: Caching turn on for " << m_CacheFilePath
                          << std::endl;
            }
        }
    }
}

void FileHTTPS::Read(char *buffer, size_t size, size_t start)
{
    if (!m_IsOpen)
        Fail("HTTPS object is closed");
    if (size == 0)
        return;
    if (start == MaxSizeT)
        start = m_Position;
    if (size > MaxSizeT - start || m_BaseOffset > MaxSizeT - start ||
        size - 1 > MaxSizeT - (m_BaseOffset + start))
        Fail("byte range overflows the object offset");
    if (m_BaseSize > 0 && (start > m_BaseSize || size > m_BaseSize - start))
        Fail("logical byte range is outside the HTTPS object");
    if (m_IsCached)
        m_CacheFileRead->Read(buffer, size, start);
    else
    {
        if (m_CachingThisFile && !m_CacheFileWrite)
            GetSize();
        if (m_IsCached)
            m_CacheFileRead->Read(buffer, size, start);
        else
        {
            Request(buffer, size, m_BaseOffset + start);
            if (m_CachingThisFile)
            {
                m_CacheFileWrite->Write(buffer, size, start);
                m_CacheFileWrite->Flush();
            }
        }
    }
    m_Position = start + size;
}

size_t FileHTTPS::GetSize()
{
    if (!m_IsOpen)
        Fail("HTTPS object is closed");
    if (m_IsCached && !m_RecheckMetadata)
        return m_BaseSize > 0 ? m_BaseSize : m_CacheSize;
    // Object size is shared by all ranges on this open transport. Close()
    // invalidates it, so reopening still checks for a changed remote object.
    if (!m_Size)
        Request(nullptr, 0, 0);
    if (m_BaseOffset > *m_Size || (m_BaseSize > 0 && m_BaseSize > *m_Size - m_BaseOffset))
        Fail("logical byte range is outside the HTTPS object");
    const auto size = m_BaseSize > 0 ? m_BaseSize : *m_Size;
    if (m_CachingThisFile && !m_CacheFileWrite)
        CheckCache(size);
    return size;
}

void FileHTTPS::Close()
{
    m_CacheFileRead.reset();
    m_CacheFileWrite.reset();
    m_IsCached = false;
    m_CachingThisFile = false;
    m_CacheSize = 0;
    m_Handle.reset();
    m_Credential = {};
    m_Size.reset();
    m_Position = 0;
    m_IsOpen = false;
}

void FileHTTPS::SeekToEnd() { m_Position = GetSize(); }
void FileHTTPS::SeekToBegin() { m_Position = 0; }
void FileHTTPS::Seek(size_t start) { m_Position = start == MaxSizeT ? GetSize() : start; }
size_t FileHTTPS::CurrentPos() { return m_Position; }
void FileHTTPS::Write(const char *, size_t, size_t) { Fail("the transport is read-only"); }
void FileHTTPS::Delete() { Fail("the transport is read-only"); }
void FileHTTPS::Truncate(size_t) { Fail("the transport is read-only"); }
void FileHTTPS::MkDir(const std::string &) { Fail("the transport is read-only"); }

} // end namespace transport
} // end namespace adios2
