/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

// The same block written row-major and column-major must compress the same way.

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <adios2.h>

#include <gtest/gtest.h>

#include "../../TestHelpers.h"

std::string engineName; // comes from command line

namespace
{

// Bytes under fname, which is a file or a directory (BP3 also writes fname.dir).
size_t OutputBytes(const std::string &fname)
{
    size_t bytes = 0;
    for (const std::string &path : {fname, fname + ".dir"})
    {
        if (std::filesystem::is_regular_file(path))
        {
            bytes += std::filesystem::file_size(path);
        }
        else if (std::filesystem::is_directory(path))
        {
            for (const auto &entry : std::filesystem::recursive_directory_iterator(path))
            {
                if (entry.is_regular_file())
                {
                    bytes += entry.file_size();
                }
            }
        }
    }
    return bytes;
}

// Returns the output size and the values read back, which must not depend on the read ordering.
std::pair<size_t, std::vector<double>>
WriteRead(const std::string &fname, adios2::ArrayOrdering order, const adios2::Dims &count,
          const std::string &op, const adios2::Params &params, const std::vector<double> &data)
{
    adios2::ADIOS adios;
    const adios2::Dims start(count.size(), 0);
    {
        adios2::IO io = adios.DeclareIO("Write", order);
        if (!engineName.empty())
        {
            io.SetEngine(engineName);
        }
        auto var = io.DefineVariable<double>("v", count, start, count);
        var.AddOperation(op, params);
        adios2::Engine writer = io.Open(fname, adios2::Mode::Write);
        writer.BeginStep();
        writer.Put(var, data.data(), adios2::Mode::Sync);
        writer.EndStep();
        writer.Close();
    }
    const size_t bytes = OutputBytes(fname);

    std::vector<double> back;
    for (const auto readOrder :
         {adios2::ArrayOrdering::RowMajor, adios2::ArrayOrdering::ColumnMajor})
    {
        adios2::IO io = adios.DeclareIO(
            readOrder == adios2::ArrayOrdering::RowMajor ? "ReadRow" : "ReadCol", readOrder);
        if (!engineName.empty())
        {
            io.SetEngine(engineName);
        }
        adios2::Engine reader = io.Open(fname, adios2::Mode::ReadRandomAccess);
        auto var = io.InquireVariable<double>("v");
        EXPECT_TRUE(var);
        std::vector<double> in;
        reader.Get(var, in, adios2::Mode::Sync);
        reader.Close();
        if (back.empty())
        {
            back = in;
        }
        else
        {
            EXPECT_EQ(in, back) << "values differ between read orderings";
        }
    }
    CleanupTestFiles(fname);
    CleanupTestFiles(fname + ".dir");
    return {bytes, back};
}

} // end anonymous namespace

TEST(BPWriteReadOperatorOrdering, RowMajorMatchesColumnMajor)
{
    // shape-aware lossy compressors and their error bounds
    std::vector<std::pair<std::string, std::pair<adios2::Params, double>>> cases;
#ifdef ADIOS2_HAVE_ZFP
    cases.push_back({"zfp", {{{"accuracy", "1e-3"}}, 1e-3}});
    cases.push_back({"zfp", {{{"rate", "8"}}, 1e-2}});
#endif
#ifdef ADIOS2_HAVE_SZ
    cases.push_back({"sz", {{{"accuracy", "1e-3"}}, 1e-3}});
#endif
#ifdef ADIOS2_HAVE_SZ3
    cases.push_back({"sz3", {{{"accuracy", "1e-3"}}, 1e-3}});
#endif
#ifdef ADIOS2_HAVE_MGARD
    cases.push_back({"mgard", {{{"tolerance", "1e-2"}, {"s", "inf"}, {"mode", "ABS"}}, 1e-2}});
#endif
    if (cases.empty())
    {
        GTEST_SKIP() << "no shape-aware lossy compressor in this build";
    }

    // smooth field, every axis a different size
    const size_t nz = 64, ny = 32, nx = 16;
    std::vector<double> data(nz * ny * nx);
    for (size_t z = 0; z < nz; ++z)
    {
        for (size_t y = 0; y < ny; ++y)
        {
            for (size_t x = 0; x < nx; ++x)
            {
                data[(z * ny + y) * nx + x] =
                    std::sin(0.11 * x) * std::cos(0.07 * y) + 0.5 * std::sin(0.05 * z + 0.03 * x);
            }
        }
    }

    for (const auto &c : cases)
    {
        const std::string &op = c.first;
        const adios2::Params &params = c.second.first;
        const double bound = c.second.second;
        SCOPED_TRACE(op + " " + params.begin()->first + "=" + params.begin()->second);

        const std::string fname =
            "BPWROperatorOrdering_" + op + "_" + params.begin()->first + ".bp";
        const auto row =
            WriteRead(fname, adios2::ArrayOrdering::RowMajor, {nz, ny, nx}, op, params, data);
        const auto col =
            WriteRead(fname, adios2::ArrayOrdering::ColumnMajor, {nx, ny, nz}, op, params, data);

        // metadata records the array ordering, so allow a few bytes
        const size_t slack = 64;
        EXPECT_LE(row.first, col.first + slack) << "output size differs between orderings";
        EXPECT_LE(col.first, row.first + slack) << "output size differs between orderings";
        ASSERT_EQ(row.second.size(), data.size());
        ASSERT_EQ(col.second.size(), data.size());
        double maxError = 0.0;
        for (size_t i = 0; i < data.size(); ++i)
        {
            ASSERT_EQ(row.second[i], col.second[i]) << "at " << i;
            maxError = std::max(maxError, std::abs(row.second[i] - data[i]));
        }
        EXPECT_LE(maxError, bound);
    }
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    if (argc > 1)
    {
        engineName = std::string(argv[1]);
    }
    return RUN_ALL_TESTS();
}
