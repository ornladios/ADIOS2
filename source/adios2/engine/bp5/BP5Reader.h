/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ADIOS2_ENGINE_BP5_BP5READER_H_
#define ADIOS2_ENGINE_BP5_BP5READER_H_

#include "adios2/common/ADIOSConfig.h"
#include "adios2/core/ADIOS.h"
#include "adios2/core/CoreTypes.h"
#include "adios2/core/Engine.h"
#include "adios2/engine/bp5/BP5Engine.h"
#include "adios2/helper/adiosComm.h"
#include "adios2/helper/adiosRangeFilter.h"
#include "adios2/helper/adiosString.h"
#include "adios2/toolkit/filepool/FilePool.h"
#include "adios2/toolkit/format/bp5/BP5Deserializer.h"
#include "adios2/toolkit/format/buffer/heap/BufferMalloc.h"
#include "adios2/toolkit/kvcache/KVCacheCommon.h"
#include "adios2/toolkit/remote/Remote.h"

#include <chrono>
#include <map>
#include <mutex>
#include <vector>

namespace adios2
{
namespace core
{
namespace engine
{

class BP5Reader : public BP5Engine, public Engine
{

public:
    /**
     * Unique constructor
     * @param io
     * @param name
     * @param openMode only read
     * @param comm
     */
    BP5Reader(IO &io, const std::string &name, const Mode mode, helper::Comm comm);

    BP5Reader(IO &io, const std::string &name, const Mode mode, helper::Comm comm, const char *md,
              const size_t mdsize);

    ~BP5Reader();

    void GetMetadata(char **md, size_t *size) final;
    StepStatus BeginStep(StepMode mode = StepMode::Read, const float timeoutSeconds = -1.0) final;

    size_t CurrentStep() const final;

    void EndStep() final;

    void PerformGets() final;

    // Context-bearing thread-safe Get pipeline; local data path only.
    std::unique_ptr<core::GetContext> NewGetContext() final;
    void PerformGets(core::GetContext &ctx) final;
    void DoGetContextDeferred(core::GetContext &ctx, VariableBase &variable, void *data,
                              const Selection &selection) final;

    MinVarInfo *MinBlocksInfo(const VariableBase &, const size_t Step) const;
    MinVarInfo *MinBlocksInfo(const VariableBase &, const size_t Step, const size_t WriterID,
                              const size_t BlockID) const;
    bool VarShape(const VariableBase &Var, const size_t Step, Dims &Shape) const;
    bool VariableMinMax(const VariableBase &, const size_t Step, MinMaxStruct &MinMax);
    std::string VariableExprStr(const VariableBase &Var);
    void SetFlattenMode(bool flatten) { m_FlattenSteps = flatten; };

    /** Per-file id from the index header; 0 if the file carries none. */
    uint32_t FileUUID() const { return m_FileUUID; }

private:
    format::BP5Deserializer *m_BP5Deserializer = nullptr;
    /* How many bytes of metadata have we already read in? */
    size_t m_MDFileAlreadyReadSize = 0;
    /* How many bytes of metadata have we already processed?
     * It is <= m_MDFileAlreadyReadSize, at = we need to read more */
    size_t m_MDFileProcessedSize = 0;
    /* The file position of the first byte that is currently
     * residing in memory. Needed for skewing positions when
     * processing metadata index.
     */
    size_t m_MDFileAbsolutePos = 0;
    /* m_MDFileAbsolutePos <= m_MDFileProcessedSize <= m_MDFileAlreadyReadSize
     */

    /* pool of open transports for data file(s) - may use S3 if DataFileTransport is set */
    std::shared_ptr<FilePool> m_DataFiles;
    /* The path that the data files are named after: the stream's, or with
     * DataFileTransport, S3ObjectPath (from the parameter or s3.json), the
     * path the writer opened */
    std::string m_DataFilesName;
    /* pool of open transports for metadata file(s) - always local */
    std::shared_ptr<FilePool> m_MetadataFiles;

    std::unique_ptr<PoolableFile> m_MDIndexFile;
    std::unique_ptr<PoolableFile> m_MDFile;
    std::unique_ptr<PoolableFile> m_MetaMetadataFile;

    // Cached at first transport open; gates NewGetContext.
    bool m_HasReentrantReadTransport = false;

    /* How many bytes of metadata index have we already read in? */
    size_t m_MDIndexFileAlreadyReadSize = 0;

