/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ios>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <adios2/common/ADIOSTypes.h>
#include <adios2/helper/adiosCommDummy.h>
#include <adios2/toolkit/transport/file/FileAWSSDK.h>

#include <aws/core/Aws.h>
#include <aws/core/auth/AWSCredentialsProviderChain.h>
#include <aws/s3/S3Client.h>
#include <aws/s3/model/DeleteObjectRequest.h>
#include <aws/s3/model/PutObjectRequest.h>

#include <gtest/gtest.h>

namespace adios2
{
namespace unit
{

class AWSSDKTransportTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        const char *endpoint = std::getenv("ADIOS2_S3_ENDPOINT");
        m_Endpoint = endpoint ? endpoint : "http://localhost:9000";
    }

    std::string m_Endpoint;
};

// Test basic write and read with S3 transport
TEST_F(AWSSDKTransportTest, DISABLED_WriteReadBasic)
{
    const std::string objectPath = "testbucket/test_basic.dat";
    constexpr size_t dataSize = 100;

    // Create test data with known pattern
    std::vector<uint8_t> dataWrite(dataSize);
    for (size_t i = 0; i < dataSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>(i);
    }

    helper::Comm comm = helper::CommDummy();

    // Write
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);
        transport->Write(reinterpret_cast<char *>(dataWrite.data()), dataWrite.size());
        transport->Close();
    }

    // Read and verify
    std::vector<uint8_t> dataRead(dataSize);
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Read);

        size_t fileSize = transport->GetSize();
        ASSERT_EQ(fileSize, dataSize) << "File size mismatch";

        transport->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size());
        transport->Close();
    }

    // Verify all bytes
    for (size_t i = 0; i < dataSize; ++i)
    {
        EXPECT_EQ(dataWrite[i], dataRead[i]) << "Mismatch at byte " << i;
    }
}

// Test multipart upload with large data (>5MB minimum part size)
TEST_F(AWSSDKTransportTest, DISABLED_WriteReadLarge)
{
    const std::string objectPath = "testbucket/test_large.dat";
    constexpr size_t dataSize = 15 * 1024 * 1024; // 15 MB - triggers multipart upload

    // Create test data with known pattern
    std::vector<uint8_t> dataWrite(dataSize);
    for (size_t i = 0; i < dataSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>((i * 7) % 256);
    }

    helper::Comm comm = helper::CommDummy();

    // Write
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        params["min_part_size"] = "5mb";
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);
        transport->Write(reinterpret_cast<char *>(dataWrite.data()), dataWrite.size());
        transport->Close();
    }

    // Read and verify
    std::vector<uint8_t> dataRead(dataSize);
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Read);

        size_t fileSize = transport->GetSize();
        ASSERT_EQ(fileSize, dataSize) << "File size mismatch";

        transport->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size());
        transport->Close();
    }

    // Verify all bytes
    for (size_t i = 0; i < dataSize; ++i)
    {
        EXPECT_EQ(dataWrite[i], dataRead[i]) << "Mismatch at byte " << i;
    }
}

// Test many small writes that accumulate in buffer before upload
// This exercises the buffer accumulation logic
TEST_F(AWSSDKTransportTest, DISABLED_ManySmallWrites)
{
    const std::string objectPath = "testbucket/test_manysmall.dat";
    constexpr size_t writeSize = 100 * 1024; // 100 KB per write
    constexpr size_t numWrites = 120;        // 12 MB total (triggers 2 part uploads)
    constexpr size_t totalSize = writeSize * numWrites;

    // Create test data with unique pattern
    std::vector<uint8_t> dataWrite(totalSize);
    for (size_t i = 0; i < totalSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>((i * 13 + i / 1000) % 256);
    }

    helper::Comm comm = helper::CommDummy();

    // Write in many small chunks - buffer should accumulate to 5MB then upload
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        params["min_part_size"] = "5mb";
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);

        for (size_t i = 0; i < numWrites; ++i)
        {
            transport->Write(reinterpret_cast<char *>(dataWrite.data() + i * writeSize), writeSize);
        }

        transport->Close();
    }

    // Read and verify
    std::vector<uint8_t> dataRead(totalSize);
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Read);

        size_t fileSize = transport->GetSize();
        ASSERT_EQ(fileSize, totalSize) << "File size mismatch";

        transport->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size());
        transport->Close();
    }

    // Verify all bytes
    for (size_t i = 0; i < totalSize; ++i)
    {
        EXPECT_EQ(dataWrite[i], dataRead[i]) << "Mismatch at byte " << i;
    }
}

