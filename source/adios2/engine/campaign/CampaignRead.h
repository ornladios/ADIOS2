/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ADIOS2_ENGINE_CAMPAIGNREAD_H_
#define ADIOS2_ENGINE_CAMPAIGNREAD_H_

#include <algorithm>
#include <atomic>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace adios2
{
namespace core
{
namespace engine
{

// Build jobs on the calling thread: archive/database and engine discovery may
// mutate shared state. A non-null owner keeps operations on one engine or
// remote connection ordered; independent file transports have no shared owner.
class CampaignReads
{
public:
    void Add(std::function<void()> read, const void *owner = nullptr)
    {
        size_t group = m_Groups.size();
        if (owner)
        {
            auto inserted = m_Owners.emplace(owner, group);
            group = inserted.first->second;
        }
        if (group == m_Groups.size())
            m_Groups.emplace_back();
        m_Groups[group].push_back(std::move(read));
    }

    void Run(size_t threads)
    {
        if (m_Groups.empty())
            return;
        threads = std::min(threads, m_Groups.size());
        std::atomic<size_t> next{0};
        std::vector<std::exception_ptr> errors(m_Groups.size());
        auto worker = [&]() {
            for (size_t i = next.fetch_add(1); i < m_Groups.size(); i = next.fetch_add(1))
            {
                try
                {
                    for (auto &read : m_Groups[i])
                        read();
                }
                catch (...)
                {
                    errors[i] = std::current_exception();
                }
            }
        };
        std::vector<std::future<void>> futures;
        for (size_t i = 1; i < threads; ++i)
            futures.push_back(std::async(std::launch::async, worker));
        worker();
        for (auto &future : futures)
            future.get();
        for (const auto &error : errors)
            if (error)
                std::rethrow_exception(error);
    }

private:
    std::vector<std::vector<std::function<void()>>> m_Groups;
    std::unordered_map<const void *, size_t> m_Owners;
};

inline size_t CampaignReadThreads()
{
    return std::min(8u, std::max(1u, std::thread::hardware_concurrency()));
}

inline size_t CampaignReadThreads(const std::string &value)
{
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("Campaign Threads must be a nonnegative integer");
    const auto threads = std::stoull(value);
    if (threads > std::numeric_limits<size_t>::max())
        throw std::invalid_argument("Campaign Threads exceeds size_t");
    return threads ? static_cast<size_t>(threads) : CampaignReadThreads();
}

} // namespace engine
} // namespace core
} // namespace adios2
#endif