    /* How many bytes of meta-metadata have we already read in? */
    size_t m_MetaMetaDataFileAlreadyReadSize = 0;
    /* How many bytes of meta-metadata have we already processed? */
    size_t m_MetaMetaDataFileAlreadyProcessedSize = 0;

    /* Remote dataset information */
    bool m_dataIsRemote = false;
    std::shared_ptr<Remote> m_Remote;
    RemoteSetup m_RemoteSetup;
    std::string m_RemoteName; // path on remote location

    bool m_WriterIsActive = true;
    adios2::profiling::JSONProfiler m_JSONProfiler;

    /* KVCache for remote data */
    kvcache::KVCacheCommon m_KVCache;
    std::unordered_map<std::string, MinVarInfo *> MinBlocksInfoMap;

    /* Fingerprint to verify local validity against remote data */
    std::string m_Fingerprint = "";

    /** used for per-step reads, TODO: to be moved to BP5Deserializer */
    size_t m_CurrentStep = 0;
    size_t m_StepsCount = 0;
    size_t m_AbsStepsInFile = 0;    // all steps parsed including unselected
    uint64_t m_LastMapStep = 0;     // remember last step that had writer map
    uint64_t m_LastWriterCount = 0; // remember writer count in that step
    bool m_FirstStep = true;

    /** used to filter steps */
    helper::RangeFilter m_SelectedSteps;

    // offset/size pairs to read sections of metadata from file in InitBuffer
    std::vector<std::pair<uint64_t, uint64_t>> m_FilteredMetadataInfo;

    Minifooter m_Minifooter;

    std::once_flag m_InitialWriterActiveCheckFlag;
    std::mutex m_ProfilerMutex;
    bool m_ReadMetadataFromFile = true;

    void Init();
    void InitParameters();
    void InitTransports();
    void ProcessMetadataFromMemory(const char *md);

    /* Sleep up to pollSeconds time if we have not reached timeoutInstant.
     * Return true if slept
     * return false if sleep was not needed because it was overtime
     */
    bool SleepOrQuit(const TimePoint &timeoutInstant, const Seconds &pollSeconds);
    /** Open one category of files within timeout.
     * @return: 0 = OK, 1 = timeout, 2 = error
     * lasterrmsg contains the error message in case of error
     */
    size_t OpenWithTimeout(std::unique_ptr<PoolableFile> &file, const std::string &fileName,
                           const TimePoint &timeoutInstant, const Seconds &pollSeconds,
                           std::string &lasterrmsg /*INOUT*/,
                           std::shared_ptr<FilePool> filePool = nullptr);

    /** Open files within timeout.
     * @return True if files are opened, False in case of timeout
     */
    void OpenFiles(TimePoint &timeoutInstant, const Seconds &pollSeconds,
                   const Seconds &timeoutSeconds);

    /** Read in metadata if exist (throwing away old).
     *  It reads and parses metadata-index, and reads metadata into memory.
     *  In streaming mode, only a limited size of metadata is read in.
     *  Changes in m_StepsCount before and after calling can be used to
     *  track if new steps (after filtering with SelectSteps) are read in
     *  and are ready to be processed.
     */
    void UpdateBuffer(const TimePoint &timeoutInstant, const Seconds &pollSeconds,
                      const Seconds &timeoutSeconds);

    bool ReadActiveFlag(std::vector<char> &buffer);

    /* Parse metadata.
     *
     * Return the size of metadataindex where parsing stopped. In streaming mode
     * parsing is limited to read only a certain size of metadata at once.
     *
     * As a side effect, the following variables are filled out:
     *   m_MetadataIndexTable
     *   m_WriterMapIndex
     *   m_FilteredMetadataInfo
     */
    size_t ParseMetadataIndex(format::BufferSTL &bufferSTL, const size_t absoluteStartPos,
                              const bool hasHeader, const size_t mdFileSize = adios2::MaxSizeT);

    /** Process the new metadata coming in (in UpdateBuffer)
     *  @param newIdxSize: the size of the new content from Index Table
     */
    void ProcessMetadataForNewSteps(const size_t newIdxSize);

    /** Check the active status of the writer.
     *  @return true if writer is still active.
     *  It sets m_WriterIsActive.
     */
    bool CheckWriterActive();

    /** set FailOnEOF on all read transports once the writer is known
     * inactive; idempotent */
    void ApplyFailOnEOFPolicy();
    bool m_FailOnEOFApplied = false;

