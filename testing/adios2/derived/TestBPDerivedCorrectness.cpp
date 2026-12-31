/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cstdint>
#include <cstring>

#include <cmath>
#include <fstream>
#include <iostream>
#include <numeric>
#include <random>
#include <stdexcept>
#include <vector>

#include <adios2.h>

#include <gtest/gtest.h>

class DerivedCorrectness : public ::testing::Test
{
public:
    DerivedCorrectness() = default;
};

class DerivedCorrectnessP : public DerivedCorrectness,
                            public ::testing::WithParamInterface<adios2::DerivedVarType>
{
protected:
    adios2::DerivedVarType GetThreads() { return GetParam(); };
};

TEST_P(DerivedCorrectnessP, ErrorTest)
{
    adios2::DerivedVarType mode = GetParam();
    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPDerivedError");
    EXPECT_THROW(bpOut.DefineDerivedVariable("derived", "x= var1 \n nofunction(x)", mode),
                 std::invalid_argument);
    EXPECT_THROW(bpOut.DefineDerivedVariable("derived", "x= var1 \n sqrt(x)", mode),
                 std::invalid_argument);
    // check for too many constants
    EXPECT_THROW(bpOut.DefineDerivedVariable("derived", "x= var1 \n pow(x, 3, 2)", mode),
                 std::invalid_argument);
}

TEST_P(DerivedCorrectnessP, ComposedExpressionTest)
{
    adios2::DerivedVarType mode = GetParam();
    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPComposedWrite");

    const size_t N = 10;
    std::default_random_engine generator;
    std::uniform_real_distribution<double> distribution(0.0, 10.0);
    std::vector<double> simArray(N);
    for (size_t i = 0; i < N; ++i)
        simArray[i] = distribution(generator);

    auto U = bpOut.DefineVariable<double>("var1", {N}, {0}, {N});
    bpOut.DefineDerivedVariable("derived", "x= var1 \n sqrt(sum(pow(x), x, 2))", mode);
    adios2::Engine bpFileWriter = bpOut.Open("BPDeriveCompose.bp", adios2::Mode::Write);

    bpFileWriter.BeginStep();
    bpFileWriter.Put(U, simArray.data());
    bpFileWriter.EndStep();
    bpFileWriter.Close();

    double epsilon = (double)0.01;
    adios2::IO bpIn = adios.DeclareIO("BPComposedRead");
    adios2::Engine bpFileReader = bpIn.Open("BPDeriveCompose.bp", adios2::Mode::Read);
    bpFileReader.BeginStep();
    auto derVar = bpIn.InquireVariable<double>("derived");
    EXPECT_EQ(derVar.Shape().size(), 1);
    EXPECT_EQ(derVar.Shape()[0], N);

    std::vector<double> readCom;
    bpFileReader.Get(derVar, readCom);
    bpFileReader.EndStep();

    for (size_t ind = 0; ind < N; ++ind)
    {
        double calcDerived = (double)sqrt(pow(simArray[ind], 2) + simArray[ind] + 2);
        EXPECT_TRUE(fabs(calcDerived - readCom[ind]) < epsilon);
    }

    bpFileReader.Close();
}

TEST_P(DerivedCorrectnessP, BasicCorrectnessTest)
{
    adios2::DerivedVarType mode = GetParam();
    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPNoData");

    const size_t N = 10;
    std::default_random_engine generator;
    std::uniform_real_distribution<float> distribution(0.0, 10.0);
    std::vector<float> simArray1(N);
    std::vector<float> simArray2(N);
    for (size_t i = 0; i < N; ++i)
        simArray1[i] = distribution(generator);

    auto U = bpOut.DefineVariable<float>("var1", {N}, {0}, {N});
    EXPECT_TRUE(U); // needed to not have a warning for not using U
    auto V = bpOut.DefineVariable<float>("var2", {N}, {0}, {N});
    bpOut.DefineDerivedVariable("derived", "x= var1 \n sqrt(x)", mode);
    adios2::Engine bpFileWriter = bpOut.Open("BPNoData.bp", adios2::Mode::Write);

    bpFileWriter.BeginStep();
    bpFileWriter.Put(V, simArray1.data());
    bpFileWriter.EndStep();
    bpFileWriter.Close();

    // check that no derived data was written
    adios2::IO bpIn = adios.DeclareIO("BPReadExpression");
    adios2::Engine bpFileReader = bpIn.Open("BPNoData.bp", adios2::Mode::Read);
    bpFileReader.BeginStep();
    auto derVar = bpIn.InquireVariable<float>("derived");
    EXPECT_FALSE(derVar);
    bpFileReader.EndStep();
    bpFileReader.Close();
}

