/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ADIOS2_TOOLKIT_FORMAT_BP5_BP5BASE_H_
#define ADIOS2_TOOLKIT_FORMAT_BP5_BP5BASE_H_

#include <stdint.h>

#include "adios2/core/Attribute.h"
#include "adios2/core/IO.h"
#include "adios2/toolkit/format/buffer/BufferV.h"
#include "adios2/toolkit/format/buffer/heap/BufferSTL.h"
#include "atl.h"
#include "ffs.h"
#include "fm.h"
#ifdef _WIN32
#pragma warning(disable : 4250)
#endif

namespace adios2
{
namespace format
{

// BP5 metadata dims are fixed-width uint64_t (platform-independent layout); the
// in-memory index math is size_t. These convert at that single seam: on 64-bit
// (size_t == uint64_t) they alias src with no copy; on 32-bit they materialize a
// converted copy (truncating dims > size_t, the documented 32-bit limitation).
// Returns nullptr for nullptr src (local arrays have no Shape/Offsets).

// Caller-owned storage: scratch must outlive the returned pointer.
inline size_t *BP5DimsToSizeT(uint64_t *src, size_t n, std::vector<size_t> &scratch)
{
    if (!src)
        return nullptr;
    if (sizeof(size_t) == sizeof(uint64_t))
        return reinterpret_cast<size_t *>(src);
    scratch.assign(src, src + n);
    return scratch.data();
}

// MinVarInfo-owned storage: lives for the MVI's lifetime (freed with it). vector
// move preserves the buffer, so earlier .data() pointers survive OwnedDims growth.
inline const size_t *BP5MVIOwnDims(MinVarInfo *MV, uint64_t *src, size_t n)
{
    if (!src)
        return nullptr;
    if (sizeof(size_t) == sizeof(uint64_t))
        return reinterpret_cast<size_t *>(src);
    MV->OwnedDims.emplace_back(src, src + n);
    return MV->OwnedDims.back().data();
}

class BP5Base
{
public:
    BP5Base();

    struct MetaMetaInfoBlock
    {
        char *MetaMetaInfo;
        uint64_t MetaMetaInfoLen;
        char *MetaMetaID;
        uint64_t MetaMetaIDLen;
    };

/* All metadata integers are fixed-width uint64_t so the on-disk/serialized layout
 * is identical on 32- and 64-bit platforms (cross-bitness portability). Values
 * larger than size_t are truncated when used as in-memory indices on 32-bit. */
#define BASE_FIELDS                                                                                \
    uint64_t Dims;               /* How many dimensions does this array have */                    \
    uint64_t BlockCount;         /* How many blocks are written   */                               \
    uint64_t DBCount;            /* Dimens * BlockCount   */                                       \
    uint64_t *Shape;             /* Global dimensionality  [Dims] NULL for local */                \
    uint64_t *Count;             /* Per-block Counts    [DBCount] */                               \
    uint64_t *Offsets;           /* Per-block Offsets   [DBCount] NULL for local */                \
    uint64_t *DataBlockLocation; /* Per-block Offset in PG [BlockCount] */

    typedef struct _MetaArrayRec
    {
        BASE_FIELDS
    } MetaArrayRec;

    typedef struct _MetaArrayRecOperator
    {
        BASE_FIELDS
        uint64_t *DataBlockSize; // Per-block Lengths [BlockCount]
    } MetaArrayRecOperator;

    typedef struct _MetaArrayRecMM
    {
        BASE_FIELDS
        char *MinMax; // char[TYPESIZE][BlockCount]  varies by type
    } MetaArrayRecMM;

    typedef struct _MetaArrayRecOperatorMM
    {
        BASE_FIELDS
        uint64_t *DataBlockSize; // Per-block Lengths [BlockCount]
        char *MinMax;            // char[TYPESIZE][BlockCount]  varies by type
    } MetaArrayRecOperatorMM;

#undef BASE_FIELDS

    struct BP5MetadataInfoStruct
    {
        uint64_t BitFieldCount;
        uint64_t *BitField;
        uint64_t DataBlockSize;
    };

    struct PrimitiveTypeAttr
    {
        const char *Name = NULL;
        uint64_t TotalElementSize = 0;
        char *Values;
    };