// Test mixed size writes - alternating small and large
// This exercises buffer filling + direct upload paths
TEST_F(AWSSDKTransportTest, DISABLED_MixedSizeWrites)
{
    const std::string objectPath = "testbucket/test_mixed.dat";

    // Pattern: small, large, small, large, small
    // 1MB + 8MB + 500KB + 6MB + 2MB = 17.5 MB
    const std::vector<size_t> writeSizes = {
        1 * 1024 * 1024, // 1 MB - goes to buffer
        8 * 1024 * 1024, // 8 MB - fills buffer, uploads part, remainder to buffer
        500 * 1024,      // 500 KB - accumulates in buffer
        6 * 1024 * 1024, // 6 MB - triggers upload
        2 * 1024 * 1024  // 2 MB - remainder in buffer, flushed on close
    };

    size_t totalSize = 0;
    for (auto s : writeSizes)
    {
        totalSize += s;
    }

    // Create test data
    std::vector<uint8_t> dataWrite(totalSize);
    for (size_t i = 0; i < totalSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>((i * 7 + i / 10000) % 256);
    }

    helper::Comm comm = helper::CommDummy();

    // Write with mixed sizes
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        params["min_part_size"] = "5mb";
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);

        size_t offset = 0;
        for (size_t writeSize : writeSizes)
        {
            transport->Write(reinterpret_cast<char *>(dataWrite.data() + offset), writeSize);
            offset += writeSize;
        }

        transport->Close();
    }

    // Read and verify
    std::vector<uint8_t> dataRead(totalSize);
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Read);

        size_t fileSize = transport->GetSize();
        ASSERT_EQ(fileSize, totalSize) << "File size mismatch";

        transport->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size());
        transport->Close();
    }

    // Verify all bytes
    for (size_t i = 0; i < totalSize; ++i)
    {
        EXPECT_EQ(dataWrite[i], dataRead[i]) << "Mismatch at byte " << i;
    }
}

// Test writes at exact part size boundaries
TEST_F(AWSSDKTransportTest, DISABLED_BoundaryWrites)
{
    const std::string objectPath = "testbucket/test_boundary.dat";
    constexpr size_t partSize = 5 * 1024 * 1024; // 5 MB part size

    // Write exactly 3 parts worth of data in various boundary-hitting patterns
    constexpr size_t totalSize = partSize * 3; // 15 MB

    std::vector<uint8_t> dataWrite(totalSize);
    for (size_t i = 0; i < totalSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>((i * 11) % 256);
    }

    helper::Comm comm = helper::CommDummy();

    // Write in chunks that hit boundaries:
    // - Exactly partSize (fills buffer exactly, triggers upload)
    // - partSize - 1 byte (just under, stays in buffer)
    // - 1 byte (completes the part)
    // - partSize + 1 (overflows by 1 byte)
    // - remaining
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        params["min_part_size"] = "5mb";
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);

        size_t offset = 0;

        // Write exactly one part
        transport->Write(reinterpret_cast<char *>(dataWrite.data() + offset), partSize);
        offset += partSize;

        // Write part - 1 byte (stays in buffer)
        transport->Write(reinterpret_cast<char *>(dataWrite.data() + offset), partSize - 1);
        offset += partSize - 1;

        // Write 1 byte (completes the buffered part)
        transport->Write(reinterpret_cast<char *>(dataWrite.data() + offset), 1);
        offset += 1;

        // Write remaining
        transport->Write(reinterpret_cast<char *>(dataWrite.data() + offset), totalSize - offset);

        transport->Close();
    }

    // Read and verify
    std::vector<uint8_t> dataRead(totalSize);
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Read);

        size_t fileSize = transport->GetSize();
        ASSERT_EQ(fileSize, totalSize) << "File size mismatch";

        transport->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size());
        transport->Close();
    }

    for (size_t i = 0; i < totalSize; ++i)
    {
        EXPECT_EQ(dataWrite[i], dataRead[i]) << "Mismatch at byte " << i;
    }
}