TEST_P(DerivedCorrectnessP, VectorCorrectnessTest)
{
    const size_t Nx = 2, Ny = 3, Nz = 10;
    const size_t steps = 2;
    // Application variable
    std::default_random_engine generator;
    std::uniform_real_distribution<float> distribution(0.0, 10.0);
    adios2::DerivedVarType mode = GetParam();

    std::vector<float> simArray1(Nx * Ny * Nz);
    std::vector<float> simArray2(Nx * Ny * Nz);
    std::vector<float> simArray3(Nx * Ny * Nz);
    std::vector<float> simArray4(Nx * Ny * Nz);
    std::vector<float> simArray5(Nx * Ny * Nz);
    std::vector<float> simArray6(Nx * Ny * Nz);
    for (size_t i = 0; i < Nx * Ny * Nz; ++i)
    {
        simArray1[i] = distribution(generator);
        simArray2[i] = distribution(generator);
        simArray3[i] = distribution(generator);
        simArray4[i] = distribution(generator);
        simArray5[i] = distribution(generator);
        simArray6[i] = distribution(generator);
    }

    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPWriteExpression");
    std::vector<std::string> varname = {"sim2/Ux", "sim2/Uy", "sim2/Uz",
                                        "sim2/Vx", "sim2/Vy", "sim2/Vz"};
    const std::string derMagName = "derived/magU";
    const std::string derCrossName = "derived/crossU";

    auto Ux = bpOut.DefineVariable<float>(varname[0], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    auto Uy = bpOut.DefineVariable<float>(varname[1], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    auto Uz = bpOut.DefineVariable<float>(varname[2], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    auto Vx = bpOut.DefineVariable<float>(varname[3], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    auto Vy = bpOut.DefineVariable<float>(varname[4], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    auto Vz = bpOut.DefineVariable<float>(varname[5], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    // clang-format off
    bpOut.DefineDerivedVariable(derMagName,
                                "x =" + varname[0] + " \n"
                                "y =" + varname[1] + " \n"
                                "z =" + varname[2] + " \n"
                                "magnitude(x,y,z)",
                                mode);
    bpOut.DefineDerivedVariable(derCrossName,
                                "Ux =" + varname[0] + " \n"
                                "Uy =" + varname[1] + " \n"
                                "Uz =" + varname[2] + " \n"
                                "Vx =" + varname[3] + " \n"
                                "Vy =" + varname[4] + " \n"
                                "Vz =" + varname[5] + " \n"
                                "cross(Ux, Uy, Uz, Vx, Vy, Vz)",
                                mode);
    // clang-format on
    std::string filename = "ADIOS2BPWriteDerivedVector.bp";
    adios2::Engine bpFileWriter = bpOut.Open(filename, adios2::Mode::Write);

    for (size_t i = 0; i < steps; i++)
    {
        bpFileWriter.BeginStep();
        bpFileWriter.Put(Ux, simArray1.data());
        bpFileWriter.Put(Uy, simArray2.data());
        bpFileWriter.Put(Uz, simArray3.data());
        bpFileWriter.Put(Vx, simArray4.data());
        bpFileWriter.Put(Vy, simArray5.data());
        bpFileWriter.Put(Vz, simArray6.data());
        bpFileWriter.EndStep();
    }
    bpFileWriter.Close();

    adios2::IO bpIn = adios.DeclareIO("BPReadMagExpression");
    adios2::Engine bpFileReader = bpIn.Open(filename, adios2::Mode::Read);

    std::vector<float> readUx;
    std::vector<float> readUy;
    std::vector<float> readUz;
    std::vector<float> readVx;
    std::vector<float> readVy;
    std::vector<float> readVz;
    std::vector<float> readMag;
    std::vector<float> readCross;

    float calcDerived;
    float epsilon = (float)0.01;
    for (size_t i = 0; i < steps; i++)
    {
        bpFileReader.BeginStep();
        auto varUx = bpIn.InquireVariable<float>(varname[0]);
        auto varUy = bpIn.InquireVariable<float>(varname[1]);
        auto varUz = bpIn.InquireVariable<float>(varname[2]);
        auto varVx = bpIn.InquireVariable<float>(varname[3]);
        auto varVy = bpIn.InquireVariable<float>(varname[4]);
        auto varVz = bpIn.InquireVariable<float>(varname[5]);
        auto varmag = bpIn.InquireVariable<float>(derMagName);
        auto varcross = bpIn.InquireVariable<float>(derCrossName);

        EXPECT_EQ(varmag.Shape().size(), 3);
        EXPECT_EQ(varmag.Shape()[0], Nx);
        EXPECT_EQ(varmag.Shape()[1], Ny);
        EXPECT_EQ(varmag.Shape()[2], Nz);

        EXPECT_EQ(varcross.Shape().size(), 4);
        EXPECT_EQ(varcross.Shape()[0], Nx);
        EXPECT_EQ(varcross.Shape()[1], Ny);
        EXPECT_EQ(varcross.Shape()[2], Nz);
        EXPECT_EQ(varcross.Shape()[3], 3);

        bpFileReader.Get(varUx, readUx);
        bpFileReader.Get(varUy, readUy);
        bpFileReader.Get(varUz, readUz);
        bpFileReader.Get(varVx, readVx);
        bpFileReader.Get(varVy, readVy);
        bpFileReader.Get(varVz, readVz);
        bpFileReader.Get(varmag, readMag);
        bpFileReader.Get(varcross, readCross);
        bpFileReader.EndStep();

        // Magnitude
        for (size_t ind = 0; ind < Nx * Ny * Nz; ++ind)
        {
            calcDerived =
                (float)sqrt(pow(readUx[ind], 2) + pow(readUy[ind], 2) + pow(readUz[ind], 2));
            EXPECT_TRUE(fabs(calcDerived - readMag[ind]) < epsilon);
        }
        // Cross Product
        for (size_t ind = 0; ind < Nx * Ny * Nz; ++ind)
        {
            calcDerived = (readUy[ind] * readVz[ind]) - (readUz[ind] * readVy[ind]);
            EXPECT_TRUE(fabs(calcDerived - readCross[3 * ind]) < epsilon);
            calcDerived = (readUx[ind] * readVz[ind]) - (readUz[ind] * readVx[ind]);
            EXPECT_TRUE(fabs(calcDerived - readCross[3 * ind + 1]) < epsilon);
            calcDerived = (readUx[ind] * readVy[ind]) - (readUy[ind] * readVx[ind]);
            EXPECT_TRUE(fabs(calcDerived - readCross[3 * ind + 2]) < epsilon);
        }
    }
    bpFileReader.Close();
}

TEST_P(DerivedCorrectnessP, CurlCorrectnessTest)
{
    const size_t Nx = 25, Ny = 70, Nz = 13;
    float error_limit = 0.0000001f;

    adios2::DerivedVarType mode = GetParam();
    std::cout << "Mode is " << mode << std::endl;

    // Application variable
    std::vector<float> simArray1(Nx * Ny * Nz);
    std::vector<float> simArray2(Nx * Ny * Nz);
    std::vector<float> simArray3(Nx * Ny * Nz);
    for (size_t i = 0; i < Nx; ++i)
    {
        for (size_t j = 0; j < Ny; ++j)
        {
            for (size_t k = 0; k < Nz; ++k)
            {
                size_t idx = (i * Ny * Nz) + (j * Nz) + k;
                float x = static_cast<float>(i);
                float y = static_cast<float>(j);
                float z = static_cast<float>(k);
                // Linear curl example
                simArray1[idx] = (6 * x * y) + (7 * z);
                simArray2[idx] = (4 * x * z) + powf(y, 2);
                simArray3[idx] = sqrtf(z) + (2 * x * y);
                /* Less linear example
                simArray1[idx] = sinf(z);
                simArray2[idx] = 4 * x;
                simArray3[idx] = powf(y, 2) * cosf(x);
                */
                /* Nonlinear example
                simArray1[idx] = expf(2 * y) * sinf(x);
                simArray2[idx] = sqrtf(z + 1) * cosf(x);
                simArray3[idx] = powf(x, 2) * sinf(y) + (6 * z);
                */
            }
        }
    }

    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPWriteExpression");
    std::vector<std::string> varname = {"sim3/VX", "sim3/VY", "sim3/VZ"};
    std::string derivedname = "derived/curlV";

    auto VX = bpOut.DefineVariable<float>(varname[0], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    auto VY = bpOut.DefineVariable<float>(varname[1], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    auto VZ = bpOut.DefineVariable<float>(varname[2], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    // clang-format off
    bpOut.DefineDerivedVariable(derivedname,
                                "Vx =" + varname[0] + " \n"
                                "Vy =" + varname[1] + " \n"
                                "Vz =" + varname[2] + " \n"
                                "curl(Vx,Vy,Vz)",
                                mode);
    // clang-format on
    std::string filename = "ADIOS2BPWriteDerivedCurl.bp";
    adios2::Engine bpFileWriter = bpOut.Open(filename, adios2::Mode::Write);

    bpFileWriter.BeginStep();
    bpFileWriter.Put(VX, simArray1.data());
    bpFileWriter.Put(VY, simArray2.data());
    bpFileWriter.Put(VZ, simArray3.data());
    bpFileWriter.EndStep();
    bpFileWriter.Close();

    adios2::IO bpIn = adios.DeclareIO("BPReadCurlExpression");
    adios2::Engine bpFileReader = bpIn.Open(filename, adios2::Mode::Read);

    std::vector<float> readVX;
    std::vector<float> readVY;
    std::vector<float> readVZ;
    std::vector<float> readCurl;

    std::vector<std::vector<float>> calcCurl;
    double sum_x = 0;
    double sum_y = 0;
    double sum_z = 0;
    bpFileReader.BeginStep();
    auto varVX = bpIn.InquireVariable<float>(varname[0]);
    auto varVY = bpIn.InquireVariable<float>(varname[1]);
    auto varVZ = bpIn.InquireVariable<float>(varname[2]);
    auto varCurl = bpIn.InquireVariable<float>(derivedname);

    EXPECT_EQ(varCurl.Shape().size(), 4);
    EXPECT_EQ(varCurl.Shape()[0], Nx);
    EXPECT_EQ(varCurl.Shape()[1], Ny);
    EXPECT_EQ(varCurl.Shape()[2], Nz);
    EXPECT_EQ(varCurl.Shape()[3], 3);

    bpFileReader.Get(varVX, readVX);
    bpFileReader.Get(varVY, readVY);
    bpFileReader.Get(varVZ, readVZ);
    bpFileReader.Get(varCurl, readCurl);
    bpFileReader.EndStep();

    float curl_x, curl_y, curl_z;
    float err_x, err_y, err_z;
    for (size_t i = 0; i < Nx; ++i)
    {
        for (size_t j = 0; j < Ny; ++j)
        {
            for (size_t k = 0; k < Nz; ++k)
            {
                size_t idx = (i * Ny * Nz) + (j * Nz) + k;
                float x = static_cast<float>(i);
                float y = static_cast<float>(j);
                float z = static_cast<float>(k);
                // Linear example
                curl_x = -(2 * x);
                curl_y = 7 - (2 * y);
                curl_z = (4 * z) - (6 * x);
                /* Less linear
                curl_x = 2 * y * cosf(x);
                curl_y = cosf(z) + (powf(y, 2) * sinf(x));
                curl_z = 4;
                */
                /* Nonlinear example
                curl_x = powf(x, 2) * cosf(y) - (cosf(x) / (2 * sqrtf(z + 1)));
                curl_y = -2 * x * sinf(y);
                curl_z = -sqrtf(z + 1) * sinf(x) - (2 * expf(2 * y) * sinf(x));
                */
                if (fabs(curl_x) < 1)
                {
                    err_x = fabs(curl_x - readCurl[3 * idx]) / (1 + fabs(curl_x));
                }
                else
                {
                    err_x = fabs(curl_x - readCurl[3 * idx]) / fabs(curl_x);
                }
                if (fabs(curl_y) < 1)
                {
                    err_y = fabs(curl_y - readCurl[3 * idx + 1]) / (1 + fabs(curl_y));
                }
                else
                {
                    err_y = fabs(curl_y - readCurl[3 * idx + 1]) / fabs(curl_y);
                }
                if (fabs(curl_z) < 1)
                {
                    err_z = fabs(curl_z - readCurl[3 * idx + 2]) / (1 + fabs(curl_z));
                }
                else
                {
                    err_z = fabs(curl_z - readCurl[3 * idx + 2]) / fabs(curl_z);
                }
                sum_x += err_x;
                sum_y += err_y;
                sum_z += err_z;
            }
        }
    }
    bpFileReader.Close();
    EXPECT_LT((sum_x + sum_y + sum_z) / (3 * Nx * Ny * Nz), error_limit);
    EXPECT_LT(sum_x / (Nx * Ny * Nz), error_limit);
    EXPECT_LT(sum_y / (Nx * Ny * Nz), error_limit);
    EXPECT_LT(sum_z / (Nx * Ny * Nz), error_limit);
}

TEST_P(DerivedCorrectnessP, CurlAggCorrectnessTest)
{
    const size_t Nx = 25, Ny = 70, Nz = 13;
    const size_t dataSize = Nx * Ny * Nz;
    float error_limit = 0.0000001f;

    adios2::DerivedVarType mode = GetParam();
    std::cout << "Mode is " << mode << std::endl;

    // Application variable
    std::vector<float> simArray(dataSize * 3);
    for (size_t i = 0; i < Nx; ++i)
    {
        for (size_t j = 0; j < Ny; ++j)
        {
            for (size_t k = 0; k < Nz; ++k)
            {
                size_t idx = (i * Ny * Nz) + (j * Nz) + k;
                float x = static_cast<float>(i);
                float y = static_cast<float>(j);
                float z = static_cast<float>(k);
                // Linear curl example
                simArray[idx] = (6 * x * y) + (7 * z);
                simArray[idx + dataSize] = (4 * x * z) + powf(y, 2);
                simArray[idx + 2 * dataSize] = sqrtf(z) + (2 * x * y);
            }
        }
    }

    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPWriteExpression");
    std::string derivedname = "derived/curlV";

    auto VX = bpOut.DefineVariable<float>("sim/V", {Nx, Ny, Nz, 3}, {0, 0, 0, 0}, {Nx, Ny, Nz, 3});
    // clang-format off
    bpOut.DefineDerivedVariable(derivedname,
                                "V=sim/V \n"
                                "curl(V)",
                                mode);
    // clang-format on
    std::string filename = "ADIOS2BPWriteDerivedCurlAgg.bp";
    adios2::Engine bpFileWriter = bpOut.Open(filename, adios2::Mode::Write);

    bpFileWriter.BeginStep();
    bpFileWriter.Put(VX, simArray.data());
    bpFileWriter.EndStep();
    bpFileWriter.Close();

    adios2::IO bpIn = adios.DeclareIO("BPReadCurlExpression");
    adios2::Engine bpFileReader = bpIn.Open(filename, adios2::Mode::Read);

    std::vector<float> readV;
    std::vector<float> readCurl;

    std::vector<std::vector<float>> calcCurl;
    double sum_x = 0;
    double sum_y = 0;
    double sum_z = 0;
    bpFileReader.BeginStep();
    auto varV = bpIn.InquireVariable<float>("sim/V");
    auto varCurl = bpIn.InquireVariable<float>(derivedname);

    EXPECT_EQ(varCurl.Shape().size(), 4);
    EXPECT_EQ(varCurl.Shape()[0], Nx);
    EXPECT_EQ(varCurl.Shape()[1], Ny);
    EXPECT_EQ(varCurl.Shape()[2], Nz);
    EXPECT_EQ(varCurl.Shape()[3], 3);

    bpFileReader.Get(varV, readV);
    bpFileReader.Get(varCurl, readCurl);
    bpFileReader.EndStep();

    float curl_x, curl_y, curl_z;
    float err_x, err_y, err_z;
    for (size_t i = 0; i < Nx; ++i)
    {
        for (size_t j = 0; j < Ny; ++j)
        {
            for (size_t k = 0; k < Nz; ++k)
            {
                size_t idx = (i * Ny * Nz) + (j * Nz) + k;
                float x = static_cast<float>(i);
                float y = static_cast<float>(j);
                float z = static_cast<float>(k);
                // Linear example
                curl_x = -(2 * x);
                curl_y = 7 - (2 * y);
                curl_z = (4 * z) - (6 * x);
                if (fabs(curl_x) < 1)
                {
                    err_x = fabs(curl_x - readCurl[3 * idx]) / (1 + fabs(curl_x));
                }
                else
                {
                    err_x = fabs(curl_x - readCurl[3 * idx]) / fabs(curl_x);
                }
                if (fabs(curl_y) < 1)
                {
                    err_y = fabs(curl_y - readCurl[3 * idx + 1]) / (1 + fabs(curl_y));
                }
                else
                {
                    err_y = fabs(curl_y - readCurl[3 * idx + 1]) / fabs(curl_y);
                }
                if (fabs(curl_z) < 1)
                {
                    err_z = fabs(curl_z - readCurl[3 * idx + 2]) / (1 + fabs(curl_z));
                }
                else
                {
                    err_z = fabs(curl_z - readCurl[3 * idx + 2]) / fabs(curl_z);
                }
                sum_x += err_x;
                sum_y += err_y;
                sum_z += err_z;
            }
        }
    }
    bpFileReader.Close();
    EXPECT_LT((sum_x + sum_y + sum_z) / (3 * Nx * Ny * Nz), error_limit);
    EXPECT_LT(sum_x / (Nx * Ny * Nz), error_limit);
    EXPECT_LT(sum_y / (Nx * Ny * Nz), error_limit);
    EXPECT_LT(sum_z / (Nx * Ny * Nz), error_limit);
}

TEST_P(DerivedCorrectnessP, MagCurlCorrectnessTest)
{
    const size_t Nx = 2, Ny = 3, Nz = 10;
    float error_limit = 0.0000001f;
    adios2::DerivedVarType mode = GetParam();
    std::cout << "Mode is " << mode << std::endl;

    std::vector<float> simArray1(Nx * Ny * Nz);
    std::vector<float> simArray2(Nx * Ny * Nz);
    std::vector<float> simArray3(Nx * Ny * Nz);
    for (size_t i = 0; i < Nx; ++i)
    {
        for (size_t j = 0; j < Ny; ++j)
        {
            for (size_t k = 0; k < Nz; ++k)
            {
                size_t idx = (i * Ny * Nz) + (j * Nz) + k;
                float x = static_cast<float>(i);
                float y = static_cast<float>(j);
                float z = static_cast<float>(k);
                simArray1[idx] = (6 * x * y) + (7 * z);
                simArray2[idx] = (4 * x * z) + powf(y, 2);
                simArray3[idx] = sqrtf(z) + (2 * x * y);
            }
        }
    }

    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPWriteExpr");
    std::vector<std::string> varname = {"sim2/Ux", "sim2/Uy", "sim2/Uz"};
    std::string derivedname = "derived/magCurlU";

    auto Ux = bpOut.DefineVariable<float>(varname[0], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    auto Uy = bpOut.DefineVariable<float>(varname[1], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    auto Uz = bpOut.DefineVariable<float>(varname[2], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    // clang-format off
    bpOut.DefineDerivedVariable(derivedname,
                                "x =" + varname[0] + " \n"
                                "y =" + varname[1] + " \n"
                                "z =" + varname[2] + " \n"
                                "magnitude(curl(x,y,z))",
                                mode);
    // clang-format on
    std::string filename = "ADIOS2BPWriteDerivedMagCurl.bp";
    adios2::Engine bpFileWriter = bpOut.Open(filename, adios2::Mode::Write);

    bpFileWriter.BeginStep();
    bpFileWriter.Put(Ux, simArray1.data());
    bpFileWriter.Put(Uy, simArray2.data());
    bpFileWriter.Put(Uz, simArray3.data());
    bpFileWriter.EndStep();
    bpFileWriter.Close();

    adios2::IO bpIn = adios.DeclareIO("BPReadMagCurlExpr");
    adios2::Engine bpFileReader = bpIn.Open(filename, adios2::Mode::Read);

    std::vector<float> readMag;
    bpFileReader.BeginStep();
    auto varmag = bpIn.InquireVariable<float>(derivedname);
    bpFileReader.Get(varmag, readMag);
    bpFileReader.EndStep();

    float curl_x, curl_y, curl_z;
    double err;
    for (size_t i = 0; i < Nx; ++i)
    {
        for (size_t j = 0; j < Ny; ++j)
        {
            for (size_t k = 0; k < Nz; ++k)
            {
                size_t idx = (i * Ny * Nz) + (j * Nz) + k;
                float x = static_cast<float>(i);
                float y = static_cast<float>(j);
                float z = static_cast<float>(k);
                curl_x = -(2 * x);
                curl_y = 7 - (2 * y);
                curl_z = (4 * z) - (6 * x);
                auto mag_curl = sqrt(pow(curl_x, 2) + pow(curl_y, 2) + pow(curl_z, 2));
                if (fabs(mag_curl) < 1)
                {
                    err = fabs(mag_curl - readMag[idx]) / (1 + fabs(mag_curl));
                }
                else
                {
                    err = fabs(mag_curl - readMag[idx]) / fabs(mag_curl);
                }
            }
        }
    }
    bpFileReader.Close();
    EXPECT_LT(err / (Nx * Ny * Nz), error_limit);
}

TEST_P(DerivedCorrectnessP, InfixArithmeticTest)
{
    adios2::DerivedVarType mode = GetParam();
    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPInfixWrite");

    const size_t N = 10;
    std::vector<float> simA(N), simB(N);
    for (size_t i = 0; i < N; ++i)
    {
        simA[i] = (float)(i + 1);
        simB[i] = (float)(i + 2);
    }

    auto A = bpOut.DefineVariable<float>("A", {N}, {0}, {N});
    auto B = bpOut.DefineVariable<float>("B", {N}, {0}, {N});
    // Test infix add and multiply with direct variable names (no aliases)
    bpOut.DefineDerivedVariable("derAdd", "A + B", mode);
    bpOut.DefineDerivedVariable("derMul", "A * B", mode);
    bpOut.DefineDerivedVariable("derSub", "A - B", mode);
    bpOut.DefineDerivedVariable("derDiv", "B / A", mode);

    adios2::Engine writer = bpOut.Open("BPInfix.bp", adios2::Mode::Write);
    writer.BeginStep();
    writer.Put(A, simA.data());
    writer.Put(B, simB.data());
    writer.EndStep();
    writer.Close();

    adios2::IO bpIn = adios.DeclareIO("BPInfixRead");
    adios2::Engine reader = bpIn.Open("BPInfix.bp", adios2::Mode::Read);
    reader.BeginStep();
    std::vector<float> readAdd, readMul, readSub, readDiv;
    reader.Get(bpIn.InquireVariable<float>("derAdd"), readAdd);
    reader.Get(bpIn.InquireVariable<float>("derMul"), readMul);
    reader.Get(bpIn.InquireVariable<float>("derSub"), readSub);
    reader.Get(bpIn.InquireVariable<float>("derDiv"), readDiv);
    reader.EndStep();

    float epsilon = 0.01f;
    for (size_t i = 0; i < N; ++i)
    {
        EXPECT_NEAR(readAdd[i], simA[i] + simB[i], epsilon);
        const float expected = simA[i] * simB[i];
        EXPECT_NEAR(readMul[i], expected, epsilon);
        EXPECT_NEAR(readSub[i], simA[i] - simB[i], epsilon);
        EXPECT_NEAR(readDiv[i], simB[i] / simA[i], epsilon);
    }
    reader.Close();
}

TEST_P(DerivedCorrectnessP, OperatorPrecedenceTest)
{
    adios2::DerivedVarType mode = GetParam();
    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPPrecedenceWrite");

    const size_t N = 10;
    std::vector<float> simA(N), simB(N), simC(N);
    for (size_t i = 0; i < N; ++i)
    {
        simA[i] = (float)(i + 1);
        simB[i] = (float)(i + 2);
        simC[i] = (float)(i + 3);
    }

    auto A = bpOut.DefineVariable<float>("A", {N}, {0}, {N});
    auto B = bpOut.DefineVariable<float>("B", {N}, {0}, {N});
    auto C = bpOut.DefineVariable<float>("C", {N}, {0}, {N});
    // a + b * c should be a + (b * c), not (a + b) * c
    bpOut.DefineDerivedVariable("derPrec", "A + B * C", mode);

    adios2::Engine writer = bpOut.Open("BPPrecedence.bp", adios2::Mode::Write);
    writer.BeginStep();
    writer.Put(A, simA.data());
    writer.Put(B, simB.data());
    writer.Put(C, simC.data());
    writer.EndStep();
    writer.Close();

    adios2::IO bpIn = adios.DeclareIO("BPPrecedenceRead");
    adios2::Engine reader = bpIn.Open("BPPrecedence.bp", adios2::Mode::Read);
    reader.BeginStep();
    std::vector<float> readPrec;
    reader.Get(bpIn.InquireVariable<float>("derPrec"), readPrec);
    reader.EndStep();

    float epsilon = 0.01f;
    for (size_t i = 0; i < N; ++i)
    {
        float expected = simA[i] + simB[i] * simC[i]; // correct precedence
        EXPECT_NEAR(readPrec[i], expected, epsilon);
    }
    reader.Close();
}

TEST_P(DerivedCorrectnessP, UnaryMinusAndConstantsTest)
{
    adios2::DerivedVarType mode = GetParam();
    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPUnaryWrite");

    const size_t N = 10;
    std::vector<double> simA(N);
    for (size_t i = 0; i < N; ++i)
        simA[i] = (double)(i + 1);

    auto A = bpOut.DefineVariable<double>("A", {N}, {0}, {N});
    // Test unary minus and constant arithmetic
    bpOut.DefineDerivedVariable("derNeg", "x = A\n -x", mode);
    bpOut.DefineDerivedVariable("derConstSub", "A - 3", mode);
    bpOut.DefineDerivedVariable("derConstSubRev", "3 - A", mode);
    bpOut.DefineDerivedVariable("derSciNot", "A * 1.5e2", mode);

    adios2::Engine writer = bpOut.Open("BPUnary.bp", adios2::Mode::Write);
    writer.BeginStep();
    writer.Put(A, simA.data());
    writer.EndStep();
    writer.Close();

    adios2::IO bpIn = adios.DeclareIO("BPUnaryRead");
    adios2::Engine reader = bpIn.Open("BPUnary.bp", adios2::Mode::Read);
    reader.BeginStep();
    std::vector<double> readNeg, readConstSub, readConstSubRev, readSciNot;
    reader.Get(bpIn.InquireVariable<double>("derNeg"), readNeg);
    reader.Get(bpIn.InquireVariable<double>("derConstSub"), readConstSub);
    reader.Get(bpIn.InquireVariable<double>("derConstSubRev"), readConstSubRev);
    reader.Get(bpIn.InquireVariable<double>("derSciNot"), readSciNot);
    reader.EndStep();

    double epsilon = 0.01;
    for (size_t i = 0; i < N; ++i)
    {
        EXPECT_NEAR(readNeg[i], -simA[i], epsilon);
        EXPECT_NEAR(readConstSub[i], simA[i] - 3.0, epsilon);
        EXPECT_NEAR(readConstSubRev[i], 3.0 - simA[i], epsilon);
        EXPECT_NEAR(readSciNot[i], simA[i] * 150.0, epsilon);
    }
    reader.Close();
}

TEST_P(DerivedCorrectnessP, PowerInfixTest)
{
    adios2::DerivedVarType mode = GetParam();
    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPPowerWrite");

    const size_t N = 10;
    std::vector<double> simA(N);
    for (size_t i = 0; i < N; ++i)
        simA[i] = (double)(i + 1);

    auto A = bpOut.DefineVariable<double>("A", {N}, {0}, {N});
    bpOut.DefineDerivedVariable("derPow", "A ^ 3", mode);

    adios2::Engine writer = bpOut.Open("BPPower.bp", adios2::Mode::Write);
    writer.BeginStep();
    writer.Put(A, simA.data());
    writer.EndStep();
    writer.Close();

    adios2::IO bpIn = adios.DeclareIO("BPPowerRead");
    adios2::Engine reader = bpIn.Open("BPPower.bp", adios2::Mode::Read);
    reader.BeginStep();
    std::vector<double> readPow;
    reader.Get(bpIn.InquireVariable<double>("derPow"), readPow);
    reader.EndStep();

    double epsilon = 0.01;
    for (size_t i = 0; i < N; ++i)
    {
        EXPECT_NEAR(readPow[i], std::pow(simA[i], 3.0), epsilon);
    }
    reader.Close();
}

TEST_P(DerivedCorrectnessP, ConstantFoldingTest)
{
    adios2::DerivedVarType mode = GetParam();
    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPConstFoldWrite");

    const size_t N = 10;
    std::vector<double> simA(N);
    for (size_t i = 0; i < N; ++i)
        simA[i] = (double)(i + 1);

    auto A = bpOut.DefineVariable<double>("A", {N}, {0}, {N});
    // (3 + 4) * A — the 3+4 should be folded to 7 at compile time
    bpOut.DefineDerivedVariable("derFold", "(3 + 4) * A", mode);
    // 2 ^ 3 * A — the 2^3 should fold to 8
    bpOut.DefineDerivedVariable("derFold2", "2 ^ 3 * A", mode);

    adios2::Engine writer = bpOut.Open("BPConstFold.bp", adios2::Mode::Write);
    writer.BeginStep();
    writer.Put(A, simA.data());
    writer.EndStep();
    writer.Close();

    adios2::IO bpIn = adios.DeclareIO("BPConstFoldRead");
    adios2::Engine reader = bpIn.Open("BPConstFold.bp", adios2::Mode::Read);
    reader.BeginStep();
    std::vector<double> readFold, readFold2;
    reader.Get(bpIn.InquireVariable<double>("derFold"), readFold);
    reader.Get(bpIn.InquireVariable<double>("derFold2"), readFold2);
    reader.EndStep();

    double epsilon = 0.01;
    for (size_t i = 0; i < N; ++i)
    {
        EXPECT_NEAR(readFold[i], 7.0 * simA[i], epsilon);
        EXPECT_NEAR(readFold2[i], 8.0 * simA[i], epsilon);
    }
    reader.Close();
}

TEST_P(DerivedCorrectnessP, MixedTypeTest)
{
    adios2::DerivedVarType mode = GetParam();
    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPMixedTypeWrite");

    const size_t N = 10;
    std::vector<float> floatData(N);
    std::vector<double> doubleData(N);
    for (size_t i = 0; i < N; ++i)
    {
        floatData[i] = static_cast<float>(i) * 1.5f;
        doubleData[i] = static_cast<double>(i) * 2.5;
    }

    std::vector<int16_t> intData(N);
    for (size_t i = 0; i < N; ++i)
        intData[i] = static_cast<int16_t>(i * 3);

    auto varF = bpOut.DefineVariable<float>("F", {N}, {0}, {N});
    auto varD = bpOut.DefineVariable<double>("D", {N}, {0}, {N});
    auto varI = bpOut.DefineVariable<int16_t>("I", {N}, {0}, {N});
    // float + double => double output (inline mixed-type dispatch)
    bpOut.DefineDerivedVariable("derAdd", "F + D", mode);
    // float * double => double output (inline mixed-type dispatch)
    bpOut.DefineDerivedVariable("derMul", "F * D", mode);
    // int16 + double => double output (exercises PROMOTE path)
    bpOut.DefineDerivedVariable("derPromote", "I + D", mode);

    adios2::Engine bpFileWriter = bpOut.Open("BPMixedType.bp", adios2::Mode::Write);
    bpFileWriter.BeginStep();
    bpFileWriter.Put(varF, floatData.data());
    bpFileWriter.Put(varD, doubleData.data());
    bpFileWriter.Put(varI, intData.data());
    bpFileWriter.EndStep();
    bpFileWriter.Close();

    {
        adios2::IO bpIn = adios.DeclareIO("BPMixedTypeRead");
        adios2::Engine bpFileReader = bpIn.Open("BPMixedType.bp", adios2::Mode::Read);
        bpFileReader.BeginStep();
        auto varAdd = bpIn.InquireVariable<double>("derAdd");
        auto varMul = bpIn.InquireVariable<double>("derMul");
        auto varProm = bpIn.InquireVariable<double>("derPromote");
        ASSERT_TRUE(varAdd);
        ASSERT_TRUE(varMul);
        ASSERT_TRUE(varProm);

        std::vector<double> readAdd(N), readMul(N), readProm(N);
        bpFileReader.Get(varAdd, readAdd);
        bpFileReader.Get(varMul, readMul);
        bpFileReader.Get(varProm, readProm);
        bpFileReader.EndStep();

        double epsilon = 0.01;
        for (size_t i = 0; i < N; ++i)
        {
            double expectedAdd = static_cast<double>(floatData[i]) + doubleData[i];
            double expectedMul = static_cast<double>(floatData[i]) * doubleData[i];
            double expectedProm = static_cast<double>(intData[i]) + doubleData[i];
            EXPECT_NEAR(readAdd[i], expectedAdd, epsilon);
            EXPECT_NEAR(readMul[i], expectedMul, epsilon);
            EXPECT_NEAR(readProm[i], expectedProm, epsilon);
        }
        bpFileReader.Close();
    }
}

TEST_P(DerivedCorrectnessP, SubSelectionTest)
{
    adios2::DerivedVarType mode = GetParam();
    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPSubSelWrite");

    const size_t Nx = 100, Ny = 100;
    std::vector<float> Ux(Nx * Ny), Uy(Nx * Ny);
    for (size_t i = 0; i < Nx * Ny; ++i)
    {
        Ux[i] = static_cast<float>(i) * 0.1f;
        Uy[i] = static_cast<float>(i) * 0.2f;
    }

    auto varUx = bpOut.DefineVariable<float>("Ux", {Nx, Ny}, {0, 0}, {Nx, Ny});
    auto varUy = bpOut.DefineVariable<float>("Uy", {Nx, Ny}, {0, 0}, {Nx, Ny});
    bpOut.DefineDerivedVariable("derAdd", "Ux + Uy", mode);

    adios2::Engine bpFileWriter = bpOut.Open("BPSubSel.bp", adios2::Mode::Write);
    bpFileWriter.BeginStep();
    bpFileWriter.Put(varUx, Ux.data());
    bpFileWriter.Put(varUy, Uy.data());
    bpFileWriter.EndStep();
    bpFileWriter.Close();

    {
        // Read a sub-selection of the derived variable
        adios2::IO bpIn = adios.DeclareIO("BPSubSelRead");
        adios2::Engine bpFileReader = bpIn.Open("BPSubSel.bp", adios2::Mode::Read);
        bpFileReader.BeginStep();
        auto varAdd = bpIn.InquireVariable<float>("derAdd");
        ASSERT_TRUE(varAdd);

        // Request a sub-region: rows 10-19, cols 20-29
        size_t selNx = 10, selNy = 10;
        size_t startX = 10, startY = 20;
        varAdd.SetSelection({{startX, startY}, {selNx, selNy}});

        std::vector<float> readAdd(selNx * selNy);
        bpFileReader.Get(varAdd, readAdd);
        bpFileReader.EndStep();

        float epsilon = 0.01f;
        for (size_t x = 0; x < selNx; ++x)
        {
            for (size_t y = 0; y < selNy; ++y)
            {
                size_t globalIdx = (startX + x) * Ny + (startY + y);
                float expected = Ux[globalIdx] + Uy[globalIdx];
                EXPECT_NEAR(readAdd[x * selNy + y], expected, epsilon);
            }
        }
        bpFileReader.Close();
    }
}

TEST_P(DerivedCorrectnessP, CurlSubSelectionTest)
{
    const size_t Nx = 25, Ny = 70, Nz = 13;
    float error_limit = 0.0000001f;
    adios2::DerivedVarType mode = GetParam();
    std::cout << "Mode is " << mode << std::endl;

    std::vector<float> simArray1(Nx * Ny * Nz);
    std::vector<float> simArray2(Nx * Ny * Nz);
    std::vector<float> simArray3(Nx * Ny * Nz);
    for (size_t i = 0; i < Nx; ++i)
    {
        for (size_t j = 0; j < Ny; ++j)
        {
            for (size_t k = 0; k < Nz; ++k)
            {
                size_t idx = (i * Ny * Nz) + (j * Nz) + k;
                float x = static_cast<float>(i);
                float y = static_cast<float>(j);
                float z = static_cast<float>(k);
                simArray1[idx] = (6 * x * y) + (7 * z);
                simArray2[idx] = (4 * x * z) + powf(y, 2);
                simArray3[idx] = sqrtf(z) + (2 * x * y);
            }
        }
    }

    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPCurlSubSelWrite");
    std::vector<std::string> varname = {"sim4/VX", "sim4/VY", "sim4/VZ"};
    std::string derivedname = "derived/curlSubSel";

    auto VX = bpOut.DefineVariable<float>(varname[0], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    auto VY = bpOut.DefineVariable<float>(varname[1], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    auto VZ = bpOut.DefineVariable<float>(varname[2], {Nx, Ny, Nz}, {0, 0, 0}, {Nx, Ny, Nz});
    // clang-format off
    bpOut.DefineDerivedVariable(derivedname,
                                "Vx =" + varname[0] + " \n"
                                "Vy =" + varname[1] + " \n"
                                "Vz =" + varname[2] + " \n"
                                "curl(Vx,Vy,Vz)",
                                mode);
    // clang-format on
    std::string filename = "ADIOS2BPWriteDerivedCurlSubSel.bp";
    adios2::Engine bpFileWriter = bpOut.Open(filename, adios2::Mode::Write);

    bpFileWriter.BeginStep();
    bpFileWriter.Put(VX, simArray1.data());
    bpFileWriter.Put(VY, simArray2.data());
    bpFileWriter.Put(VZ, simArray3.data());
    bpFileWriter.EndStep();
    bpFileWriter.Close();

    // Read a sub-selection of the curl output
    const size_t selX = 5, selY = 10, selZ = 2;
    const size_t selNx = 10, selNy = 20, selNz = 5;

    adios2::IO bpIn = adios.DeclareIO("BPCurlSubSelRead");
    adios2::Engine bpFileReader = bpIn.Open(filename, adios2::Mode::Read);
    bpFileReader.BeginStep();
    auto varCurl = bpIn.InquireVariable<float>(derivedname);
    ASSERT_TRUE(varCurl);

    EXPECT_EQ(varCurl.Shape().size(), 4);
    EXPECT_EQ(varCurl.Shape()[0], Nx);
    EXPECT_EQ(varCurl.Shape()[1], Ny);
    EXPECT_EQ(varCurl.Shape()[2], Nz);
    EXPECT_EQ(varCurl.Shape()[3], 3);

    // Select an interior sub-region: all 3 components
    varCurl.SetSelection({{selX, selY, selZ, 0}, {selNx, selNy, selNz, 3}});
    std::vector<float> readCurl(selNx * selNy * selNz * 3);
    bpFileReader.Get(varCurl, readCurl);
    bpFileReader.EndStep();

    double sum_x = 0, sum_y = 0, sum_z = 0;
    for (size_t i = 0; i < selNx; ++i)
    {
        for (size_t j = 0; j < selNy; ++j)
        {
            for (size_t k = 0; k < selNz; ++k)
            {
                size_t idx = (i * selNy * selNz) + (j * selNz) + k;
                float x = static_cast<float>(selX + i);
                float y = static_cast<float>(selY + j);
                float z = static_cast<float>(selZ + k);
                float curl_x = -(2 * x);
                float curl_y = 7 - (2 * y);
                float curl_z = (4 * z) - (6 * x);
                float err_x = fabs(curl_x - readCurl[3 * idx]) /
                              (fabs(curl_x) < 1 ? (1 + fabs(curl_x)) : fabs(curl_x));
                float err_y = fabs(curl_y - readCurl[3 * idx + 1]) /
                              (fabs(curl_y) < 1 ? (1 + fabs(curl_y)) : fabs(curl_y));
                float err_z = fabs(curl_z - readCurl[3 * idx + 2]) /
                              (fabs(curl_z) < 1 ? (1 + fabs(curl_z)) : fabs(curl_z));
                sum_x += err_x;
                sum_y += err_y;
                sum_z += err_z;
            }
        }
    }
    bpFileReader.Close();
    EXPECT_LT(sum_x / (selNx * selNy * selNz), error_limit);
    EXPECT_LT(sum_y / (selNx * selNy * selNz), error_limit);
    EXPECT_LT(sum_z / (selNx * selNy * selNz), error_limit);
}

TEST_P(DerivedCorrectnessP, AddOperationTest)
{
    adios2::DerivedVarType mode = GetParam();
    adios2::ADIOS adios;
    adios2::IO bpOut = adios.DeclareIO("BPDerivedOperation");
    bpOut.SetEngine("BP5");

    const size_t N = 10000;
    std::vector<double> simArray1(N), simArray2(N);
    for (size_t i = 0; i < N; ++i)
    {
        simArray1[i] = static_cast<double>(i % 100);
        simArray2[i] = 1.0;
    }
    auto U = bpOut.DefineVariable<double>("var1", {N}, {0}, {N});
    auto V = bpOut.DefineVariable<double>("var2", {N}, {0}, {N});
    auto derived = bpOut.DefineDerivedVariable("derived", "x = var1 \n y = var2 \n x + y", mode);
    EXPECT_TRUE(derived);
    EXPECT_EQ(derived.Name(), "derived");
    EXPECT_EQ(derived.Type(), mode);

#ifdef ADIOS2_HAVE_BZIP2
    const std::string opType = "bzip2";
#else
    const std::string opType = "null";
#endif
    if (mode != adios2::DerivedVarType::StoreData)
    {
        EXPECT_THROW(derived.AddOperation(opType), std::invalid_argument);
        EXPECT_EQ(derived.Operations().size(), 0);
        return;
    }
    derived.AddOperation(opType);
    auto ops = derived.Operations();
    ASSERT_EQ(ops.size(), 1);
    EXPECT_EQ(ops[0].Type(), opType);

    adios2::Engine bpFileWriter = bpOut.Open("BPDerivedOperation.bp", adios2::Mode::Write);
    bpFileWriter.BeginStep();
    bpFileWriter.Put(U, simArray1.data());
    bpFileWriter.Put(V, simArray2.data());
    bpFileWriter.EndStep();
    bpFileWriter.Close();

#ifdef ADIOS2_HAVE_BZIP2
    // var1 and var2 are stored raw, the compressed derived data adds little
    std::ifstream dataFile("BPDerivedOperation.bp/data.0", std::ios::binary | std::ios::ate);
    ASSERT_TRUE(dataFile.good());
    const size_t rawInputs = 2 * N * sizeof(double);
    EXPECT_LT(static_cast<size_t>(dataFile.tellg()), rawInputs + N * sizeof(double) / 2);
#endif

    adios2::IO bpIn = adios.DeclareIO("BPDerivedOperationRead");
    adios2::Engine bpFileReader = bpIn.Open("BPDerivedOperation.bp", adios2::Mode::Read);
    bpFileReader.BeginStep();
    auto derVar = bpIn.InquireVariable<double>("derived");
    ASSERT_TRUE(derVar);
    std::vector<double> readDerived;
    bpFileReader.Get(derVar, readDerived, adios2::Mode::Sync);
    bpFileReader.EndStep();
    bpFileReader.Close();

    ASSERT_EQ(readDerived.size(), N);
    for (size_t i = 0; i < N; ++i)
    {
        EXPECT_EQ(readDerived[i], simArray1[i] + simArray2[i]);
    }

    derived.RemoveOperations();
    EXPECT_EQ(derived.Operations().size(), 0);
}

INSTANTIATE_TEST_SUITE_P(DerivedCorrectness, DerivedCorrectnessP,
                         ::testing::Values(adios2::DerivedVarType::StatsOnly,
                                           adios2::DerivedVarType::ExpressionString,
                                           adios2::DerivedVarType::StoreData));
int main(int argc, char **argv)
{
    int result;
    ::testing::InitGoogleTest(&argc, argv);

    result = RUN_ALL_TESTS();

    return result;
}