    struct StringArrayAttr
    {
        const char *Name = NULL;
        uint64_t ElementCount = 0;
        const char **Values = NULL;
    };

    struct BP5AttrStruct
    {
        uint64_t PrimAttrCount = 0;
        struct PrimitiveTypeAttr *PrimAttrs =
            (struct PrimitiveTypeAttr *)malloc(sizeof(struct PrimitiveTypeAttr));
        uint64_t StrAttrCount = 0;
        struct StringArrayAttr *StrAttrs =
            (struct StringArrayAttr *)malloc(sizeof(struct StringArrayAttr));
    };

    size_t DataTypeSize[(int)DataType::Struct + 1] = {
        0,                   // None
        1,                   // Int8
        2,                   // Int16
        4,                   // Int32
        8,                   // Int64
        1,                   // UInt8
        2,                   // UInt16
        4,                   // UInt32
        8,                   // UInt64
        sizeof(float),       // Float
        sizeof(double),      // Double
        sizeof(long double), // LongDouble
        sizeof(cfloat),      // FloatComplex
        sizeof(cdouble),     // DoubleComplex
        0,                   // String
        1,                   // Char
        0,                   // Struct
    };

    FMField prim_attr_field_list[4] = {
        {"name", "string", sizeof(char *), FMOffset(PrimitiveTypeAttr *, Name)},
        {"TotalElementSize", "integer", sizeof(uint64_t),
         FMOffset(PrimitiveTypeAttr *, TotalElementSize)},
        {"Values", "char[TotalElementSize]", 1, FMOffset(PrimitiveTypeAttr *, Values)},
        {NULL, NULL, 0, 0}};

    FMField string_attr_field_list[4] = {
        {"name", "string", sizeof(char *), FMOffset(StringArrayAttr *, Name)},
        {"ElementCount", "integer", sizeof(uint64_t), FMOffset(StringArrayAttr *, ElementCount)},
        {"Values", "string[ElementCount]", sizeof(char *), FMOffset(StringArrayAttr *, Values)},
        {NULL, NULL, 0, 0}};

    FMField bp5_attr_field_list[5] = {
        {"PrimAttrCount", "integer", sizeof(uint64_t), FMOffset(BP5AttrStruct *, PrimAttrCount)},
        {"PrimAttrs", "PrimAttr[PrimAttrCount]", sizeof(PrimitiveTypeAttr),
         FMOffset(BP5AttrStruct *, PrimAttrs)},
        {"StrAttrCount", "integer", sizeof(uint64_t), FMOffset(BP5AttrStruct *, StrAttrCount)},
        {"StrAttrs", "StrAttr[StrAttrCount]", sizeof(StringArrayAttr),
         FMOffset(BP5AttrStruct *, StrAttrs)},
        {NULL, NULL, 0, 0}};

    FMStructDescRec attr_struct_list[4] = {
        {"GenericAttributes", bp5_attr_field_list, sizeof(BP5AttrStruct), NULL},
        {"PrimAttr", prim_attr_field_list, sizeof(PrimitiveTypeAttr), NULL},
        {"StrAttr", string_attr_field_list, sizeof(StringArrayAttr), NULL},
        {NULL, NULL, 0, NULL}};

    void BP5BitfieldSet(struct BP5MetadataInfoStruct *MBase, int Bit) const;
    int BP5BitfieldTest(struct BP5MetadataInfoStruct *MBase, int Bit) const;
    FMField *MetaArrayRecListPtr;
    FMField *MetaArrayRecOperatorListPtr;
    FMField *MetaArrayRecMM1ListPtr;
    FMField *MetaArrayRecOperatorMM1ListPtr;
    FMField *MetaArrayRecMM2ListPtr;
    FMField *MetaArrayRecOperatorMM2ListPtr;
    FMField *MetaArrayRecMM4ListPtr;
    FMField *MetaArrayRecOperatorMM4ListPtr;
    FMField *MetaArrayRecMM8ListPtr;
    FMField *MetaArrayRecOperatorMM8ListPtr;
    FMField *MetaArrayRecMM16ListPtr;
    FMField *MetaArrayRecOperatorMM16ListPtr;
};
} // end namespace format
} // end namespace adios2

#endif /* ADIOS2_UTILITIES_FORMAT_B5_BP5Base_H_ */
