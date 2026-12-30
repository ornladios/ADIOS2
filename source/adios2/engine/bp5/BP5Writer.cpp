/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "BP5Writer.h"
#include "BP5Writer.tcc"
#include "adios2/toolkit/format/bp5/BP5Helper.h"

#include "adios2/common/ADIOSMacros.h"
#include "adios2/core/IO.h"
#include "adios2/helper/adiosFunctions.h" //CheckIndexRange
#include "adios2/helper/adiosMath.h"      // SetWithinLimit
#include "adios2/helper/adiosMemory.h"    // NdCopy
#include "adios2/helper/adiosSystem.h"    // CleanupBPDirectory
#include "adios2/toolkit/format/buffer/chunk/ChunkV.h"
#include "adios2/toolkit/format/buffer/malloc/MallocV.h"
#include "adios2/toolkit/transport/OpenFile.h"
#include "adios2/toolkit/transport/file/FileFStream.h"
#include <adios2-perfstubs-interface.h>

#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip> // setw
#include <iostream>
#include <memory> // make_shared
#include <random>
#include <sstream>

namespace adios2
{
namespace core
{
namespace engine
{

using namespace adios2::format;

BP5Writer::BP5Writer(IO &io, const std::string &name, const Mode mode, helper::Comm comm)
: Engine("BP5Writer", io, name, mode, std::move(comm)), m_BP5Serializer(), m_Profiler(m_Comm),
  m_AggregatorInitializedThisStep(false)
{
    m_EngineStart = Now();
    PERFSTUBS_SCOPED_TIMER("BP5Writer::Open");
    m_IO.m_ReadStreaming = false;

    // Initialize variables used in conditionals that determine code path followed
    // by ranks during initialization
    m_AppendSubfileCount = 0;
    m_AppendAggregatorCount = 0;
    m_AppendWriterCount = 0;

    Init();
    m_IsOpen = true;
    m_DataPosShared = false;
}

std::string BP5Writer::GetCacheKey(aggregator::MPIAggregator *aggregator)
{
    std::stringstream ss;
    ss << "ssidx:" << aggregator->m_SubStreamIndex;
    return ss.str();
}

helper::RankPartition BP5Writer::GetPartitionInfo(const uint64_t rankDataSize, const int subStreams,
                                                  helper::Comm const &parentComm)
{
    std::string gpi_str = "InitAgg-dsb_GPI";
    m_Profiler.AddTimerWatch(gpi_str);
    profiling::ProfilerGuard g(m_Profiler, gpi_str);

    int parentRank = parentComm.Rank();
    int numPartitions = subStreams;

    if (numPartitions == 0)
    {
        // Neither NumAggregators nor NumSubFiles were specified, so the default should
        // be equal to the number of nodes, which we compute here.
        adios2::helper::Comm tempComm =
            parentComm.GroupByShm("Get number of subfiles for partitioning (dsb 1)");
        int tempRank = tempComm.Rank();
        int color = (tempRank == 0 ? 0 : 1);
        adios2::helper::Comm onePerNodeComm =
            parentComm.Split(color, 0, "Get number of subfiles for partitioning (dsb 2)");

        if (tempRank == 0)
        {
            numPartitions = onePerNodeComm.Size();
        }
        numPartitions = tempComm.BroadcastValue<int>(numPartitions, 0);

        tempComm.Free();
        onePerNodeComm.Free();

        if (m_RankMPI == 0 && m_Parameters.verbose > 2)
        {
            std::cout << "InitAggregator() - DataSizeBased: Defaulting number of substreams to "
                      << "the number of nodes, which is: " << numPartitions << std::endl;
        }
    }

    std::string gather_str = gpi_str + "_AllGather";
    m_Profiler.AddTimerWatch(gather_str);
    m_Profiler.Start(gather_str);
    std::vector<uint64_t> allsizes = parentComm.AllGatherValues(rankDataSize);
    m_Profiler.Stop(gather_str);

    if (parentRank == 0 && m_Parameters.verbose > 0)
    {
        std::cout << "Rank data sizes: [";
        for (size_t i = 0; i < allsizes.size(); ++i)
        {
            if (i > 0)
            {
                std::cout << ", ";
            }
            std::cout << allsizes[i];
        }
        std::cout << "]" << std::endl;
    }

    std::string p_str = gpi_str + "_partition";
    m_Profiler.AddTimerWatch(p_str);
    m_Profiler.Start(p_str);
    m_Partitioning = helper::PartitionRanks(allsizes, numPartitions);
    m_Profiler.Stop(p_str);

    if (parentRank == 0 && m_Parameters.verbose > 0)
    {
        m_Partitioning.PrintSummary();
    }

    return m_Partitioning.FindPartition(parentRank);
}

StepStatus BP5Writer::BeginStep(StepMode mode, const float timeoutSeconds)
{
    profiling::ProfilerGuard bs(m_Profiler, "BS");
    if (m_BetweenStepPairs)
    {
        helper::Throw<std::logic_error>("Engine", "BP5Writer", "BeginStep",
                                        "BeginStep() is called a second time "
                                        "without an intervening EndStep()");
    }

    Seconds ts = Now() - m_EngineStart;
    // std::cout << "BEGIN STEP starts at: " << ts.count() << std::endl;
    m_BetweenStepPairs = true;

    if (!m_IsFirstStep)
    {
        m_LastTimeBetweenSteps = Now() - m_EndStepEnd;
        m_TotalTimeBetweenSteps += m_LastTimeBetweenSteps;
        m_AvgTimeBetweenSteps = m_TotalTimeBetweenSteps / m_WriterStep;
        m_ExpectedTimeBetweenSteps = m_LastTimeBetweenSteps;
        if (m_ExpectedTimeBetweenSteps > m_AvgTimeBetweenSteps)
        {
            m_ExpectedTimeBetweenSteps = m_AvgTimeBetweenSteps;
        }
    }

    if (m_IsFirstStep && m_Parameters.UseOneTimeAttributes)
    {
        const auto &attributes = m_IO.GetAttributes();

        for (const auto &attributePair : attributes)
        {
            m_BP5Serializer.OnetimeMarshalAttribute(*(attributePair.second));
        }
        m_MarshalAttributesNecessary = false;
    }

    m_MultiBlockWrite = false;

    // one-time stuff after Open must be done above
    m_IsFirstStep = false;

    if (m_Parameters.AsyncWrite)
    {
        m_AsyncWriteLock.lock();
        m_flagRush = true;
        m_AsyncWriteLock.unlock();
        TimePoint wait_start = Now();
        if (m_WriteFuture.valid())
        {
            profiling::ProfilerGuard g(m_Profiler, "BS_WaitOnAsync");

            (void)m_WriteFuture.get();
            m_Comm.Barrier();
            AsyncWriteDataCleanup();
            Seconds wait = Now() - wait_start;
            if (m_Comm.Rank() == 0)
            {
                WriteMetadataFileIndex(m_LatestMetaDataPos, m_LatestMetaDataSize);
                if (m_Parameters.verbose > 0)
                {
                    std::cout << "BeginStep, wait on async write was = " << wait.count()
                              << " time since EndStep was = " << m_LastTimeBetweenSteps.count()
                              << " expect next one to be = " << m_ExpectedTimeBetweenSteps.count()
                              << std::endl;
                }
            }
        }
    }

    if (m_Parameters.BufferVType == (int)BufferVType::MallocVType)
    {
        m_BP5Serializer.InitStep(new MallocV(
            "BP5Writer", false, m_BP5Serializer.m_BufferAlign, m_BP5Serializer.m_BufferBlockSize,
            m_Parameters.InitialBufferSize, m_Parameters.GrowthFactor));
    }
    else
    {
        m_BP5Serializer.InitStep(new ChunkV("BP5Writer", false, m_BP5Serializer.m_BufferAlign,
                                            m_BP5Serializer.m_BufferBlockSize,
                                            m_Parameters.BufferChunkSize));
    }
    m_ThisTimestepDataSize = 0;

    ts = Now() - m_EngineStart;
    // std::cout << "BEGIN STEP ended at: " << ts.count() << std::endl;
    return StepStatus::OK;
}

size_t BP5Writer::CurrentStep() const { return m_WriterStep; }

void BP5Writer::PerformPuts()
{
    PERFSTUBS_SCOPED_TIMER("BP5Writer::PerformPuts");
    profiling::ProfilerGuard g(m_Profiler, "PP");

    m_BP5Serializer.PerformPuts(m_Parameters.AsyncWrite || m_Parameters.DirectIO);
    return;
}

void BP5Writer::WriteMetaMetadata(
    const std::vector<format::BP5Base::MetaMetaInfoBlock> MetaMetaBlocks)
{
    std::string mm_str = "WriteMmD";
    profiling::ProfilerGuard g(m_Profiler, mm_str);

    for (auto &b : MetaMetaBlocks)
    {
        m_MetaMetadataFile->Write((char *)&b.MetaMetaIDLen, sizeof(uint64_t));
        m_MetaMetadataFile->Write((char *)&b.MetaMetaInfoLen, sizeof(uint64_t));
        m_MetaMetadataFile->Write((char *)b.MetaMetaID, b.MetaMetaIDLen);
        m_MetaMetadataFile->Write((char *)b.MetaMetaInfo, b.MetaMetaInfoLen);
    }
    m_MetaMetadataFile->Flush();
}

uint64_t BP5Writer::WriteMetadata(const std::vector<core::iovec> &MetaDataBlocks,
                                  const std::vector<core::iovec> &AttributeBlocks)
{
    // this function is called by TwoLevelAggregationMetadata
    profiling::ProfilerGuard g(m_Profiler, "WriteMD");

    uint64_t MDataTotalSize = 0;
    uint64_t MetaDataSize = 0;
    std::vector<uint64_t> SizeVector;
    std::vector<uint64_t> AttrSizeVector;
    SizeVector.reserve(MetaDataBlocks.size());
    for (auto &b : MetaDataBlocks)
    {
        MDataTotalSize += sizeof(uint64_t) + b.iov_len;
        SizeVector.push_back(b.iov_len);
    }
    for (auto &b : AttributeBlocks)
    {
        MDataTotalSize += sizeof(uint64_t) + b.iov_len;
        AttrSizeVector.push_back(b.iov_len);
    }
    MetaDataSize = 0;
    m_MetadataFile->Write((char *)&MDataTotalSize, sizeof(uint64_t));
    MetaDataSize += sizeof(uint64_t);
    m_MetadataFile->Write((char *)SizeVector.data(), sizeof(uint64_t) * SizeVector.size());
    MetaDataSize += sizeof(uint64_t) * AttrSizeVector.size();
    m_MetadataFile->Write((char *)AttrSizeVector.data(), sizeof(uint64_t) * AttrSizeVector.size());
    MetaDataSize += sizeof(uint64_t) * AttrSizeVector.size();
    {
        profiling::ProfilerGuard g(m_Profiler, "WriteMD_Blocks");
        for (auto &b : MetaDataBlocks)
        {
            if (!b.iov_base)
                continue;
            m_MetadataFile->Write((char *)b.iov_base, b.iov_len);
            MetaDataSize += b.iov_len;
        }
    }
    for (auto &b : AttributeBlocks)
    {
        if (!b.iov_base)
            continue;
        m_MetadataFile->Write((char *)b.iov_base, b.iov_len);
        MetaDataSize += b.iov_len;
    }

    m_MetadataFile->Flush();

    m_MetaDataPos += MetaDataSize;
    return MetaDataSize;
}

uint64_t BP5Writer::WriteMetadata(const std::vector<char> &ContigMetaData,
                                  const std::vector<size_t> &SizeVector,
                                  const std::vector<core::iovec> &AttributeBlocks)
{
    // this function is called by SelectiveAggregationMetadata
    profiling::ProfilerGuard g(m_Profiler, "WriteMD");
    size_t MDataTotalSize = std::accumulate(SizeVector.begin(), SizeVector.end(), size_t(0));
    uint64_t MetaDataSize = 0;
    std::vector<uint64_t> AttrSizeVector;

    MDataTotalSize += SizeVector.size() * sizeof(uint64_t);
    for (size_t a = 0; a < SizeVector.size(); a++)
    {
        if (a < AttributeBlocks.size())
        {
            auto &b = AttributeBlocks[a];
            MDataTotalSize += sizeof(uint64_t) + b.iov_len;
            AttrSizeVector.push_back(b.iov_len);
        }
        else
        {
            AttrSizeVector.push_back(0);
            MDataTotalSize += sizeof(uint64_t);
        }
    }
    // Assemble all output into a single WriteV call:
    //   [header: MDataTotalSize|SizeVector|AttrSizeVector] [ContigMetaData] [AttributeBlocks...]
    MetaDataSize = 0;
    std::vector<uint64_t> headerBuf;
    headerBuf.reserve(1 + SizeVector.size() + AttrSizeVector.size());
    headerBuf.push_back(static_cast<uint64_t>(MDataTotalSize));
    for (auto s : SizeVector)
        headerBuf.push_back(static_cast<uint64_t>(s));
    headerBuf.insert(headerBuf.end(), AttrSizeVector.begin(), AttrSizeVector.end());

    std::vector<core::iovec> iovs;
    iovs.reserve(2 + AttributeBlocks.size());
    iovs.push_back({headerBuf.data(), sizeof(uint64_t) * headerBuf.size()});
    if (!ContigMetaData.empty())
        iovs.push_back({ContigMetaData.data(), ContigMetaData.size()});
    for (auto &b : AttributeBlocks)
        if (b.iov_base && b.iov_len)
            iovs.push_back(b);

    m_MetadataFile->WriteV(iovs.data(), static_cast<int>(iovs.size()));

    MetaDataSize += sizeof(uint64_t);                         // MDataTotalSize field
    MetaDataSize += sizeof(uint64_t) * AttrSizeVector.size(); // SizeVector fields
    MetaDataSize += sizeof(uint64_t) * AttrSizeVector.size(); // AttrSizeVector fields
    MetaDataSize += ContigMetaData.size();
    for (auto &b : AttributeBlocks)
        if (b.iov_base && b.iov_len)
            MetaDataSize += b.iov_len;

    m_MetadataFile->Flush();

    m_MetaDataPos += MetaDataSize;
    return MetaDataSize;
}

void BP5Writer::AsyncWriteDataCleanup()
{
    if (m_Parameters.AsyncWrite)
    {
        switch (m_Parameters.AggregationType)
        {
        case (int)AggregationType::EveryoneWrites:
        case (int)AggregationType::EveryoneWritesSerial:
        case (int)AggregationType::DataSizeBased:
            AsyncWriteDataCleanup_EveryoneWrites();
            break;
        case (int)AggregationType::TwoLevelShm:
            AsyncWriteDataCleanup_TwoLevelShm();
            break;
        default:
            break;
        }
    }
}

void BP5Writer::WriteData(format::BufferV *Data)
{
    std::string wd_str = "WriteData";
    profiling::ProfilerGuard g(m_Profiler, wd_str);

    if (m_Parameters.verbose > 1)
    {
        std::cout << " BP5Writer::" << m_Comm.Rank() << "::WriteData() " << std::endl;
    }

    if (m_Parameters.AsyncWrite)
    {
        // If a previous async write is still in flight (e.g. from a prior
        // PerformDataWrite within the same step), wait for it before starting
        // a new one.  This prevents concurrent access to the transport layer.
        // The inter-step asynchrony (EndStep -> BeginStep) is unaffected
        // because BeginStep already waits before any new writes occur.
        if (m_WriteFuture.valid())
        {
            m_AsyncWriteLock.lock();
            m_flagRush = true;
            m_AsyncWriteLock.unlock();
            (void)m_WriteFuture.get();
            AsyncWriteDataCleanup();
        }

        switch (m_Parameters.AggregationType)
        {
        case (int)AggregationType::EveryoneWrites:
            WriteData_EveryoneWrites_Async(Data, false);
            break;
        case (int)AggregationType::EveryoneWritesSerial:
        case (int)AggregationType::DataSizeBased:
            WriteData_EveryoneWrites_Async(Data, true);
            break;
        case (int)AggregationType::TwoLevelShm:
            WriteData_TwoLevelShm_Async(Data);
            break;
        default:
            helper::Throw<std::invalid_argument>("Engine", "BP5Writer", "WriteData",
                                                 "Aggregation method " +
                                                     std::to_string(m_Parameters.AggregationType) +
                                                     "is not supported in BP5");
        }
    }
    else
    {
        // Free Data even if the write throws
        std::unique_ptr<format::BufferV> dataOwner(Data);
        switch (m_Parameters.AggregationType)
        {
        case (int)AggregationType::EveryoneWrites:
            WriteData_EveryoneWrites(Data, false);
            break;
        case (int)AggregationType::EveryoneWritesSerial:
            WriteData_EveryoneWrites(Data, true);
            break;
        case (int)AggregationType::DataSizeBased:
            // First initialize aggregator and transports if we haven't done it yet this step
            if (!m_AggregatorInitializedThisStep)
            {
                // We can't allow ranks to change subfiles between calls to Put(), so we only
                // do this initialization once per timestep. Consequently, partition decision
                // could be based on incomplete step data.
                InitAggregator(Data->Size());
                InitTransports();
                m_AggregatorInitializedThisStep = true;
            }

            // For rerouting to be useful, there must be multiple writers sending
            // data to multiple subfiles.
            if (m_Parameters.EnableWriterRerouting && m_Comm.Size() > 1 &&
                m_Aggregator->m_SubStreams > 1)
            {
                if (!m_MultiBlockWrite)
                {
                    WriteData_WithRerouting(Data);
                }
                else
                {
                    if (m_Parameters.verbose > 1)
                    {
                        std::cout << "Rerouting aggregation and multiblock writes are not "
                                  << "supported at the same time, disabling rerouting" << std::endl;
                    }
                    WriteData_EveryoneWrites(Data, true);
                }
            }
            else
            {
                WriteData_EveryoneWrites(Data, true);
            }
            break;
        case (int)AggregationType::TwoLevelShm:
            WriteData_TwoLevelShm(Data);
            break;
        default:
            helper::Throw<std::invalid_argument>("Engine", "BP5Writer", "WriteData",
                                                 "Aggregation method " +
                                                     std::to_string(m_Parameters.AggregationType) +
                                                     "is not supported in BP5");
        }
        AggTransportData &aggData = m_AggregatorSpecifics.at(GetCacheKey(m_Aggregator));
        // Non-aggregator ranks in TwoLevelShm-style modes reach here without an
        // open substream (only the aggregator rank holds the transport).
        if (aggData.m_DataSubstream)
        {
            aggData.m_DataSubstream->Flush();
            aggData.m_DataSubstream->FinalizeSegment();
        }
    }
}

void BP5Writer::WriteData_EveryoneWrites(format::BufferV *Data, bool SerializedWriters)
{
    const aggregator::MPIChain *a = dynamic_cast<aggregator::MPIChain *>(m_Aggregator);

    // new step writing starts at offset m_DataPos on aggregator
    // others will wait for the position to arrive from the rank below

    if (a->m_Comm.Rank() > 0)
    {
        a->m_Comm.Recv(&m_DataPos, 1, a->m_Comm.Rank() - 1, 0,
                       "Chain token in BP5Writer::WriteData");
        if (m_Parameters.verbose > 3)
        {
            std::cout << "g-" << m_Comm.Rank() << "/a-" << a->m_Comm.Rank()
                      << " received data pos = " << m_DataPos << " from a/" << a->m_Comm.Rank() - 1
                      << std::endl;
        }
    }
    else if (m_Parameters.AggregationType == (int)AggregationType::DataSizeBased &&
             m_DataPosShared == true)
    {
        // We are one of the aggregator rank 0.  If we are doing data-size based aggregation
        // and this is the second timestep or later, we should update our notion of m_DataPos
        m_DataPos = m_SubstreamDataPos[a->m_SubStreamIndex];
        m_DataPosShared = false;
    }

    // align to PAGE_SIZE
    m_DataPos += helper::PaddingToAlignOffset(m_DataPos, m_Parameters.StripeSize);
    m_StartDataPos = m_DataPos;

    if (!SerializedWriters && a->m_Comm.Rank() < a->m_Comm.Size() - 1)
    {
        /* Send the token before writing so everyone can start writing asap */
        uint64_t nextWriterPos = m_DataPos + Data->Size();
        a->m_Comm.Isend(&nextWriterPos, 1, a->m_Comm.Rank() + 1, 0,
                        "Chain token in BP5Writer::WriteData");
    }

    m_DataPos += Data->Size();
    std::vector<core::iovec> DataVec = Data->DataVec();
    AggTransportData &aggData = m_AggregatorSpecifics.at(GetCacheKey(m_Aggregator));
    aggData.m_DataSubstream->WriteV(DataVec.data(), static_cast<int>(DataVec.size()),
                                    m_StartDataPos);

    if (SerializedWriters && a->m_Comm.Rank() < a->m_Comm.Size() - 1)
    {
        /* send token now, effectively serializing the writers in the chain */
        uint64_t nextWriterPos = m_DataPos;
        if (m_Parameters.verbose > 3)
        {
            std::cout << "g-" << m_Comm.Rank() << "/a-" << a->m_Comm.Rank()
                      << " sending data pos = " << m_DataPos << " to a/" << a->m_Comm.Rank() + 1
                      << std::endl;
        }
        a->m_Comm.Isend(&nextWriterPos, 1, a->m_Comm.Rank() + 1, 0,
                        "Chain token in BP5Writer::WriteData");
    }

    if (a->m_Comm.Size() > 1)
    {
        // at the end, last rank sends back the final data pos to first rank
        // so it can update its data pos
        if (a->m_Comm.Rank() == a->m_Comm.Size() - 1)
        {
            if (m_Parameters.verbose > 3)
            {
                std::cout << "g-" << m_Comm.Rank() << "/a-" << a->m_Comm.Rank()
                          << " sending data pos = " << m_DataPos << " to a/0" << std::endl;
            }
            a->m_Comm.Isend(&m_DataPos, 1, 0, 0, "Final chain token in BP5Writer::WriteData");
        }
        if (a->m_Comm.Rank() == 0)
        {
            a->m_Comm.Recv(&m_DataPos, 1, a->m_Comm.Size() - 1, 0,
                           "Chain token in BP5Writer::WriteData");
            if (m_Parameters.verbose > 3)
            {
                std::cout << "g-" << m_Comm.Rank() << "/a-0"
                          << " received data pos = " << m_DataPos << " from a/"
                          << a->m_Comm.Size() - 1 << std::endl;
            }
        }
    }

    if (m_Parameters.verbose > 2)
    {
        std::cout << "Rank " << m_Comm.Rank() << " m_StartDataPos = " << m_StartDataPos
                  << " final m_DataPos = " << m_DataPos << std::endl;
    }
}

void BP5Writer::WriteMetadataFileIndex(uint64_t MetaDataPos, uint64_t MetaDataSize)
{
    if (m_Parameters.verbose > 1)
    {
        std::cout << "Rank " << m_Comm.Rank() << " WriteMetadataFileIndex(" << MetaDataPos << ", "
                  << MetaDataSize << ")" << std::endl;
    }

    // bufsize: Step record
    size_t bufsize =
        1 + (4 + ((FlushPosSizeInfo.size() * 2) + 1) * m_Comm.Size()) * sizeof(uint64_t);
    if (MetaDataPos == 0)
    {
        //  First time, write the headers
        bufsize += m_IndexHeaderSize;
    }
    if (!m_WriterSubfileMap.empty())
    {
        // WriterMap record
        bufsize += 1 + (4 + m_Comm.Size()) * sizeof(uint64_t);
    }

    std::vector<char> buf(bufsize);
    size_t pos = 0;
    uint64_t d;
    unsigned char record;

    if (MetaDataPos == 0)
    {
        //  First time, write the headers
        MakeHeader(buf, pos, "Index Table", true);
    }

    // WriterMap record
    if (!m_WriterSubfileMap.empty())
    {
        if (m_Parameters.verbose > 2)
        {
            std::cout << "Rank " << m_Comm.Rank() << " writing non-empty WriterMapRecord"
                      << std::endl;
        }
        record = WriterMapRecord;
        helper::CopyToBuffer(buf, pos, &record, 1); // record type
        d = (3 + m_Comm.Size()) * sizeof(uint64_t);
        helper::CopyToBuffer(buf, pos, &d, 1); // record length
        d = static_cast<uint64_t>(m_Comm.Size());
        helper::CopyToBuffer(buf, pos, &d, 1);
        d = static_cast<uint64_t>(m_Aggregator->m_NumAggregators);
        helper::CopyToBuffer(buf, pos, &d, 1);
        d = static_cast<uint64_t>(m_Aggregator->m_SubStreams);
        helper::CopyToBuffer(buf, pos, &d, 1);
        helper::CopyToBuffer(buf, pos, m_WriterSubfileMap.data(), m_Comm.Size());
        m_WriterSubfileMap.clear();
    }

    // Step record
    record = StepRecord;
#ifdef DUMPDATALOCINFO
    size_t StepRecordStartPos = pos;
#endif
    helper::CopyToBuffer(buf, pos, &record, 1); // record type
    d = (3 + ((FlushPosSizeInfo.size() * 2) + 1) * m_Comm.Size()) * sizeof(uint64_t);
    helper::CopyToBuffer(buf, pos, &d, 1); // record length
    helper::CopyToBuffer(buf, pos, &MetaDataPos, 1);
    helper::CopyToBuffer(buf, pos, &MetaDataSize, 1);
    d = static_cast<uint64_t>(FlushPosSizeInfo.size());
    helper::CopyToBuffer(buf, pos, &d, 1);

    for (int writer = 0; writer < m_Comm.Size(); writer++)
    {
        for (size_t flushNum = 0; flushNum < FlushPosSizeInfo.size(); flushNum++)
        {
            // add two numbers here
            helper::CopyToBuffer(buf, pos, &FlushPosSizeInfo[flushNum][2 * writer], 2);
        }
        helper::CopyToBuffer(buf, pos, &m_WriterDataPos[writer], 1);
    }

    m_MetadataIndexFile->Write((char *)buf.data(), buf.size());
#ifdef DUMPDATALOCINFO
    std::cout << "WriterMapRecordType is: " << (buf.data() + StepRecordStartPos)[0] << std::endl;
    size_t *BufPtr = (size_t *)(buf.data() + StepRecordStartPos + 1);
    std::cout << "WriterMapRecordLength is: " << *BufPtr++ << std::endl;
    std::cout << "MetadataPos is: " << *BufPtr++ << std::endl;
    std::cout << "MetadataSize is: " << *BufPtr++ << std::endl;
    std::cout << "Flush count is :" << *BufPtr++ << std::endl;
    std::cout << "Write Index positions = {" << std::endl;

    for (size_t i = 0; i < m_Comm.Size(); ++i)
    {
        std::cout << "Writer " << i << " has data at: " << std::endl;
        uint64_t eachWriterSize = FlushPosSizeInfo.size() * 2 + 1;
        for (size_t j = 0; j < FlushPosSizeInfo.size(); ++j)
        {
            std::cout << "loc:" << *BufPtr++;
            std::cout << " siz:" << *BufPtr++ << std::endl;
        }
        std::cout << "loc:" << *BufPtr++ << std::endl;
    }
    std::cout << "}" << std::endl;
#endif
    m_MetadataIndexFile->Flush();

    /* reset for next timestep */
    FlushPosSizeInfo.clear();
}

void BP5Writer::NotifyEngineAttribute(std::string name, DataType type) noexcept
{
    helper::Throw<std::invalid_argument>("BP5Writer", "Engine", "ThrowUp",
                                         "Engine does not support NotifyEngineAttribute");
}

void BP5Writer::NotifyEngineAttribute(std::string name, AttributeBase *Attr, void *data) noexcept
{
    if (!m_Parameters.UseOneTimeAttributes)
    {
        m_MarshalAttributesNecessary = true;
        return;
    }

    m_BP5Serializer.OnetimeMarshalAttribute(*Attr);
    m_MarshalAttributesNecessary = false;
}

void BP5Writer::MarshalAttributes()
{
    PERFSTUBS_SCOPED_TIMER("BP5Writer::MarshalAttributes");
    const auto &attributes = m_IO.GetAttributes();

    // if there are no new attributes, nothing to do
    if (!m_MarshalAttributesNecessary)
    {
        return;
    }
    m_MarshalAttributesNecessary = false;

    for (const auto &attributePair : attributes)
    {
        const std::string name(attributePair.first);
        auto baseAttr = &attributePair.second;
        const DataType type((*baseAttr)->m_Type);
        int element_count = -1;

        if (!attributePair.second->m_IsSingleValue)
        {
            element_count = (int)(*baseAttr)->m_Elements;
        }

        if (type == DataType::None)
        {
        }
        else if (type == helper::GetDataType<std::string>())
        {
            core::Attribute<std::string> &attribute = *m_IO.InquireAttribute<std::string>(name);
            void *data_addr;
            if (attribute.m_IsSingleValue)
            {
                data_addr = (void *)attribute.m_DataSingleValue.c_str();
            }
            else
            {
                const char **tmp = (const char **)malloc(sizeof(char *) * element_count);
                for (int i = 0; i < element_count; i++)
                {
                    auto str = &attribute.m_DataArray[i];
                    tmp[i] = str->c_str();
                }
                // tmp will be free'd after final attribute marshalling
                data_addr = (void *)tmp;
            }

            m_BP5Serializer.MarshalAttribute(name.c_str(), type, sizeof(char *), element_count,
                                             data_addr);
            if (!attribute.m_IsSingleValue)
            {
                // array of strings
                free(data_addr);
            }
        }
#define declare_type(T)                                                                            \
    else if (type == helper::GetDataType<T>())                                                     \
    {                                                                                              \
        core::Attribute<T> &attribute = *m_IO.InquireAttribute<T>(name);                           \
        int element_count = -1;                                                                    \
        void *data_addr = &attribute.m_DataSingleValue;                                            \
        if (!attribute.m_IsSingleValue)                                                            \
        {                                                                                          \
            element_count = (int)attribute.m_Elements;                                             \
            data_addr = attribute.m_DataArray.data();                                              \
        }                                                                                          \
        m_BP5Serializer.MarshalAttribute(attribute.m_Name.c_str(), type, sizeof(T), element_count, \
                                         data_addr);                                               \
    }

        ADIOS2_FOREACH_PRIMITIVE_STDTYPE_1ARG(declare_type)
#undef declare_type
    }
}

#ifdef ADIOS2_HAVE_DERIVED_VARIABLE
void BP5Writer::ComputeDerivedVariables()
{
    PERFSTUBS_SCOPED_TIMER("BP5Writer::ComputeDerivedVariables");
    auto const &m_VariablesDerived = m_IO.GetDerivedVariables();
    auto const &m_Variables = m_IO.GetVariables();
    // parse all derived variables
    for (auto it = m_VariablesDerived.begin(); it != m_VariablesDerived.end(); it++)
    {
        // identify the variables used in the derived variable
        auto derivedVar = dynamic_cast<core::VariableDerived *>((*it).second.get());
        std::vector<std::string> varList = derivedVar->VariableNameList();
        // to create a mapping between variable name and the varInfo (dim and data pointer)
        std::map<std::string, std::unique_ptr<MinVarInfo>> nameToVarInfo;
        // native-typed storage for injected attribute values; must outlive
        // ApplyExpression below
        std::vector<std::unique_ptr<uint64_t>> attrValues;
        bool computeDerived = true;
        for (auto varName : varList)
        {
            if (varName[0] == '@')
            {
                // attribute input: inject the attribute's current value as a
                // single-value (0-dim) block; modifiable attributes take
                // effect every step
                attrValues.push_back(std::unique_ptr<uint64_t>(new uint64_t(0)));
                m_IO.DerivedAttributeValue(varName.substr(1), attrValues.back().get());
                auto mvi = std::unique_ptr<MinVarInfo>(new MinVarInfo(0, (const size_t *)nullptr));
                MinBlockInfo blk = {};
                blk.BufferP = attrValues.back().get();
                mvi->BlocksInfo.push_back(blk);
                nameToVarInfo.insert({varName, std::move(mvi)});
                continue;
            }
            auto itVariable = m_Variables.find(varName);
            if (itVariable == m_Variables.end())
                helper::Throw<std::invalid_argument>("Core", "IO", "DefineDerivedVariable",
                                                     "using undefine variable " + varName +
                                                         " in defining the derived variable " +
                                                         (*it).second->m_Name);
            // extract the dimensions and data for each variable
            VariableBase *varBase = itVariable->second.get();
            auto mvi = WriterMinBlocksInfo(*varBase);
            if (!mvi || mvi->BlocksInfo.size() == 0)
            {
                computeDerived = false;
                break;
            }
            nameToVarInfo.insert({varName, std::unique_ptr<MinVarInfo>(mvi)});
        }
        // skip computing derived variables if it contains variables that are not written this step
        if (!computeDerived)
            continue;

        // compute the values for the derived variables that are not type ExpressionString
        std::vector<std::tuple<void *, Dims, Dims>> DerivedBlockData;
        // for expressionString, just generate the blocksinfo
        bool DoCompute = derivedVar->GetDerivedType() != DerivedVarType::ExpressionString;
        DerivedBlockData = derivedVar->ApplyExpression(nameToVarInfo, DoCompute);

        // Send the derived variable to ADIOS2 internal logic
        for (auto derivedBlock : DerivedBlockData)
        {
            // set the shape of the variable for each block
            if (!(*it).second->IsConstantDims())
            {
                (*it).second->m_Start = std::get<1>(derivedBlock);
                (*it).second->m_Count = std::get<2>(derivedBlock);
            }
            PutCommon(*(*it).second.get(), std::get<0>(derivedBlock), true /* sync */);
            if (derivedVar->GetDerivedType() != DerivedVarType::ExpressionString)
                free(std::get<0>(derivedBlock));
        }
    }
}
#endif

void BP5Writer::SelectiveAggregationMetadata(format::BP5Serializer::TimestepInfo TSInfo)
{
    std::string agg_str = "ES_MDAgg";
    profiling::ProfilerGuard g(m_Profiler, agg_str);

    std::vector<format::BP5Base::MetaMetaInfoBlock> UniqueMetaMetaBlocks;
    std::vector<uint64_t> DataSizes;
    std::vector<core::iovec> AttributeBlocks;
    std::vector<size_t> MetaEncodeSize;
    m_WriterDataPos.resize(0);
    m_WriterDataPos.push_back(m_StartDataPos);
    UniqueMetaMetaBlocks = TSInfo.NewMetaMetaBlocks;
    if (TSInfo.AttributeEncodeBuffer)
        AttributeBlocks.push_back(
            {TSInfo.AttributeEncodeBuffer->Data(), TSInfo.AttributeEncodeBuffer->m_FixedSize});
    size_t AlignedMetadataSize = (TSInfo.MetaEncodeBuffer->m_FixedSize + 7) & ~0x7;
    MetaEncodeSize.push_back(AlignedMetadataSize);

    if (m_Comm.Size() == 1 && UniqueMetaMetaBlocks.empty())
    {
        // Single rank with no new MetaMetaBlocks: skip the aggregation
        // ceremony (MPI gather/bcast, MD5 hashing, profiler string
        // construction) and go directly to write.  We cannot take this
        // path when UniqueMetaMetaBlocks is non-empty because the
        // aggregation path aligns MetaMetaInfoLen to 8 bytes and
        // produces malloc'd copies; skipping that changes the .mmd
        // file layout.

        // The aggregation path aligns attribute block sizes to 8 bytes
        // and zeroes the padding.  Match that here.
        if (!AttributeBlocks.empty() && AttributeBlocks[0].iov_base)
        {
            size_t origLen = AttributeBlocks[0].iov_len;
            size_t alignedLen = (origLen + 7) & ~0x7;
            if (alignedLen > origLen)
            {
                std::memset(static_cast<char *>(const_cast<void *>(AttributeBlocks[0].iov_base)) +
                                origLen,
                            0, alignedLen - origLen);
            }
            AttributeBlocks[0].iov_len = alignedLen;
        }

        m_LatestMetaDataPos = m_MetaDataPos;
        std::vector<char> ContigMetadata(AlignedMetadataSize);
        std::memcpy(ContigMetadata.data(), TSInfo.MetaEncodeBuffer->Data(),
                    TSInfo.MetaEncodeBuffer->m_FixedSize);
        m_LatestMetaDataSize = WriteMetadata(ContigMetadata, MetaEncodeSize, AttributeBlocks);
        // AttributeBlocks[0].iov_base points into TSInfo.AttributeEncodeBuffer
        // (a shared_ptr) — do NOT free it; the shared_ptr owns that memory.
        if (!m_Parameters.AsyncWrite)
            WriteMetadataFileIndex(m_LatestMetaDataPos, m_LatestMetaDataSize);
        return;
    }

    {
        std::string aggInfo_str = agg_str + "_AggInfo";
        m_Profiler.AddTimerWatch(aggInfo_str);
        profiling::ProfilerGuard aggInfoGuard(m_Profiler, aggInfo_str);
        BP5Helper::BP5AggregateInformation(m_Comm, m_Profiler, UniqueMetaMetaBlocks,
                                           AttributeBlocks, MetaEncodeSize, m_WriterDataPos);
    }

    std::string gwm_str = agg_str + "_GatherWriteMeta";
    m_Profiler.AddTimerWatch(gwm_str);
    profiling::ProfilerGuard gwmGuard(m_Profiler, gwm_str);

    if (m_Comm.Rank() == 0)
    {
        if (m_Parameters.verbose > 2)
        {
            std::cout << "Performing selective metadata aggregation" << std::endl;
        }

        size_t MetadataTotalSize =
            std::accumulate(MetaEncodeSize.begin(), MetaEncodeSize.end(), size_t(0));
        assert(m_WriterDataPos.size() == static_cast<size_t>(m_Comm.Size()));

        WriteMetaMetadata(UniqueMetaMetaBlocks);
        for (auto &mm : UniqueMetaMetaBlocks)
        {
            free((void *)mm.MetaMetaInfo);
            free((void *)mm.MetaMetaID);
        }

        m_LatestMetaDataPos = m_MetaDataPos;
        std::vector<char> ContigMetadata;
        ContigMetadata.resize(MetadataTotalSize);
        auto AlignedCounts = MetaEncodeSize;
        for (auto &C : AlignedCounts)
            C /= 8;

        {
            std::string gmb_str = gwm_str + "_MDBlocks";
            m_Profiler.AddTimerWatch(gmb_str);
            profiling::ProfilerGuard g(m_Profiler, gmb_str);

            if (m_Comm.Size() > m_Parameters.OneLevelGatherRanksLimit)
            {
                BP5Helper::GathervArraysTwoLevel(
                    m_AggregatorMetadata.m_Comm, m_CommMetadataAggregators, m_Profiler,
                    (uint64_t *)TSInfo.MetaEncodeBuffer->Data(), AlignedMetadataSize / 8,
                    AlignedCounts.data(), AlignedCounts.size(), (uint64_t *)ContigMetadata.data(),
                    0);
            }
            else
            {
                m_Comm.GathervArrays((uint64_t *)TSInfo.MetaEncodeBuffer->Data(),
                                     AlignedMetadataSize / 8, AlignedCounts.data(),
                                     AlignedCounts.size(), (uint64_t *)ContigMetadata.data(), 0);
            }
        }

        m_LatestMetaDataSize = WriteMetadata(ContigMetadata, MetaEncodeSize, AttributeBlocks);

        for (auto &a : AttributeBlocks)
            free((void *)a.iov_base);
        if (!m_Parameters.AsyncWrite)
        {
            WriteMetadataFileIndex(m_LatestMetaDataPos, m_LatestMetaDataSize);
        }
    }
    else
    {
        if (m_Comm.Size() > m_Parameters.OneLevelGatherRanksLimit)
        {
            BP5Helper::GathervArraysTwoLevel(
                m_AggregatorMetadata.m_Comm, m_CommMetadataAggregators, m_Profiler,
                (uint64_t *)TSInfo.MetaEncodeBuffer->Data(), AlignedMetadataSize / 8, NULL,
                0, // AlignedCounts.data(), AlignedCounts.size(),
                nullptr, 0);
        }
        else
        {
            m_Comm.GathervArrays(TSInfo.MetaEncodeBuffer->Data(), AlignedMetadataSize,
                                 MetaEncodeSize.data(), MetaEncodeSize.size(), (char *)nullptr, 0);
        }
    }
}

void BP5Writer::TwoLevelAggregationMetadata(format::BP5Serializer::TimestepInfo TSInfo)
{
    std::string agg_str = "ES_MDAgg";
    profiling::ProfilerGuard g(m_Profiler, agg_str);

    /*
     * Two-step metadata aggregation
     */
    std::vector<char> MetaBuffer;
    {
        std::string level1_str = agg_str + "_lv1";
        m_Profiler.AddTimerWatch(level1_str);
        profiling::ProfilerGuard g(m_Profiler, level1_str);

        core::iovec m{TSInfo.MetaEncodeBuffer->Data(), TSInfo.MetaEncodeBuffer->m_FixedSize};
        core::iovec a{nullptr, 0};
        if (TSInfo.AttributeEncodeBuffer)
        {
            a = {TSInfo.AttributeEncodeBuffer->Data(), TSInfo.AttributeEncodeBuffer->m_FixedSize};
        }
        MetaBuffer = m_BP5Serializer.CopyMetadataToContiguous(
            TSInfo.NewMetaMetaBlocks, {m}, {a}, {m_ThisTimestepDataSize}, {m_StartDataPos});

        std::string meta1_gather_str =
            level1_str + "_" + std::to_string(m_AggregatorMetadata.m_Comm.Size());
        m_Profiler.AddTimerWatch(meta1_gather_str, true);

        if (m_AggregatorMetadata.m_Comm.Size() > 1)
        { // level 1
            m_Profiler.Start(meta1_gather_str);
            size_t LocalSize = MetaBuffer.size();
            std::vector<size_t> RecvCounts = m_AggregatorMetadata.m_Comm.GatherValues(LocalSize, 0);
            std::vector<char> RecvBuffer;
            if (m_AggregatorMetadata.m_Comm.Rank() == 0)
            {
                uint64_t TotalSize = 0;
                for (auto &n : RecvCounts)
                    TotalSize += n;
                RecvBuffer.resize(TotalSize);
            }
            m_AggregatorMetadata.m_Comm.GathervArrays(MetaBuffer.data(), LocalSize,
                                                      RecvCounts.data(), RecvCounts.size(),
                                                      RecvBuffer.data(), 0);
            m_Profiler.Stop(meta1_gather_str);
            if (m_AggregatorMetadata.m_Comm.Rank() == 0)
            {
                std::vector<format::BP5Base::MetaMetaInfoBlock> UniqueMetaMetaBlocks;
                std::vector<uint64_t> DataSizes;
                std::vector<uint64_t> WriterDataPositions;
                std::vector<core::iovec> AttributeBlocks;
                auto Metadata = m_BP5Serializer.BreakoutContiguousMetadata(
                    RecvBuffer, RecvCounts, UniqueMetaMetaBlocks, AttributeBlocks, DataSizes,
                    WriterDataPositions);

                MetaBuffer.clear();
                MetaBuffer = m_BP5Serializer.CopyMetadataToContiguous(
                    UniqueMetaMetaBlocks, Metadata, AttributeBlocks, DataSizes,
                    WriterDataPositions);
            }
        } // level 1
    }

    {
        // level 2
        std::string level2_str = agg_str + "_lv2";
        m_Profiler.AddTimerWatch(level2_str);
        profiling::ProfilerGuard g(m_Profiler, level2_str);

        if (m_AggregatorMetadata.m_Comm.Rank() == 0)
        {
            if (m_Parameters.verbose > 2)
            {
                std::cout << "Performing two-level metadata aggregation" << std::endl;
            }
            std::vector<char> RecvBuffer;
            std::vector<char> *buf;
            std::vector<size_t> RecvCounts;
            size_t LocalSize = MetaBuffer.size();
            std::string meta2_gather_str =
                level2_str + "_" + std::to_string(m_CommMetadataAggregators.Size());
            m_Profiler.AddTimerWatch(meta2_gather_str, true);
            if (m_CommMetadataAggregators.Size() > 1)
            {
                profiling::ProfilerGuard g(m_Profiler, meta2_gather_str);
                m_Profiler.Start(meta2_gather_str);
                RecvCounts = m_CommMetadataAggregators.GatherValues(LocalSize, 0);
                if (m_CommMetadataAggregators.Rank() == 0)
                {
                    uint64_t TotalSize = 0;
                    for (auto &n : RecvCounts)
                        TotalSize += n;
                    RecvBuffer.resize(TotalSize);
                    /*std::cout << "MD Lvl-2: rank " << m_Comm.Rank() << " gather "
                              << TotalSize << " bytes from aggregator group"
                              << std::endl;*/
                }

                m_CommMetadataAggregators.GathervArrays(MetaBuffer.data(), LocalSize,
                                                        RecvCounts.data(), RecvCounts.size(),
                                                        RecvBuffer.data(), 0);
                buf = &RecvBuffer;
            }
            else
            {
                buf = &MetaBuffer;
                RecvCounts.push_back(LocalSize);
            }

            if (m_CommMetadataAggregators.Rank() == 0)
            {
                std::vector<format::BP5Base::MetaMetaInfoBlock> UniqueMetaMetaBlocks;
                std::vector<uint64_t> DataSizes;
                std::vector<core::iovec> AttributeBlocks;
                m_WriterDataPos.resize(0);
                auto Metadata = m_BP5Serializer.BreakoutContiguousMetadata(
                    *buf, RecvCounts, UniqueMetaMetaBlocks, AttributeBlocks, DataSizes,
                    m_WriterDataPos);
                assert(m_WriterDataPos.size() == static_cast<size_t>(m_Comm.Size()));
                WriteMetaMetadata(UniqueMetaMetaBlocks);
                m_LatestMetaDataPos = m_MetaDataPos;
                m_LatestMetaDataSize = WriteMetadata(Metadata, AttributeBlocks);
                if (!m_Parameters.AsyncWrite)
                {
                    WriteMetadataFileIndex(m_LatestMetaDataPos, m_LatestMetaDataSize);
                }
            }
        } // level 2
    }
}

void BP5Writer::EndStep()
{
    if (m_Parameters.verbose > 1)
    {
        std::cout << " BP5Writer::" << m_Comm.Rank() << "::EndStep() " << std::endl;
    }

#ifdef ADIOS2_HAVE_DERIVED_VARIABLE
    if (!m_IO.GetDerivedVariables().empty())
    {
        profiling::ProfilerGuard g(m_Profiler, "ES_DeriveVars");
        ComputeDerivedVariables();
    }
#endif
    m_BetweenStepPairs = false;
    PERFSTUBS_SCOPED_TIMER("BP5Writer::EndStep");
    m_Profiler.Start("ES");

    m_Profiler.Start("ES_CloseTS");
    MarshalAttributes();

    // true: advances step
    auto TSInfo = m_BP5Serializer.CloseTimestep((int)m_WriterStep,
                                                m_Parameters.AsyncWrite || m_Parameters.DirectIO);

    /* TSInfo includes NewMetaMetaBlocks, the MetaEncodeBuffer, the
     * AttributeEncodeBuffer and the data encode Vector */

    m_ThisTimestepDataSize += TSInfo.DataBuffer->Size();
    m_Profiler.Stop("ES_CloseTS");

    m_Profiler.Start("ES_WriteData");
    // TSInfo destructor would delete the DataBuffer so we need to save it
    // for async IO and let the writer free it up when not needed anymore
    m_AsyncWriteLock.lock();
    m_flagRush = false;
    m_AsyncWriteLock.unlock();

    // WriteData will free TSInfo.DataBuffer
    WriteData(TSInfo.DataBuffer);
    TSInfo.DataBuffer = NULL;

    m_Profiler.Stop("ES_WriteData");

    if (m_Parameters.verbose > 4)
    {
        std::cout << "Rank " << m_Comm.Rank() << " deciding whether new writer map is needed"
                  << std::endl;
        std::cout << "  m_WriterStep: " << m_WriterStep << std::endl;
        std::cout << "  m_OpenMode == Mode::Append: " << (m_OpenMode == Mode::Append ? "yes" : "no")
                  << std::endl;
        std::cout << "  m_AppendWriterCount: " << m_AppendWriterCount
                  << ", m_Comm.Size(): " << m_Comm.Size() << std::endl;
        std::cout << "  m_AppendAggregatorCount: " << m_AppendAggregatorCount
                  << ", m_Aggregator->m_NumAggregators: " << m_Aggregator->m_NumAggregators
                  << std::endl;
        std::cout << "  m_AppendSubfileCount: " << m_AppendSubfileCount
                  << ", m_Aggregator->m_SubStreams: " << m_Aggregator->m_SubStreams << std::endl;
        std::cout << "  m_Parameters.EnableWriterRerouting: "
                  << (m_Parameters.EnableWriterRerouting ? "true" : "false") << std::endl;
        std::cout << "  m_Parameters.AggregationType == (int)AggregationType::DataSizeBased): "
                  << (m_Parameters.AggregationType == (int)AggregationType::DataSizeBased ? "true"
                                                                                          : "false")
                  << std::endl;
    }

    bool appendCondition =
        m_OpenMode == Mode::Append &&
        ((m_AppendWriterCount != static_cast<unsigned int>(m_Comm.Size())) ||
         (m_AppendAggregatorCount != static_cast<unsigned int>(m_Aggregator->m_NumAggregators)) ||
         (m_AppendSubfileCount != static_cast<unsigned int>(m_Aggregator->m_SubStreams)));

    if (!m_WriterStep || appendCondition || m_Parameters.EnableWriterRerouting ||
        (m_Parameters.AggregationType == (int)AggregationType::DataSizeBased))
    {
        // new Writer Map is needed
        if (m_Parameters.verbose > 2)
        {
            std::cout << "Rank " << m_Comm.Rank() << " new writer map needed" << std::endl;
        }
        const uint64_t a = static_cast<uint64_t>(m_Aggregator->m_SubStreamIndex);
        m_WriterSubfileMap = m_Comm.GatherValues(a, 0);
    }

    if (m_Parameters.UseSelectiveMetadataAggregation)
    {
        SelectiveAggregationMetadata(TSInfo);
    }
    else
    {
        TwoLevelAggregationMetadata(TSInfo);
    }

    if (m_Parameters.AsyncWrite)
    {
        /* Start counting computation blocks between EndStep and next BeginStep
         * each time */
        {
            m_AsyncWriteLock.lock();
            m_ComputationBlockTimes.clear();
            m_ComputationBlocksLength = 0.0;
            m_ComputationBlockID = 0;
            m_AsyncWriteLock.unlock();
        }
    }
    if (m_Comm.Rank() == 0)
    {
        m_MetadataIndexFile->Flush();
        m_MetadataFile->Flush();
        m_MetaMetadataFile->Flush();
    }
    if (m_Parameters.AggregationType == (int)AggregationType::DataSizeBased)
    {
        std::string dsb_tag_str = "ES_DSB";
        m_Profiler.AddTimerWatch(dsb_tag_str);
        profiling::ProfilerGuard g(m_Profiler, dsb_tag_str);

        if (m_Aggregator->m_Comm.Rank() == 0)
        {
            std::string ag_str = "ES_DSB_AllGather";
            m_Profiler.AddTimerWatch(ag_str);
            profiling::ProfilerGuard g(m_Profiler, ag_str);
            // Need all aggregator chains rank 0 processes to know the m_DataPos
            // of each substream
            std::vector<uint64_t> subStreamPos = m_CommAggregators.AllGatherValues(m_DataPos);

            for (size_t i = 0; i < subStreamPos.size(); ++i)
            {
                m_SubstreamDataPos[i] = subStreamPos[i];
            }
        }

        // Broadcast substream data positions to all ranks, since any
        // of them could become a substream rank 0 on the next time step

        std::string bc_str = "ES_DSB_Broadcast";
        m_Profiler.AddTimerWatch(bc_str);
        m_Profiler.Start(bc_str);
        m_Aggregator->m_Comm.BroadcastVector(m_SubstreamDataPos, 0);
        m_DataPosShared = true;
        m_Profiler.Stop(bc_str);

        if (m_Parameters.verbose > 2)
        {
            std::cout << "Rank " << m_Comm.Rank() << " thinks substream positions are: [";
            for (size_t i = 0; i < m_SubstreamDataPos.size(); ++i)
            {
                std::cout << m_SubstreamDataPos[i] << " ";
            }
            std::cout << "]" << std::endl;
        }
    }

    m_Profiler.Stop("ES");
    m_WriterStep++;
    m_AggregatorInitializedThisStep = false;
    m_EndStepEnd = Now();
    if (!m_RankMPI)
    {
        m_IO.m_ADIOS.RecordOutputStep(m_Name, UnknownStep, UnknownTime);
    }
    /* Seconds ts2 = Now() - m_EngineStart;
     std::cout << "END STEP ended at: " << ts2.count() << std::endl;*/
}

// PRIVATE
void BP5Writer::Init()
{
    if (m_IO.m_TransportsParameters.size() > 1)
    {
        helper::Throw<std::invalid_argument>(
            "Engine", "BP5Writer", "Init",
            "BP5 engine accepts only one transport per IO; got " +
                std::to_string(m_IO.m_TransportsParameters.size()) +
                ". Multiple parallel transports per IO are no longer supported.");
    }

    m_BP5Serializer.m_Engine = this;
    m_RankMPI = m_Comm.Rank();
    InitParameters();
    InitMetadataTransports();

    // For data size based aggregation, we can't initialize the aggregator
    // until we actually have the data in our hands to know home much each
    // rank needs to write. So in that case, we defer this initialization
    // until WriteData(), and subsequently redo it on each time step.
    if (m_Parameters.AggregationType != (int)AggregationType::DataSizeBased)
    {
        InitAggregator();
        InitTransports();
    }
}

MinVarInfo *BP5Writer::WriterMinBlocksInfo(const core::VariableBase &Var)
{
    return m_BP5Serializer.MinBlocksInfo(Var);
}

void BP5Writer::InitParameters()
{
    ParseParams(m_IO, m_Parameters);
    m_WriteToBB = !(m_Parameters.BurstBufferPath.empty());
    m_DrainBB = m_WriteToBB && m_Parameters.BurstBufferDrain;

    unsigned int nproc = (unsigned int)m_Comm.Size();
    m_Parameters.NumAggregators = helper::SetWithinLimit(m_Parameters.NumAggregators, 0U, nproc);
    m_Parameters.NumSubFiles = helper::SetWithinLimit(m_Parameters.NumSubFiles, 0U, nproc);
    m_Parameters.AggregatorRatio = helper::SetWithinLimit(m_Parameters.AggregatorRatio, 0U, nproc);
    if (m_Parameters.NumAggregators == 0)
    {
        if (m_Parameters.AggregatorRatio > 0)
        {
            m_Parameters.NumAggregators =
                helper::SetWithinLimit(nproc / m_Parameters.AggregatorRatio, 0U, nproc);
        }
        else if (m_Parameters.NumSubFiles > 0)
        {
            m_Parameters.NumAggregators =
                helper::SetWithinLimit(m_Parameters.NumSubFiles, 0U, nproc);
        }
    }
    m_Parameters.NumSubFiles =
        helper::SetWithinLimit(m_Parameters.NumSubFiles, 0U, m_Parameters.NumAggregators);

    // Limiting to max 64MB page size
    m_Parameters.StripeSize = helper::SetWithinLimit(m_Parameters.StripeSize, 0U, 67108864U);

    // For S3/object storage, disable stripe alignment to avoid non-sequential writes
    // S3 multipart upload requires sequential writes; StripeSize=1 means no padding
    if (m_Parameters.DataFileTransport == "awssdk")
    {
        m_Parameters.StripeSize = 1;
    }

    if (m_Parameters.StripeSize == 0)
    {
        m_Parameters.StripeSize = 4096;
    }

    if (m_Parameters.DirectIO)
    {
        if (m_Parameters.DirectIOAlignBuffer == 0)
        {
            m_Parameters.DirectIOAlignBuffer = m_Parameters.DirectIOAlignOffset;
        }
        m_BP5Serializer.m_BufferBlockSize = m_Parameters.DirectIOAlignOffset;
        m_BP5Serializer.m_BufferAlign = m_Parameters.DirectIOAlignBuffer;
        if (m_Parameters.StripeSize % m_Parameters.DirectIOAlignOffset)
        {
            size_t k = m_Parameters.StripeSize / m_Parameters.DirectIOAlignOffset + 1;
            m_Parameters.StripeSize = (unsigned int)(k * m_Parameters.DirectIOAlignOffset);
        }
        if (m_Parameters.BufferChunkSize % m_Parameters.DirectIOAlignOffset)
        {
            size_t k = m_Parameters.BufferChunkSize / m_Parameters.DirectIOAlignOffset + 1;
            m_Parameters.BufferChunkSize = k * m_Parameters.DirectIOAlignOffset;
        }
    }

    m_BP5Serializer.m_StatsLevel = m_Parameters.StatsLevel;
}

uint64_t BP5Writer::CountStepsInMetadataIndex(format::BufferSTL &bufferSTL)
{
    const auto &buffer = bufferSTL.m_Buffer;
    size_t &position = bufferSTL.m_Position;

    if (buffer.size() < m_IndexHeaderSize)
    {
        m_AppendMetadataPos = 0;
        m_AppendMetaMetadataPos = 0;
        m_AppendMetadataIndexPos = 0;
        m_AppendDataPos.resize(m_Aggregator->m_NumAggregators,
                               0ULL); // safe bet
        return 0;
    }

    // Check endinanness
    position = m_EndianFlagPosition;
    const uint8_t endianness = helper::ReadValue<uint8_t>(buffer, position);
    bool IsLittleEndian = (endianness == 0) ? true : false;
    if (helper::IsLittleEndian() != IsLittleEndian)
    {
        std::string m = (IsLittleEndian ? "Little" : "Big");

        helper::Throw<std::runtime_error>("Engine", "BP5Writer", "CountStepsInMetadataIndex",
                                          "ADIOS2 BP5 Engine only supports appending with the same "
                                          "endianness. The existing file is " +
                                              m + "Endian");
    }

    // BP version
    position = m_BPVersionPosition;
    uint8_t Version = helper::ReadValue<uint8_t>(buffer, position, IsLittleEndian);
    if (Version != 5)
    {
        helper::Throw<std::runtime_error>("Engine", "BP5Writer", "CountStepsInMetadataIndex",
                                          "ADIOS2 BP5 Engine only supports bp format "
                                          "version 5, found " +
                                              std::to_string(Version) + " version");
    }

    // BP minor version
    position = m_BPMinorVersionPosition;
    uint8_t minorVersion = helper::ReadValue<uint8_t>(buffer, position, IsLittleEndian);
    if (minorVersion != m_BP5MinorVersion)
    {
        helper::Throw<std::runtime_error>(
            "Engine", "BP5Writer", "CountStepsInMetadataIndex",
            "Current ADIOS2 BP5 Engine can only append to bp format 5." +
                std::to_string(m_BP5MinorVersion) + " but this file is 5." +
                std::to_string(minorVersion) + " version");
    }

    position = m_ColumnMajorFlagPosition;
    const uint8_t columnMajor = helper::ReadValue<uint8_t>(buffer, position, IsLittleEndian);
    const uint8_t NowColumnMajor = (m_IO.m_ArrayOrder == ArrayOrdering::ColumnMajor) ? 'y' : 'n';
    if (columnMajor != NowColumnMajor)
    {
        std::string m = (columnMajor == 'y' ? "column" : "row");
        helper::Throw<std::runtime_error>("Engine", "BP5Writer", "CountStepsInMetadataIndex",
                                          "ADIOS2 BP5 Engine only supports appending with the same "
                                          "column/row major settings as it was written."
                                          " Existing file is " +
                                              m + " major");
    }

    position = m_IndexHeaderSize; // after the header
    // Just count the steps first
    unsigned int availableSteps = 0;
    uint64_t nDataFiles = 0;
    while (position < buffer.size())
    {
        const unsigned char recordID =
            helper::ReadValue<unsigned char>(buffer, position, IsLittleEndian);
        position += sizeof(uint64_t); // recordLength

        switch (recordID)
        {
        case IndexRecord::WriterMapRecord: {
            m_AppendWriterCount =
                (uint32_t)helper::ReadValue<uint64_t>(buffer, position, IsLittleEndian);
            m_AppendAggregatorCount =
                (uint32_t)helper::ReadValue<uint64_t>(buffer, position, IsLittleEndian);
            m_AppendSubfileCount =
                (uint32_t)helper::ReadValue<uint64_t>(buffer, position, IsLittleEndian);
            if (m_AppendSubfileCount > nDataFiles)
            {
                nDataFiles = m_AppendSubfileCount;
            }
            // jump over writermap
            position += m_AppendWriterCount * sizeof(uint64_t);
            break;
        }
        case IndexRecord::StepRecord: {
            position += 2 * sizeof(uint64_t); // MetadataPos, MetadataSize
            const uint64_t FlushCount =
                helper::ReadValue<uint64_t>(buffer, position, IsLittleEndian);
            // jump over the metadata positions
            position += sizeof(uint64_t) * m_AppendWriterCount * ((2 * FlushCount) + 1);
            availableSteps++;
            break;
        }
        }
    }

    unsigned int targetStep = 0;

    if (m_Parameters.AppendAfterSteps < 0)
    {
        // -1 means append after last step
        int s = (int)availableSteps + m_Parameters.AppendAfterSteps + 1;
        if (s < 0)
        {
            s = 0;
        }
        targetStep = static_cast<unsigned int>(s);
    }
    else
    {
        targetStep = static_cast<unsigned int>(m_Parameters.AppendAfterSteps);
    }
    if (targetStep > availableSteps)
    {
        targetStep = availableSteps;
    }

    m_AppendDataPos.resize(nDataFiles, 0ULL);

    if (!targetStep)
    {
        // append at 0 is like writing new file
        m_AppendMetadataPos = 0;
        m_AppendMetaMetadataPos = 0;
        m_AppendMetadataIndexPos = 0;
        return 0;
    }

    m_AppendMetadataPos = MaxSizeT; // size of header
    m_AppendMetaMetadataPos = MaxSizeT;
    m_AppendMetadataIndexPos = MaxSizeT;
    std::fill(m_AppendDataPos.begin(), m_AppendDataPos.end(), MaxSizeT);

    if (targetStep == availableSteps)
    {
        // append after existing steps
        return targetStep;
    }

    // append but not at 0 and not after existing steps
    // Read each record now completely to get offsets at step+1
    position = m_IndexHeaderSize;
    unsigned int currentStep = 0;
    std::vector<uint64_t> writerToFileMap;
    // reading one step beyond target to get correct offsets
    while (currentStep <= targetStep && position < buffer.size())
    {
        const unsigned char recordID =
            helper::ReadValue<unsigned char>(buffer, position, IsLittleEndian);
        position += sizeof(uint64_t); // recordLength

        switch (recordID)
        {
        case IndexRecord::WriterMapRecord: {
            m_AppendWriterCount =
                (uint32_t)helper::ReadValue<uint64_t>(buffer, position, IsLittleEndian);
            m_AppendAggregatorCount =
                (uint32_t)helper::ReadValue<uint64_t>(buffer, position, IsLittleEndian);
            m_AppendSubfileCount =
                (uint32_t)helper::ReadValue<uint64_t>(buffer, position, IsLittleEndian);

            // Get the process -> subfile map
            writerToFileMap.clear();
            for (uint64_t i = 0; i < m_AppendWriterCount; i++)
            {
                const uint64_t subfileIdx =
                    helper::ReadValue<uint64_t>(buffer, position, IsLittleEndian);
                writerToFileMap.push_back(subfileIdx);
            }
            break;
        }
        case IndexRecord::StepRecord: {
            m_AppendMetadataIndexPos =
                position - sizeof(unsigned char) - sizeof(uint64_t); // pos of RecordID
            const uint64_t MetadataPos =
                helper::ReadValue<uint64_t>(buffer, position, IsLittleEndian);
            position += sizeof(uint64_t); // MetadataSize
            const uint64_t FlushCount =
                helper::ReadValue<uint64_t>(buffer, position, IsLittleEndian);

            m_AppendMetadataPos = static_cast<size_t>(MetadataPos);

            if (currentStep == targetStep)
            {
                // we need the very first (smallest) write position to each
                // subfile Offsets and sizes,  2*FlushCount + 1 per writer
                for (uint64_t i = 0; i < m_AppendWriterCount; i++)
                {
                    // first flush/write position will do
                    const size_t FirstDataPos = static_cast<size_t>(
                        helper::ReadValue<uint64_t>(buffer, position, IsLittleEndian));
                    position += sizeof(uint64_t) * 2 * FlushCount; // no need to read
                    /* std::cout << "Writer " << i << " subfile " <<
                       writerToFileMap[i]  << "  first data loc:" <<
                       FirstDataPos << std::endl; */
                    if (FirstDataPos < m_AppendDataPos[writerToFileMap[i]])
                    {
                        m_AppendDataPos[writerToFileMap[i]] = FirstDataPos;
                    }
                }
            }
            else
            {
                // jump over all data offsets in this step
                position += sizeof(uint64_t) * m_AppendWriterCount * (1 + 2 * FlushCount);
            }
            currentStep++;
            break;
        }
        }
    }
    return targetStep;
}

void BP5Writer::InitAggregator(const uint64_t DataSize)
{
    // in BP5, aggregation is "always on", but processes may be alone, so
    // m_Aggregator.m_IsActive is always true
    // m_Aggregator.m_Comm.Rank() will always succeed (not abort)
    // m_Aggregator.m_SubFileIndex is always set
    std::string init_str = "InitAgg";

    if (m_Parameters.AsyncWrite)
    {
        init_str += "-async";
    }

    if (m_Parameters.AggregationType == (int)AggregationType::EveryoneWrites)
        init_str += "-ew";
    else if (m_Parameters.AggregationType == (int)AggregationType::EveryoneWritesSerial)
        init_str += "-ews";
    else if (m_Parameters.AggregationType == (int)AggregationType::DataSizeBased)
        init_str += "-dsb";
    else
        init_str += "-tls";

    m_Profiler.AddTimerWatch(init_str);
    m_Profiler.Start(init_str);

    if (m_Parameters.AggregationType == (int)AggregationType::EveryoneWrites ||
        m_Parameters.AggregationType == (int)AggregationType::EveryoneWritesSerial)
    {
        m_Parameters.NumSubFiles = m_Parameters.NumAggregators;
        m_AggregatorEveroneWrites.Init(m_Parameters.NumAggregators, m_Parameters.NumSubFiles,
                                       m_Comm);
        m_IAmDraining = m_AggregatorEveroneWrites.m_IsAggregator;
        m_IAmWritingData = true;
        DataWritingComm = &m_AggregatorEveroneWrites.m_Comm;
        m_Aggregator = static_cast<aggregator::MPIAggregator *>(&m_AggregatorEveroneWrites);
    }
    else if (m_Parameters.AggregationType == (int)AggregationType::DataSizeBased)
    {
        // Close() is a no-op if never initialized
        if (m_Parameters.verbose > 1)
        {
            std::cout << "InitAggregator() - DataSizeBased: Closing and re-opening MPIChain"
                      << std::endl;
        }

        // Partition ranks based on data size

        helper::RankPartition myPart = GetPartitionInfo(DataSize, m_Parameters.NumSubFiles, m_Comm);

        // Close the aggregator and re-initialize with the partitioning details for this rank
        m_AggregatorDataSizeBased.Close();
        m_AggregatorDataSizeBased.InitExplicit(myPart.m_subStreams, myPart.m_subStreamIndex,
                                               myPart.m_aggregatorRank, myPart.m_rankOrder, m_Comm);

        m_IAmDraining = m_AggregatorDataSizeBased.m_IsAggregator;
        m_IAmWritingData = true;
        m_Aggregator = static_cast<aggregator::MPIAggregator *>(&m_AggregatorDataSizeBased);

        if (m_WriterStep > 0)
        {
            m_CommAggregators.Free("freeing aggregators comm for data-size based aggregation");
        }
        else
        {
            // Stuff we only want to do on the first timestep
            m_SubstreamDataPos.resize(myPart.m_subStreams);
        }

        // This comm is for aggregator ranks only, it is used to exchange information about
        // the current data position in each file at the end of each write.
        int color = m_Aggregator->m_Comm.Rank();
        m_CommAggregators =
            m_Comm.Split(color, static_cast<int>(m_Aggregator->m_SubStreamIndex),
                         "(re)creating aggregators comm for data-size based aggregation");
    }
    else
    {
        size_t numNodes = m_AggregatorTwoLevelShm.PreInit(m_Comm);
        (void)numNodes;
        m_AggregatorTwoLevelShm.Init(m_Parameters.NumAggregators, m_Parameters.NumSubFiles, m_Comm);

        /*std::cout << "Rank " << m_RankMPI << " aggr? "
                  << m_AggregatorTwoLevelShm.m_IsAggregator << " master? "
                  << m_AggregatorTwoLevelShm.m_IsMasterAggregator
                  << " aggr size = " << m_AggregatorTwoLevelShm.m_Size
                  << " rank = " << m_AggregatorTwoLevelShm.m_Rank
                  << " subfile = " << m_AggregatorTwoLevelShm.m_SubStreamIndex
                  << " type = " << m_Parameters.AggregationType << std::endl;*/

        m_IAmDraining = m_AggregatorTwoLevelShm.m_IsMasterAggregator;
        m_IAmWritingData = m_AggregatorTwoLevelShm.m_IsAggregator;
        DataWritingComm = &m_AggregatorTwoLevelShm.m_AggregatorChainComm;
        m_Aggregator = static_cast<aggregator::MPIAggregator *>(&m_AggregatorTwoLevelShm);
    }

    m_Profiler.Stop(init_str);

    /* Metadata aggregator for two-level metadata aggregation */
    {
        size_t n = static_cast<size_t>(m_Comm.Size());
        size_t a = (int)floor(sqrt((double)n));
        m_AggregatorMetadata.Init(a, a, m_Comm);
        /* chain of rank 0s form the second level of aggregation */
        int color = m_AggregatorMetadata.m_Comm.Rank();
        m_CommMetadataAggregators =
            m_Comm.Split(color, 0, "creating level 2 chain of aggregators at Open");
    }
}

void BP5Writer::InitMetadataTransports()
{
    if (m_IO.m_TransportsParameters.empty())
    {
        Params defaultTransportParameters;
        defaultTransportParameters["transport"] = "File";
        m_IO.m_TransportsParameters.push_back(defaultTransportParameters);
    }

    // Set up data transport parameters - use different transport if DataFileTransport is specified
    if (!m_Parameters.DataFileTransport.empty())
    {
        // User specified a different transport for data files (e.g., "awssdk" for S3)
        Params dataTransportParams;
        // Set transport type to "file" and library to the specified transport library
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
        // Pass S3 object mode to transport ("multi" or "single")
        if (!m_Parameters.S3ObjectMode.empty())
        {
            dataTransportParams["s3_object_mode"] = m_Parameters.S3ObjectMode;
        }
        if (!m_Parameters.S3DirectUploadThreshold.empty())
        {
            dataTransportParams["direct_upload_threshold"] = m_Parameters.S3DirectUploadThreshold;
        }
        // Tell S3 transport the total subfile count so it can clean up
        // stale objects from prior runs that used more subfiles
        if (m_Parameters.NumSubFiles > 0)
        {
            dataTransportParams["s3_num_subfiles"] = std::to_string(m_Parameters.NumSubFiles);
        }

        m_DataTransportsParameters.push_back(dataTransportParams);
    }
    else
    {
        // Use same transport for data as metadata
        m_DataTransportsParameters = m_IO.m_TransportsParameters;
    }

    if (m_WriteToBB)
    {
        m_BBName = m_Parameters.BurstBufferPath + PathSeparator + m_Name;
    }
    else
    {
        m_BBName = m_Name;
    }
    /* From this point, engine writes to m_BBName, which points to either
        the BB file system if BB is turned on, or to the target file system.
        m_Name always points to the target file system, to which the drainer
        should write if BB is turned on
    */

    /* Create the directories either on target or burst buffer if used */
    if (m_Comm.Rank() == 0)
    {
        m_MetadataFileName = GetBPMetadataFileName(m_Name);
        m_MetaMetadataFileName = GetBPMetaMetadataFileName(m_Name);
        m_MetadataIndexFileName = GetBPMetadataIndexFileName(m_Name);
    }

    transport::MkDirsBarrier(m_Comm, {m_MetadataFileName}, m_IO.m_TransportsParameters,
                             m_Parameters.NodeLocal || m_WriteToBB);

    // Write s3.json sidecar so readers can auto-detect hybrid S3 storage
    if (m_Comm.Rank() == 0 && !m_Parameters.DataFileTransport.empty())
    {
        std::string sidecarPath = m_Name + PathSeparator + "s3.json";
        std::ofstream sf(sidecarPath);
        if (sf.good())
        {
            sf << "{\n";
            sf << "  \"version\": 1,\n";
            sf << "  \"transport\": \"" << m_Parameters.DataFileTransport << "\"";
            if (!m_Parameters.S3Endpoint.empty())
            {
                sf << ",\n  \"endpoint\": \"" << m_Parameters.S3Endpoint << "\"";
            }
            if (!m_Parameters.S3Bucket.empty())
            {
                sf << ",\n  \"bucket\": \"" << m_Parameters.S3Bucket << "\"";
            }
            // The data objects are named after the path this stream was opened
            // with; a reader that opens it by another path needs this one
            sf << ",\n  \"object_path\": \"" << m_Name << "\"";
            sf << "\n}\n";
            sf.close();
        }
    }

    /* Everyone opens its data file. Each aggregation chain opens
       one data file and does so in chain, not everyone at once */
    if (m_Parameters.AsyncOpen)
    {
        for (size_t i = 0; i < m_IO.m_TransportsParameters.size(); ++i)
        {
            m_IO.m_TransportsParameters[i]["asyncopen"] = "true";
        }
        for (size_t i = 0; i < m_DataTransportsParameters.size(); ++i)
        {
            m_DataTransportsParameters[i]["asyncopen"] = "true";
        }
    }
    if (m_Parameters.DirectIO)
    {
        for (size_t i = 0; i < m_IO.m_TransportsParameters.size(); ++i)
        {
            m_IO.m_TransportsParameters[i]["DirectIO"] = "true";
        }
        for (size_t i = 0; i < m_DataTransportsParameters.size(); ++i)
        {
            m_DataTransportsParameters[i]["DirectIO"] = "true";
        }
    }

    if (m_Comm.Rank() == 0)
    {
        if (m_Parameters.verbose > 1)
        {
            std::cout << "Rank " << m_Comm.Rank() << " opening metadata files" << std::endl;
        }
        // force turn off directio to metadata files
        for (size_t i = 0; i < m_IO.m_TransportsParameters.size(); ++i)
        {
            m_IO.m_TransportsParameters[i]["DirectIO"] = "false";
        }
        m_MetaMetadataFile = transport::OpenFile(m_Comm, m_MetaMetadataFileName, m_OpenMode,
                                                 m_IO.m_TransportsParameters[0], true);

        m_MetadataFile = transport::OpenFile(m_Comm, m_MetadataFileName, m_OpenMode,
                                             m_IO.m_TransportsParameters[0], true);

        m_MetadataIndexFile = transport::OpenFile(m_Comm, m_MetadataIndexFileName, m_OpenMode,
                                                  m_IO.m_TransportsParameters[0], true);

        if (m_DrainBB)
        {
            const std::vector<std::string> drainTransportNames =
                transportman::TransportMan::GetFilesBaseNames(m_Name, m_IO.m_TransportsParameters);
            m_DrainMetadataFileNames = GetBPMetadataFileNames(drainTransportNames);
            m_DrainMetadataIndexFileNames = GetBPMetadataIndexFileNames(drainTransportNames);

            for (const auto &name : m_DrainMetadataFileNames)
            {
                m_FileDrainer.AddOperationOpen(name, m_OpenMode);
            }
            for (const auto &name : m_DrainMetadataIndexFileNames)
            {
                m_FileDrainer.AddOperationOpen(name, m_OpenMode);
            }
        }
    }
}

void BP5Writer::InitTransports()
{
    // Cleanup stale files from previous writes (only on first step in Write mode)
    if (m_OpenMode == Mode::Write && m_WriterStep == 0)
    {
        std::vector<std::string> filesToKeep;
        filesToKeep.push_back(GetBPMetadataFileName(m_Name));      // md.0
        filesToKeep.push_back(GetBPMetaMetadataFileName(m_Name));  // mmd.0
        filesToKeep.push_back(GetBPMetadataIndexFileName(m_Name)); // md.idx
        // data.0 through data.(NumAggregators-1)
        for (size_t i = 0; i < m_Aggregator->m_NumAggregators; i++)
        {
            filesToKeep.push_back(GetBPSubStreamName(m_Name, i, true, false));
        }
        if (!m_Parameters.DataFileTransport.empty())
        {
            filesToKeep.push_back(m_Name + PathSeparator + "s3.json");
        }
        helper::CleanupBPDirectory(m_Name, filesToKeep, m_Comm);
    }

    OpenSubfile();

    AggTransportData &aggData = m_AggregatorSpecifics.at(GetCacheKey(m_Aggregator));

    if (m_IAmDraining)
    {
        // Only (master)aggregators will run draining processes
        if (m_DrainBB)
        {
            const std::vector<std::string> drainTransportNames =
                transportman::TransportMan::GetFilesBaseNames(m_Name, m_DataTransportsParameters);
            aggData.m_DrainSubStreamName =
                GetBPSubStreamName(drainTransportNames[0], m_Aggregator->m_SubStreamIndex);
            /* start up BB thread */
            //            m_FileDrainer.SetVerbose(
            //				     m_Parameters.BurstBufferVerbose,
            //				     m_Comm.Rank());
            m_FileDrainer.Start();
        }
    }

    /* Create the directories on burst buffer if used */
    if (m_DrainBB)
    {
        /* Create the directories on target anyway by main thread */
        transport::MkDirsBarrier(m_Comm, {aggData.m_DrainSubStreamName}, m_DataTransportsParameters,
                                 m_Parameters.NodeLocal);
    }

    if (m_IAmDraining)
    {
        if (m_DrainBB)
        {
            m_FileDrainer.AddOperationOpen(aggData.m_DrainSubStreamName, m_OpenMode);
        }
    }

    InitBPBuffer();
}

void BP5Writer::OpenSubfile(bool useComm, bool forceAppend)
{
    std::string cacheKey = GetCacheKey(m_Aggregator);
    auto search = m_AggregatorSpecifics.find(cacheKey);
    bool cacheHit = false;

    if (search != m_AggregatorSpecifics.end())
    {
        if (m_Parameters.verbose > 2)
        {
            std::cout << "Rank " << m_Comm.Rank() << " cache hit for aggregator key " << cacheKey
                      << std::endl;
        }
        cacheHit = true;
    }
    else
    {
        // Didn't have one in the cache, add it now
        if (m_Parameters.verbose > 2)
        {
            std::cout << "Rank " << m_Comm.Rank() << " cache miss for aggregator key " << cacheKey
                      << std::endl;
        }
        m_AggregatorSpecifics.emplace(cacheKey, AggTransportData{});
    }

    AggTransportData &aggData = m_AggregatorSpecifics.at(cacheKey);

    // /path/name.bp.dir/name.bp.rank
    aggData.m_SubStreamName = GetBPSubStreamName(m_Name, m_Aggregator->m_SubStreamIndex);

    helper::Comm openSyncComm;

    if (m_Parameters.AggregationType == (int)AggregationType::DataSizeBased && useComm)
    {
        // Split my writer chain so only ranks that actually need to open a
        // file can do so in an ordered fashion.
        int color = cacheHit == true ? 0 : 1;
        openSyncComm = m_AggregatorDataSizeBased.m_Comm.Split(
            color, m_AggregatorDataSizeBased.m_Comm.Rank(),
            "Synchronize opening files for DataSizeBased aggregation");
        DataWritingComm = &openSyncComm;
    }

    if (m_IAmWritingData)
    {
        if (!cacheHit)
        {
            adios2::Mode mode = m_OpenMode;

            if (m_Parameters.AggregationType == (int)AggregationType::DataSizeBased)
            {
                if (m_WriterStep > 0 || forceAppend)
                {
                    // override the mode to be append if we're opening a file that
                    // was already opened by another rank.
                    mode = Mode::Append;
                }
            }

            if (useComm)
            {
                if (m_Parameters.verbose > 1)
                {
                    std::cout << "Rank " << m_Comm.Rank() << " opening data file with Comm"
                              << std::endl;
                }
                aggData.m_DataSubstream = transport::OpenFileChained(
                    m_Comm, aggData.m_SubStreamName, mode, m_DataTransportsParameters[0], true,
                    *DataWritingComm);
            }
            else
            {
                if (m_Parameters.verbose > 1)
                {
                    std::cout << "Rank " << m_Comm.Rank() << " opening data file no Comm"
                              << std::endl;
                }
                aggData.m_DataSubstream = transport::OpenFile(m_Comm, aggData.m_SubStreamName, mode,
                                                              m_DataTransportsParameters[0], true);
            }
        }
    }

    if (m_Parameters.AggregationType == (int)AggregationType::DataSizeBased && useComm)
    {
        openSyncComm.Free();
    }
}

/*generate the header for the metadata index file*/
void BP5Writer::MakeHeader(std::vector<char> &buffer, size_t &position, const std::string fileType,
                           const bool isActive)
{
    auto lf_CopyVersionChar = [](const std::string version, std::vector<char> &buffer,
                                 size_t &position) {
        helper::CopyToBuffer(buffer, position, version.c_str());
    };

    if (sizeof(BP5IndexTableHeader) != 64)
    {
        std::cerr << "BP5 Index Table Header must be 64 bytes" << std::endl;
        exit(1);
    }

    if (position > 0)
    {
        helper::Throw<std::invalid_argument>(
            "Engine", "BP5Writer", "MakeHeader",
            "BP4Serializer::MakeHeader can only be called for an empty "
            "buffer. This one for " +
                fileType + " already has content of " + std::to_string(position) + " bytes.");
    }

    if (buffer.size() < m_IndexHeaderSize)
    {
        buffer.resize(m_IndexHeaderSize);
    }

    const std::string majorVersion(std::to_string(ADIOS2_VERSION_MAJOR));
    const char minorVersionChar = '0' + ADIOS2_VERSION_MINOR;
    const std::string minorVersion(1, minorVersionChar);
    const std::string patchVersion(std::to_string(ADIOS2_VERSION_PATCH));

    // byte 0-31: Readable tag
    if (position != m_VersionTagPosition)
    {
        helper::Throw<std::runtime_error>(
            "Engine", "BP5Writer", "MakeHeader",
            "ADIOS Coding ERROR in BP4Serializer::MakeHeader. Version Tag "
            "position mismatch");
    }
    std::string versionLongTag("ADIOS-BP v" + majorVersion + "." + minorVersion + "." +
                               patchVersion + " ");
    size_t maxTypeLen = m_VersionTagLength - versionLongTag.size();
    const std::string fileTypeStr = fileType.substr(0, maxTypeLen);
    versionLongTag += fileTypeStr;
    const size_t versionLongTagSize = versionLongTag.size();
    if (versionLongTagSize < m_VersionTagLength)
    {
        helper::CopyToBuffer(buffer, position, versionLongTag.c_str(), versionLongTagSize);
        position += m_VersionTagLength - versionLongTagSize;
    }
    else if (versionLongTagSize > m_VersionTagLength)
    {
        helper::CopyToBuffer(buffer, position, versionLongTag.c_str(), m_VersionTagLength);
    }
    else
    {
        helper::CopyToBuffer(buffer, position, versionLongTag.c_str(), m_VersionTagLength);
    }

    // byte 32-35: MAJOR MINOR PATCH Unused

    lf_CopyVersionChar(majorVersion, buffer, position);
    lf_CopyVersionChar(minorVersion, buffer, position);
    lf_CopyVersionChar(patchVersion, buffer, position);
    position = m_EndianFlagPosition;

    // byte 36: endianness
    if (position != m_EndianFlagPosition)
    {
        helper::Throw<std::runtime_error>(
            "Engine", "BP5Writer", "MakeHeader",
            "ADIOS Coding ERROR in BP5Writer::MakeHeader. Endian Flag "
            "position mismatch");
    }
    const uint8_t endianness = helper::IsLittleEndian() ? 0 : 1;
    helper::CopyToBuffer(buffer, position, &endianness);

    // byte 37: BP Version 5
    if (position != m_BPVersionPosition)
    {
        helper::Throw<std::runtime_error>("Engine", "BP5Writer", "MakeHeader",
                                          "ADIOS Coding ERROR in BP5Writer::MakeHeader. BP Version "
                                          "position mismatch");
    }
    const uint8_t version = 5;
    helper::CopyToBuffer(buffer, position, &version);

    // byte 38: BP Minor version 1
    if (position != m_BPMinorVersionPosition)
    {
        helper::Throw<std::runtime_error>(
            "Engine", "BP5Writer", "MakeHeader",
            "ADIOS Coding ERROR in BP5Writer::MakeHeader. BP Minor version "
            "position mismatch");
    }
    const uint8_t minorversion = m_BP5MinorVersion;
    helper::CopyToBuffer(buffer, position, &minorversion);

    // byte 39: Active flag (used in Index Table only)
    if (position != m_ActiveFlagPosition)
    {
        helper::Throw<std::runtime_error>(
            "Engine", "BP5Writer", "MakeHeader",
            "ADIOS Coding ERROR in BP5Writer::MakeHeader. Active Flag "
            "position mismatch");
    }
    const uint8_t activeFlag = (isActive ? 1 : 0);
    helper::CopyToBuffer(buffer, position, &activeFlag);

    // byte 40 columnMajor
    // write if data is column major in metadata and data
    const uint8_t columnMajor = (m_IO.m_ArrayOrder == ArrayOrdering::ColumnMajor) ? 'y' : 'n';
    helper::CopyToBuffer(buffer, position, &columnMajor);

    helper::CopyToBuffer(buffer, position, &m_Parameters.FlattenSteps);

    // byte 42-45: random per-file id (written once here, preserved across append)
    if (position != m_FileUUIDPosition)
    {
        helper::Throw<std::runtime_error>("Engine", "BP5Writer", "MakeHeader",
                                          "ADIOS Coding ERROR in BP5Writer::MakeHeader. File UUID "
                                          "position mismatch");
    }
    std::random_device rd;
    uint32_t fileUUID = static_cast<uint32_t>(rd());
    while (fileUUID == 0) // 0 is the "none" sentinel
    {
        fileUUID = static_cast<uint32_t>(rd());
    }
    helper::CopyToBuffer(buffer, position, &fileUUID);

    // remainder  unused
    position = m_IndexHeaderSize;
    // absolutePosition = position;
}

void BP5Writer::UpdateActiveFlag(const bool active)
{
    const char activeChar = (active ? '\1' : '\0');
    m_MetadataIndexFile->Write(&activeChar, 1, m_ActiveFlagPosition);
    m_MetadataIndexFile->Flush();
    m_MetadataIndexFile->SeekToEnd();
    if (m_DrainBB)
    {
        for (size_t i = 0; i < m_DrainMetadataIndexFileNames.size(); ++i)
        {
            m_FileDrainer.AddOperationWriteAt(m_DrainMetadataIndexFileNames[i],
                                              m_ActiveFlagPosition, 1, &activeChar);
            m_FileDrainer.AddOperationSeekEnd(m_DrainMetadataIndexFileNames[i]);
        }
    }
}

void BP5Writer::InitBPBuffer()
{
    AggTransportData &aggData = m_AggregatorSpecifics.at(GetCacheKey(m_Aggregator));

    if (m_OpenMode == Mode::Append && !m_WriterStep)
    {
        format::BufferSTL preMetadataIndex;
        size_t preMetadataIndexFileSize;

        if (m_Comm.Rank() == 0)
        {
            preMetadataIndexFileSize = m_MetadataIndexFile->GetSize();
            preMetadataIndex.m_Buffer.resize(preMetadataIndexFileSize);
            preMetadataIndex.m_Buffer.assign(preMetadataIndex.m_Buffer.size(), '\0');
            preMetadataIndex.m_Position = 0;
            m_MetadataIndexFile->Read(preMetadataIndex.m_Buffer.data(), preMetadataIndexFileSize);
        }
        m_Comm.BroadcastVector(preMetadataIndex.m_Buffer);
        m_WriterStep = CountStepsInMetadataIndex(preMetadataIndex);

        // truncate and seek
        if (m_Aggregator->m_IsAggregator)
        {
            const size_t off = m_AppendDataPos[m_Aggregator->m_SubStreamIndex];
            if (off < MaxSizeT)
            {
                aggData.m_DataSubstream->Truncate(off);
                // Seek is needed since truncate does not seek.
                // Seek instead of SeekToEnd in case a transport
                // does not support actual truncate.
                aggData.m_DataSubstream->Seek(off);
                m_DataPos = off;
            }
            else
            {
                m_DataPos = aggData.m_DataSubstream->GetSize();
            }
        }

        if (m_Comm.Rank() == 0)
        {
            // Truncate existing metadata file
            if (m_AppendMetadataPos < MaxSizeT)
            {
                m_MetaDataPos = m_AppendMetadataPos;
                m_MetadataFile->Truncate(m_MetaDataPos);
                m_MetadataFile->Seek(m_MetaDataPos);
            }
            else
            {
                m_MetaDataPos = m_MetadataFile->GetSize();
                m_MetadataFile->SeekToEnd();
            }

            // Truncate existing meta-meta file
            if (m_AppendMetaMetadataPos < MaxSizeT)
            {
                m_MetaMetadataFile->Truncate(m_AppendMetaMetadataPos);
                m_MetaMetadataFile->Seek(m_AppendMetaMetadataPos);
            }
            else
            {
                m_MetadataIndexFile->SeekToEnd();
            }

            // Set the flag in the header of metadata index table to 1 again
            // to indicate a new run begins
            UpdateActiveFlag(true);

            // Truncate existing index file
            if (m_AppendMetadataIndexPos < MaxSizeT)
            {
                m_MetadataIndexFile->Truncate(m_AppendMetadataIndexPos);
                m_MetadataIndexFile->Seek(m_AppendMetadataIndexPos);
            }
            else
            {
                m_MetadataIndexFile->SeekToEnd();
            }
        }
        m_AppendDataPos.clear();
    }

    if (!m_WriterStep)
    {
        /* This is a new file or append at 0
         * Make headers in data buffer and metadata buffer (but do not write
         * them yet so that Open() can stay free of writing to disk)
         */
        if (m_Comm.Rank() == 0)
        {
            m_MetadataIndexFile->SeekToBegin();
            m_MetadataFile->SeekToBegin();
            m_MetaMetadataFile->SeekToBegin();
        }
        // last attempt to clean up datafile if called with append mode,
        // data existed but index was missing
        if (m_Aggregator->m_IsAggregator)
        {
            aggData.m_DataSubstream->Seek(0);
        }
    }

    if (m_Comm.Rank() == 0)
    {
        m_WriterDataPos.resize(m_Comm.Size());
    }
}

void BP5Writer::EnterComputationBlock() noexcept
{
    if (m_Parameters.AsyncWrite && !m_BetweenStepPairs)
    {
        m_ComputationBlockStart = Now();
        {
            m_AsyncWriteLock.lock();
            m_InComputationBlock = true;
            m_AsyncWriteLock.unlock();
        }
    }
}

void BP5Writer::ExitComputationBlock() noexcept
{
    if (m_Parameters.AsyncWrite && m_InComputationBlock)
    {
        double t = Seconds(Now() - m_ComputationBlockStart).count();
        {
            m_AsyncWriteLock.lock();
            if (t > 0.1) // only register long enough intervals
            {
                m_ComputationBlockTimes.emplace_back(m_ComputationBlockID, t);
                m_ComputationBlocksLength += t;
            }
            m_InComputationBlock = false;
            ++m_ComputationBlockID;
            m_AsyncWriteLock.unlock();
        }
    }
}

void BP5Writer::FlushData(const bool isFinal)
{
    BufferV *DataBuf;
    if (m_Parameters.BufferVType == (int)BufferVType::MallocVType)
    {
        DataBuf = m_BP5Serializer.ReinitStepData(
            new MallocV("BP5Writer", false, m_BP5Serializer.m_BufferAlign,
                        m_BP5Serializer.m_BufferBlockSize, m_Parameters.InitialBufferSize,
                        m_Parameters.GrowthFactor),
            m_Parameters.AsyncWrite || m_Parameters.DirectIO);
    }
    else
    {
        DataBuf = m_BP5Serializer.ReinitStepData(
            new ChunkV("BP5Writer", false, m_BP5Serializer.m_BufferAlign,
                       m_BP5Serializer.m_BufferBlockSize, m_Parameters.BufferChunkSize),
            m_Parameters.AsyncWrite || m_Parameters.DirectIO);
    }

    auto databufsize = DataBuf->Size();
    WriteData(DataBuf);
    /* DataBuf is deleted in WriteData() */
    DataBuf = nullptr;

    m_ThisTimestepDataSize += databufsize;

    if (!isFinal)
    {
        uint64_t tmp[2];
        // aggregate start pos and data size to rank 0
        tmp[0] = m_StartDataPos;
        tmp[1] = databufsize;

        std::vector<uint64_t> RecvBuffer;
        if (m_Comm.Rank() == 0)
        {
            RecvBuffer.resize(m_Comm.Size() * 2);
        }
        m_Comm.GatherArrays(tmp, 2, RecvBuffer.data(), 0);
        if (m_Comm.Rank() == 0)
        {
            FlushPosSizeInfo.push_back(RecvBuffer);
        }
    }
}

void BP5Writer::Flush(const int transportIndex) {}

void BP5Writer::PerformDataWrite()
{
    profiling::ProfilerGuard g(m_Profiler, "PDW");
    m_MultiBlockWrite = true;
    FlushData(false);
}

void BP5Writer::DestructorClose(bool Verbose) noexcept
{
    if (Verbose)
    {
        std::cerr << "BP5 Writer \"" << m_Name << "\" Destroyed without a prior Close()."
                  << std::endl;
        std::cerr << "This may result in corrupt output." << std::endl;
    }
    // close metadata index file
    if (m_Comm.Rank() == 0)
        UpdateActiveFlag(false);
    m_IsOpen = false;
}

BP5Writer::~BP5Writer()
{
    if (m_IsOpen)
    {
        DestructorClose(m_FailVerbose);
    }
    m_IsOpen = false;
}

void BP5Writer::DoClose(const int transportIndex)
{

    {
        profiling::ProfilerGuard g(m_Profiler, "DC");

        PERFSTUBS_SCOPED_TIMER("BP5Writer::Close");

        if ((m_WriterStep == 0) && !m_BetweenStepPairs)
        {
            /* never did begin step, do one now */
            BeginStep(StepMode::Update);
        }
        if (m_BetweenStepPairs)
        {
            EndStep();
        }

        TimePoint wait_start = Now();
        Seconds wait(0.0);
        if (m_WriteFuture.valid())
        {
            profiling::ProfilerGuard g(m_Profiler, "DC_WaitOnAsync1");
            m_AsyncWriteLock.lock();
            m_flagRush = true;
            m_AsyncWriteLock.unlock();
            (void)m_WriteFuture.get();
            wait += Now() - wait_start;
        }

        // However many AggTransportData we created, we need to close them all.
        // transportIndex is ignored: per-engine multi-transport is no longer
        // supported (see Init's check), so we always close every substream.
        (void)transportIndex;
        for (auto &aggPair : m_AggregatorSpecifics)
        {
            if (aggPair.second.m_DataSubstream)
            {
                aggPair.second.m_DataSubstream->Close();
            }
        }

        // Delete files from temporary storage if draining was on

        if (m_Comm.Rank() == 0)
        {
            // close metadata file
            m_MetadataFile->Close();

            // close metametadata file
            m_MetaMetadataFile->Close();
        }

        if (m_Parameters.AsyncWrite)
        {
            // wait until all process' writing thread completes
            profiling::ProfilerGuard g(m_Profiler, "DC_WaitOnAsync2");
            wait_start = Now();
            m_Comm.Barrier();
            AsyncWriteDataCleanup();
            wait += Now() - wait_start;
            if (m_Comm.Rank() == 0 && m_Parameters.verbose > 0)
            {
                std::cout << "Close waited " << wait.count() << " seconds on async threads"
                          << std::endl;
            }
        }

        if (m_Comm.Rank() == 0)
        {
            if (m_Parameters.AsyncWrite)
            {
                WriteMetadataFileIndex(m_LatestMetaDataPos, m_LatestMetaDataSize);
            }
            // close metadata index file
            UpdateActiveFlag(false);
            m_MetadataIndexFile->Close();
        }
    }
    FlushProfiler();

    // Release transports now, rather than waiting for engine destruction.
    // This ensures transports using external resources (like AWS SDK) are
    // cleaned up while those resources are still available.
    for (auto &aggPair : m_AggregatorSpecifics)
    {
        aggPair.second.m_DataSubstream.reset();
    }
    m_MetadataFile.reset();
    m_MetaMetadataFile.reset();
    m_MetadataIndexFile.reset();
}

void BP5Writer::FlushProfiler()
{
    std::vector<std::string> transportTypes;
    std::vector<std::string> transportNames;
    std::vector<adios2::profiling::IOChrono *> transportProfilers;

    for (auto &specs : m_AggregatorSpecifics)
    {
        if (specs.second.m_DataSubstream)
        {
            auto &t = specs.second.m_DataSubstream;
            transportTypes.push_back(t->m_Type);
            transportNames.push_back(t->m_Name);
            transportProfilers.push_back(&t->m_Profiler);
        }
    }

    // find first File type output, where we can write the profile
    int fileTransportIdx = -1;
    for (size_t i = 0; i < transportTypes.size(); ++i)
    {
        if (transportTypes[i].compare(0, 4, "File") == 0)
        {
            fileTransportIdx = static_cast<int>(i);
        }
    }

    if (m_RankMPI == 0)
    {
        transportTypes.push_back(m_MetadataFile->m_Type + "_" + m_MetadataFile->m_Library);
        transportNames.push_back(std::filesystem::path(m_MetadataFile->m_Name).filename().string());
        transportProfilers.push_back(&m_MetadataFile->m_Profiler);
    }

    // m_Profiler.WriteOut(transportTypes, transportProfilers);

    const std::string lineJSON(
        m_Profiler.GetRankProfilingJSON(transportTypes, transportNames, transportProfilers) +
        ",\n");

    const std::vector<char> profilingJSON(m_Profiler.AggregateProfilingJSON(lineJSON));

    if (m_RankMPI == 0)
    {
        // std::cout << "write profiling file!" << std::endl;
        std::string profileFileName;
        if (m_DrainBB)
        {
            // auto bpTargetNames =
            // m_BP4Serializer.GetBPBaseNames({m_Name});
            std::vector<std::string> bpTargetNames = {m_Name};
            if (fileTransportIdx > -1)
            {
                profileFileName = bpTargetNames[0] + "/profiling.json";
            }
            else
            {
                profileFileName = bpTargetNames[0] + "_profiling.json";
            }
            m_FileDrainer.AddOperationWrite(profileFileName, profilingJSON.size(),
                                            profilingJSON.data());
        }
        else
        {
            transport::FileFStream profilingJSONStream(m_Comm);
            // auto bpBaseNames =
            // m_BP4Serializer.GetBPBaseNames({m_BBName});
            std::vector<std::string> bpBaseNames = {m_Name};
            if (fileTransportIdx > -1)
            {
                profileFileName = bpBaseNames[0] + "/profiling.json";
            }
            else
            {
                profileFileName = bpBaseNames[0] + "_profiling.json";
            }
            profilingJSONStream.Open(profileFileName, Mode::Write);
            profilingJSONStream.Write(profilingJSON.data(), profilingJSON.size());
            profilingJSONStream.Close();
        }
    }
}

size_t BP5Writer::DebugGetDataBufferSize() const
{
    return m_BP5Serializer.DebugGetDataBufferSize();
}

void BP5Writer::PutCommon(VariableBase &variable, const void *values, bool sync)
{
    if (!m_BetweenStepPairs)
    {
        BeginStep(StepMode::Update);
    }

    // if the user buffer is allocated on the GPU always use sync mode
    auto memSpace = variable.GetMemorySpace(values);
    if (memSpace != MemorySpace::Host)
        sync = true;

    size_t *Shape = NULL;
    size_t *Start = NULL;
    size_t *Count = NULL;
    size_t DimCount = variable.m_Count.size();

    if (variable.m_ShapeID == ShapeID::GlobalArray)
    {
        Shape = variable.m_Shape.data();
        Count = variable.m_Count.data();
        Start = variable.m_Start.data();
    }
    else if (variable.m_ShapeID == ShapeID::LocalArray)
    {
        Count = variable.m_Count.data();
    }
    else if (variable.m_ShapeID == ShapeID::JoinedArray)
    {
        Count = variable.m_Count.data();
        Shape = variable.m_Shape.data();
    }

    size_t ObjSize;
    if (variable.m_Type == DataType::Struct)
    {
        ObjSize = variable.m_ElementSize;
    }
    else
    {
        ObjSize = helper::GetDataTypeSize(variable.m_Type);
    }

    if (!sync)
    {
        /* If arrays is small, force copying to internal buffer to aggregate
         * small writes */
        size_t n = helper::GetTotalSize(variable.m_Count) * ObjSize;
        if (n < m_Parameters.MinDeferredSize)
        {
            sync = true;
        }
    }

    if (!variable.m_MemoryCount.empty())
    {
        const bool sourceRowMajor = (m_IO.m_ArrayOrder == ArrayOrdering::RowMajor);
        helper::DimsArray MemoryStart(variable.m_MemoryStart);
        helper::DimsArray MemoryCount(variable.m_MemoryCount);
        helper::DimsArray varCount(variable.m_Count);

        int DimCount = (int)variable.m_Count.size();
        helper::DimsArray ZeroDims(DimCount, (size_t)0);

        if (!sourceRowMajor)
        {
            std::reverse(MemoryStart.begin(), MemoryStart.end());
            std::reverse(MemoryCount.begin(), MemoryCount.end());
            std::reverse(varCount.begin(), varCount.end());
        }

        if (!variable.m_Operations.empty())
        {
            // Compression needs contiguous data upfront, so copy the
            // selected sub-region into a temp buffer first, then let
            // Marshal compress from it via the normal data path.
            size_t n = helper::GetTotalSize(variable.m_Count) * ObjSize;
            std::vector<char> tmpBuf(n);

            helper::NdCopy((const char *)values, helper::CoreDims(ZeroDims), MemoryCount,
                           sourceRowMajor, false, tmpBuf.data(), MemoryStart, varCount,
                           sourceRowMajor, false, (int)ObjSize, helper::CoreDims(),
                           helper::CoreDims(), helper::CoreDims(), helper::CoreDims(),
                           false /* safemode */, memSpace, /* duringWrite */ true);
            m_BP5Serializer.Marshal((void *)&variable, variable.m_Name.c_str(), variable.m_Type,
                                    variable.m_ElementSize, DimCount, Shape, Count, Start,
                                    tmpBuf.data(), sync, nullptr);
        }
        else
        {
            // No compression: allocate space in the output buffer via span,
            // then NdCopy directly into it (avoids an extra copy).
            format::BufferV::BufferPos bp5span(0, 0, 0);
            m_BP5Serializer.Marshal((void *)&variable, variable.m_Name.c_str(), variable.m_Type,
                                    variable.m_ElementSize, DimCount, Shape, Count, Start, nullptr,
                                    false, &bp5span);
            void *ptr = m_BP5Serializer.GetPtr(bp5span.bufferIdx, bp5span.posInBuffer);

            helper::NdCopy((const char *)values, helper::CoreDims(ZeroDims), MemoryCount,
                           sourceRowMajor, false, (char *)ptr, MemoryStart, varCount,
                           sourceRowMajor, false, (int)ObjSize, helper::CoreDims(),
                           helper::CoreDims(), helper::CoreDims(), helper::CoreDims(),
                           false /* safemode */, memSpace, /* duringWrite */ true);
        }
    }
    else
    {
        if (variable.m_Type == DataType::String)
        {
            std::string &source = *(std::string *)values;
            void *p = &(source[0]);
            m_BP5Serializer.Marshal((void *)&variable, variable.m_Name.c_str(), variable.m_Type,
                                    variable.m_ElementSize, DimCount, Shape, Count, Start, &p, sync,
                                    nullptr);
        }
        else
            m_BP5Serializer.Marshal((void *)&variable, variable.m_Name.c_str(), variable.m_Type,
                                    variable.m_ElementSize, DimCount, Shape, Count, Start, values,
                                    sync, nullptr);
    }
}

#define declare_type(T)                                                                            \
    void BP5Writer::DoPut(Variable<T> &variable, typename Variable<T>::Span &span,                 \
                          const bool initialize, const T &value)                                   \
    {                                                                                              \
        PERFSTUBS_SCOPED_TIMER("BP5Writer::Put");                                                  \
        PutCommonSpan(variable, span, initialize, value);                                          \
    }                                                                                              \
    size_t BP5Writer::PutCount(Variable<T> &variable)                                              \
    {                                                                                              \
        return m_BP5Serializer.PutCount((void *)&variable);                                        \
    }

ADIOS2_FOREACH_PRIMITIVE_STDTYPE_1ARG(declare_type)
#undef declare_type

#define declare_type(T)                                                                            \
    void BP5Writer::DoPutSync(Variable<T> &variable, const T *data)                                \
    {                                                                                              \
        PutCommon(variable, data, true);                                                           \
    }                                                                                              \
    void BP5Writer::DoPutDeferred(Variable<T> &variable, const T *data)                            \
    {                                                                                              \
        PutCommon(variable, data, false);                                                          \
    }

ADIOS2_FOREACH_STDTYPE_1ARG(declare_type)
#undef declare_type

#define declare_type(T, L)                                                                         \
    T *BP5Writer::DoBufferData_##L(const int bufferIdx, const size_t payloadPosition,              \
                                   const size_t bufferID) noexcept                                 \
    {                                                                                              \
        return reinterpret_cast<T *>(m_BP5Serializer.GetPtr(bufferIdx, payloadPosition));          \
    }

ADIOS2_FOREACH_PRIMITVE_STDTYPE_2ARGS(declare_type)
#undef declare_type

void BP5Writer::DoPutStructSync(VariableStruct &variable, const void *data)
{
    PutCommon(variable, data, true);
}

void BP5Writer::DoPutStructDeferred(VariableStruct &variable, const void *data)
{
    PutCommon(variable, data, false);
}

} // end namespace engine
} // end namespace core
} // end namespace adios2