// Test very small writes (1 KB each) - stress test buffer accumulation
TEST_F(AWSSDKTransportTest, DISABLED_VerySmallWrites)
{
    const std::string objectPath = "testbucket/test_verysmall.dat";
    constexpr size_t writeSize = 1024; // 1 KB per write
    constexpr size_t numWrites = 6000; // 6 MB total
    constexpr size_t totalSize = writeSize * numWrites;

    std::vector<uint8_t> dataWrite(totalSize);
    for (size_t i = 0; i < totalSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>((i * 17 + i / 100) % 256);
    }

    helper::Comm comm = helper::CommDummy();

    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        params["min_part_size"] = "5mb";
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);

        for (size_t i = 0; i < numWrites; ++i)
        {
            transport->Write(reinterpret_cast<char *>(dataWrite.data() + i * writeSize), writeSize);
        }

        transport->Close();
    }

    std::vector<uint8_t> dataRead(totalSize);
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Read);

        size_t fileSize = transport->GetSize();
        ASSERT_EQ(fileSize, totalSize) << "File size mismatch";

        transport->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size());
        transport->Close();
    }

    for (size_t i = 0; i < totalSize; ++i)
    {
        EXPECT_EQ(dataWrite[i], dataRead[i]) << "Mismatch at byte " << i;
    }
}

// Test configurable part sizes
TEST_F(AWSSDKTransportTest, DISABLED_PartSizeParameter)
{
    const std::string objectPath = "testbucket/test_partsize.dat";
    constexpr size_t dataSize = 20 * 1024 * 1024; // 20 MB

    // Create test data
    std::vector<uint8_t> dataWrite(dataSize);
    for (size_t i = 0; i < dataSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>((i * 17) % 256);
    }

    helper::Comm comm = helper::CommDummy();

    // Write with 6MB part size (should create multiple parts)
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        params["min_part_size"] = "6mb";
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);
        transport->Write(reinterpret_cast<char *>(dataWrite.data()), dataWrite.size());
        transport->Close();
    }

    // Read and verify
    std::vector<uint8_t> dataRead(dataSize);
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Read);

        size_t fileSize = transport->GetSize();
        ASSERT_EQ(fileSize, dataSize) << "File size mismatch";

        transport->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size());
        transport->Close();
    }

    // Verify all bytes
    for (size_t i = 0; i < dataSize; ++i)
    {
        EXPECT_EQ(dataWrite[i], dataRead[i]) << "Mismatch at byte " << i;
    }
}

// Test single-object mode (multipart upload, existing behavior)
TEST_F(AWSSDKTransportTest, DISABLED_SingleObjectMode)
{
    const std::string objectPath = "testbucket/test_singlemode.dat";
    constexpr size_t dataSize = 12 * 1024 * 1024; // 12 MB

    std::vector<uint8_t> dataWrite(dataSize);
    for (size_t i = 0; i < dataSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>((i * 19) % 256);
    }

    helper::Comm comm = helper::CommDummy();

    // Write in single-object mode (multipart upload)
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        params["s3_object_mode"] = "single";
        params["min_part_size"] = "5mb";
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);
        transport->Write(reinterpret_cast<char *>(dataWrite.data()), dataWrite.size());
        transport->Close();
    }

    // Read back (should find single object directly via HeadObject)
    std::vector<uint8_t> dataRead(dataSize);
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Read);

        size_t fileSize = transport->GetSize();
        ASSERT_EQ(fileSize, dataSize) << "File size mismatch";

        transport->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size());
        transport->Close();
    }

    for (size_t i = 0; i < dataSize; ++i)
    {
        EXPECT_EQ(dataWrite[i], dataRead[i]) << "Mismatch at byte " << i;
    }
}

