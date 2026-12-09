/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cstdint>

#include <filesystem>
#include <string>
#include <vector>

#include <adios2.h>

#include <gtest/gtest.h>

#include "../ParamsHelpers.h"

std::string engineName;           // comes from command line
adios2::Params engineParams = {}; // parsed from command line

// A stream is read after its directory was renamed. With local data files,
// they move with the metadata. With DataFileTransport (e.g. S3 objects, named
// after the path the writer opened), the reader finds them through the
// "object_path" of s3.json, or the S3ObjectPath parameter.
class BPMovedStreamTest : public ::testing::Test
{
protected:
    static constexpr size_t Nx = 10;
    static constexpr size_t NSteps = 3;

    static int32_t Value(size_t step, size_t i) { return static_cast<int32_t>(step * 100 + i); }

    void Write(const std::string &name)
    {
        adios2::ADIOS adios;
        adios2::IO io = adios.DeclareIO("Write");
        io.SetEngine(engineName);
        io.SetParameters(engineParams);
        auto var = io.DefineVariable<int32_t>("v", {Nx}, {0}, {Nx});
        adios2::Engine writer = io.Open(name, adios2::Mode::Write);
        for (size_t step = 0; step < NSteps; ++step)
        {
            std::vector<int32_t> data(Nx);
            for (size_t i = 0; i < Nx; ++i)
            {
                data[i] = Value(step, i);
            }
            writer.BeginStep();
            writer.Put(var, data.data(), adios2::Mode::Sync);
            writer.EndStep();
        }
        writer.Close();
    }

    void Move(const std::string &from, const std::string &to)
    {
        std::filesystem::remove_all(to);
        std::filesystem::rename(from, to);
    }

    void Read(const std::string &name, const adios2::Params &params)
    {
        adios2::ADIOS adios;
        adios2::IO io = adios.DeclareIO("Read");
        io.SetEngine(engineName);
        io.SetParameters(params);
        adios2::Engine reader = io.Open(name, adios2::Mode::Read);
        size_t step = 0;
        while (reader.BeginStep() == adios2::StepStatus::OK)
        {
            auto var = io.InquireVariable<int32_t>("v");
            ASSERT_TRUE(var);
            std::vector<int32_t> data;
            reader.Get(var, data, adios2::Mode::Sync);
            reader.EndStep();
            ASSERT_EQ(data.size(), Nx);
            for (size_t i = 0; i < Nx; ++i)
            {
                EXPECT_EQ(data[i], Value(step, i)) << "step " << step << " i " << i;
            }
            ++step;
        }
        reader.Close();
        EXPECT_EQ(step, NSteps);
    }
};

// The reader is given no data transport parameters, as a reader that knows
// nothing about the stream: they come from s3.json, if any
TEST_F(BPMovedStreamTest, FromSidecar)
{
    const std::string from = "BPMovedStreamFromSidecar.bp";
    const std::string to = "BPMovedStreamFromSidecar.moved.bp";
    Write(from);
    Move(from, to);

    adios2::Params params = engineParams;
    for (const auto &key :
         {"DataFileTransport", "S3Endpoint", "S3Bucket", "S3ObjectMode", "S3DirectUploadThreshold"})
    {
        params.erase(key);
    }
    Read(to, params);
}

// The reader is given all the writer's parameters, and S3ObjectPath. Without
// DataFileTransport, S3ObjectPath is ignored: the data files moved too.
TEST_F(BPMovedStreamTest, FromParameter)
{
    const std::string from = "BPMovedStreamFromParameter.bp";
    const std::string to = "BPMovedStreamFromParameter.moved.bp";
    Write(from);
    Move(from, to);

    adios2::Params params = engineParams;
    params["S3ObjectPath"] = from;
    Read(to, params);
}

int main(int argc, char **argv)
{
    int result;
    ::testing::InitGoogleTest(&argc, argv);

    if (argc > 1)
    {
        engineName = std::string(argv[1]);
    }
    if (argc > 2)
    {
        engineParams = ParseEngineParams(argv[2]);
    }

    result = RUN_ALL_TESTS();
    return result;
}
