/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ADIOS2_ENGINE_CAMPAIGNREADER_H_
#define ADIOS2_ENGINE_CAMPAIGNREADER_H_

#include "CampaignData.h"
#include "CampaignRead.h"
#include "adios2/common/ADIOSConfig.h"
#include "adios2/core/ADIOS.h"
#include "adios2/core/Engine.h"
#include "adios2/helper/adiosComm.h"
#include "adios2/helper/adiosFunctions.h"
#include "adios2/toolkit/remote/Remote.h"
#include <deque>
#include <functional>
#include <regex>

namespace adios2
{
namespace core
{
namespace engine
{

class CampaignReader : public Engine
{
public:
    /**
     * Constructor for single BP capsule engine, writes in BP format into a
     * single
     * heap capsule
     * @param name unique name given to the engine
     * @param accessMode
     * @param comm
     * @param method
     * @param hostLanguage
     */
    CampaignReader(IO &adios, const std::string &name, const Mode mode, helper::Comm comm);

    ~CampaignReader();
    StepStatus BeginStep(StepMode mode = StepMode::Read, const float timeoutSeconds = -1.0) final;
    void PerformGets() final;
    size_t CurrentStep() const final;
    void EndStep() final;

    MinVarInfo *MinBlocksInfo(const VariableBase &, const size_t Step) const;
    bool VarShape(const VariableBase &Var, const size_t Step, Dims &Shape) const;
    bool VariableMinMax(const VariableBase &, const size_t Step, MinMaxStruct &MinMax);
    std::string VariableExprStr(const VariableBase &Var);

private:
    size_t m_ReadThreads = CampaignReadThreads();
    CampaignReads *m_PreparingReads = nullptr;
    void ReadOrSchedule(std::function<void()> read, const void *owner = nullptr)
    {
        if (m_PreparingReads)
            m_PreparingReads->Add(std::move(read), owner);
        else
            read();
    }
    UserOptions::Campaign m_Options;
    std::vector<std::string> m_IncludePatterns;  // reg.expr. include datasets
    std::vector<std::regex> m_IncludePatternsRe; // reg.expr. include datasets, compiled
    std::vector<std::string> m_ExcludePatterns;  // reg.expr. exclude datasets
    std::vector<std::regex> m_ExcludePatternsRe; // reg.expr. exclude datasets, compiled
    int m_ReaderRank;                            // my rank in the readers' comm

    int m_CurrentStep = 0;

    // EndStep must call PerformGets if necessary
    bool m_NeedPerformGets = false;
    std::deque<std::function<void()>> m_PendingGets;

    std::vector<adios2::core::IO *> m_IOs;
    std::vector<adios2::core::Engine *> m_Engines;

    // variables coming from individual engines
    struct VarInternalInfo
    {
        void *originalVar; // Variable<T> in the actual IO
        size_t ioIdx;      // actual IO in m_IOs
        size_t engineIdx;  // actual engine in m_Engines
        VarInternalInfo(void *p, size_t i, size_t e) : originalVar(p), ioIdx(i), engineIdx(e) {}
    };
    std::unordered_map<std::string, VarInternalInfo> m_VarInternalInfo;

    // variables handled by Campaign Reader itself
    struct CampaignVarInternalInfo
    {
        void *originalVar; // Variable<T> in m_IO
        size_t dsIdx;      // in m_CampaignData.datasets
        size_t repIdx;     // in m_CampaignData.datasets.replicas
        std::string path;  // local/remote file path, empty for in-DB data
        bool local;        // local or remote?
        CampaignVarInternalInfo(void *p, size_t i, size_t j, bool local)
        : originalVar(p), dsIdx(i), repIdx(j), local(local), taroffset(0), tarsize(0),
          params(Params())
        {
        }
        CampaignVarInternalInfo(void *p, size_t i, size_t j, bool local, const std::string &path)
        : originalVar(p), dsIdx(i), repIdx(j), path(path), local(local), taroffset(0), tarsize(0),
          params(Params())
        {
        }
        size_t taroffset; // location in a TAR file
        size_t tarsize;   // >0 means the data is in a TAR file at taroffset
        Params params;    // info for https/s3
    };
    std::unordered_map<std::string, CampaignVarInternalInfo> m_CampaignVarInternalInfo;

    std::vector<std::string> m_LocalhostAliases; // config.yaml hostname + hosts.yaml "local" hosts