// Test multi-object mode with FinalizeSegment (simulates step boundaries)
TEST_F(AWSSDKTransportTest, DISABLED_MultiObjectFinalizeSegment)
{
    const std::string objectPath = "testbucket/test_finalize.dat";
    constexpr size_t stepSize = 500 * 1024; // 500 KB per "step"
    constexpr size_t numSteps = 5;
    constexpr size_t totalSize = stepSize * numSteps;

    std::vector<uint8_t> dataWrite(totalSize);
    for (size_t i = 0; i < totalSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>((i * 23 + i / 1000) % 256);
    }

    helper::Comm comm = helper::CommDummy();

    // Write with FinalizeSegment after each "step"
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        params["s3_object_mode"] = "multi";
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);

        for (size_t step = 0; step < numSteps; ++step)
        {
            transport->Write(reinterpret_cast<char *>(dataWrite.data() + step * stepSize),
                             stepSize);
            transport->FinalizeSegment();
        }

        transport->Close();
    }

    // Read back via multi-object discovery
    std::vector<uint8_t> dataRead(totalSize);
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Read);

        size_t fileSize = transport->GetSize();
        ASSERT_EQ(fileSize, totalSize) << "File size mismatch";

        transport->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size());
        transport->Close();
    }

    for (size_t i = 0; i < totalSize; ++i)
    {
        EXPECT_EQ(dataWrite[i], dataRead[i]) << "Mismatch at byte " << i;
    }
}

// Test zero-copy large write creates separate objects
TEST_F(AWSSDKTransportTest, DISABLED_MultiObjectZeroCopy)
{
    const std::string objectPath = "testbucket/test_zerocopy_multi.dat";
    constexpr size_t smallSize = 100 * 1024;      // 100 KB buffered
    constexpr size_t largeSize = 2 * 1024 * 1024; // 2 MB direct upload
    constexpr size_t totalSize = smallSize + largeSize;

    std::vector<uint8_t> dataWrite(totalSize);
    for (size_t i = 0; i < totalSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>((i * 31) % 256);
    }

    helper::Comm comm = helper::CommDummy();

    // Write: small buffer + large direct upload = 2 objects
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        params["s3_object_mode"] = "multi";
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);

        // Small write goes to buffer
        transport->Write(reinterpret_cast<char *>(dataWrite.data()), smallSize);
        // Large write: flushes buffer as object 0, uploads large as object 1
        transport->Write(reinterpret_cast<char *>(dataWrite.data() + smallSize), largeSize);

        transport->Close();
    }

    // Read back
    std::vector<uint8_t> dataRead(totalSize);
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Read);

        size_t fileSize = transport->GetSize();
        ASSERT_EQ(fileSize, totalSize) << "File size mismatch";

        transport->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size());
        transport->Close();
    }

    for (size_t i = 0; i < totalSize; ++i)
    {
        EXPECT_EQ(dataWrite[i], dataRead[i]) << "Mismatch at byte " << i;
    }
}

// Test read spanning object boundaries (safety net — doesn't happen in BP5)
TEST_F(AWSSDKTransportTest, DISABLED_MultiObjectCrossBoundaryRead)
{
    const std::string objectPath = "testbucket/test_crossread.dat";
    constexpr size_t stepSize = 1000; // small objects for easy boundary testing
    constexpr size_t numSteps = 4;
    constexpr size_t totalSize = stepSize * numSteps; // 4000 bytes

    std::vector<uint8_t> dataWrite(totalSize);
    for (size_t i = 0; i < totalSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>(i % 256);
    }

    helper::Comm comm = helper::CommDummy();

    // Write 4 objects of 1000 bytes each
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        params["s3_object_mode"] = "multi";
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);
        for (size_t step = 0; step < numSteps; ++step)
        {
            transport->Write(reinterpret_cast<char *>(dataWrite.data() + step * stepSize),
                             stepSize);
            transport->FinalizeSegment();
        }
        transport->Close();
    }

    // Read spanning object boundary: bytes 800-1200 (spans object 0 and 1)
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Read);

        constexpr size_t readStart = 800;
        constexpr size_t readSize = 400; // crosses boundary at 1000
        std::vector<uint8_t> crossRead(readSize);

        transport->Read(reinterpret_cast<char *>(crossRead.data()), readSize, readStart);

        for (size_t i = 0; i < readSize; ++i)
        {
            EXPECT_EQ(crossRead[i], dataWrite[readStart + i])
                << "Cross-boundary mismatch at offset " << (readStart + i);
        }

        // Also read spanning 3 objects: bytes 500-2500
        constexpr size_t readStart2 = 500;
        constexpr size_t readSize2 = 2000;
        std::vector<uint8_t> wideRead(readSize2);

        transport->Read(reinterpret_cast<char *>(wideRead.data()), readSize2, readStart2);

        for (size_t i = 0; i < readSize2; ++i)
        {
            EXPECT_EQ(wideRead[i], dataWrite[readStart2 + i])
                << "Wide cross-boundary mismatch at offset " << (readStart2 + i);
        }

        transport->Close();
    }
}