    /** ParseMetadataIndex stopped before index records whose metadata extents
     * exceed md.0's actual size (truncated or not yet flushed) */
    bool m_MDTrimmedSteps = false;

    /** warned once that attributes are unreadable (format lost to truncation) */
    bool m_AttrFormatWarned = false;

    /** Check for a step that is already in memory but haven't
     * been processed yet.
     *  @return true: if new step has been found and processed, false otherwise
     *  Used by CheckForNewSteps() to get the next step from memory if there is
     * one.
     */
    bool ProcessNextStepInMemory();

    /** Check for new steps withing timeout and only if writer is active.
     *  @return the status flag
     *  Used by BeginStep() to get new steps from file when it reaches the
     *  end of steps in memory.
     */
    StepStatus CheckForNewSteps(Seconds timeoutSeconds);

    /** Notify the engine when InquireVariable is called when the IO is empty.
     * Called from IO.tcc
     */
    void NotifyEngineNoVarsQuery();

#define declare_type(T)                                                                            \
    void DoGetSync(Variable<T> &, T *) final;                                                      \
    void DoGetDeferred(Variable<T> &, T *) final;                                                  \
    void DoGetSync(Variable<T> &, T *, const Selection &) final;                                   \
    void DoGetDeferred(Variable<T> &, T *, const Selection &) final;
    ADIOS2_FOREACH_STDTYPE_1ARG(declare_type)
#undef declare_type

    void DoClose(const int transportIndex = -1) final;

    void FlushProfiler();

    /** In Mode::Read, Get() is only valid between BeginStep() and EndStep() */
    void CheckGetInStep(const VariableBase &variable) const;

    void GetSyncCommon(VariableBase &variable, void *data);

    void GetDeferredCommon(VariableBase &variable, void *data);

    void GetSyncCommon(VariableBase &variable, void *data, const Selection &selection);

    void GetDeferredCommon(VariableBase &variable, void *data, const Selection &selection);

    void DoGetStructSync(VariableStruct &, void *);
    void DoGetStructDeferred(VariableStruct &, void *);

    template <class T>
    void ReadVariableBlocks(Variable<T> &variable);

    size_t DoSteps() const final;

    void DoGetAbsoluteSteps(const VariableBase &variable, std::vector<size_t> &keys) const final;

    uint32_t m_WriterColumnMajor = 0;
    bool m_ReaderIsRowMajor = true;
    bool m_WriterIsRowMajor = true;
    bool m_FlattenSteps = false; // set to true of writer requested all steps be flattened into 1

    uint32_t m_FileUUID = 0; // per-file id from the index header; 0 means none

    format::BufferSTL m_MetadataIndex;
    format::BufferSTL m_MetaMetadata;
    format::BufferMalloc m_Metadata;

    void InstallMetaMetaData(format::BufferSTL MetaMetadata);
    /** false = the step references formats a truncated mmd.0 no longer
     * describes (random access only; streaming throws instead) */
    bool InstallMetadataForTimestep(size_t Step);
    bool ParallelInstallMetadataForTimestep(size_t Step);
    bool StepMetadataFormatsKnown(size_t Step);
    double ReadData(PoolableFile *DataFile, const size_t WriterRank, const size_t Timestep,
                    const uint64_t StartOffset, const size_t Length, char *Destination);

    struct WriterMapStruct
    {
        uint32_t WriterCount = 0;
        uint32_t AggregatorCount = 0;
        uint32_t SubfileCount = 0;
        std::vector<uint64_t> RankToSubfile; // size WriterCount
    };

    // step -> writermap but not for all steps
    std::map<uint64_t, WriterMapStruct> m_WriterMap;
    // step -> writermap index (for all steps)
    std::vector<uint64_t> m_WriterMapIndex;

    void PerformLocalGets(format::BP5Deserializer::BP5GetContext &ctx);

    void PerformRemoteGets();

    void PerformRemoteGetsWithKVCache();

    void DestructorClose(bool Verbose) noexcept;

    /* Communicator connecting ranks on each Compute Node.
       Only used to calculate the number of threads available for reading */
    helper::Comm m_NodeComm;
    helper::Comm singleComm;
    unsigned int m_Threads;
    helper::TarInfoMap m_TarInfoMap;
    std::string UpdateWithTarInfo(const std::string &path, Params &params);
};

} // end namespace engine
} // end namespace core
} // end namespace adios2

#endif /* ADIOS2_ENGINE_BP5_BP5READER_H_ */