    void Init() final; ///< called from constructor, gets the selected Skeleton
                       /// transport method from settings
    void ReadConfig(std::string path);
    void InitParameters() final;
    void InitTransports() final;
    void DoClose(const int transportIndex = -1);

#define declare_type(T)                                                                            \
    void DoGetSync(Variable<T> &, T *) final;                                                      \
    void DoGetDeferred(Variable<T> &, T *) final;                                                  \
    std::map<size_t, std::vector<typename Variable<T>::BPInfo>> DoAllStepsBlocksInfo(              \
        const Variable<T> &variable) const final;                                                  \
                                                                                                   \
    std::vector<std::vector<typename Variable<T>::BPInfo>> DoAllRelativeStepsBlocksInfo(           \
        const Variable<T> &) const final;                                                          \
                                                                                                   \
    std::vector<typename Variable<T>::BPInfo> DoBlocksInfo(const Variable<T> &variable,            \
                                                           const size_t step) const final;

    ADIOS2_FOREACH_STDTYPE_1ARG(declare_type)
#undef declare_type

    /* Campaign Reader own implementation of these functions */
    template <class T>
    void GetSyncTCC(Variable<T> &variable, T *data);
    template <class T>
    void GetDeferredTCC(Variable<T> &variable, T *data);
    template <class T>
    std::map<size_t, std::vector<typename Variable<T>::BPInfo>>
    AllStepsBlocksInfoTCC(const Variable<T> &variable) const;
    template <class T>
    std::vector<std::vector<typename Variable<T>::BPInfo>>
    AllRelativeStepsBlocksInfoTCC(const Variable<T> &variable) const;
    template <class T>
    std::vector<typename Variable<T>::BPInfo> BlocksInfoTCC(const Variable<T> &variable,
                                                            const size_t step) const;

    void ExtractInMemoryMetadataToDisk(const std::string name, const std::vector<char> &memobj,
                                       const std::string &cachePath);
    std::string SaveRemoteMD(size_t dsIdx, size_t repIdx, adios2::core::IO &io, bool timeseries);
    void CreateDatasetAttributes(const std::string type, const std::string &name,
                                 const size_t dsIdx, const size_t repIdx,
                                 const std::string localPath);
    CampaignVarInternalInfo *CreateTextVariable(const std::string &name, const size_t len,
                                                const size_t dsIdx, const size_t repIdx,
                                                const bool local, const std::string &path = "",
                                                const std::string &taropt = "");
    CampaignVarInternalInfo *CreateImageVariable(const std::string &name, const size_t len,
                                                 const size_t dsIdx, const size_t repIdx,
                                                 const bool local, const std::string &path = "",
                                                 const std::string &taropt = "");

    void GetVariableFromDB(std::string name, size_t dsIdx, size_t repIdx, DataType type,
                           void *data);
    void OpenDatasetWithADIOS(std::string prefixName, FileFormat format, adios2::core::IO &io,
                              std::string &localPath);

    /**
     * Called if destructor is called on an open engine.  Should warn or take
     * any non-complex measure that might help recover.
     */
    void DestructorClose(bool Verbose) noexcept final;

    /**
     * Create a new variable with name `name` in `io`
     * based on an existing variable.
     */
    template <class T>
    Variable<T> &DuplicateVariable(Variable<T> *variable, IO &io, std::string &name,
                                   VarInternalInfo &vii);

    /**
     * Create a new attribute with name `name` in `io`
     * based on an existing attribute.
     */
    template <class T>
    Attribute<T> &DuplicateAttribute(Attribute<T> *attribute, IO &io, std::string &name);

    /**
     * Find the actual engine/variable with name `name` in `io`
     * from the campaign variable.
     * Returns pair of variable and engine, or nullptr,nullptr if not found
     */
    template <class T>
    std::pair<Variable<T> *, Engine *> FindActualVariable(Variable<T> &variable);

    /**
     * Copy the internals of campaign variable to actual engine's variable before executing
     * operations on it
     */
    template <class T>
    Variable<T> *CopyPropertiesToActualVariable(Variable<T> &campaignVariable,
                                                Variable<T> *actualVariable);

    /** Block info function for string variables directly owned by Campaign Reader engine */
    std::vector<typename core::Variable<std::string>::BPInfo>
    BlocksInfoCommon(const core::Variable<std::string> &variable,
                     const std::vector<size_t> &blocksIndexOffsets) const;

    CampaignData m_CampaignData;
    std::unique_ptr<Remote> m_ConnectionManager = nullptr; // for reading keys from conn.manager

    // for reading individual remote file (using remote server)
    void ReadRemoteFile(const std::string &remoteHost, const std::string &remotePath,
                        const size_t offset, const size_t size, void *data);

    // for reading individual remote file (using https/s3)
    void ReadRemoteFile(const std::string &remoteHost, const std::string &remotePath,
                        const Params &params, const size_t offset, const size_t size, char *data);

    // check if name is included and not excluded by patterns
    bool Matches(const std::string &dsname);
};

} // end namespace engine
} // end namespace core
} // end namespace adios2

#endif /* ADIOS2_ENGINE_CAMPAIGNREADER_H_ */
