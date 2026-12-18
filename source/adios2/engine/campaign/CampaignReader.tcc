/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ADIOS2_ENGINE_CAMPAIGNREADER_TCC_
#define ADIOS2_ENGINE_CAMPAIGNREADER_TCC_

#include "CampaignReader.h"

#include <adios2-perfstubs-interface.h>

#include <cstring>
#include <fstream>
#include <iostream>

namespace adios2
{
namespace core
{
namespace engine
{

template <class T>
inline Variable<T> &CampaignReader::DuplicateVariable(Variable<T> *variable, IO &io,
                                                      std::string &name, VarInternalInfo &vii)
{
    auto &v = io.DefineVariable<T>(name, variable->Shape());
    v.m_AvailableStepsCount = variable->GetAvailableStepsCount();
    v.m_AvailableStepsStart = variable->GetAvailableStepsStart();
    v.m_ShapeID = variable->m_ShapeID;
    v.m_SingleValue = variable->m_SingleValue;
    v.m_ReadAsJoined = variable->m_ReadAsJoined;
    v.m_ReadAsLocalValue = variable->m_ReadAsLocalValue;
    v.m_RandomAccess = variable->m_RandomAccess;
    v.m_MemSpace = variable->m_MemSpace;
    v.m_JoinedDimPos = variable->m_JoinedDimPos;
    v.m_AvailableStepBlockIndexOffsets = variable->m_AvailableStepBlockIndexOffsets;
    v.m_AvailableShapes = variable->m_AvailableShapes;
    v.m_Min = variable->m_Min;
    v.m_Max = variable->m_Max;
    v.m_Value = variable->m_Value;
    v.m_StepsStart = variable->m_StepsStart;
    v.m_StepsCount = variable->m_StepsCount;
    v.m_Start = variable->m_Start;
    v.m_Count = variable->m_Count;
    v.m_AccuracyRequested = variable->m_AccuracyRequested;
    v.m_AccuracyProvided = variable->m_AccuracyProvided;

    v.m_Engine = this; // Variable::Shape() uses this member to call engine
    vii.originalVar = static_cast<void *>(variable);
    m_VarInternalInfo.emplace(name, vii);
    return v;
}

template <class T>
inline Attribute<T> &CampaignReader::DuplicateAttribute(Attribute<T> *attribute, IO &io,
                                                        std::string &name)
{
    if (attribute->m_IsSingleValue)
    {
        auto &a = io.DefineAttribute<T>(name, attribute->m_DataSingleValue);
        return a;
    }
    auto &a = io.DefineAttribute<T>(name, attribute->m_DataArray.data(), attribute->m_Elements);
    return a;
}

template <class T>
std::pair<Variable<T> *, Engine *> CampaignReader::FindActualVariable(Variable<T> &variable)
{
    auto it = m_VarInternalInfo.find(variable.m_Name);
    if (it == m_VarInternalInfo.end())
    {
        return std::make_pair(nullptr, nullptr);
    }

    Variable<T> *v = reinterpret_cast<Variable<T> *>(it->second.originalVar);
    Engine *e = m_Engines[it->second.engineIdx];

    return std::make_pair(v, e);
}

template <class T>
Variable<T> *CampaignReader::CopyPropertiesToActualVariable(Variable<T> &campaignVariable,
                                                            Variable<T> *actualVariable)
{
    actualVariable->m_SelectionType = campaignVariable.m_SelectionType;
    actualVariable->m_Start = campaignVariable.m_Start;
    actualVariable->m_Count = campaignVariable.m_Count;
    actualVariable->m_StepsStart = campaignVariable.m_StepsStart;
    actualVariable->m_StepsCount = campaignVariable.m_StepsCount;
    actualVariable->m_BlockID = campaignVariable.m_BlockID;
    actualVariable->m_MemoryStart = campaignVariable.m_MemoryStart;
    actualVariable->m_MemoryCount = campaignVariable.m_MemoryCount;
    actualVariable->m_MemSpace = campaignVariable.m_MemSpace;
    actualVariable->m_AccuracyRequested = campaignVariable.m_AccuracyRequested;
    return actualVariable;
}

template <class T>
void CampaignReader::GetSyncTCC(Variable<T> &variable, T *data)
{
    auto lf_CheckStartCount = [&](const std::string &name, const size_t length, const size_t start,
                                  const size_t count) {
        if (start > length || count > length - start)
        {
            helper::Throw<std::invalid_argument>(
                "Engine", "CampaignReader", "Get(Sync)",
                "Asking for reading too many elements of variable " + name + " of size = " +
                    std::to_string(length) + " with count = " + std::to_string(count) +
                    " from start = " + std::to_string(start));
        }
    };

    PERFSTUBS_SCOPED_TIMER("CampaignReader::Get");
    std::pair<Variable<T> *, Engine *> p = FindActualVariable(variable);
    if (p.first != nullptr)
    {
        CopyPropertiesToActualVariable(variable, p.first);
        p.second->Get(*p.first, data, adios2::Mode::Sync);
    }
    else if (DataType::Char == helper::GetDataType<T>() ||
             DataType::UInt8 == helper::GetDataType<T>())
    {
        auto it = m_CampaignVarInternalInfo.find(variable.m_Name);
        if (it != m_CampaignVarInternalInfo.end())
        {
            // TEXT/IMAGE variables expose one-dimensional byte selections.
            auto &compressedRep =
                m_CampaignData.datasets.at(it->second.dsIdx).replicas.at(it->second.repIdx);
            if (!compressedRep.textCompression.empty() && compressedRep.textCompression != "none")
            {
                lf_CheckStartCount(variable.m_Name, compressedRep.textLength, variable.m_Start[0],
                                   variable.m_Count[0]);
                std::vector<char> stored(it->second.tarsize ? it->second.tarsize
                                                            : compressedRep.size);
                if (!compressedRep.files.empty())
                {
                    stored.resize(
                        m_CampaignData.files.at(compressedRep.files.front()).lengthOriginal);
                    GetVariableFromDB(it->first, it->second.dsIdx, it->second.repIdx,
                                      variable.m_Type, stored.data());
                }
                else if (it->second.local)
                {
                    std::ifstream source(it->second.path, std::ios::binary);
                    source.seekg(it->second.taroffset);
                    source.read(stored.data(), stored.size());
                    if (!source)
                        throw std::runtime_error("Campaign: incomplete compressed text read");
                }
                else
                {
                    const auto &host = m_CampaignData.hosts.at(compressedRep.hostIdx).hostname;
                    if (!it->second.params.empty())
                        ReadRemoteFile(host, it->second.path, it->second.params,
                                       it->second.taroffset, stored.size(), stored.data());
                    else
                        ReadRemoteFile(host, it->second.path, it->second.taroffset, stored.size(),
                                       stored.data());
                }
                auto decoded = DecodeCampaignText(compressedRep, stored);
                if (variable.m_Count[0])
                    std::memcpy(static_cast<void *>(data), decoded.data() + variable.m_Start[0],
                                variable.m_Count[0]);
            }
            else if (it->second.local && !it->second.path.empty())
            {
                // local file
                std::ifstream is(it->second.path, std::ios::binary);
                if (!is)
                    throw std::ios_base::failure("CampaignReader: cannot open local file");
                size_t length = it->second.tarsize;
                if (length == 0)
                {
                    is.seekg(0, std::ios::end);
                    length = is.tellg();
                    is.seekg(0, std::ios::beg);
                }
                else
                {
                    is.seekg(it->second.taroffset, std::ios::beg);
                }
                if (m_Options.verbose > 1)
                {
                    std::cout << "---- Read local file " << it->second.path << "  size = " << length
                              << std::endl;
                }
                lf_CheckStartCount(variable.m_Name, length, variable.m_Start[0],
                                   variable.m_Count[0]);
                const auto start = variable.m_Start[0];
                const auto count = variable.m_Count[0];
                const auto path = it->second.path;
                const auto offset = it->second.taroffset;
                ReadOrSchedule([path, offset, start, count, data]() {
                    std::ifstream input(path, std::ios::binary);
                    input.seekg(offset + start);
                    input.read(reinterpret_cast<char *>(data), count);
                    if (!input)
                        throw std::ios_base::failure("CampaignReader: incomplete local read");
                });
            }
            else if (m_CampaignData.datasets[it->second.dsIdx]
                         .replicas[it->second.repIdx]
                         .files.size())
            {
                // Database reads stay on the calling thread. Decompression
                // needs the whole object, but the destination may be a slice.
                auto &rep = m_CampaignData.datasets[it->second.dsIdx].replicas[it->second.repIdx];
                const auto length = m_CampaignData.files.at(rep.files.at(0)).lengthOriginal;
                lf_CheckStartCount(variable.m_Name, length, variable.m_Start[0],
                                   variable.m_Count[0]);
                std::vector<char> bytes(length);
                GetVariableFromDB(it->first, it->second.dsIdx, it->second.repIdx, variable.m_Type,
                                  bytes.data());
                if (variable.m_Count[0])
                    std::memcpy(static_cast<void *>(data), bytes.data() + variable.m_Start[0],
                                variable.m_Count[0]);
            }
            else
            {
                // remote file
                std::string remotePath = it->second.path;
                auto &ds = m_CampaignData.datasets[it->second.dsIdx];
                auto &rep = ds.replicas[it->second.repIdx];
                if (m_Options.verbose > 0)
                {
                    std::cout << " -- Read remote file "
                              << m_CampaignData.hosts[rep.hostIdx].hostname << ":" << remotePath
                              << "  of size " << rep.size << "\n";
                }
                size_t length = rep.size;
                size_t offset = variable.m_Start[0];
                if (it->second.tarsize > 0)
                {
                    offset = it->second.taroffset + variable.m_Start[0];
                    length = it->second.tarsize;
                }
                lf_CheckStartCount(variable.m_Name, length, variable.m_Start[0],
                                   variable.m_Count[0]);
                if (!it->second.params.empty())
                {
                    ReadRemoteFile(m_CampaignData.hosts[rep.hostIdx].hostname, remotePath,
                                   it->second.params, offset, variable.m_Count[0], (char *)data);
                }
                else
                {
                    ReadRemoteFile(m_CampaignData.hosts[rep.hostIdx].hostname, remotePath, offset,
                                   variable.m_Count[0], (void *)data);
                }
            }
        }
    }
}

template <class T>
void CampaignReader::GetDeferredTCC(Variable<T> &variable, T *data)
{
    PERFSTUBS_SCOPED_TIMER("CampaignReader::Get");
    std::pair<Variable<T> *, Engine *> p = FindActualVariable(variable);
    if (p.first != nullptr)
    {
        CopyPropertiesToActualVariable(variable, p.first);
        p.second->Get(*p.first, data, adios2::Mode::Deferred);
        m_NeedPerformGets = true;
    }
    else
    {
        m_PendingGets.emplace_back(
            [this, variable, data]() mutable { GetSyncTCC(variable, data); });
        m_NeedPerformGets = true;
    }
}

template <class T>
std::map<size_t, std::vector<typename Variable<T>::BPInfo>>
CampaignReader::AllStepsBlocksInfoTCC(const Variable<T> &variable) const
{
}

template <class T>
std::vector<std::vector<typename Variable<T>::BPInfo>>
CampaignReader::AllRelativeStepsBlocksInfoTCC(const Variable<T> &variable) const
{
}

template <class T>
std::vector<typename Variable<T>::BPInfo> CampaignReader::BlocksInfoTCC(const Variable<T> &variable,
                                                                        const size_t step) const
{
}

std::vector<typename core::Variable<std::string>::BPInfo>
CampaignReader::BlocksInfoCommon(const core::Variable<std::string> &variable,
                                 const std::vector<size_t> &blocksIndexOffsets) const
{
    std::vector<typename core::Variable<std::string>::BPInfo> blocksInfo;
    /*
        blocksInfo.reserve(1);

        typename core::Variable<std::string>::BPInfo blockInfo;
        blockInfo.Shape = blockCharacteristics.Shape;
        blockInfo.Start = blockCharacteristics.Start;
        blockInfo.Count = blockCharacteristics.Count;
        blockInfo.WriterID = blockCharacteristics.Statistics.FileIndex;
        blockInfo.IsReverseDims = m_ReverseDimensions;

        if (m_ReverseDimensions)
        {
            std::reverse(blockInfo.Shape.begin(), blockInfo.Shape.end());
            std::reverse(blockInfo.Start.begin(), blockInfo.Start.end());
            std::reverse(blockInfo.Count.begin(), blockInfo.Count.end());
        }

        if (blockCharacteristics.Statistics.IsValue) // value
        {
            blockInfo.IsValue = true;
            blockInfo.Value = blockCharacteristics.Statistics.Value;
        }
        else // array
        {
            blockInfo.IsValue = false;
            blockInfo.Min = blockCharacteristics.Statistics.Min;
            blockInfo.Max = blockCharacteristics.Statistics.Max;
            blockInfo.MinMaxs = blockCharacteristics.Statistics.MinMaxs;
            blockInfo.SubBlockInfo = blockCharacteristics.Statistics.SubBlockInfo;
        }
        if (blockInfo.Shape.size() == 1 &&
            blockInfo.Shape.front() == static_cast<size_t>(LocalValueDim))
        {
            blockInfo.Shape = Dims{blocksIndexOffsets.size()};
            blockInfo.Count = Dims{1};
            blockInfo.Start = Dims{n};
            blockInfo.Min = blockCharacteristics.Statistics.Value;
            blockInfo.Max = blockCharacteristics.Statistics.Value;
        }
        // bp index starts at 1
        blockInfo.Step = static_cast<size_t>(blockCharacteristics.Statistics.Step - 1);
        blockInfo.BlockID = n;
        blocksInfo.push_back(blockInfo);
    */
    return blocksInfo;
}

} // end namespace engine
} // end namespace core
} // end namespace adios2

#endif // ADIOS2_ENGINE_CAMPAIGNREADER_TCC_
