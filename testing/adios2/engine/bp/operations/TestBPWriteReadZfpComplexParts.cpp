/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

// zfp compresses the real and imaginary parts of a complex block separately, so a complex block
// compresses like its two parts written as real arrays: same values, about the same size.

#include <cmath>
#include <complex>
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

// Returns the output size and the values read back.
template <class T>
std::pair<size_t, std::vector<T>> WriteRead(const std::string &fname, adios2::ArrayOrdering order,
                                            const adios2::Dims &count, const std::vector<T> &data)
{
    adios2::ADIOS adios;
    {
        adios2::IO io = adios.DeclareIO("Write", order);
        if (!engineName.empty())
        {
            io.SetEngine(engineName);
        }
        auto var = io.DefineVariable<T>("v", count, adios2::Dims(count.size(), 0), count);
        var.AddOperation("zfp", {{"accuracy", "1e-3"}});
        adios2::Engine writer = io.Open(fname, adios2::Mode::Write);
        writer.BeginStep();
        writer.Put(var, data.data(), adios2::Mode::Sync);
        writer.EndStep();
        writer.Close();
    }
    const size_t bytes = OutputBytes(fname);

    adios2::IO io = adios.DeclareIO("Read", order);
    if (!engineName.empty())
    {
        io.SetEngine(engineName);
    }
    adios2::Engine reader = io.Open(fname, adios2::Mode::ReadRandomAccess);
    auto var = io.InquireVariable<T>("v");
    EXPECT_TRUE(var);
    std::vector<T> back;
    reader.Get(var, back, adios2::Mode::Sync);
    reader.Close();
    CleanupTestFiles(fname);
    CleanupTestFiles(fname + ".dir");
    return {bytes, back};
}

} // end anonymous namespace

TEST(BPWriteReadZfpComplexParts, ComplexMatchesParts)
{
    // smooth, unrelated real and imaginary parts, every axis a different size
    const size_t nz = 64, ny = 32, nx = 16;
    const adios2::Dims count = {nz, ny, nx};
    std::vector<double> re(nz * ny * nx), im(nz * ny * nx);
    std::vector<std::complex<double>> c(nz * ny * nx);
    for (size_t z = 0; z < nz; ++z)
    {
        for (size_t y = 0; y < ny; ++y)
        {
            for (size_t x = 0; x < nx; ++x)
            {
                const size_t i = (z * ny + y) * nx + x;
                re[i] = std::sin(0.11 * x) * std::cos(0.07 * y) + 0.5 * std::sin(0.05 * z);
                im[i] = 3.0 + std::cos(0.13 * x + 0.02 * z) * std::sin(0.09 * y);
                c[i] = {re[i], im[i]};
            }
        }
    }

    const auto reOut =
        WriteRead("BPWRZfpComplexParts_re.bp", adios2::ArrayOrdering::RowMajor, count, re);
    const auto imOut =
        WriteRead("BPWRZfpComplexParts_im.bp", adios2::ArrayOrdering::RowMajor, count, im);
    const auto cOut =
        WriteRead("BPWRZfpComplexParts_c.bp", adios2::ArrayOrdering::RowMajor, count, c);
    const auto cColOut = WriteRead("BPWRZfpComplexParts_ccol.bp",
                                   adios2::ArrayOrdering::ColumnMajor, {nx, ny, nz}, c);

    ASSERT_EQ(cOut.second.size(), c.size());
    ASSERT_EQ(cColOut.second.size(), c.size());
    for (size_t i = 0; i < c.size(); ++i)
    {
        ASSERT_EQ(cOut.second[i].real(), reOut.second[i]) << "at " << i;
        ASSERT_EQ(cOut.second[i].imag(), imOut.second[i]) << "at " << i;
        ASSERT_EQ(cColOut.second[i], cOut.second[i]) << "at " << i;
        ASSERT_LE(std::abs(cOut.second[i].real() - re[i]), 1e-3) << "at " << i;
        ASSERT_LE(std::abs(cOut.second[i].imag() - im[i]), 1e-3) << "at " << i;
    }

    // one file of metadata vs two; interleaving re and im would cost far more than the slack
    const size_t slack = 1024;
    EXPECT_LE(cOut.first, reOut.first + imOut.first + slack);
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