// Test that a read past the objects listed at open waits for the writer to
// add them, as FilePOSIX waits for a file to grow
TEST_F(AWSSDKTransportTest, DISABLED_MultiObjectGrowingRead)
{
    const std::string objectPath = "testbucket/test_growing.dat";
    constexpr size_t segmentSize = 100 * 1024;
    constexpr size_t numSegments = 3;
    constexpr size_t totalSize = segmentSize * numSegments;

    std::vector<uint8_t> dataWrite(totalSize);
    for (size_t i = 0; i < totalSize; ++i)
    {
        dataWrite[i] = static_cast<uint8_t>((i * 7 + i / 999) % 256);
    }

    helper::Comm comm = helper::CommDummy();
    Params params;
    params["endpoint"] = m_Endpoint;
    params["s3_object_mode"] = "multi";

    auto writer = std::make_unique<transport::FileAWSSDK>(comm);
    writer->SetParameters(params);
    writer->Open(objectPath, Mode::Write);
    writer->Write(reinterpret_cast<char *>(dataWrite.data()), segmentSize);
    writer->FinalizeSegment();

    auto reader = std::make_unique<transport::FileAWSSDK>(comm);
    reader->SetParameters(params);
    reader->Open(objectPath, Mode::Read);
    ASSERT_EQ(reader->GetSize(), segmentSize);

    // The rest of the file appears while the reader waits for it
    std::string writeError;
    std::thread writing([&]() {
        try
        {
            for (size_t segment = 1; segment < numSegments; ++segment)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                writer->Write(reinterpret_cast<char *>(dataWrite.data() + segment * segmentSize),
                              segmentSize);
                writer->FinalizeSegment();
            }
        }
        catch (std::exception &e)
        {
            writeError = e.what();
        }
    });
    std::vector<uint8_t> dataRead(totalSize);
    std::string readError;
    try
    {
        reader->Read(reinterpret_cast<char *>(dataRead.data()), totalSize, 0);
    }
    catch (std::exception &e)
    {
        readError = e.what();
    }
    writing.join();
    ASSERT_TRUE(writeError.empty()) << writeError;
    ASSERT_TRUE(readError.empty()) << readError;
    writer->Close();
    reader->Close();

    for (size_t i = 0; i < totalSize; ++i)
    {
        ASSERT_EQ(dataWrite[i], dataRead[i]) << "Mismatch at byte " << i;
    }
}

