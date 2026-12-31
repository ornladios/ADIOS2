/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <chrono>
#include <cstdio>
#include <errno.h>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory> // unique_ptr (uninitialized read scratch)
#include <mutex>
#include <stdexcept>
#include <thread>
#include <tuple>

#include "adios2/helper/adiosMath.h" // SetWithinLimit
#include "adios2/toolkit/remote/EVPathRemote.h"
#include "adios2/toolkit/remote/XrootdHttpRemote.h"
#include "adios2/toolkit/remote/XrootdRemote.h"
#include "adios2/toolkit/transport/OpenFile.h"
#include "adios2/toolkit/transport/file/FileFStream.h"
#include <adios2-perfstubs-interface.h>
#include <filesystem>

#include "adios2/toolkit/filepool/FilePool.h"

#include "BP5Reader.h"
#include "BP5Reader.tcc"
#include "adios2/toolkit/derived/ExprNode.h"

using TP = std::chrono::high_resolution_clock::time_point;
#define NOW() std::chrono::high_resolution_clock::now();
#define DURATION(T1, T2) static_cast<double>((T2 - T1).count()) / 1000000000.0;

namespace adios2
{
namespace core
{
namespace engine
{

BP5Reader::BP5Reader(IO &io, const std::string &name, const Mode mode, helper::Comm comm)
: Engine("BP5Reader", io, name, mode, std::move(comm)), m_Remote(), m_JSONProfiler(m_Comm)
{
    PERFSTUBS_SCOPED_TIMER("BP5Reader::Open");
    Init();
    m_IsOpen = true;
}

BP5Reader::BP5Reader(IO &io, const std::string &name, const Mode mode, helper::Comm comm,
                     const char *md, const size_t mdsize)
: Engine("BP5Reader", io, name, mode, std::move(comm)), m_Remote(), m_JSONProfiler(m_Comm)
{
    PERFSTUBS_SCOPED_TIMER("BP5Reader::Open");
    m_ReadMetadataFromFile = false;
    Init();
    ProcessMetadataFromMemory(md);
    m_IsOpen = true;
}

BP5Reader::~BP5Reader()
{
    if (m_BP5Deserializer)
        delete m_BP5Deserializer;
    if (m_IsOpen)
    {
        DestructorClose(m_FailVerbose);
    }
    m_IsOpen = false;
}

void BP5Reader::DestructorClose(bool Verbose) noexcept
{
    // Nothing special needs to be done to "close" a BP5 reader during shutdown
    // if it hasn't already been Closed
    m_IsOpen = false;
}

static const char BP5HEADER[] = "BP5     ";
constexpr size_t HEADERLENGTH = 8; // this must be the same across all engines

void BP5Reader::GetMetadata(char **md, size_t *size)
{
    uint64_t sizes[3] = {m_Metadata.Size(), m_MetaMetadata.m_Buffer.size(),
                         m_MetadataIndex.m_Buffer.size()};

    /* BP5 modifies the metadata block in memory during processing
       so we have to read it from file again
    */
    std::vector<char> mdbuf(sizes[0]);
    if (!m_MDFile)
    {
        std::string metadataFile(GetBPMetadataFileName(m_Name));
        m_MDFile = m_DataFiles->Acquire(metadataFile, m_dataIsRemote);
    }
    m_MDFile->Read(mdbuf.data(), sizes[0], 0);

    size_t mdsize = HEADERLENGTH + sizeof(sizes) + sizes[0] + sizes[1] + sizes[2];
    *md = (char *)malloc(mdsize);
    *size = mdsize;
    char *p = *md;

    memcpy(p, BP5HEADER, HEADERLENGTH);
    p += HEADERLENGTH;
    memcpy(p, sizes, sizeof(sizes));
    p += sizeof(sizes);
    memcpy(p, mdbuf.data(), sizes[0]);
    p += sizes[0];
    memcpy(p, m_MetaMetadata.m_Buffer.data(), sizes[1]);
    p += sizes[1];
    memcpy(p, m_MetadataIndex.m_Buffer.data(), sizes[2]);
    p += sizes[2];
}

void BP5Reader::ProcessMetadataFromMemory(const char *md)
{
    uint64_t size_mdidx, size_md, size_mmd;
    char header[HEADERLENGTH + 1];
    const char *p = md;
    memcpy(header, p, HEADERLENGTH);
    header[HEADERLENGTH] = '\0';
    p = p + HEADERLENGTH;
    std::string h1(BP5HEADER);
    std::string h2(header);
    if (h1 != h2)
    {
        helper::Throw<std::invalid_argument>(
            "Engine", "BP5Reader", "ProcessMetadataFromMemory",
            "BP5Reader was called with in-memory object but the header is invalid: [" + h2 +
                "]  for file " + m_Name);
    }

    memcpy(&size_md, p, sizeof(uint64_t));
    p = p + sizeof(uint64_t);
    memcpy(&size_mmd, p, sizeof(uint64_t));
    p = p + sizeof(uint64_t);
    memcpy(&size_mdidx, p, sizeof(uint64_t));
    p = p + sizeof(uint64_t);

    std::string hint("when processing metadata from memory");

    m_Metadata.Resize(size_md, hint);
    std::memcpy(m_Metadata.Data(), p, size_md);
    p = p + size_md;

    size_t pos = 0;
    m_MetaMetadata.Resize(size_mmd, hint);
    helper::CopyToBuffer(m_MetaMetadata.m_Buffer, pos, p, size_mmd);
    p = p + size_mmd;

    pos = 0;
    m_MetadataIndex.Resize(size_mdidx, hint);
    helper::CopyToBuffer(m_MetadataIndex.m_Buffer, pos, p, size_mdidx);
    p = p + size_mdidx;

    size_t parsedIdxSize = 0;
    const auto stepsBefore = m_StepsCount;

    parsedIdxSize = ParseMetadataIndex(m_MetadataIndex, 0, true);

    // cut down the index buffer by throwing away the read but unprocessed
    // steps
    m_MetadataIndex.m_Buffer.resize(parsedIdxSize);
    // next time read index file from this position
    m_MDIndexFileAlreadyReadSize += parsedIdxSize;

    // At this point first in time we learned the writer's major and we can
    // create the serializer object
    if (!m_BP5Deserializer)
    {
        m_BP5Deserializer = new format::BP5Deserializer(m_WriterIsRowMajor, m_ReaderIsRowMajor,
                                                        (m_OpenMode == Mode::ReadRandomAccess),
                                                        false, m_Minifooter.IsLittleEndian);
        m_BP5Deserializer->m_Engine = this;
    }

    if (m_StepsCount > stepsBefore)
    {
        InstallMetaMetaData(m_MetaMetadata);

        if (m_OpenMode == Mode::ReadRandomAccess)
        {
            for (size_t Step = 0; Step < m_MetadataIndexTable.size(); Step++)
            {
                m_BP5Deserializer->SetupForStep(Step,
                                                m_WriterMap[m_WriterMapIndex[Step]].WriterCount);
                InstallMetadataForTimestep(Step);
            }
        }
    }
}

bool BP5Reader::StepMetadataFormatsKnown(size_t Step)
{
    // Can every writer rank's metadata block for this step be decoded, i.e.
    // is each block's format among the (possibly truncated) mmd.0 records
    // installed so far? Checked before any block is installed so a step is
    // either fully available or not present at all.
    size_t pgstart = m_MetadataIndexTable[Step][0];
    size_t Position = pgstart + sizeof(uint64_t); // skip total data size
    const uint64_t WriterCount = m_WriterMap[m_WriterMapIndex[Step]].WriterCount;
    size_t MDPosition = Position + 2 * sizeof(uint64_t) * WriterCount;
    for (size_t WriterRank = 0; WriterRank < WriterCount; WriterRank++)
    {
        size_t ThisMDSize =
            helper::ReadValue<uint64_t>(m_Metadata.Data(), Position, m_Minifooter.IsLittleEndian);
        char *ThisMD = m_Metadata.Data() + MDPosition;
        if (!m_BP5Deserializer->MetadataFormatKnown(ThisMD))
        {
            return false;
        }
        MDPosition += ThisMDSize;
    }
    return true;
}

bool BP5Reader::InstallMetadataForTimestep(size_t Step)
{
    if (!StepMetadataFormatsKnown(Step))
    {
        if (m_OpenMode != Mode::ReadRandomAccess)
        {
            helper::Throw<std::runtime_error>(
                "Engine", "BP5Reader", "InstallMetadataForTimestep",
                "step metadata references data formats missing from a truncated "
                "meta-metadata (mmd.0) file; the file was likely cut short by an "
                "interrupted writer");
        }
        return false;
    }
    size_t pgstart = m_MetadataIndexTable[Step][0];
    size_t Position = pgstart + sizeof(uint64_t); // skip total data size
    const uint64_t WriterCount = m_WriterMap[m_WriterMapIndex[Step]].WriterCount;
    size_t MDPosition = Position + 2 * sizeof(uint64_t) * WriterCount;
    for (size_t WriterRank = 0; WriterRank < WriterCount; WriterRank++)
    {
        // variable metadata for timestep
        size_t ThisMDSize =
            helper::ReadValue<uint64_t>(m_Metadata.Data(), Position, m_Minifooter.IsLittleEndian);
        char *ThisMD = m_Metadata.Data() + MDPosition;
        if ((m_OpenMode == Mode::ReadRandomAccess) || (m_FlattenSteps))
        {
            m_BP5Deserializer->InstallMetaData(ThisMD, ThisMDSize, WriterRank, Step);
        }
        else
        {
            m_BP5Deserializer->InstallMetaData(ThisMD, ThisMDSize, WriterRank);
        }
        MDPosition += ThisMDSize;
    }
    for (size_t WriterRank = 0; WriterRank < WriterCount; WriterRank++)
    {
        // attribute metadata for timestep
        size_t ThisADSize =
            helper::ReadValue<uint64_t>(m_Metadata.Data(), Position, m_Minifooter.IsLittleEndian);
        char *ThisAD = m_Metadata.Data() + MDPosition;
        if (ThisADSize > 0)
        {
            if (m_BP5Deserializer->MetadataFormatKnown(ThisAD))
            {
                m_BP5Deserializer->InstallAttributeData(ThisAD, ThisADSize);
            }
            else if (!m_AttrFormatWarned)
            {
                // format lost to a truncated mmd.0: variables may still be
                // fully readable, so degrade to serving them without attributes
                m_AttrFormatWarned = true;
                if (m_Comm.Rank() == 0)
                    std::cerr << "ADIOS2 BP5 reader WARNING: " << m_Name
                              << " attribute metadata references a data format missing from "
                                 "the meta-metadata file (truncated by an interrupted "
                                 "writer?); attributes will be unavailable"
                              << std::endl;
            }
        }
        MDPosition += ThisADSize;
    }
#ifdef ADIOS2_HAVE_DERIVED_VARIABLE
    // Reader-derived variables with attribute bindings stay pending until the
    // attributes (installed above, after variable metadata) are available.
    m_BP5Deserializer->InstallReaderDerivedVariables();
#endif
    return true;
}

bool BP5Reader::ParallelInstallMetadataForTimestep(size_t Step)
{
    if (!StepMetadataFormatsKnown(Step))
    {
        if (m_OpenMode != Mode::ReadRandomAccess)
        {
            helper::Throw<std::runtime_error>(
                "Engine", "BP5Reader", "ParallelInstallMetadataForTimestep",
                "step metadata references data formats missing from a truncated "
                "meta-metadata (mmd.0) file; the file was likely cut short by an "
                "interrupted writer");
        }
        return false;
    }
    const uint64_t WriterCount = m_WriterMap[m_WriterMapIndex[Step]].WriterCount;
    size_t m_MetadataThreads = m_Parameters.MetadataThreads;
    size_t nThreads = (m_MetadataThreads < WriterCount ? m_MetadataThreads : WriterCount);
    size_t nextRank = 0;
    std::mutex mutexRankMetadata;
    std::vector<size_t> MDsize_vec(WriterCount);
    std::vector<size_t> MDpos_vec(WriterCount);
    std::vector<void *> PreppedBuffer_vec(WriterCount);
    std::vector<FFSTypeHandle> FFSFormat_vec(WriterCount);

    auto lf_GetNextRank = [&]() -> size_t {
        std::lock_guard<std::mutex> lockGuard(mutexRankMetadata);
        size_t idx = MaxSizeT;
        if (nextRank < WriterCount)
        {
            idx = nextRank;
            ++nextRank;
        }
        return idx;
    };

    auto lf_InstallForRank = [&](const size_t threadID) -> bool {
        while (true)
        {
            const auto rank = lf_GetNextRank();
            if (rank > WriterCount)
            {
                break;
            }
            size_t ThisMDSize = MDsize_vec[rank];
            char *ThisMD = m_Metadata.Data() + MDpos_vec[rank];
            FFSTypeHandle FFSFormat = FFSFormat_vec[rank];
            void *PreppedBuffer =
                m_BP5Deserializer->MetadataBufferPrep(ThisMD, ThisMDSize, rank, FFSFormat);
            {
                std::lock_guard<std::mutex> lockGuard(mutexRankMetadata);
                PreppedBuffer_vec[rank] = PreppedBuffer;
                FFSFormat_vec[rank] = FFSFormat;
            }
        }
        return true;
    };

    std::vector<std::future<bool>> futures(nThreads);
    size_t pgstart = m_MetadataIndexTable[Step][0];
    size_t Position = pgstart + sizeof(uint64_t); // skip total data size
    size_t MDPosition = Position + 2 * sizeof(uint64_t) * WriterCount;
    for (size_t WriterRank = 0; WriterRank < WriterCount; WriterRank++)
    {
        // variable metadata for timestep
        size_t ThisMDSize =
            helper::ReadValue<uint64_t>(m_Metadata.Data(), Position, m_Minifooter.IsLittleEndian);
        MDsize_vec[WriterRank] = ThisMDSize;
        MDpos_vec[WriterRank] = MDPosition;
        char *ThisMD = m_Metadata.Data() + MDPosition;
        FFSFormat_vec[WriterRank] = m_BP5Deserializer->BufferMetaMetaPrep(ThisMD);
        MDPosition += ThisMDSize;
    }

    {
        std::vector<std::future<bool>> futures(nThreads);

        // launch Threads-1 threads to process subsets of handles,
        // then main thread process the last subset
        for (size_t tid = 0; tid < nThreads; ++tid)
        {
            futures[tid] = std::async(std::launch::async, lf_InstallForRank, tid + 1);
        }

        // wait for all async threads
        for (auto &f : futures)
        {
            (void)f.get();
        }
    }
    // complete the metadata installation, serial part
    for (size_t WriterRank = 0; WriterRank < WriterCount; WriterRank++)
    {
        if ((m_OpenMode == Mode::ReadRandomAccess) || (m_FlattenSteps))
        {
            m_BP5Deserializer->InstallMetadataBuffer(PreppedBuffer_vec[WriterRank], WriterRank,
                                                     Step, FFSFormat_vec[WriterRank]);
        }
        else
        {
            m_BP5Deserializer->InstallMetadataBuffer(PreppedBuffer_vec[WriterRank], WriterRank,
                                                     SIZE_MAX, FFSFormat_vec[WriterRank]);
        }
    }

    for (size_t WriterRank = 0; WriterRank < WriterCount; WriterRank++)
    {
        // attribute metadata for timestep
        size_t ThisADSize =
            helper::ReadValue<uint64_t>(m_Metadata.Data(), Position, m_Minifooter.IsLittleEndian);
        char *ThisAD = m_Metadata.Data() + MDPosition;
        if (ThisADSize > 0)
        {
            if (m_BP5Deserializer->MetadataFormatKnown(ThisAD))
            {
                m_BP5Deserializer->InstallAttributeData(ThisAD, ThisADSize);
            }
            else if (!m_AttrFormatWarned)
            {
                // format lost to a truncated mmd.0: variables may still be
                // fully readable, so degrade to serving them without attributes
                m_AttrFormatWarned = true;
                if (m_Comm.Rank() == 0)
                    std::cerr << "ADIOS2 BP5 reader WARNING: " << m_Name
                              << " attribute metadata references a data format missing from "
                                 "the meta-metadata file (truncated by an interrupted "
                                 "writer?); attributes will be unavailable"
                              << std::endl;
            }
        }
        MDPosition += ThisADSize;
    }
#ifdef ADIOS2_HAVE_DERIVED_VARIABLE
    // Reader-derived variables with attribute bindings stay pending until the
    // attributes (installed above, after variable metadata) are available.
    m_BP5Deserializer->InstallReaderDerivedVariables();
#endif
    return true;
}

StepStatus BP5Reader::BeginStep(StepMode mode, const float timeoutSeconds)
{
    PERFSTUBS_SCOPED_TIMER("BP5Reader::BeginStep");

    if (m_OpenMode != Mode::Read)
    {
        helper::Throw<std::logic_error>("Engine", "BP5Reader", "BeginStep",
                                        "BeginStep called in random access mode");
    }
    if (m_BetweenStepPairs)
    {
        helper::Throw<std::logic_error>("Engine", "BP5Reader", "BeginStep",
                                        "BeginStep() is called a second time "
                                        "without an intervening EndStep()");
    }

    if (mode != StepMode::Read)
    {
        helper::Throw<std::invalid_argument>(
            "Engine", "BP5Reader", "BeginStep",
            "mode is not supported yet, only Read is valid for engine "
            "BP5Reader, in call to BeginStep");
    }

    // used to inquire for variables in streaming mode
    m_IO.m_ReadStreaming = true;

    StepStatus status = StepStatus::OK;
    if (m_FirstStep)
    {
        if (!m_StepsCount)
        {
            // not steps was found in Open/Init, check for new steps now
            status = CheckForNewSteps(Seconds(timeoutSeconds));
        }
    }
    else
    {
        if (m_CurrentStep + 1 >= m_StepsCount)
        {
            // we processed steps in memory, check for new steps now
            status = CheckForNewSteps(Seconds(timeoutSeconds));
        }
    }

    if (status == StepStatus::OK)
    {
        m_BetweenStepPairs = true;
        if (m_FirstStep)
        {
            m_FirstStep = false;
        }
        else
        {
            ++m_CurrentStep;
        }

        m_IO.m_EngineStep = m_CurrentStep;

        m_BP5Deserializer->SetupForStep(m_CurrentStep,
                                        m_WriterMap[m_WriterMapIndex[m_CurrentStep]].WriterCount);

        if (m_Parameters.MetadataThreads > 1)
        {
            ParallelInstallMetadataForTimestep(m_CurrentStep);
        }
        else
        {
            InstallMetadataForTimestep(m_CurrentStep);
        }
        m_IO.ResetVariablesStepSelection(false, "in call to BP5 Reader BeginStep");
    }

    return status;
}

size_t BP5Reader::CurrentStep() const { return m_CurrentStep; }

void BP5Reader::CheckGetInStep(const VariableBase &variable) const
{
    if (m_OpenMode == Mode::Read && !m_BetweenStepPairs)
    {
        helper::Throw<std::logic_error>("Engine", "BP5Reader", "Get",
                                        "Get() of variable " + variable.m_Name +
                                            " outside a BeginStep()/EndStep() pair. In Mode::Read "
                                            "data is read step by step; to read without steps, "
                                            "open the file in Mode::ReadRandomAccess");
    }
}

void BP5Reader::EndStep()
{
    if (m_OpenMode != Mode::Read)
    {
        helper::Throw<std::logic_error>("Engine", "BP5Reader", "EndStep",
                                        "EndStep called in random access mode");
    }
    if (!m_BetweenStepPairs)
    {
        helper::Throw<std::logic_error>("Engine", "BP5Reader", "EndStep",
                                        "EndStep() is called without a successful BeginStep()");
    }
    m_BetweenStepPairs = false;
    PERFSTUBS_SCOPED_TIMER("BP5Reader::EndStep");
    PerformGets();
    for (auto &item : MinBlocksInfoMap)
    {
        delete item.second;
    }
    MinBlocksInfoMap.clear();
}

std::string BP5Reader::UpdateWithTarInfo(const std::string &path, Params &params)
{
    if (m_dataIsRemote)
        return path;
    auto fileName = std::filesystem::path(path).filename().string();
    std::string retval = path;
    if (m_Parameters.verbose > 1)
    {
        std::cout << "--- UpdateWithTarInfo path = " << path << ", fileName = " << fileName
                  << "  map size = " << m_TarInfoMap.size() << std::endl;
    }
    auto it = m_TarInfoMap.find(fileName);
    if (it != m_TarInfoMap.end())
    {
        std::string offset = std::to_string(std::get<0>(it->second));
        std::string size = std::to_string(std::get<1>(it->second));
        params["taroffset"] = offset;
        params["tarsize"] = size;
        params["filenameintar"] = fileName;
        // Do not use this for URLs: retval = std::filesystem::path(path).parent_path().string();
        retval = path.substr(0, path.length() - fileName.length() - 1);
        if (m_Parameters.verbose > 1)
        {
            std::cout << "--- UpdateWithTarInfo Add params taroffset = " << offset
                      << ", tarsize = " << size << " for file " << retval << std::endl;
        }
    }
    return retval;
}

double BP5Reader::ReadData(PoolableFile *DataFile, const size_t WriterRank, const size_t Timestep,
                           const uint64_t StartOffset, const size_t Length, char *Destination)
{
    /*
     * Warning: this function is called by multiple threads
     */
    size_t FlushCount = m_MetadataIndexTable[Timestep][2];
    size_t DataPosPos = m_MetadataIndexTable[Timestep][3];

    /* Each block is in exactly one flush. The StartOffset was calculated
       as if all the flushes were in a single contiguous block in file.
    */
    TP startRead = NOW();
    auto lf_ReadAt = [&](const uint64_t base, const uint64_t offset) {
        const uint64_t maxOffset = static_cast<uint64_t>(std::numeric_limits<size_t>::max());
        if (offset > maxOffset || base > maxOffset - offset)
        {
            helper::Throw<std::overflow_error>("Engine", "BP5Reader", "ReadData",
                                               "file offset exceeds size_t on this platform");
        }
        try
        {
            DataFile->Read(Destination, Length, static_cast<size_t>(base + offset));
        }
        catch (std::ios_base::failure &e)
        {
            if (m_WriterIsActive)
            {
                helper::Throw<std::ios_base::failure>(
                    "Engine", "BP5Reader", "ReadData",
                    std::string(e.what()) +
                        " -- the file is still marked as actively written; if its writer no "
                        "longer exists, run adios2_deactivate_bp on it to mark it final");
            }
            throw;
        }
    };
    size_t InfoStartPos = DataPosPos + (WriterRank * (2 * FlushCount + 1) * sizeof(uint64_t));
    uint64_t SumDataSize = 0; // count in contiguous space
    for (size_t flush = 0; flush < FlushCount; flush++)
    {
        uint64_t ThisDataPos = helper::ReadValue<uint64_t>(m_MetadataIndex.m_Buffer, InfoStartPos,
                                                           m_Minifooter.IsLittleEndian);
        uint64_t ThisDataSize = helper::ReadValue<uint64_t>(m_MetadataIndex.m_Buffer, InfoStartPos,
                                                            m_Minifooter.IsLittleEndian);

        if (StartOffset < SumDataSize + ThisDataSize)
        {
            // discount offsets of skipped flushes
            uint64_t Offset = StartOffset - SumDataSize;
            lf_ReadAt(ThisDataPos, Offset);
            TP endRead = NOW();
            double timeRead = DURATION(startRead, endRead);
            return timeRead;
        }
        SumDataSize += ThisDataSize;
    }

    uint64_t ThisDataPos = helper::ReadValue<uint64_t>(m_MetadataIndex.m_Buffer, InfoStartPos,
                                                       m_Minifooter.IsLittleEndian);
    uint64_t Offset = StartOffset - SumDataSize;
    lf_ReadAt(ThisDataPos, Offset);

    TP endRead = NOW();
    double timeRead = DURATION(startRead, endRead);
    return timeRead;
}

void BP5Reader::PerformGets()
{
    // if dataIsRemote is true and m_Remote is not true, this is our first time through
    // PerformGets() Either we don't need a remote open (m_dataIsRemote=false), or we need to Open
    // remote file (or die trying)
    if (m_dataIsRemote && !m_Remote)
    {
        bool RowMajorOrdering = (m_IO.m_ArrayOrder == ArrayOrdering::RowMajor);

        // If nothing is pending, don't open
        if (m_BP5Deserializer->DefaultGetContext().PendingGetRequests.size() == 0)
            return;

        Params params;
        if (!m_Parameters.TarInfo.empty())
            params["TarInfo"] = m_Parameters.TarInfo;
        if (!m_Parameters.SelectSteps.empty())
            params["SelectSteps"] = m_Parameters.SelectSteps;
        if (m_Parameters.IgnoreFlattenSteps)
            params["IgnoreFlattenSteps"] = "true";
        // Send our file id so the server can detect stale cached metadata (0 = none).
        if (m_FileUUID != 0)
            params["FileUUID"] = std::to_string(m_FileUUID);

        m_Remote = GetRemote(m_RemoteSetup, m_RemoteName, m_OpenMode, RowMajorOrdering, params);

#ifdef ADIOS2_HAVE_KVCACHE
        if (getenv("useKVCache"))
        {
            m_KVCache.OpenConnection();
            m_Fingerprint = m_Parameters.UUID;
            if (m_Fingerprint.empty())
            {
                m_KVCache.RemotePathHashMd5(m_RemoteName, m_Fingerprint);
            }
            m_KVCache.SetLocalCacheFile(m_Name + PathSeparator + "data");
        }
#endif
        if (m_Remote == nullptr)
        {
            helper::Throw<std::ios_base::failure>(
                "Engine", "BP5Reader", "OpenFiles",
                "Remote file " + m_Name +
                    " cannot be opened. Possible server or file specification error.");
        }
        if (!(*m_Remote)) // evaluate validity of object, not just that the pointer is non-NULL
        {
            helper::Throw<std::ios_base::failure>(
                "Engine", "BP5Reader", "OpenFiles",
                "Remote file " + m_Name +
                    " cannot be opened. Possible server or file specification error.");
        }
    }

    if (m_Remote)
    {
#ifdef ADIOS2_HAVE_KVCACHE
        if (getenv("useKVCache"))
        {
            PerformRemoteGetsWithKVCache();
        }
        else
        {
            PerformRemoteGets();
        }
#else
        PerformRemoteGets();
#endif
    }
    else
    {
        PerformLocalGets(m_BP5Deserializer->DefaultGetContext());
    }

    // clear pending requests inside deserializer
    m_BP5Deserializer->ClearGetState();
}

std::unique_ptr<core::GetContext> BP5Reader::NewGetContext()
{
    // Needs ReadRandomAccess (no step lifecycle) + reentrant Read (POSIX only).
    if (m_OpenMode != Mode::ReadRandomAccess)
    {
        return nullptr;
    }
    if (!m_HasReentrantReadTransport)
    {
        return nullptr;
    }
    return std::make_unique<format::BP5Deserializer::BP5GetContext>();
}

void BP5Reader::DoGetContextDeferred(core::GetContext &abstract_ctx, VariableBase &variable,
                                     void *data, const Selection &selection)
{
    auto &ctx = static_cast<format::BP5Deserializer::BP5GetContext &>(abstract_ctx);
    m_BP5Deserializer->QueueGet(ctx, variable, data, selection);
}

void BP5Reader::PerformGets(core::GetContext &abstract_ctx)
{
    if (m_dataIsRemote)
    {
        helper::Throw<std::logic_error>("Engine", "BP5Reader", "PerformGets(GetContext&)",
                                        "Context-bearing PerformGets is supported only for "
                                        "local (non-remote) BP5 reads");
    }
    auto &ctx = static_cast<format::BP5Deserializer::BP5GetContext &>(abstract_ctx);
    PerformLocalGets(ctx);
}

void BP5Reader::PerformRemoteGetsWithKVCache()
{
    auto GetRequests = m_BP5Deserializer->DefaultGetContext().PendingGetRequests;
    std::vector<Remote::GetHandle> handles;

    struct RequestInfo
    {
        size_t ReqSeq;
        size_t TypeSize;
        size_t ReqSize;
        std::string CacheKey;
        bool DirectCopy;
        kvcache::QueryBox ReqBox;
        void *Data;

        // Constructor to initialize Start and Count with DimCount
        RequestInfo(size_t dimCount) : ReqBox(dimCount) {}
    };
    std::vector<RequestInfo> remoteRequestsInfo;
    std::vector<RequestInfo> cachedRequestsInfo;

    for (size_t req_seq = 0; req_seq < GetRequests.size(); req_seq++)
    {
        auto &Req = GetRequests[req_seq];
        const DataType varType = m_IO.InquireVariableType(Req.VarName);
        VariableBase *VB = m_BP5Deserializer->GetVariableBaseFromBP5VarRec(Req.VarRec);

        std::string keyPrefix = m_Fingerprint + "|" + Req.VarName + "|";
        if (Req.BlockID != std::numeric_limits<std::size_t>::max())
        {
            MinVarInfo *minBlocksInfo = nullptr;
            if (MinBlocksInfoMap.find(keyPrefix) == MinBlocksInfoMap.end())
            {
                minBlocksInfo = MinBlocksInfo(*VB, Req.RelStep);
                MinBlocksInfoMap[keyPrefix] = minBlocksInfo;
            }
            else
            {
                minBlocksInfo = MinBlocksInfoMap[keyPrefix];
            }
            Req.Start.resize(minBlocksInfo->Dims);
            Req.Count.resize(minBlocksInfo->Dims);
            for (auto &blockInfo : minBlocksInfo->BlocksInfo)
            {
                if (Req.BlockID == blockInfo.BlockID)
                {
                    for (int i = 0; i < minBlocksInfo->Dims; i++)
                    {
                        Req.Start[i] = blockInfo.Start[i];
                        Req.Count[i] = blockInfo.Count[i];
                    }
                    break;
                }
            }
        }

        // Start/Count in cache includes steps as first dimension
        adios2::Dims cacheStart = helper::DimsWithStep(Req.RelStep, Req.Start);
        adios2::Dims cacheCount = helper::DimsWithStep(Req.StepCount, Req.Count);

        RequestInfo ReqInfo(cacheCount.size());
        ReqInfo.ReqSeq = req_seq;
        ReqInfo.TypeSize = helper::GetDataTypeSize(varType);

        kvcache::QueryBox targetBox(cacheStart, cacheCount);
        std::string targetKey = keyPrefix + targetBox.toString();

        // Exact Match: check if targetKey exists
        if (m_KVCache.Exists(targetKey))
        {
            ReqInfo.CacheKey = targetKey;
            ReqInfo.DirectCopy = true;
            ReqInfo.ReqSize = targetBox.size();
            cachedRequestsInfo.push_back(ReqInfo);

            // std::cout << "Found " << targetKey << " in cache" << std::endl;
        }
        else
        {
            int max_depth = 999;
            if (getenv("maxDepth"))
            {
                max_depth = std::stoi(getenv("maxDepth"));
            }

            std::unordered_set<std::string> samePrefixKeys;
            std::vector<kvcache::QueryBox> regularBoxes;
            std::vector<kvcache::QueryBox> cachedBoxes;
            m_KVCache.KeyPrefixExistence(keyPrefix, samePrefixKeys);

            if (samePrefixKeys.size() > 0)
            {
                targetBox.GetMaxInteractBox(samePrefixKeys, max_depth, 0, regularBoxes,
                                            cachedBoxes);
            }
            else
            {
                regularBoxes.push_back(targetBox);
            }

            /*std::cout << "Going to retrieve " << regularBoxes.size()
                      << " boxes from remote server, and " << cachedBoxes.size()
                      << " boxes from cache" << std::endl;*/

            // Get data from remote server
            for (auto &box : regularBoxes)
            {

                ReqInfo.ReqSize = box.size();
                ReqInfo.CacheKey = keyPrefix + box.toString();
                ReqInfo.ReqBox = box;
                ReqInfo.Data = malloc(ReqInfo.ReqSize * ReqInfo.TypeSize);
                std::vector<size_t> start;
                std::vector<size_t> count;
                box.StartToVector(start, 1); // start without step
                box.CountToVector(count, 1); // count without step
                size_t stepStart = box.Start[0];
                size_t stepCount = box.Count[0];
                auto handle = m_Remote->Get(Req.VarName, stepStart, stepCount, Req.BlockID, count,
                                            start, Req.AccuracyRequested, ReqInfo.Data,
                                            ReqInfo.ReqSize * ReqInfo.TypeSize);
                handles.push_back(handle);
                remoteRequestsInfo.push_back(ReqInfo);
            }

            // Get data from cache
            for (auto &box : cachedBoxes)
            {
                ReqInfo.CacheKey = keyPrefix + box.toString();
                ReqInfo.ReqBox = box;
                ReqInfo.DirectCopy = false;
                cachedRequestsInfo.push_back(ReqInfo);
            }
        }
    }

    // Get data from cache server
    std::cout << "RemoteGet " << GetRequests.size() << " requests, fileID " << m_Fingerprint
              << " cached " << cachedRequestsInfo.size() << " remote " << handles.size() << " items"
              << std::endl;
    for (auto &ReqInfo : cachedRequestsInfo)
    {
        m_KVCache.AppendGetCommandInBatch(ReqInfo.CacheKey.c_str());
    }

    for (auto &ReqInfo : cachedRequestsInfo)
    {
        auto &Req = GetRequests[ReqInfo.ReqSeq];
        if (ReqInfo.DirectCopy)
        {
            m_KVCache.ExecuteGetBatch(ReqInfo.CacheKey.c_str(), ReqInfo.ReqSize * ReqInfo.TypeSize,
                                      Req.Data);
        }
        else
        {
            void *data = malloc(ReqInfo.ReqBox.size() * ReqInfo.TypeSize);
            m_KVCache.ExecuteGetBatch(ReqInfo.CacheKey.c_str(),
                                      ReqInfo.ReqBox.size() * ReqInfo.TypeSize, data);
            // cache result includes steps, need to adjust output Start/Count for N+1 dim copy
            adios2::Dims outStart = helper::DimsWithStep(Req.RelStep, Req.Start);
            adios2::Dims outCount = helper::DimsWithStep(Req.StepCount, Req.Count);
            helper::NdCopy(reinterpret_cast<char *>(data), ReqInfo.ReqBox.Start,
                           ReqInfo.ReqBox.Count, true, false, reinterpret_cast<char *>(Req.Data),
                           outStart, outCount, true, false, static_cast<int>(ReqInfo.TypeSize));
            free(data);
        }
    }

    // Get data from remote and cache it
    for (size_t handle_seq = 0; handle_seq < handles.size(); handle_seq++)
    {
        auto handle = handles[handle_seq];
        m_Remote->WaitForGet(handle);
        auto &ReqInfo = remoteRequestsInfo[handle_seq];
        auto &Req = GetRequests[ReqInfo.ReqSeq];
        // cache result includes steps, need to adjust output Start/Count for N+1 dim copy
        adios2::Dims outStart = helper::DimsWithStep(Req.RelStep, Req.Start);
        adios2::Dims outCount = helper::DimsWithStep(Req.StepCount, Req.Count);
        helper::NdCopy(reinterpret_cast<char *>(ReqInfo.Data), ReqInfo.ReqBox.Start,
                       ReqInfo.ReqBox.Count, true, false, reinterpret_cast<char *>(Req.Data),
                       outStart, outCount, true, false, static_cast<int>(ReqInfo.TypeSize));

        m_KVCache.AppendSetCommandInBatch(ReqInfo.CacheKey.c_str(),
                                          ReqInfo.ReqSize * ReqInfo.TypeSize, ReqInfo.Data);
        free(ReqInfo.Data);
    }

    // Execute batch commands of Set
    for (size_t handle_seq = 0; handle_seq < handles.size(); handle_seq++)
    {
        auto &ReqInfo = remoteRequestsInfo[handle_seq];
        m_KVCache.ExecuteSetBatch(ReqInfo.CacheKey.c_str());
    }
}

void BP5Reader::PerformRemoteGets()
{
    auto GetRequests = m_BP5Deserializer->DefaultGetContext().PendingGetRequests;

    /* A memory selection describes the layout of the caller's buffer, not what
     * to fetch, so it is applied on this side: the remote returns the box
     * contiguously and it is placed here, as FinalizeGet does for a local read.
     * Without this the box lands at the front of the buffer and the ghost
     * cells the caller left room for are overwritten. */
    struct MemSelScatter
    {
        void *Dest;
        std::unique_ptr<char[]> Box;
        Dims Start;
        Dims Count;
        Dims MemoryStart;
        Dims MemoryCount;
        int ElementSize;
    };
    std::vector<MemSelScatter> memSelScatters;

    /* Refuse what cannot be placed before allocating anything, so a throw here
     * does not leak a staging buffer. */
    for (auto &Req : GetRequests)
    {
        if (Req.MemoryStart.empty())
        {
            continue;
        }
        VariableBase *VB = m_BP5Deserializer->GetVariableBaseFromBP5VarRec(Req.VarRec);
        if (Req.StepCount > 1)
        {
            helper::Throw<std::invalid_argument>(
                "Engine", "BP5Reader", "PerformRemoteGets",
                "a memory selection on a multi-step Get is not supported for remote data, "
                "for variable " +
                    VB->m_Name + "; read the steps one at a time");
        }
        /* Only a bounding-box request carries Start and Count; a block request
         * leaves them empty, and there is no geometry to place the box into. */
        if (Req.Count.size() != Req.MemoryStart.size() ||
            Req.Start.size() != Req.MemoryStart.size())
        {
            helper::Throw<std::invalid_argument>(
                "Engine", "BP5Reader", "PerformRemoteGets",
                "a memory selection needs a bounding box of the same number of dimensions "
                "to place, for variable " +
                    VB->m_Name);
        }
    }

    for (auto &Req : GetRequests)
    {
        if (Req.MemoryStart.empty())
        {
            continue;
        }
        VariableBase *VB = m_BP5Deserializer->GetVariableBaseFromBP5VarRec(Req.VarRec);
        const size_t boxBytes = helper::GetTotalSize(Req.Count) * VB->m_ElementSize;
        auto box = std::make_unique<char[]>(boxBytes);
        memSelScatters.push_back({Req.Data, std::move(box), Req.Start, Req.Count, Req.MemoryStart,
                                  Req.MemoryCount, (int)VB->m_ElementSize});
        Req.Data = memSelScatters.back().Box.get();
    }

    /* Every coordinate below is in one frame: the box occupies
     * [Start, Start+Count).  The staging buffer covers exactly that, and the
     * caller's buffer covers MemoryCount with the box at MemoryStart inside it,
     * so its origin in this frame is Start - MemoryStart. */
    auto lf_PlaceMemorySelections = [&]() {
        for (auto &s : memSelScatters)
        {
            Dims destMemStart(s.Start.size());
            for (size_t d = 0; d < s.Start.size(); ++d)
            {
                destMemStart[d] = s.Start[d] - s.MemoryStart[d];
            }
            helper::NdCopy(s.Box.get(), s.Start, s.Count, true, false, (char *)s.Dest, s.Start,
                           s.Count, true, false, s.ElementSize, s.Start, s.Count, destMemStart,
                           s.MemoryCount);
        }
        memSelScatters.clear();
    };

    // Try batch get first — single HTTP round-trip for all variables
    {
        std::vector<Remote::BatchGetRequest> batchReqs;
        batchReqs.reserve(GetRequests.size());
        for (auto &Req : GetRequests)
        {
            VariableBase *VB = m_BP5Deserializer->GetVariableBaseFromBP5VarRec(Req.VarRec);
            size_t destSize = helper::GetTotalSize(Req.Count) * Req.StepCount * VB->m_ElementSize;
            batchReqs.push_back({Req.VarName, Req.RelStep, Req.StepCount, Req.BlockID, Req.Count,
                                 Req.Start, Req.AccuracyRequested, Req.Data, destSize});
        }
        if (m_Remote->BatchGet(batchReqs))
        {
            lf_PlaceMemorySelections();
            return;
        }
    }

    // Fall back to individual Gets
    std::vector<Remote::GetHandle> handles;
    for (auto &Req : GetRequests)
    {
        VariableBase *VB = m_BP5Deserializer->GetVariableBaseFromBP5VarRec(Req.VarRec);
        size_t destSize = helper::GetTotalSize(Req.Count) * Req.StepCount * VB->m_ElementSize;
        auto handle = m_Remote->Get(Req.VarName, Req.RelStep, Req.StepCount, Req.BlockID, Req.Count,
                                    Req.Start, Req.AccuracyRequested, Req.Data, destSize);
        handles.push_back(handle);
    }

    size_t nHandles = handles.size();

    size_t nextHandle = 0;
    std::mutex mutexReadRequests;

    auto lf_GetNextHandle = [&]() -> size_t {
        std::lock_guard<std::mutex> lockGuard(mutexReadRequests);
        size_t reqidx = MaxSizeT;
        if (nextHandle < nHandles)
        {
            reqidx = nextHandle;
            ++nextHandle;
        }
        return reqidx;
    };

    auto lf_WaitForGet = [&](const size_t threadID) -> bool {
        while (true)
        {
            const auto reqidx = lf_GetNextHandle();
            if (reqidx > nHandles)
            {
                break;
            }
            m_Remote->WaitForGet(handles[reqidx]);
        }
        return true;
    };

    if (m_Threads > 1 && nHandles > 1)
    {
        size_t nThreads = (m_Threads < nHandles ? m_Threads : nHandles);
        std::vector<std::future<bool>> futures(nThreads - 1);

        for (size_t tid = 0; tid < nThreads - 1; ++tid)
        {
            futures[tid] = std::async(std::launch::async, lf_WaitForGet, tid + 1);
        }

        lf_WaitForGet(0);

        for (auto &f : futures)
        {
            (void)f.get();
        }
    }
    else
    {
        for (auto &handle : handles)
        {
            m_Remote->WaitForGet(handle);
        }
    }

    lf_PlaceMemorySelections();
}

void BP5Reader::PerformLocalGets(format::BP5Deserializer::BP5GetContext &ctx)
{
    auto lf_CompareReqSubfile =
        [&](const adios2::format::BP5Deserializer::ReadRequest &r1,
            const adios2::format::BP5Deserializer::ReadRequest &r2) -> bool {
        return (m_WriterMap[m_WriterMapIndex[r1.Timestep]].RankToSubfile[r1.WriterRank] <
                m_WriterMap[m_WriterMapIndex[r2.Timestep]].RankToSubfile[r2.WriterRank]);
    };

    std::call_once(m_InitialWriterActiveCheckFlag, [this]() {
        CheckWriterActive();
        ApplyFailOnEOFPolicy();
    });
    // TP start = NOW();
    PERFSTUBS_SCOPED_TIMER("BP5Reader::PerformGets");
    {
        std::lock_guard<std::mutex> lock(m_ProfilerMutex);
        m_JSONProfiler.Start("DataRead");
    }
    size_t maxReadSize;

    // TP startGenerate = NOW();
    auto ReadRequests = m_BP5Deserializer->GenerateReadRequests(ctx, false, &maxReadSize);
    size_t nRequest = ReadRequests.size();
    // TP endGenerate = NOW();
    // double generateTime = DURATION(startGenerate, endGenerate);

    size_t nextRequest = 0;
    std::mutex mutexReadRequests;

    auto lf_GetNextRequest = [&]() -> size_t {
        std::lock_guard<std::mutex> lockGuard(mutexReadRequests);
        size_t reqidx = MaxSizeT;
        if (nextRequest < nRequest)
        {
            reqidx = nextRequest;
            ++nextRequest;
        }
        if (reqidx <= nRequest)
        {
            std::lock_guard<std::mutex> profLock(m_ProfilerMutex);
            m_JSONProfiler.AddBytes("dataread", ReadRequests[reqidx].ReadLength);
        }
        return reqidx;
    };

    auto lf_Reader = [&](const int FileManagerID,
                         const size_t maxOpenFiles) -> std::tuple<double, double, double, size_t> {
        double copyTotal = 0.0;
        double readTotal = 0.0;
        double subfileTotal = 0.0;
        size_t nReads = 0;
        // Uninitialized on purpose: vector<char>(n) value-initializes, so each
        // thread memset maxReadSize once per step even though every byte handed
        // to NdCopy is overwritten by the read that precedes it.
        std::unique_ptr<char[]> buf(new char[maxReadSize]);

        std::unique_ptr<PoolableFile> DataFile = nullptr;
        size_t LastSubfileNum = -1;
        while (true)
        {
            double timeSubfile = 0.0;
            const auto reqidx = lf_GetNextRequest();
            if (reqidx > nRequest)
            {
                break;
            }
            auto &Req = ReadRequests[reqidx];
            if (!Req.DestinationAddr)
            {
                Req.DestinationAddr = buf.get();
            }
            size_t SubfileNum = static_cast<size_t>(
                m_WriterMap[m_WriterMapIndex[Req.Timestep]].RankToSubfile[Req.WriterRank]);

            // if we're on the same subfile, DataFile is already valid
            // (We're Acquiring the datafile here rather than in ReadData to increase reuse in case
            // multiple consecutive requests target the same subfile
            if (SubfileNum != LastSubfileNum)
            {
                TP startSubfile = NOW();
                const std::string subFileName =
                    GetBPSubStreamName(m_DataFilesName, SubfileNum, m_Minifooter.HasSubFiles, true);
                DataFile = m_DataFiles->Acquire(subFileName);

                TP endSubfile = NOW();
                timeSubfile += DURATION(startSubfile, endSubfile);
            }
            double timeRead = ReadData(DataFile.get(), Req.WriterRank, Req.Timestep,
                                       Req.StartOffset, Req.ReadLength, Req.DestinationAddr);

            TP startCopy = NOW();
            m_BP5Deserializer->FinalizeGet(ctx, Req, false);
            TP endCopy = NOW();
            subfileTotal += timeSubfile;
            readTotal += timeRead;
            copyTotal += DURATION(startCopy, endCopy);
            ++nReads;
        }
        return std::make_tuple(subfileTotal, readTotal, copyTotal, nReads);
    };

    // TP startRead = NOW();
    // double sortTime = 0.0;
    if (m_Threads > 1 && nRequest > 1)
    {
        // TP startSort = NOW();
        std::sort(ReadRequests.begin(), ReadRequests.end(), lf_CompareReqSubfile);
        // TP endSort = NOW();
        // sortTime = DURATION(startSort, endSort);
        size_t nThreads = (m_Threads < nRequest ? m_Threads : nRequest);

        size_t maxOpenFiles = helper::SetWithinLimit(
            (size_t)m_Parameters.MaxOpenFilesAtOnce / nThreads, (size_t)1, MaxSizeT);

        std::vector<std::future<std::tuple<double, double, double, size_t>>> futures(nThreads - 1);

        // launch Threads-1 threads to process subsets of requests,
        // then main thread process the last subset
        for (size_t tid = 0; tid < nThreads - 1; ++tid)
        {
            futures[tid] = std::async(std::launch::async, lf_Reader, (int)(tid + 1), maxOpenFiles);
        }
        // main thread runs last subset of reads
        /*auto tMain = */ lf_Reader(0, maxOpenFiles);
        /*{
            double tSubfile = std::get<0>(tMain);
            double tRead = std::get<1>(tMain);
            double tCopy = std::get<2>(tMain);
            size_t nReads = std::get<3>(tMain);
            std::cout << " -> PerformGets() thread MAIN total = "
                      << tSubfile + tRead + tCopy << "s, subfile = " << tSubfile
                      << "s, read = " << tRead << "s, copy = " << tCopy
                      << ", nReads = " << nReads << std::endl;
        }*/

        // wait for all async threads
        for (auto &f : futures)
        {
            (void)f.get();
        }
    }
    else
    {
        // Uninitialized: see the threaded path above.
        std::unique_ptr<char[]> buf(new char[maxReadSize]);
        std::unique_ptr<PoolableFile> DataFile = nullptr;
        size_t LastSubfileNum = -1;
        for (auto &Req : ReadRequests)
        {
            if (!Req.DestinationAddr)
            {
                Req.DestinationAddr = buf.get();
            }
            {
                std::lock_guard<std::mutex> profLock(m_ProfilerMutex);
                m_JSONProfiler.AddBytes("dataread", Req.ReadLength);
            }
            size_t SubfileNum = static_cast<size_t>(
                m_WriterMap[m_WriterMapIndex[Req.Timestep]].RankToSubfile[Req.WriterRank]);

            // if we're on the same subfile, DataFile is already valid
            // (We're Acquiring the datafile here rather than in ReadData to increase reuse in case
            // multiple consecutive requests target the same subfile
            if (SubfileNum != LastSubfileNum)
            {
                TP startSubfile = NOW();
                const std::string subFileName =
                    GetBPSubStreamName(m_DataFilesName, SubfileNum, m_Minifooter.HasSubFiles, true);
                DataFile = m_DataFiles->Acquire(subFileName);

                TP endSubfile = NOW();
                double timeSubfile = DURATION(startSubfile, endSubfile);
                (void)timeSubfile;
            }
            ReadData(DataFile.get(), Req.WriterRank, Req.Timestep, Req.StartOffset, Req.ReadLength,
                     Req.DestinationAddr);
            m_BP5Deserializer->FinalizeGet(ctx, Req, false);
        }
    }
    m_BP5Deserializer->FinalizeDerivedGets(ctx, ReadRequests);
    ctx.Clear();
    {
        std::lock_guard<std::mutex> profLock(m_ProfilerMutex);
        m_JSONProfiler.Stop("DataRead");
    }
    /*TP end = NOW();
    double t1 = DURATION(start, end);
    double t2 = DURATION(startRead, end);
    std::cout << " -> PerformGets() total = " << t1 << "s, Read loop = " << t2
              << "s, sort = " << sortTime << "s, generate = " << generateTime
              << ", nRequests = " << nRequest << std::endl;*/
}

// PRIVATE
void BP5Reader::Init()
{
    if ((m_OpenMode != Mode::Read) && (m_OpenMode != Mode::ReadRandomAccess))
    {
        helper::Throw<std::invalid_argument>("Engine", "BP5Reader", "Init",
                                             "BPFileReader only supports OpenMode::Read or "
                                             "OpenMode::ReadRandomAccess from" +
                                                 m_Name);
    }

    if (m_IO.m_TransportsParameters.size() > 1)
    {
        helper::Throw<std::invalid_argument>(
            "Engine", "BP5Reader", "Init",
            "BP5 engine accepts only one transport per IO; got " +
                std::to_string(m_IO.m_TransportsParameters.size()) +
                ". Multiple parallel transports per IO are no longer supported.");
    }

    // if IO was involved in reading before this flag may be true now
    m_IO.m_ReadStreaming = false;
    m_ReaderIsRowMajor = (m_IO.m_ArrayOrder == ArrayOrdering::RowMajor);
    InitParameters();
    InitTransports();
    if (!m_Parameters.SelectSteps.empty())
    {
        m_SelectedSteps.ParseSelection(m_Parameters.SelectSteps);
    }

    // Don't try to open the remote file when we open local metadata.  Do that on demand.
    if (!m_Parameters.RemoteDataPath.empty())
        m_dataIsRemote = true;
    if (getenv("DoRemote") || getenv("DoXRootD") || getenv("DoXRootDHttps") ||
        getenv("DoXRootDHttp") || getenv("DoXRootDXrdCl"))
        m_dataIsRemote = true;

    if (m_dataIsRemote)
    {
        if (!m_Parameters.RemoteDataPath.empty())
        {
            m_RemoteName = m_Parameters.RemoteDataPath;
        }
        else if (getenv("DoRemote") || getenv("DoXRootD") || getenv("DoXRootDHttps") ||
                 getenv("DoXRootDHttp") || getenv("DoXRootDXrdCl"))
        {
            m_RemoteName = m_Name;
        }
        m_RemoteSetup = GetRemoteSetup(m_Parameters.RemoteHost);
        if (m_RemoteSetup.hostName.empty())
        {
            helper::Throw<std::invalid_argument>(
                "Engine", "BP5Reader", "OpenFiles",
                "No remote hostname was found for dataset " + m_RemoteName +
                    ". Make sure you define proper access to the server to serve this path.");
        }
        if (m_RemoteSetup.protocol == HostAccessProtocol::Invalid)
        {
            if (m_RemoteSetup.hostName == "localhost")
            {
                // special case for debugging on localhost
                m_RemoteSetup.protocol = HostAccessProtocol::SSH;
            }
            else
            {
                helper::Throw<std::invalid_argument>(
                    "Engine", "BP5Reader", "OpenFiles",
                    "No acceptable protocol (xrootd or ssh) was found for " +
                        m_RemoteSetup.hostName + " to read " + m_RemoteName +
                        ". Make sure you define proper access to the server to serve this path.");
            }
        }
    }

    if (m_ReadMetadataFromFile)
    {
        /* Do a collective wait for the file(s) to appear within timeout.
           Make sure every process comes to the same conclusion */
        const Seconds timeoutSeconds = Seconds(m_Parameters.OpenTimeoutSecs);

        Seconds pollSeconds = Seconds(m_Parameters.BeginStepPollingFrequencySecs);
        if (pollSeconds > timeoutSeconds)
        {
            pollSeconds = timeoutSeconds;
        }

        TimePoint timeoutInstant = Now() + timeoutSeconds;
        OpenFiles(timeoutInstant, pollSeconds, timeoutSeconds);
        UpdateBuffer(timeoutInstant, pollSeconds / 10, timeoutSeconds);
    }
}

void BP5Reader::InitParameters()
{
    ParseParams(m_IO, m_Parameters);
    // Don't wait for a missing file unless asked to (FileStream sets a timeout)
    if (m_Parameters.OpenTimeoutSecs < 0.0f)
    {
        m_Parameters.OpenTimeoutSecs = 0.0f;
    }

    m_Threads = m_Parameters.Threads;
    if (m_Threads == 0)
    {
        helper::Comm m_NodeComm = m_Comm.GroupByShm("creating per-node comm at BP5 Open(read)");
        unsigned int NodeSize = static_cast<unsigned int>(m_NodeComm.Size());
        unsigned int NodeThreadSize = helper::NumHardwareThreadsPerNode();
        if (NodeThreadSize > 0)
        {
            m_Threads = helper::SetWithinLimit(NodeThreadSize / NodeSize, 1U, 16U);
        }
        else
        {
            m_Threads = helper::SetWithinLimit(8U / NodeSize, 1U, 8U);
        }
    }

    m_Parameters.MaxOpenFilesAtOnce = (unsigned int)helper::SetWithinLimit(
        (size_t)m_Parameters.MaxOpenFilesAtOnce, (size_t)1, MaxSizeT);
    size_t limit = helper::RaiseLimitNoFile();
    if (m_Parameters.MaxOpenFilesAtOnce > (unsigned int)limit - 8)
    {
        m_Parameters.MaxOpenFilesAtOnce = (unsigned int)limit - 8;
    }
    if (m_Parameters.MaxOpenFilesAtOnce < m_Threads)
    {
        if (m_Comm.Rank() == 0)
        {
            std::cerr << "Warning, Read threads count (" << m_Threads
                      << ") greater than max open files(" << m_Parameters.MaxOpenFilesAtOnce
                      << "), lowering threads limit" << std::endl;
        }
        m_Threads = (unsigned int)m_Parameters.MaxOpenFilesAtOnce;
    }
}

bool BP5Reader::SleepOrQuit(const TimePoint &timeoutInstant, const Seconds &pollSeconds)
{
    auto now = Now();
    if (now >= timeoutInstant)
    {
        return false;
    }
    auto remainderTime = timeoutInstant - now;
    auto sleepTime = pollSeconds;
    if (remainderTime < sleepTime)
    {
        sleepTime = remainderTime;
    }
    std::this_thread::sleep_for(sleepTime);
    return true;
}

size_t BP5Reader::OpenWithTimeout(std::unique_ptr<PoolableFile> &file, const std::string &fileName,
                                  const TimePoint &timeoutInstant, const Seconds &pollSeconds,
                                  std::string &lasterrmsg /*INOUT*/,
                                  std::shared_ptr<FilePool> filePool)
{
    // Use provided filePool or default to m_DataFiles
    if (!filePool)
    {
        filePool = m_DataFiles;
    }
    size_t flag = 1; // 0 = OK, opened file, 1 = timeout, 2 = error
    do
    {
        try
        {
            errno = 0;
            // if dataIsRemote, our filename is real and not in a tar file
            bool skipTarInfoParameter = m_dataIsRemote;
            file = filePool->Acquire(fileName, skipTarInfoParameter);
            if (file && file->file)
            {
                m_HasReentrantReadTransport = file->file->m_ReentrantRead;
            }
            flag = 0; // found file
            break;
        }
        catch (std::ios_base::failure &e)
        {
            lasterrmsg = std::string("errno=" + std::to_string(errno) + ": " + e.what());
            if (errno == ENOENT)
            {
                flag = 1; // timeout
            }
            else
            {
                flag = 2; // fatal error
                break;
            }
        }
    } while (SleepOrQuit(timeoutInstant, pollSeconds));
    return flag;
}

void BP5Reader::OpenFiles(TimePoint &timeoutInstant, const Seconds &pollSeconds,
                          const Seconds &timeoutSeconds)
{
    /* Poll */
    size_t flag = 1; // 0 = OK, opened file, 1 = timeout, 2 = error
    std::string lasterrmsg;
    if (m_Comm.Rank() == 0)
    {
        /* Open the metadata index table */
        std::string metadataIndexFile(GetBPMetadataIndexFileName(m_Name));

        flag = OpenWithTimeout(m_MDIndexFile, metadataIndexFile, timeoutInstant, pollSeconds,
                               lasterrmsg, m_MetadataFiles);
        if (flag == 0)
        {
            /* Open the metadata file */
            std::string metadataFile(GetBPMetadataFileName(m_Name));

            /* We found md.idx. If we don't find md.0 immediately  we should
             * wait a little bit hoping for the file system to catch up.
             * This slows down finding the error in file reading mode but
             * it will be more robust in streaming mode
             */
            if (timeoutSeconds == Seconds(0.0))
            {
                timeoutInstant += Seconds(5.0);
            }

            flag = OpenWithTimeout(m_MDFile, metadataFile, timeoutInstant, pollSeconds, lasterrmsg,
                                   m_MetadataFiles);
            if (flag != 0)
            {
                /* Close the metadata index table */
                m_MDIndexFile->Close();
            }
            else
            {
                /* Open the metametadata file */
                const std::string metametadataFile(GetBPMetaMetadataFileName(m_Name));

                /* We found md.idx. If we don't find md.0 immediately  we should
                 * wait a little bit hoping for the file system to catch up.
                 * This slows down finding the error in file reading mode but
                 * it will be more robust in streaming mode
                 */
                if (timeoutSeconds == Seconds(0.0))
                {
                    timeoutInstant += Seconds(5.0);
                }

                flag = OpenWithTimeout(m_MetaMetadataFile, metametadataFile, timeoutInstant,
                                       pollSeconds, lasterrmsg, m_MetadataFiles);
                if (flag != 0)
                {
                    /* Close the metametadata index table */
                    m_MDIndexFile->Close();
                    m_MDFile->Close();
                }
            }
        }
    }

    flag = m_Comm.BroadcastValue(flag, 0);
    if (flag == 2)
    {
        if (m_Comm.Rank() == 0 && !lasterrmsg.empty())
        {
            helper::Throw<std::ios_base::failure>("Engine", "BP5Reader", "OpenFiles",
                                                  "File " + m_Name +
                                                      " cannot be opened: " + lasterrmsg);
        }
        else
        {
            helper::Throw<std::ios_base::failure>("Engine", "BP5Reader", "OpenFiles",
                                                  "File " + m_Name + " cannot be opened");
        }
    }
    else if (flag == 1)
    {
        if (m_Comm.Rank() == 0)
        {
            helper::Throw<std::ios_base::failure>(
                "Engine", "BP5Reader", "OpenFiles",
                "File " + m_Name + " could not be found within the " +
                    std::to_string(timeoutSeconds.count()) + "s timeout: " + lasterrmsg);
        }
        else
        {
            helper::Throw<std::ios_base::failure>(
                "Engine", "BP5Reader", "OpenFiles",
                "File " + m_Name + " could not be found within the " +
                    std::to_string(timeoutSeconds.count()) + "s timeout");
        }
    }

    /* The writer stores the index header together with its first step. A
     * reader that follows the writer (IgnoreActiveFlag=false) opens without it
     * and waits for steps in BeginStep(), possibly in the writer's own process.
     * Any other reader waits for the header within the open timeout: without
     * it there is nothing to read (e.g. the writer was killed before it
     * completed a step). */
    if ((m_OpenMode != Mode::ReadRandomAccess) && !m_Parameters.IgnoreActiveFlag)
    {
        return;
    }
    size_t haveHeader = 0;
    if (m_Comm.Rank() == 0)
    {
        const Seconds headerPoll = std::max(pollSeconds, Seconds(0.1));
        do
        {
            if (m_MDIndexFile->GetSize() >= m_IndexHeaderSize)
            {
                haveHeader = 1;
                break;
            }
        } while (SleepOrQuit(timeoutInstant, headerPoll));
    }
    haveHeader = m_Comm.BroadcastValue(haveHeader, 0);
    if (!haveHeader)
    {
        helper::Throw<std::runtime_error>(
            "Engine", "BP5Reader", "OpenFiles",
            "metadata index file of " + m_Name + " has no header after the " +
                std::to_string(timeoutSeconds.count()) +
                "s timeout: its writer has not completed a step, or was interrupted before it "
                "did, so it contains no readable data");
    }
}

MinVarInfo *BP5Reader::MinBlocksInfo(const VariableBase &Var, const size_t Step) const
{
    return m_BP5Deserializer->MinBlocksInfo(Var, Step);
}

MinVarInfo *BP5Reader::MinBlocksInfo(const VariableBase &Var, const size_t Step,
                                     const size_t WriterID, const size_t BlockID) const
{
    return m_BP5Deserializer->MinBlocksInfo(Var, Step, WriterID, BlockID);
}

bool BP5Reader::VarShape(const VariableBase &Var, const size_t Step, Dims &Shape) const
{
    return m_BP5Deserializer->VarShape(Var, Step, Shape);
}

bool BP5Reader::VariableMinMax(const VariableBase &Var, const size_t Step, MinMaxStruct &MinMax)
{
    return m_BP5Deserializer->VariableMinMax(Var, Step, MinMax);
}

std::string BP5Reader::VariableExprStr(const VariableBase &Var)
{
#ifdef ADIOS2_HAVE_DERIVED_VARIABLE
    char *expPtr = m_BP5Deserializer->VariableExprStr(Var);
    if (expPtr != nullptr)
    {
        derived::ExprNode node = detail::ParseToExprNode(expPtr);
        return derived::ToStringExpr(node);
    }
#endif
    std::string noDerive("");
    return noDerive;
}

void BP5Reader::InitTransports()
{
    if (m_IO.m_TransportsParameters.empty())
    {
        Params defaultTransportParameters;
        defaultTransportParameters["transport"] = "File";
        m_IO.m_TransportsParameters.push_back(defaultTransportParameters);
    }
    if (!m_Parameters.TarInfo.empty())
    {
        m_TarInfoMap = helper::StringToTarInfo(m_Parameters.TarInfo);
        if (m_Parameters.verbose > 1)
        {
            std::cout << "--- BP5Reader TarInfo = " << m_Parameters.TarInfo
                      << "\n    map size = " << m_TarInfoMap.size() << std::endl;
        }
    }

    // Metadata files always use default local transport
    auto opener = [this](const std::string &name, const Params &params) {
        return transport::OpenFile(m_Comm, name, Mode::Read, params, false);
    };
    m_MetadataFiles = std::make_shared<FilePool>(opener, m_IO.m_TransportsParameters[0],
                                                 m_Parameters.MaxOpenFilesAtOnce, &m_TarInfoMap);

    // Auto-detect S3 hybrid storage via s3.json sidecar.
    // Only rank 0 reads the file to avoid filesystem metadata storms at scale.
    // All ranks participate in the broadcast unconditionally so the collective doesn't deadlock.
    if (m_Parameters.DataFileTransport.empty())
    {
        if (m_Comm.Rank() == 0)
        {
            std::string sidecarPath = m_Name + PathSeparator + "s3.json";
            std::ifstream sf(sidecarPath);
            if (sf.good())
            {
                std::string content((std::istreambuf_iterator<char>(sf)),
                                    std::istreambuf_iterator<char>());
                sf.close();

                auto extractField = [&content](const std::string &key) -> std::string {
                    std::string pattern = "\"" + key + "\": \"";
                    auto pos = content.find(pattern);
                    if (pos == std::string::npos)
                    {
                        pattern = "\"" + key + "\":\"";
                        pos = content.find(pattern);
                    }
                    if (pos == std::string::npos)
                    {
                        return "";
                    }
                    pos += pattern.size();
                    auto end = content.find("\"", pos);
                    if (end == std::string::npos)
                    {
                        return "";
                    }
                    return content.substr(pos, end - pos);
                };

                m_Parameters.DataFileTransport = extractField("transport");
                if (!m_Parameters.DataFileTransport.empty())
                {
                    if (m_Parameters.S3Endpoint.empty())
                    {
                        m_Parameters.S3Endpoint = extractField("endpoint");
                    }
                    if (m_Parameters.S3Bucket.empty())
                    {
                        m_Parameters.S3Bucket = extractField("bucket");
                    }
                    if (m_Parameters.S3ObjectPath.empty())
                    {
                        m_Parameters.S3ObjectPath = extractField("object_path");
                    }
                    if (m_Parameters.verbose > 0)
                    {
                        std::cout << "BP5Reader: detected s3.json sidecar, DataFileTransport="
                                  << m_Parameters.DataFileTransport << std::endl;
                    }
                }
            }
        }

        // Broadcast sidecar results from rank 0 to all ranks.
        // Every rank enters BroadcastValue so the collective is satisfied.
        // len==0 means no sidecar was found; everyone skips the rest.
        auto bcastString = [this](std::string &str) {
            size_t len = m_Comm.BroadcastValue(str.size(), 0);
            if (len > 0)
            {
                std::vector<char> buf(len);
                if (m_Comm.Rank() == 0)
                {
                    std::copy(str.begin(), str.end(), buf.begin());
                }
                m_Comm.Bcast(buf.data(), len, 0);
                if (m_Comm.Rank() != 0)
                {
                    str.assign(buf.begin(), buf.end());
                }
            }
        };
        bcastString(m_Parameters.DataFileTransport);
        if (!m_Parameters.DataFileTransport.empty())
        {
            bcastString(m_Parameters.S3Endpoint);
            bcastString(m_Parameters.S3Bucket);
            bcastString(m_Parameters.S3ObjectPath);
        }
    }

    // The data objects are named after the path the writer opened, which
    // may not be the one this reader opened: the metadata may have been
    // moved, or opened by a relative path or another mount point. Data
    // files in the same directory as the metadata keep the reader's path.
    m_DataFilesName = (m_Parameters.DataFileTransport.empty() || m_Parameters.S3ObjectPath.empty())
                          ? m_Name
                          : m_Parameters.S3ObjectPath;

    // Set up data transport parameters - use different transport if DataFileTransport is specified
    Params dataTransportParams;
    if (!m_Parameters.DataFileTransport.empty())
    {
        // Using a different transport for data files (e.g., "awssdk" for S3)
        dataTransportParams["transport"] = "file";
        dataTransportParams["library"] = m_Parameters.DataFileTransport;

        // Pass through S3-specific parameters if set
        if (!m_Parameters.S3Endpoint.empty())
        {
            dataTransportParams["endpoint"] = m_Parameters.S3Endpoint;
        }
        if (!m_Parameters.S3Bucket.empty())
        {
            dataTransportParams["bucket"] = m_Parameters.S3Bucket;
        }
        if (!m_Parameters.S3AccessKeyID.empty())
        {
            dataTransportParams["accesskeyid"] = m_Parameters.S3AccessKeyID;
        }
        if (!m_Parameters.S3SecretKey.empty())
        {
            dataTransportParams["secretkey"] = m_Parameters.S3SecretKey;
        }
        if (!m_Parameters.S3SessionToken.empty())
        {
            dataTransportParams["sessiontoken"] = m_Parameters.S3SessionToken;
        }
        // Pass verbose level to transport
        if (m_Parameters.verbose > 0)
        {
            dataTransportParams["verbose"] = std::to_string(m_Parameters.verbose);
        }

        auto dataOpener = [this](const std::string &name, const Params &params) {
            return transport::OpenFile(m_Comm, name, Mode::Read, params, false);
        };
        m_DataFiles = std::make_shared<FilePool>(dataOpener, dataTransportParams,
                                                 m_Parameters.MaxOpenFilesAtOnce, &m_TarInfoMap);
    }
    else
    {
        // Same transport for both metadata and data
        m_DataFiles = m_MetadataFiles;
    }
}

void BP5Reader::InstallMetaMetaData(format::BufferSTL buffer)
{
    size_t Position = m_MetaMetaDataFileAlreadyProcessedSize;
    const size_t size = buffer.m_Buffer.size();
    while (Position < size)
    {
        format::BP5Base::MetaMetaInfoBlock MMI;

        // A record cut short by a killed writer (or one still being appended
        // in streaming) must not be installed: stop at the last complete
        // record and leave Position there so a later, longer read retries it.
        const size_t savedPosition = Position;
        if (size - Position < 2 * sizeof(uint64_t))
            break;
        MMI.MetaMetaIDLen =
            helper::ReadValue<uint64_t>(buffer.m_Buffer, Position, m_Minifooter.IsLittleEndian);
        MMI.MetaMetaInfoLen =
            helper::ReadValue<uint64_t>(buffer.m_Buffer, Position, m_Minifooter.IsLittleEndian);
        if (MMI.MetaMetaIDLen > size - Position || MMI.MetaMetaInfoLen > size - Position ||
            MMI.MetaMetaIDLen + MMI.MetaMetaInfoLen > size - Position)
        {
            Position = savedPosition;
            break;
        }
        MMI.MetaMetaID = buffer.Data() + Position;
        MMI.MetaMetaInfo = buffer.Data() + Position + MMI.MetaMetaIDLen;
        m_BP5Deserializer->InstallMetaMetaData(MMI);
        Position += MMI.MetaMetaIDLen + MMI.MetaMetaInfoLen;
    }
    m_MetaMetaDataFileAlreadyProcessedSize = Position;
}

void BP5Reader::UpdateBuffer(const TimePoint &timeoutInstant, const Seconds &pollSeconds,
                             const Seconds &timeoutSeconds)
{
    size_t newIdxSize = 0;
    m_MetadataIndex.Reset(true, false);
    m_MetadataIndex.m_Buffer.resize(0);
    if (m_Comm.Rank() == 0 && m_MDIndexFile)
    {
        /* Read metadata index table into memory */
        size_t metadataIndexFileSize = m_MDIndexFile->GetSize();
        newIdxSize = metadataIndexFileSize - m_MDIndexFileAlreadyReadSize;
        if (metadataIndexFileSize > m_MDIndexFileAlreadyReadSize)
        {
            m_MetadataIndex.m_Buffer.resize(newIdxSize);
            m_MDIndexFile->Read(m_MetadataIndex.m_Buffer.data(), newIdxSize,
                                m_MDIndexFileAlreadyReadSize);
        }
        else
        {
            m_MetadataIndex.m_Buffer.resize(0);
        }

        /* When the writer is done (activeFlag == false), fstat() may
           briefly report a stale (too small) size for md.idx due to
           filesystem metadata lag. Poll until the size stabilizes so
           we don't miss trailing index entries. Check both the already-known
           m_WriterIsActive flag (for subsequent reads) and the raw header
           byte (for the first read before ParseMetadataIndex runs). */
        if (newIdxSize > 0 && (!m_WriterIsActive ||
                               (!m_MDIndexFileAlreadyReadSize && newIdxSize >= m_IndexHeaderSize &&
                                (m_MetadataIndex.m_Buffer[m_ActiveFlagPosition] != '\1' ||
                                 m_Parameters.IgnoreActiveFlag))))
        {
            for (int retry = 0; retry < 20; retry++)
            {
                size_t updatedSize = m_MDIndexFile->GetSize();
                if (updatedSize > metadataIndexFileSize)
                {
                    size_t extraSize = updatedSize - metadataIndexFileSize;
                    m_MetadataIndex.m_Buffer.resize(newIdxSize + extraSize);
                    m_MDIndexFile->Read(m_MetadataIndex.m_Buffer.data() + newIdxSize, extraSize,
                                        metadataIndexFileSize);
                    newIdxSize += extraSize;
                    metadataIndexFileSize = updatedSize;
                    /* Size grew — check again in case even more appeared */
                }
                else
                {
                    break; /* Size stabilized, we have everything */
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
    }

    // broadcast metadata index buffer to all ranks from zero
    m_Comm.BroadcastVector(m_MetadataIndex.m_Buffer);
    newIdxSize = m_MetadataIndex.m_Buffer.size();

    // md.0's actual size bounds which index records are usable: a step whose
    // metadata extent is not (yet) backed by md.0 bytes is not readable
    size_t mdActualSize = 0;
    if (m_Comm.Rank() == 0 && m_MDFile)
    {
        mdActualSize = m_MDFile->GetSize();
    }
    mdActualSize = m_Comm.BroadcastValue(mdActualSize, 0);

    size_t parsedIdxSize = 0;
    const auto stepsBefore = m_StepsCount;
    if (newIdxSize > 0)
    {
        /* Parse metadata index table */
        const bool hasHeader = (!m_MDIndexFileAlreadyReadSize);
        m_MDTrimmedSteps = false;
        parsedIdxSize = ParseMetadataIndex(m_MetadataIndex, 0, hasHeader, mdActualSize);
        if (m_MDTrimmedSteps && m_OpenMode == Mode::ReadRandomAccess && m_Comm.Rank() == 0)
        {
            std::cerr << "ADIOS2 BP5 reader WARNING: " << m_Name
                      << " lists steps whose metadata the md.0 file does not contain; the "
                         "file appears truncated by an interrupted writer. Serving the "
                      << m_StepsCount << " complete step(s)."
                      << (m_WriterIsActive
                              ? " The file is still marked as actively written; if its writer "
                                "is gone, run adios2_deactivate_bp on it to mark it final."
                              : "")
                      << std::endl;
        }
        // now we are sure the index header has been parsed,
        // first step parsing done
        // m_FilteredMetadataInfo is created

        // cut down the index buffer by throwing away the read but unprocessed
        // steps
        m_MetadataIndex.m_Buffer.resize(parsedIdxSize);
        // next time read index file from this position
        m_MDIndexFileAlreadyReadSize += parsedIdxSize;

        // At this point first in time we learned the writer's major and we can
        // create the serializer object
        if (!m_BP5Deserializer)
        {
            m_BP5Deserializer = new format::BP5Deserializer(
                m_WriterIsRowMajor, m_ReaderIsRowMajor, (m_OpenMode != Mode::Read),
                (m_FlattenSteps), m_Minifooter.IsLittleEndian);
            m_BP5Deserializer->m_Engine = this;
        }
    }
    if (m_StepsCount > stepsBefore)
    {
        m_Metadata.Reset(true, false);
        m_MetaMetadata.Reset(true, false);
        if (m_Comm.Rank() == 0)
        {
            // How much metadata do we need to read?
            size_t fileFilteredSize = 0;
            for (auto p : m_FilteredMetadataInfo)
            {
                fileFilteredSize += p.second;
            }

            /* Read metadata file into memory but first make sure
             * it has the content that the index table refers to */
            auto p = m_FilteredMetadataInfo.back();
            uint64_t expectedMinFileSize = p.first + p.second;
            size_t actualFileSize = 0;
            do
            {
                actualFileSize = m_MDFile->GetSize();
                if (actualFileSize >= expectedMinFileSize)
                {
                    break;
                }
            } while (SleepOrQuit(timeoutInstant, pollSeconds));

            if (actualFileSize >= expectedMinFileSize)
            {
                m_JSONProfiler.Start("MetaDataRead");
                m_Metadata.Resize(fileFilteredSize, "allocating metadata buffer, "
                                                    "in call to BP5Reader Open");
                size_t mempos = 0;
                for (auto p : m_FilteredMetadataInfo)
                {
                    m_JSONProfiler.AddBytes("metadataread", p.second);
                    m_MDFile->Read(m_Metadata.Data() + mempos, p.second, p.first);
                    mempos += p.second;
                }
                m_MDFileAlreadyReadSize = expectedMinFileSize;
                m_JSONProfiler.Stop("MetaDataRead");
            }
            else
            {
                helper::Throw<std::ios_base::failure>(
                    "Engine", "BP5Reader", "UpdateBuffer",
                    "File " + m_Name +
                        " was found with an index file but md.0 "
                        "has not contained enough data within "
                        "the specified timeout of " +
                        std::to_string(timeoutSeconds.count()) +
                        " seconds. index size = " + std::to_string(newIdxSize) +
                        " metadata size = " + std::to_string(actualFileSize) +
                        " expected size = " + std::to_string(expectedMinFileSize) +
                        ". One reason could be if the reader finds old "
                        "data while the writer is creating the new files." +
                        std::string(m_WriterIsActive
                                        ? " The file is marked as actively written; if its "
                                          "writer no longer exists, run adios2_deactivate_bp "
                                          "on it to mark it final."
                                        : ""));
            }

            /* Read new meta-meta-data into memory and append to existing one in
             * memory. Guard against null — mmd.0 may have been closed in a
             * previous call when the writer was inactive. */
            if (m_MetaMetadataFile)
            {
                const size_t metametadataFileSize = m_MetaMetadataFile->GetSize();
                if (metametadataFileSize > m_MetaMetaDataFileAlreadyReadSize)
                {
                    const size_t newMMDSize =
                        metametadataFileSize - m_MetaMetaDataFileAlreadyReadSize;
                    m_JSONProfiler.Start("MetaMetaDataRead");
                    m_JSONProfiler.AddBytes("metametadataread", newMMDSize);
                    m_MetaMetadata.Resize(metametadataFileSize,
                                          "(re)allocating meta-meta-data buffer, "
                                          "in call to BP5Reader Open");
                    m_MetaMetadataFile->Read(m_MetaMetadata.m_Buffer.data() +
                                                 m_MetaMetaDataFileAlreadyReadSize,
                                             newMMDSize, m_MetaMetaDataFileAlreadyReadSize);
                    m_MetaMetaDataFileAlreadyReadSize += newMMDSize;
                    m_JSONProfiler.Stop("MetaMetaDataRead");
                }
            }
        }

        // broadcast metadata index buffer to all ranks from zero
        m_Comm.BroadcastVector(m_MetaMetadata.m_Buffer);

        InstallMetaMetaData(m_MetaMetadata);

        size_t inputSize = m_Comm.BroadcastValue(m_Metadata.Size(), 0);

        if (m_Comm.Rank() != 0)
        {
            m_Metadata.Resize(inputSize, "metadata broadcast");
        }

        m_Comm.Bcast(m_Metadata.Data(), inputSize, 0);

        if ((m_OpenMode == Mode::ReadRandomAccess) || m_FlattenSteps)
        {
            for (size_t Step = 0; Step < m_MetadataIndexTable.size(); Step++)
            {
                m_BP5Deserializer->SetupForStep(Step,
                                                m_WriterMap[m_WriterMapIndex[Step]].WriterCount);
                bool ok;
                if (m_Parameters.MetadataThreads > 1)
                {
                    ok = ParallelInstallMetadataForTimestep(Step);
                }
                else
                {
                    ok = InstallMetadataForTimestep(Step);
                }
                if (!ok)
                {
                    // This step's metadata needs formats beyond what a
                    // truncated mmd.0 still describes; it and all later
                    // steps are unreadable. Serve the complete prefix.
                    if (m_Comm.Rank() == 0)
                    {
                        std::cerr << "ADIOS2 BP5 reader WARNING: " << m_Name << " step " << Step
                                  << " and beyond reference data formats missing from the "
                                     "meta-metadata file; the file appears truncated by an "
                                     "interrupted writer. Serving the first "
                                  << Step << " step(s)."
                                  << (m_WriterIsActive
                                          ? " The file is still marked as actively written; "
                                            "if its writer is gone, run adios2_deactivate_bp "
                                            "on it to mark it final."
                                          : "")
                                  << std::endl;
                    }
                    m_StepsCount = Step;
                    break;
                }
            }
        }
    }

    /* Close metadata files individually once all their data is in memory.
       Only rank 0 has these files open; on other ranks the pointers are
       already null, so reset() is a harmless no-op.
       After releasing the PoolableFile, we must also Evict the entry from the
       FilePool — otherwise the pool keeps the transport (and FD) alive for
       potential reuse. */
    if (!m_WriterIsActive)
    {
        /* mmd.0 is always read in full — close it immediately */
        if (m_MetaMetadataFile)
        {
            m_MetaMetadataFile.reset();
            m_DataFiles->Evict(GetBPMetaMetadataFileName(m_Name));
        }
        /* md.idx: close only when all index entries have been parsed
           (parsedIdxSize >= newIdxSize). In streaming mode the 16 MB limit
           may leave unparsed entries for a later call. */
        if (m_MDIndexFile && parsedIdxSize >= newIdxSize)
        {
            m_MDIndexFile.reset();
            m_DataFiles->Evict(GetBPMetadataIndexFileName(m_Name));
        }
        /* md.0: close once all index entries are parsed — at that point
           every metadata section they reference has already been read. */
        if (m_MDFile && !m_MDIndexFile)
        {
            m_MDFile.reset();
            m_DataFiles->Evict(GetBPMetadataFileName(m_Name));
        }
    }
}

size_t BP5Reader::ParseMetadataIndex(format::BufferSTL &bufferSTL, const size_t absoluteStartPos,
                                     const bool hasHeader, const size_t mdFileSize)
{
    const auto &buffer = bufferSTL.m_Buffer;
    size_t &position = bufferSTL.m_Position;

    if (hasHeader)
    {
        if (buffer.size() < m_IndexHeaderSize)
        {
            // A file shorter than its own 64-byte header. In streaming mode a
            // just-created file can transiently look like this, so report
            // nothing parsed and let the poll loop retry; in random access
            // the file is final and unusable.
            if (m_OpenMode == Mode::ReadRandomAccess)
                helper::Throw<std::runtime_error>(
                    "Engine", "BP5Reader", "ParseMetadataIndex",
                    "metadata index file is smaller than its header (" +
                        std::to_string(buffer.size()) +
                        " bytes); the file is truncated or corrupt, possibly by an "
                        "interrupted writer");
            return 0;
        }
        // Read header (64 bytes)
        // long version string
        position = m_VersionTagPosition;
        m_Minifooter.VersionTag.assign(&buffer[position], m_VersionTagLength);

        position = m_EndianFlagPosition;
        const uint8_t endianness = helper::ReadValue<uint8_t>(buffer, position);
        m_Minifooter.IsLittleEndian = (endianness == 0) ? true : false;

        // This has no flag in BP5 header. Always true
        m_Minifooter.HasSubFiles = true;

        // BP version
        position = m_BPVersionPosition;
        m_Minifooter.Version =
            helper::ReadValue<uint8_t>(buffer, position, m_Minifooter.IsLittleEndian);
        if (m_Minifooter.Version != 5)
        {
            helper::Throw<std::runtime_error>("Engine", "BP5Reader", "ParseMetadataIndex",
                                              "ADIOS2 BP5 Engine only supports bp format "
                                              "version 5, found " +
                                                  std::to_string(m_Minifooter.Version) +
                                                  " version");
        }

        // BP minor version, unused
        position = m_BPMinorVersionPosition;
        const uint8_t minorversion =
            helper::ReadValue<uint8_t>(buffer, position, m_Minifooter.IsLittleEndian);
        if (minorversion != m_BP5MinorVersion)
        {
            helper::Throw<std::runtime_error>("Engine", "BP5Reader", "ParseMetadataIndex",
                                              "Current ADIOS2 BP5 Engine only supports version 5." +
                                                  std::to_string(m_BP5MinorVersion) + ", found 5." +
                                                  std::to_string(minorversion) + " version");
        }

        // Writer active flag
        position = m_ActiveFlagPosition;
        const char activeChar =
            helper::ReadValue<uint8_t>(buffer, position, m_Minifooter.IsLittleEndian);
        m_WriterIsActive = (activeChar == '\1') && !m_Parameters.IgnoreActiveFlag;

        position = m_ColumnMajorFlagPosition;
        const uint8_t val =
            helper::ReadValue<uint8_t>(buffer, position, m_Minifooter.IsLittleEndian);
        m_WriterIsRowMajor = val == 'n';

        position = m_FlattenStepsPosition;
        const uint8_t flatten_val =
            helper::ReadValue<uint8_t>(buffer, position, m_Minifooter.IsLittleEndian);
        m_FlattenSteps = (flatten_val != 0);

        if (m_Parameters.IgnoreFlattenSteps)
            m_FlattenSteps = false;

        // byte 42-45: per-file id (0 = none)
        position = m_FileUUIDPosition;
        m_FileUUID = helper::ReadValue<uint32_t>(buffer, position, m_Minifooter.IsLittleEndian);

        // move position to first row
        position = m_IndexHeaderSize;
    }

    // set a limit for metadata size in streaming mode
    size_t maxMetadataSizeInMemory = adios2::MaxSizeT;
    if (m_OpenMode == Mode::Read)
    {
        maxMetadataSizeInMemory = 16777216; // 16MB
    }
    size_t metadataSizeToRead = 0;

    // Read each record now
    uint64_t MetadataPosTotalSkip = 0;
    m_MetadataIndexTable.clear();
    m_FilteredMetadataInfo.clear();
    uint64_t minfo_pos = 0;
    uint64_t minfo_size = 0;
    int n = 0;    // a loop counter for current run4
    int nrec = 0; // number of records in current run

    while (position < buffer.size() && metadataSizeToRead < maxMetadataSizeInMemory)
    {
        /* Stop on any partial record; it will be re-read next poll */
        const size_t recordHeaderSize = sizeof(unsigned char) + sizeof(uint64_t);
        if (position + recordHeaderSize > buffer.size())
        {
            break;
        }

        const size_t savedPosition = position;
        bool stopParsing = false;
        const unsigned char recordID =
            helper::ReadValue<unsigned char>(buffer, position, m_Minifooter.IsLittleEndian);
        const uint64_t recordLength =
            helper::ReadValue<uint64_t>(buffer, position, m_Minifooter.IsLittleEndian);

        if (position + recordLength > buffer.size())
        {
            /* Incomplete record body; rewind for next poll */
            position = savedPosition;
            break;
        }

        const size_t dbgRecordStartPosition = position;

        switch (recordID)
        {
        case IndexRecord::WriterMapRecord: {
            auto p = m_WriterMap.emplace(m_StepsCount, WriterMapStruct());
            auto &s = p.first->second;
            s.WriterCount = (uint32_t)helper::ReadValue<uint64_t>(buffer, position,
                                                                  m_Minifooter.IsLittleEndian);
            s.AggregatorCount = (uint32_t)helper::ReadValue<uint64_t>(buffer, position,
                                                                      m_Minifooter.IsLittleEndian);
            s.SubfileCount = (uint32_t)helper::ReadValue<uint64_t>(buffer, position,
                                                                   m_Minifooter.IsLittleEndian);
            // Get the process -> subfile map
            s.RankToSubfile.resize(s.WriterCount);
            for (uint64_t i = 0; i < s.WriterCount; i++)
            {
                const uint64_t subfileIdx =
                    helper::ReadValue<uint64_t>(buffer, position, m_Minifooter.IsLittleEndian);
                s.RankToSubfile[i] = subfileIdx;
            }
            m_LastMapStep = m_StepsCount;
            m_LastWriterCount = s.WriterCount;
            break;
        }
        case IndexRecord::StepRecord: {
            std::vector<uint64_t> ptrs;
            const uint64_t MetadataPos =
                helper::ReadValue<uint64_t>(buffer, position, m_Minifooter.IsLittleEndian);
            const uint64_t MetadataSize =
                helper::ReadValue<uint64_t>(buffer, position, m_Minifooter.IsLittleEndian);
            const uint64_t FlushCount =
                helper::ReadValue<uint64_t>(buffer, position, m_Minifooter.IsLittleEndian);

            if (MetadataPos + MetadataSize > mdFileSize)
            {
                /* The index promises metadata that md.0 does not (yet) hold.
                   Streaming: the writer's md flush may just not be visible
                   yet; stop here and let the next poll retry from this
                   record. A killed writer never delivers it, and the steps
                   before this one remain fully readable. */
                m_MDTrimmedSteps = true;
                position = savedPosition;
                stopParsing = true;
                break;
            }

            if (!n)
            {
                minfo_pos = MetadataPos; // initialize minfo_pos properly
                MetadataPosTotalSkip = MetadataPos;
            }

            if (m_SelectedSteps.IsSelected(m_AbsStepsInFile))
            {
                m_WriterMapIndex.push_back(m_LastMapStep);

                // pos in metadata in memory
                ptrs.push_back(MetadataPos - MetadataPosTotalSkip);
                ptrs.push_back(MetadataSize);
                ptrs.push_back(FlushCount);
                ptrs.push_back(position);
                // absolute pos in file before read
                ptrs.push_back(MetadataPos);
                m_MetadataIndexTable[m_StepsCount] = ptrs;
#ifdef DUMPDATALOCINFO
                for (uint64_t i = 0; i < m_WriterCount; i++)
                {
                    size_t DataPosPos = ptrs[3];
                    std::cout << "Writer " << i << " data at ";
                    for (uint64_t j = 0; j < FlushCount; j++)
                    {
                        const uint64_t DataPos = helper::ReadValue<uint64_t>(
                            buffer, DataPosPos, m_Minifooter.IsLittleEndian);
                        const uint64_t DataSize = helper::ReadValue<uint64_t>(
                            buffer, DataPosPos, m_Minifooter.IsLittleEndian);
                        std::cout << "loc:" << DataPos << " siz:" << DataSize << "; ";
                    }
                    const uint64_t DataPos = helper::ReadValue<uint64_t>(
                        buffer, DataPosPos, m_Minifooter.IsLittleEndian);
                    std::cout << "loc:" << DataPos << std::endl;
                }
#endif
                minfo_size += MetadataSize;
                metadataSizeToRead += MetadataSize;
                m_StepsCount++;
            }
            else
            {
                MetadataPosTotalSkip += MetadataSize;
                if (minfo_size > 0)
                {
                    m_FilteredMetadataInfo.push_back(std::make_pair(minfo_pos, minfo_size));
                }
                minfo_pos = MetadataPos + MetadataSize;
                minfo_size = 0;
            }

            // skip over the writer -> data file offset records
            position += sizeof(uint64_t) * m_LastWriterCount * ((2 * FlushCount) + 1);
            ++m_AbsStepsInFile;
            ++n;
            break;
        }
        }
        if (stopParsing)
        {
            break;
        }
        // dbg
        if ((position - dbgRecordStartPosition) != (size_t)recordLength)
        {
            helper::Throw<std::runtime_error>(
                "Engine", "BP5Reader", "ParseMetadataIndex",
                "Record " + std::to_string(nrec) + " (id = " + std::to_string(recordID) +
                    ") has invalid length " + std::to_string(recordLength) + ". We parsed " +
                    std::to_string(position - dbgRecordStartPosition) + " bytes for this record"

            );
        }
        ++nrec;
    }
    if (minfo_size > 0)
    {
        m_FilteredMetadataInfo.push_back(std::make_pair(minfo_pos, minfo_size));
    }

    return position;
}

bool BP5Reader::ReadActiveFlag(std::vector<char> &buffer)
{
    if (buffer.size() < m_ActiveFlagPosition)
    {
        helper::Throw<std::runtime_error>("Engine", "BP5Reader", "ReadActiveFlag",
                                          "called with a buffer smaller than required");
    }
    // Writer active flag
    size_t position = m_ActiveFlagPosition;
    const char activeChar =
        helper::ReadValue<uint8_t>(buffer, position, m_Minifooter.IsLittleEndian);
    m_WriterIsActive = (activeChar == '\1') && !m_Parameters.IgnoreActiveFlag;
    return m_WriterIsActive;
}

void BP5Reader::ApplyFailOnEOFPolicy()
{
    // Once the writer is known inactive, no file can legitimately be shorter
    // than its metadata promises: make transport-level EOF a bounded wait and
    // then a clean error instead of an indefinite wait for a writer to append.
    if (m_FailOnEOFApplied || (m_WriterIsActive && m_OpenMode != Mode::ReadRandomAccess))
        return;
    m_FailOnEOFApplied = true;
    Params transportParameters;
    transportParameters["FailOnEOF"] = "true";
    transportParameters["EOFWaitSecs"] = std::to_string(m_Parameters.EOFWaitSecs);
    if (m_DataFiles)
        m_DataFiles->SetParameters(transportParameters);
    if (m_MetadataFiles && m_MetadataFiles != m_DataFiles)
        m_MetadataFiles->SetParameters(transportParameters);
    if (m_MDIndexFile)
        m_MDIndexFile->SetParameters(transportParameters);
    if (m_MDFile)
        m_MDFile->SetParameters(transportParameters);
    if (m_MetaMetadataFile)
        m_MetaMetadataFile->SetParameters(transportParameters);
}

bool BP5Reader::CheckWriterActive()
{
    // with IgnoreActiveFlag the writer is never waited for, even if the index
    // has no header yet (writer killed before its first step)
    if (m_ReadMetadataFromFile && m_WriterIsActive && !m_Parameters.IgnoreActiveFlag)
    {
        size_t flag = 1;
        if (m_Comm.Rank() == 0)
        {
            auto fsize = m_MDIndexFile->GetSize();
            if (fsize >= m_IndexHeaderSize)
            {
                std::vector<char> header(m_IndexHeaderSize, '\0');
                m_MDIndexFile->Read(header.data(), m_IndexHeaderSize, 0);
                bool active = ReadActiveFlag(header);
                flag = (active ? 1 : 0);
            }
        }
        flag = m_Comm.BroadcastValue(flag, 0);
        m_WriterIsActive = (flag > 0);
    }
    else
    {
        m_WriterIsActive = false;
    }
    ApplyFailOnEOFPolicy();
    return m_WriterIsActive;
}

StepStatus BP5Reader::CheckForNewSteps(Seconds timeoutSeconds)
{
    /* Do a collective wait for a step within timeout.
       Make sure every reader comes to the same conclusion */
    StepStatus retval = StepStatus::OK;

    if (timeoutSeconds < Seconds::zero())
    {
        timeoutSeconds = Seconds(999999999); // max 1 billion seconds wait
    }
    const TimePoint timeoutInstant = Now() + timeoutSeconds;

    auto pollSeconds = Seconds(m_Parameters.BeginStepPollingFrequencySecs);
    if (pollSeconds > timeoutSeconds)
    {
        pollSeconds = timeoutSeconds;
    }

    /* Poll */
    const auto stepsBefore = m_StepsCount;
    do
    {
        UpdateBuffer(timeoutInstant, pollSeconds / 10, timeoutSeconds);
        if (m_StepsCount > stepsBefore)
        {
            // The steps read now may be the writer's last, and their data
            // reads need to know whether it is done
            CheckWriterActive();
            break;
        }
        if (!CheckWriterActive())
        {
            /* Race condition: When checking data in UpdateBuffer, new
             * step(s) may have not arrived yet. When checking active flag,
             * the writer may have completed write and terminated. So we may
             * have missed a step or two. */
            UpdateBuffer(timeoutInstant, pollSeconds / 10, timeoutSeconds);
            break;
        }
    } while (SleepOrQuit(timeoutInstant, pollSeconds));

    if (m_StepsCount > stepsBefore)
    {
        /* we have got new steps and new metadata in memory */
        retval = StepStatus::OK;
    }
    else
    {
        m_IO.m_ReadStreaming = false;
        if (m_WriterIsActive)
        {
            retval = StepStatus::NotReady;
        }
        else
        {
            retval = StepStatus::EndOfStream;
        }
    }
    return retval;
}

void BP5Reader::DoGetAbsoluteSteps(const VariableBase &variable, std::vector<size_t> &keys) const
{
    m_BP5Deserializer->GetAbsoluteSteps(variable, keys);
    return;
}

#define declare_type(T)                                                                            \
    void BP5Reader::DoGetSync(Variable<T> &variable, T *data)                                      \
    {                                                                                              \
        PERFSTUBS_SCOPED_TIMER("BP5Reader::Get");                                                  \
        GetSyncCommon(variable, data);                                                             \
    }                                                                                              \
    void BP5Reader::DoGetDeferred(Variable<T> &variable, T *data)                                  \
    {                                                                                              \
        PERFSTUBS_SCOPED_TIMER("BP5Reader::Get");                                                  \
        GetDeferredCommon(variable, data);                                                         \
    }                                                                                              \
    void BP5Reader::DoGetSync(Variable<T> &variable, T *data, const Selection &selection)          \
    {                                                                                              \
        PERFSTUBS_SCOPED_TIMER("BP5Reader::Get");                                                  \
        GetSyncCommon(variable, data, selection);                                                  \
    }                                                                                              \
    void BP5Reader::DoGetDeferred(Variable<T> &variable, T *data, const Selection &selection)      \
    {                                                                                              \
        PERFSTUBS_SCOPED_TIMER("BP5Reader::Get");                                                  \
        GetDeferredCommon(variable, data, selection);                                              \
    }
ADIOS2_FOREACH_STDTYPE_1ARG(declare_type)
#undef declare_type

void BP5Reader::DoGetStructSync(VariableStruct &variable, void *data)
{
    PERFSTUBS_SCOPED_TIMER("BP5Reader::Get");
    GetSyncCommon(variable, data);
}

void BP5Reader::DoGetStructDeferred(VariableStruct &variable, void *data)
{
    PERFSTUBS_SCOPED_TIMER("BP5Reader::Get");
    GetDeferredCommon(variable, data);
}

void BP5Reader::DoClose(const int transportIndex)
{
    PERFSTUBS_SCOPED_TIMER("BP5Reader::Close");
    if (!m_BP5Deserializer)
    {
        // Open never got far enough to build the deserializer (e.g. the
        // metadata index was empty or unusable); nothing to flush.
    }
    else if (m_OpenMode == Mode::ReadRandomAccess)
    {
        PerformGets();
    }
    else if (m_BetweenStepPairs)
    {
        EndStep();
    }
    FlushProfiler();

    // Release PoolableFile objects BEFORE their owning FilePools.
    // PoolableFile destructor calls Release() on its pool, which locks
    // the pool's mutex. If the pool is destroyed first, the mutex is invalid.
    m_MDFile.reset();
    m_MDIndexFile.reset();
    m_MetaMetadataFile.reset();

    // Now safe to release the file pools and their transports.
    // This ensures transports using external resources (like AWS SDK)
    // are cleaned up while those resources are still available.
    m_DataFiles.reset();
    m_MetadataFiles.reset();
}

#if defined(_WIN32)
#include <windows.h>
#define getpid() GetCurrentProcessId();
#elif defined(__linux) || defined(__APPLE__) || defined(__OpenBSD__) || defined(__FreeBSD__) ||    \
    defined(__NetBSD__) || defined(__DragonFly__) || defined(__CYGWIN__)
#include <sys/types.h>
#include <unistd.h>
#else
#define getpid() (long long)-1;
#endif

void BP5Reader::FlushProfiler()
{
    std::vector<std::string> transportTypes;
    std::vector<std::string> transportNames;
    std::vector<profiling::IOChrono *> transportProfilers;

    auto lf_AddMe = [&](const std::shared_ptr<Transport> &tm) -> void {
        if (tm)
        {
            transportTypes.push_back(tm->m_Type + "_" + tm->m_Library);
            transportNames.push_back(std::filesystem::path(tm->m_Name).filename().string());
            transportProfilers.push_back(&tm->m_Profiler);
        }
    };

    //    lf_AddMe(m_MDFile);
    //    lf_AddMe(m_MDIndexFile);
    //    lf_AddMe(m_MetaMetadataFile);

    auto PoolList = m_DataFiles->ListOfTransports();
    for (auto const &Trans : PoolList)
    {
        lf_AddMe(Trans);
    }

    const std::string LineJSON(
        m_JSONProfiler.GetRankProfilingJSON(transportTypes, transportNames, transportProfilers) +
        ",\n");

    const std::vector<char> profilingJSON(m_JSONProfiler.AggregateProfilingJSON(LineJSON));

    if (m_RankMPI == 0)
    {
        std::string profileFileName;
        transport::FileFStream profilingJSONStream(m_Comm);
        std::string bpBaseName = std::filesystem::path(m_Name).filename().string();

        auto PID = getpid();
        std::stringstream PIDstr;
        PIDstr << std::hex << PID;
        // write profile json in /tmp
        profileFileName = "/tmp/" + bpBaseName + "_" + PIDstr.str() + "_profiling.json";

        try
        {
            (void)remove(profileFileName.c_str());
            profilingJSONStream.Open(profileFileName, Mode::Write);
            profilingJSONStream.Write(profilingJSON.data(), profilingJSON.size());
            profilingJSONStream.Close();
        }
        catch (...)
        { // do nothing
        }
    }
}

size_t BP5Reader::DoSteps() const
{
    if (m_FlattenSteps)
        return 1;
    else
        return m_StepsCount;
}

void BP5Reader::NotifyEngineNoVarsQuery()
{
    // In random access an empty-but-valid (or truncated-to-empty) file is
    // simply a file with no variables; InquireVariable returning nullptr is
    // the right answer. The advice below is for streaming misuse only.
    if (m_OpenMode == Mode::ReadRandomAccess)
        return;
    if (!m_BetweenStepPairs)
    {
        helper::Throw<std::logic_error>(
            "Engine", "BP5Reader", "NotifyEngineNoVarsQuery",
            "You've called InquireVariable() when the IO is empty and "
            "outside a BeginStep/EndStep pair.  If this is code that is "
            "newly "
            "transititioning to the BP5 file engine, you may be relying "
            "upon "
            "deprecated behaviour.  If you intend to use ADIOS using the "
            "Begin/EndStep interface, move all InquireVariable calls "
            "inside "
            "the BeginStep/EndStep pair.  If intending to use "
            "random-access "
            "file mode, change your Open() mode parameter to "
            "Mode::ReadRandomAccess.");
    }
}

} // end namespace engine
} // end namespace core
} // end namespace adios2
