/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Checks that the metadata BP5Serializer produces can be decoded in place by
 * a reader on the same platform, i.e. that the writer lays out its metadata
 * fields the way FFS localizes them on the reader side.
 */

#include <complex>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <adios2/core/ADIOS.h>
#include <adios2/core/IO.h>
#include <adios2/core/Variable.h>
#include <adios2/toolkit/format/bp5/BP5Serializer.h>
#include <adios2/toolkit/format/buffer/malloc/MallocV.h>

#include "ffs.h"
#include "fm.h"

#include <gtest/gtest.h>

using namespace adios2;

class BP5MetadataLayout : public ::testing::Test
{
protected:
    FMContext fmc = create_local_FMcontext();
    FFSContext ffsc = create_FFSContext_FM(fmc);

    ~BP5MetadataLayout()
    {
        free_FFSContext(ffsc);
        free_FMcontext(fmc);
    }

    void LoadMetaMeta(const std::vector<format::BP5Base::MetaMetaInfoBlock> &Blocks)
    {
        for (const auto &MM : Blocks)
        {
            char *ID = (char *)malloc(MM.MetaMetaIDLen);
            char *Info = (char *)malloc(MM.MetaMetaInfoLen);
            memcpy(ID, MM.MetaMetaID, MM.MetaMetaIDLen);
            memcpy(Info, MM.MetaMetaInfo, MM.MetaMetaInfoLen);
            load_external_format_FMcontext(fmc, ID, (int)MM.MetaMetaIDLen, Info);
            free(ID);
        }
    }

    /* the reader's conversion setup, as in BP5Deserializer::BufferMetaMetaPrep */
    bool InPlace(char *Block)
    {
        FFSTypeHandle Handle = FFSTypeHandle_from_encode(ffsc, Block);
        EXPECT_NE(Handle, nullptr);
        if (!Handle)
            return false;
        if (!FFShas_conversion(Handle))
        {
            FMStructDescList List =
                FMcopy_struct_list(format_list_of_FMFormat(FMformat_from_ID(fmc, Block)));
            FMlocalize_structs(List);
            establish_conversion(ffsc, Handle, List);
            FMfree_struct_list(List);
        }
        return FFSdecode_in_place_possible(Handle);
    }
};

template <class T>
static void PutScalar(format::BP5Serializer &S, core::IO &io, const std::string &Name, T Value)
{
    auto &V = io.DefineVariable<T>(Name);
    S.Marshal(&V, Name.c_str(), V.m_Type, V.m_ElementSize, 0, nullptr, nullptr, nullptr, &Value,
              true, nullptr);
}

template <class T>
static void PutArray(format::BP5Serializer &S, core::IO &io, const std::string &Name,
                     const std::vector<T> &Data)
{
    const size_t N = Data.size(), Zero = 0;
    auto &V = io.DefineVariable<T>(Name, {N}, {0}, {N});
    S.Marshal(&V, Name.c_str(), V.m_Type, V.m_ElementSize, 1, &N, &N, &Zero, Data.data(), true,
              nullptr);
}

TEST_F(BP5MetadataLayout, InPlaceDecode)
{
    core::ADIOS adios("C++");
    core::IO &io = adios.DeclareIO("layout");
    format::BP5Serializer S;

    /* interleave small scalars with array records so padding matters */
    S.InitStep(new format::MallocV("test", true));
    PutScalar<int8_t>(S, io, "i8", 1);
    PutArray<double>(S, io, "ad", {1.0, 2.0, 3.0});
    PutScalar<int16_t>(S, io, "i16", 2);
    PutArray<int8_t>(S, io, "a8", {1, 2, 3});
    PutScalar<float>(S, io, "f", 3.0f);
    PutScalar<std::complex<double>>(S, io, "cd", {1.0, 2.0});
    PutScalar<int8_t>(S, io, "i8b", 4);
    PutScalar<std::complex<float>>(S, io, "cf", {1.0f, 2.0f});
    PutArray<std::complex<double>>(S, io, "acd", {{1.0, 2.0}});
    PutScalar<int32_t>(S, io, "i32", 5);
    PutScalar<long double>(S, io, "ld", 6.0L);
    PutArray<long double>(S, io, "ald", {1.0L, 2.0L});
    PutScalar<uint64_t>(S, io, "u64", 7);
    {
        auto &V = io.DefineVariable<std::string>("s");
        std::string Value = "hello";
        void *P = &Value[0];
        S.Marshal(&V, "s", V.m_Type, V.m_ElementSize, 0, nullptr, nullptr, nullptr, &P, true,
                  nullptr);
    }
    int8_t AttrI8 = 1;
    std::complex<double> AttrCD(1.0, 2.0);
    double AttrD = 1.0;
    S.MarshalAttribute("attr_i8", DataType::Int8, sizeof(AttrI8), (size_t)-1, &AttrI8);
    S.MarshalAttribute("attr_cd", DataType::DoubleComplex, sizeof(AttrCD), (size_t)-1, &AttrCD);
    S.MarshalAttribute("attr_d", DataType::Double, sizeof(AttrD), (size_t)-1, &AttrD);

    auto TS = S.CloseTimestep(0);
    delete TS.DataBuffer;
    LoadMetaMeta(TS.NewMetaMetaBlocks);
    EXPECT_TRUE(InPlace(TS.MetaEncodeBuffer->Data())) << "step 0 metadata";
    ASSERT_TRUE(TS.AttributeEncodeBuffer);
    EXPECT_TRUE(InPlace(TS.AttributeEncodeBuffer->Data())) << "step 0 attributes";

    /* a variable first written on a later step appends to the layout */
    S.InitStep(new format::MallocV("test", true));
    PutScalar<int8_t>(S, io, "i8c", 8);
    PutArray<float>(S, io, "af", {1.0f, 2.0f});
    auto TS1 = S.CloseTimestep(1);
    delete TS1.DataBuffer;
    LoadMetaMeta(TS1.NewMetaMetaBlocks);
    EXPECT_TRUE(InPlace(TS1.MetaEncodeBuffer->Data())) << "step 1 metadata";
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