// Test that with FailOnEOF a read past the objects fails after EOFWaitSecs
TEST_F(AWSSDKTransportTest, DISABLED_MultiObjectFailOnEOF)
{
    const std::string objectPath = "testbucket/test_fail_on_eof.dat";
    constexpr size_t dataSize = 100 * 1024;
    std::vector<uint8_t> dataWrite(dataSize, 3);

    helper::Comm comm = helper::CommDummy();
    Params params;
    params["endpoint"] = m_Endpoint;
    params["s3_object_mode"] = "multi";
    {
        auto writer = std::make_unique<transport::FileAWSSDK>(comm);
        writer->SetParameters(params);
        writer->Open(objectPath, Mode::Write);
        writer->Write(reinterpret_cast<char *>(dataWrite.data()), dataSize);
        writer->Close();
    }

    params["FailOnEOF"] = "true";
    params["EOFWaitSecs"] = "1";
    auto reader = std::make_unique<transport::FileAWSSDK>(comm);
    reader->SetParameters(params);
    reader->Open(objectPath, Mode::Read);

    std::vector<uint8_t> dataRead(2 * dataSize);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_THROW(reader->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size(), 0),
                 std::ios_base::failure);
    const std::chrono::duration<double> waited = std::chrono::steady_clock::now() - start;
    EXPECT_GE(waited.count(), 1.0);
    EXPECT_LT(waited.count(), 10.0);

    // Once the end is confirmed, a further read fails without waiting again
    const auto again = std::chrono::steady_clock::now();
    EXPECT_THROW(reader->Read(reinterpret_cast<char *>(dataRead.data()), dataRead.size(), 0),
                 std::ios_base::failure);
    EXPECT_LT(std::chrono::duration<double>(std::chrono::steady_clock::now() - again).count(), 0.5);
    reader->Close();
}

// Puts and deletes the objects of a multi-object file directly, to change
// them under a reader
class S3Objects
{
public:
    explicit S3Objects(const std::string &endpoint)
    {
        Aws::S3::S3ClientConfiguration config;
        config.endpointOverride = endpoint;
        config.useVirtualAddressing = false;
        config.region = "us-east-1";
#if defined(AWS_SDK_VERSION_MAJOR) &&                                                              \
    (AWS_SDK_VERSION_MAJOR > 1 ||                                                                  \
     (AWS_SDK_VERSION_MAJOR == 1 &&                                                                \
      (AWS_SDK_VERSION_MINOR > 11 ||                                                               \
       (AWS_SDK_VERSION_MINOR == 11 && AWS_SDK_VERSION_PATCH >= 486))))
        config.checksumConfig.requestChecksumCalculation =
            Aws::Client::RequestChecksumCalculation::WHEN_REQUIRED;
#endif
        m_Client = std::make_unique<Aws::S3::S3Client>(
            Aws::Auth::DefaultAWSCredentialsProviderChain().GetAWSCredentials(), config,
            Aws::Client::AWSAuthV4Signer::PayloadSigningPolicy::Never, false);
    }

    void Put(const std::string &key, const std::vector<uint8_t> &data)
    {
        Aws::S3::Model::PutObjectRequest request;
        request.SetBucket("testbucket");
        request.SetKey(key);
        auto body = Aws::MakeShared<Aws::StringStream>("S3Objects");
        body->write(reinterpret_cast<const char *>(data.data()), data.size());
        request.SetBody(body);
        request.SetContentLength(static_cast<long long>(data.size()));
        auto outcome = m_Client->PutObject(request);
        if (!outcome.IsSuccess())
        {
            throw std::runtime_error("couldn't put " + key + ": " +
                                     outcome.GetError().GetMessage());
        }
    }

    void Delete(const std::string &key)
    {
        Aws::S3::Model::DeleteObjectRequest request;
        request.SetBucket("testbucket");
        request.SetKey(key);
        auto outcome = m_Client->DeleteObject(request);
        if (!outcome.IsSuccess())
        {
            throw std::runtime_error("couldn't delete " + key + ": " +
                                     outcome.GetError().GetMessage());
        }
    }

private:
    std::unique_ptr<Aws::S3::S3Client> m_Client;
};

// Writes a multi-object file of one object per segment, segment i filled
// with the value i + 1
static void WriteSegments(const std::string &objectPath, const Params &params,
                          const size_t numSegments, const size_t segmentSize)
{
    helper::Comm comm = helper::CommDummy();
    auto writer = std::make_unique<transport::FileAWSSDK>(comm);
    writer->SetParameters(params);
    writer->Open(objectPath, Mode::Write);
    for (size_t i = 0; i < numSegments; ++i)
    {
        std::vector<uint8_t> segment(segmentSize, static_cast<uint8_t>(i + 1));
        writer->Write(reinterpret_cast<char *>(segment.data()), segment.size());
        writer->FinalizeSegment();
    }
    writer->Close();
}

