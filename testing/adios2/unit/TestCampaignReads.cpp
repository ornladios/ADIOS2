/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "adios2/engine/campaign/CampaignRead.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <gtest/gtest.h>
#include <mutex>

using adios2::core::engine::CampaignReads;

TEST(CampaignReads, IndependentTransfersOverlap)
{
    CampaignReads reads;
    std::mutex mutex;
    std::condition_variable condition;
    size_t arrived = 0;
    std::atomic<size_t> completed{0};
    for (size_t i = 0; i < 2; ++i)
        reads.Add([&]() {
            std::unique_lock<std::mutex> lock(mutex);
            ++arrived;
            condition.notify_all();
            EXPECT_TRUE(
                condition.wait_for(lock, std::chrono::seconds(5), [&]() { return arrived == 2; }));
            ++completed;
        });
    reads.Run(2);
    EXPECT_EQ(completed, 2);
}

TEST(CampaignReads, SharedEnginePreservesOrder)
{
    CampaignReads reads;
    std::atomic<size_t> next{0};
    for (size_t i = 0; i < 20; ++i)
        reads.Add([&, i]() { EXPECT_EQ(next.fetch_add(1), i); }, &next);
    reads.Run(4);
    EXPECT_EQ(next, 20);
}

TEST(CampaignReads, WaitsForWorkersBeforeRethrowing)
{
    CampaignReads reads;
    std::atomic<bool> completed{false};
    reads.Add([]() { throw std::runtime_error("read failed"); });
    reads.Add([&]() { completed = true; });
    EXPECT_THROW(reads.Run(2), std::runtime_error);
    EXPECT_TRUE(completed);
    CampaignReads empty;
    EXPECT_NO_THROW(empty.Run(4));
}

TEST(CampaignReads, ThreadParameter)
{
    using adios2::core::engine::CampaignReadThreads;
    EXPECT_EQ(CampaignReadThreads("1"), 1);
    EXPECT_EQ(CampaignReadThreads("4"), 4);
    EXPECT_GE(CampaignReadThreads("0"), 1);
    EXPECT_LE(CampaignReadThreads("0"), 8);
    EXPECT_THROW(CampaignReadThreads("-1"), std::invalid_argument);
    EXPECT_THROW(CampaignReadThreads("4extra"), std::invalid_argument);
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