// Reads [start, start + size) of a file, and returns the error, if any
static std::string TryRead(transport::FileAWSSDK &reader, std::vector<uint8_t> &data,
                           const size_t start)
{
    try
    {
        reader.Read(reinterpret_cast<char *>(data.data()), data.size(), start);
    }
    catch (std::exception &e)
    {
        return e.what();
    }
    return "";
}

// Test that a read fails if an object read previously has changed since, even if
// the objects listed now extend the file
TEST_F(AWSSDKTransportTest, DISABLED_MultiObjectChangedObject)
{
    const std::string objectPath = "testbucket/test_changed_object.dat";
    const std::string key = "test_changed_object.dat.";
    constexpr size_t segmentSize = 1024;

    helper::Comm comm = helper::CommDummy();
    Params params;
    params["endpoint"] = m_Endpoint;
    params["s3_object_mode"] = "multi";
    WriteSegments(objectPath, params, 2, segmentSize);

    params["FailOnEOF"] = "true";
    params["EOFWaitSecs"] = "5";
    auto reader = std::make_unique<transport::FileAWSSDK>(comm);
    reader->SetParameters(params);
    reader->Open(objectPath, Mode::Read);
    std::vector<uint8_t> dataRead(2 * segmentSize);
    ASSERT_EQ(TryRead(*reader, dataRead, 0), "");

    // Same size, different content: only the ETag tells
    S3Objects objects(m_Endpoint);
    objects.Put(key + "1", std::vector<uint8_t>(segmentSize, 0xee));
    objects.Put(key + "2", std::vector<uint8_t>(segmentSize, 3));

    std::vector<uint8_t> next(segmentSize);
    const std::string error = TryRead(*reader, next, 2 * segmentSize);
    EXPECT_NE(error.find("changed while it was open"), std::string::npos) << error;
    reader->Close();
}

// Test that a read fails if the file is written again while it is open
TEST_F(AWSSDKTransportTest, DISABLED_MultiObjectRewritten)
{
    const std::string objectPath = "testbucket/test_rewritten.dat";
    constexpr size_t segmentSize = 1024;

    helper::Comm comm = helper::CommDummy();
    Params params;
    params["endpoint"] = m_Endpoint;
    params["s3_object_mode"] = "multi";
    WriteSegments(objectPath, params, 2, segmentSize);

    Params readParams = params;
    readParams["FailOnEOF"] = "true";
    readParams["EOFWaitSecs"] = "5";
    auto reader = std::make_unique<transport::FileAWSSDK>(comm);
    reader->SetParameters(readParams);
    reader->Open(objectPath, Mode::Read);
    std::vector<uint8_t> dataRead(2 * segmentSize);
    ASSERT_EQ(TryRead(*reader, dataRead, 0), "");

    // A writer deletes the objects, and writes new ones, of other sizes
    WriteSegments(objectPath, params, 4, 3 * segmentSize / 4);

    std::vector<uint8_t> next(segmentSize);
    const std::string error = TryRead(*reader, next, 2 * segmentSize);
    EXPECT_NE(error.find("changed while it was open"), std::string::npos) << error;
    reader->Close();
}

// Test that a listing without an object listed previously isn't used: the read
// past the objects listed previously fails once EOFWaitSecs is over
TEST_F(AWSSDKTransportTest, DISABLED_MultiObjectDroppedObject)
{
    const std::string objectPath = "testbucket/test_dropped_object.dat";
    const std::string key = "test_dropped_object.dat.";
    constexpr size_t segmentSize = 1024;

    helper::Comm comm = helper::CommDummy();
    Params params;
    params["endpoint"] = m_Endpoint;
    params["s3_object_mode"] = "multi";
    WriteSegments(objectPath, params, 2, segmentSize);

    params["FailOnEOF"] = "true";
    params["EOFWaitSecs"] = "1";
    auto reader = std::make_unique<transport::FileAWSSDK>(comm);
    reader->SetParameters(params);
    reader->Open(objectPath, Mode::Read);
    std::vector<uint8_t> dataRead(2 * segmentSize);
    ASSERT_EQ(TryRead(*reader, dataRead, 0), "");

    // Objects 0, 2 and 3 would make a file long enough for the read
    S3Objects objects(m_Endpoint);
    objects.Delete(key + "1");
    objects.Put(key + "2", std::vector<uint8_t>(segmentSize, 3));
    objects.Put(key + "3", std::vector<uint8_t>(segmentSize, 4));

    std::vector<uint8_t> next(segmentSize);
    const auto start = std::chrono::steady_clock::now();
    const std::string error = TryRead(*reader, next, 2 * segmentSize);
    const std::chrono::duration<double> waited = std::chrono::steady_clock::now() - start;
    EXPECT_NE(error, "") << "read " << int(next[0]) << " from a listing without object 1";
    EXPECT_GE(waited.count(), 1.0);
    reader->Close();
}

// Test that a listing with a gap in the object numbers isn't used: the read
// waits for the missing object
TEST_F(AWSSDKTransportTest, DISABLED_MultiObjectSkippedObject)
{
    const std::string objectPath = "testbucket/test_skipped_object.dat";
    const std::string key = "test_skipped_object.dat.";
    constexpr size_t segmentSize = 1024;

    helper::Comm comm = helper::CommDummy();
    Params params;
    params["endpoint"] = m_Endpoint;
    params["s3_object_mode"] = "multi";
    WriteSegments(objectPath, params, 1, segmentSize);

    auto reader = std::make_unique<transport::FileAWSSDK>(comm);
    reader->SetParameters(params);
    reader->Open(objectPath, Mode::Read);
    std::vector<uint8_t> dataRead(segmentSize);
    ASSERT_EQ(TryRead(*reader, dataRead, 0), "");

    // Object 2 appears before object 1
    S3Objects objects(m_Endpoint);
    objects.Put(key + "2", std::vector<uint8_t>(segmentSize, 3));
    std::string putError;
    std::thread putting([&]() {
        try
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            objects.Put(key + "1", std::vector<uint8_t>(segmentSize, 2));
        }
        catch (std::exception &e)
        {
            putError = e.what();
        }
    });
    std::vector<uint8_t> next(segmentSize);
    const std::string error = TryRead(*reader, next, segmentSize);
    putting.join();
    ASSERT_EQ(putError, "");
    ASSERT_EQ(error, "");
    reader->Close();

    for (size_t i = 0; i < segmentSize; ++i)
    {
        ASSERT_EQ(next[i], 2) << "Mismatch at byte " << i;
    }
}

// Test that a failed upload is reported once, by Close, and that destroying
// the transport afterwards neither uploads the data again nor throws
TEST_F(AWSSDKTransportTest, DISABLED_FailedUploadOnClose)
{
    // A bucket that doesn't exist, so that every upload fails
    const std::string objectPath = "adios2-no-such-bucket/test_failed_upload.dat";
    constexpr size_t dataSize = 1000;
    std::vector<uint8_t> dataWrite(dataSize, 1);

    helper::Comm comm = helper::CommDummy();
    {
        auto transport = std::make_unique<transport::FileAWSSDK>(comm);
        Params params;
        params["endpoint"] = m_Endpoint;
        params["s3_object_mode"] = "multi";
        transport->SetParameters(params);

        transport->Open(objectPath, Mode::Write);
        transport->Write(reinterpret_cast<char *>(dataWrite.data()), dataWrite.size());

        // The buffered data is uploaded, and fails, on Close
        EXPECT_THROW(transport->Close(), std::ios_base::failure);

        // The transport is still open after the failed Close, so the
        // destructor closes it again; that must not throw
    }
}

} // namespace unit
} // namespace adios2

int main(int argc, char **argv)
{
    // Initialize AWS SDK before running tests
    Aws::SDKOptions options;
    Aws::InitAPI(options);

    ::testing::InitGoogleTest(&argc, argv);
    int result = RUN_ALL_TESTS();

    // Shutdown AWS SDK after tests complete
    Aws::ShutdownAPI(options);

    return result;
}
