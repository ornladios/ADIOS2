# SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
#
# SPDX-License-Identifier: Apache-2.0

# ------------------------------------------------------------------------------#
# Distributed under the OSI-approved Apache License, Version 2.0.  See
# accompanying file Copyright.txt for details.
# ------------------------------------------------------------------------------#

add_library(adios2_core
  common/ADIOSTypes.cpp

  core/Attribute.cpp
  core/AttributeBase.cpp
  core/ADIOS.cpp
  core/DefinitionBatch.cpp
  core/Engine.cpp
  core/IO.cpp core/IO.tcc
  core/Operator.cpp
  core/Stream.cpp core/Stream.tcc
  core/Variable.cpp core/Variable.tcc
  core/VariableStruct.cpp
  core/VariableBase.cpp
  core/Span.cpp core/Span.tcc
  core/Group.cpp core/Group.tcc
  core/Info.cpp
  common/Selection.cpp

  # operator
  operator/OperatorFactory.cpp
  operator/compress/CompressNull.cpp

  # helper
  helper/adiosComm.h helper/adiosComm.cpp
  helper/adiosCommDummy.h helper/adiosCommDummy.cpp
  helper/adiosDynamicBinder.h helper/adiosDynamicBinder.cpp
  helper/adiosMath.cpp
  helper/adiosMemory.cpp
  helper/adiosNetwork.cpp
  helper/adiosPartitioner.cpp
  helper/adiosPluginManager.cpp
  helper/adiosRerouting.cpp
  helper/adiosString.cpp helper/adiosString.tcc
  helper/adiosSystem.cpp
  helper/adiosType.cpp
  helper/adiosXML.cpp
  helper/adiosXMLUtil.cpp
  helper/adiosYAML.cpp
  helper/adiosLog.cpp
  helper/adiosRangeFilter.cpp

  # engine derived classes
  engine/bp3/BP3Reader.cpp engine/bp3/BP3Reader.tcc
  engine/bp3/BP3Writer.cpp engine/bp3/BP3Writer.tcc

  engine/bp4/BP4Reader.cpp engine/bp4/BP4Reader.tcc
  engine/bp4/BP4Writer.cpp engine/bp4/BP4Writer.tcc

  engine/bp5/BP5Engine.cpp
  engine/bp5/BP5Reader.cpp
  engine/bp5/BP5Reader.tcc
  engine/bp5/BP5Writer.cpp
  engine/bp5/BP5Writer_EveryoneWrites_Async.cpp
  engine/bp5/BP5Writer.tcc
  engine/bp5/BP5Writer_TwoLevelShm_Async.cpp
  engine/bp5/BP5Writer_TwoLevelShm.cpp
  engine/bp5/BP5Writer_WithRerouting.cpp

  engine/timeseries/TimeSeriesReader.cpp engine/timeseries/TimeSeriesReader.tcc

  engine/skeleton/SkeletonReader.cpp engine/skeleton/SkeletonReader.tcc
  engine/skeleton/SkeletonWriter.cpp engine/skeleton/SkeletonWriter.tcc

  engine/inline/InlineReader.cpp engine/inline/InlineReader.tcc
  engine/inline/InlineWriter.cpp engine/inline/InlineWriter.tcc

  engine/null/NullWriter.cpp engine/null/NullWriter.tcc
  engine/null/NullReader.cpp engine/null/NullReader.tcc

  engine/plugin/PluginEngine.cpp
  operator/plugin/PluginOperator.cpp

  # toolkit
  toolkit/burstbuffer/FileDrainer.cpp
  toolkit/burstbuffer/FileDrainerSingleThread.cpp

  toolkit/filepool/FilePool.cpp
  toolkit/filepool/SharedTarFDCache.cpp

  toolkit/format/buffer/Buffer.cpp
  toolkit/format/buffer/BufferV.cpp
  toolkit/format/buffer/chunk/ChunkV.cpp
  toolkit/format/buffer/ffs/BufferFFS.cpp
  toolkit/format/buffer/heap/BufferSTL.cpp
  toolkit/format/buffer/heap/BufferMalloc.cpp
  toolkit/format/buffer/malloc/MallocV.cpp

  toolkit/format/bp/BPBase.cpp toolkit/format/bp/BPBase.tcc
  toolkit/format/bp/BPSerializer.cpp toolkit/format/bp/BPSerializer.tcc

  toolkit/format/bp/bp3/BP3Base.cpp
  toolkit/format/bp/bp3/BP3Serializer.cpp toolkit/format/bp/bp3/BP3Serializer.tcc
  toolkit/format/bp/bp3/BP3Deserializer.cpp toolkit/format/bp/bp3/BP3Deserializer.tcc

  toolkit/format/bp/bp4/BP4Base.cpp
  toolkit/format/bp/bp4/BP4Serializer.cpp toolkit/format/bp/bp4/BP4Serializer.tcc
  toolkit/format/bp/bp4/BP4Deserializer.cpp toolkit/format/bp/bp4/BP4Deserializer.tcc
  toolkit/format/bp/bpBackCompatOperation/compress/BPBackCompatBlosc.cpp

  toolkit/format/bp5/BP5Base.cpp
  toolkit/format/bp5/BP5Deserializer.cpp
  toolkit/format/bp5/BP5Deserializer.tcc
  toolkit/format/bp5/BP5Serializer.cpp
  toolkit/format/bp5/BP5Helper.cpp

  toolkit/profiling/iochrono/Timer.cpp
  toolkit/profiling/iochrono/IOChrono.cpp

  toolkit/query/Query.cpp
  toolkit/query/Worker.cpp
  toolkit/query/XmlWorker.cpp
  toolkit/query/BlockIndex.cpp

  toolkit/remote/Remote.cpp

  toolkit/transport/Transport.cpp
  toolkit/transport/OpenFile.cpp
  toolkit/transport/file/FileStdio.cpp
  toolkit/transport/file/FileFStream.cpp
  toolkit/transport/null/NullTransport.cpp

  toolkit/transportman/TransportMan.cpp

  toolkit/shm/Spinlock.cpp
  toolkit/shm/SerializeProcesses.cpp
  toolkit/shm/TokenChain.h

  toolkit/aggregator/mpi/MPIAggregator.cpp
  toolkit/aggregator/mpi/MPIChain.cpp
  toolkit/aggregator/mpi/MPIShmChain.cpp
)
set_property(TARGET adios2_core PROPERTY EXPORT_NAME core)
set_property(TARGET adios2_core PROPERTY OUTPUT_NAME adios2${ADIOS2_LIBRARY_SUFFIX}_core)

if (ADIOS2_ENABLE_DELAYED_WRITE)
  target_compile_definitions(adios2_core PRIVATE ADIOS2_ENABLE_DELAYED_WRITE)
endif()

set(maybe_adios2_core_derived)

if(ADIOS2_HAVE_Derived_Variable)
  target_sources(adios2_core PRIVATE
    core/VariableDerived.cpp
    toolkit/derived/ExprCodeStream.cpp
    toolkit/derived/Function.cpp)
  set_target_properties(adios2_core PROPERTIES
    INCLUDE_DIRECTORIES "$<BUILD_INTERFACE:${ADIOS2_SOURCE_DIR}/source/adios2/toolkit/derived/parser>;$<BUILD_INTERFACE:${ADIOS2_BINARY_DIR}/source/adios2>;$<BUILD_INTERFACE:${ADIOS2_BINARY_DIR}/thirdparty/dill/dill>")
  # dill::dill exists in both configurations: an ALIAS in the internal
  # thirdparty build, an imported target from an external find_package.
  # TryFuse needs the dill 4.x vector API (minimum in thirdparty/CMakeLists);
  # without it derived variables still work, expressions just always run on
  # the interpreter (no JIT fusion).
  if(TARGET dill::dill)
    target_link_libraries(adios2_core PRIVATE dill::dill)
    target_compile_definitions(adios2_core PRIVATE ADIOS2_HAVE_DILL_FUSION)
    set(ADIOS2_HAVE_DILL_FUSION TRUE CACHE INTERNAL "derived JIT fusion available")
  else()
    message(STATUS "Derived-variable JIT fusion disabled: dill >= 4.0 not found")
    set(ADIOS2_HAVE_DILL_FUSION FALSE CACHE INTERNAL "derived JIT fusion available")
  endif()
  find_package(BISON "3.8.2")
  find_package(FLEX)

  if(NOT BISON_FOUND OR NOT FLEX_FOUND OR(NOT BISON_VERSION VERSION_GREATER_EQUAL "3.8.2"))
    include(ADIOSBisonFlexSub)
    SETUP_ADIOS_BISON_FLEX_SUB()
  else()
    BISON_TARGET(MyParser
      toolkit/derived/parser/parser.y
      ${CMAKE_CURRENT_BINARY_DIR}/parser.cpp
      COMPILE_FLAGS "-o parser.cpp --header=parser.h"
      DEFINES_FILE ${CMAKE_CURRENT_BINARY_DIR}/parser.h)
    FLEX_TARGET(MyScanner
      toolkit/derived/parser/lexer.l
      ${CMAKE_CURRENT_BINARY_DIR}/lexer.cpp
      COMPILE_FLAGS "-o lexer.cpp --header-file=lexer.h"
      DEFINES_FILE ${CMAKE_CURRENT_BINARY_DIR}/lexer.h)
    ADD_FLEX_BISON_DEPENDENCY(MyScanner MyParser)
  endif()

  if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
    SET_SOURCE_FILES_PROPERTIES(${CMAKE_CURRENT_BINARY_DIR}/lexer.cpp PROPERTIES COMPILE_FLAGS -Wno-sign-compare)
  elseif("${CMAKE_CXX_COMPILER_ID}" STREQUAL "Intel")
    SET_SOURCE_FILES_PROPERTIES(${CMAKE_CURRENT_BINARY_DIR}/parser.cpp PROPERTIES COMPILE_FLAGS -Wno-unused-but-set-variable)
  elseif("${CMAKE_CXX_COMPILER_ID}" STREQUAL "AppleClang")
    SET_SOURCE_FILES_PROPERTIES(${CMAKE_CURRENT_BINARY_DIR}/parser.cpp PROPERTIES COMPILE_FLAGS -Wno-unused-but-set-variable)
  elseif("${CMAKE_CXX_COMPILER_ID}" STREQUAL "IntelLLVM")
    SET_SOURCE_FILES_PROPERTIES(${CMAKE_CURRENT_BINARY_DIR}/parser.cpp PROPERTIES COMPILE_FLAGS -Wno-unused-but-set-variable)
  elseif("${CMAKE_CXX_COMPILER_ID}" STREQUAL "MSVC")
    SET_SOURCE_FILES_PROPERTIES(toolkit/derived/ExprCodeStream.cpp toolkit/derived/Function.cpp PROPERTIES COMPILE_FLAGS "/wd4005 /wd4065 /wd4267 -DYY_NO_UNISTD_H")
  endif()

  add_library(adios2_core_derived
    ${CMAKE_CURRENT_BINARY_DIR}/lexer.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/parser.cpp
    toolkit/derived/parser/ASTDriver.cpp
    toolkit/derived/parser/ASTNode.cpp
    toolkit/derived/parser/ASTToExprNode.cpp)
  set_target_properties(adios2_core_derived PROPERTIES
    VISIBILITY_INLINES_HIDDEN ON
    INCLUDE_DIRECTORIES "$<BUILD_INTERFACE:${ADIOS2_SOURCE_DIR}/source>;$<BUILD_INTERFACE:${ADIOS2_SOURCE_DIR}/source/adios2/toolkit/derived/parser>;$<BUILD_INTERFACE:${ADIOS2_BINARY_DIR}/source/adios2>"
    EXPORT_NAME core_derived
    OUTPUT_NAME adios2${ADIOS2_LIBRARY_SUFFIX}_core_derived)
  target_link_libraries(adios2_core PRIVATE adios2_core_derived)
  set(maybe_adios2_core_derived adios2_core_derived)

  if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    set_target_properties(adios2_core_derived PROPERTIES COMPILE_FLAGS "/wd4005 /wd4267 /wd4065 -DYY_NO_UNISTD_H")
  endif()
endif()

set(maybe_adios2_core_cuda)

if(ADIOS2_HAVE_CUDA)
  add_library(adios2_core_cuda helper/adiosCUDA.cu)
  set_target_properties(adios2_core_cuda PROPERTIES
    CUDA_SEPARABLE_COMPILATION ON
    CUDA_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    INCLUDE_DIRECTORIES "$<BUILD_INTERFACE:${ADIOS2_SOURCE_DIR}/source>;$<BUILD_INTERFACE:${ADIOS2_BINARY_DIR}/source>"
    EXPORT_NAME core_cuda
    OUTPUT_NAME adios2${ADIOS2_LIBRARY_SUFFIX}_core_cuda
  )
  target_link_libraries(adios2_core PRIVATE adios2_core_cuda CUDA::cudart)
  set(maybe_adios2_core_cuda adios2_core_cuda)
endif()

set(maybe_adios2_core_kokkos)

if(ADIOS2_HAVE_Kokkos)
  # Kokkos imposes us to set our CMAKE_CXX_COMPILER to Kokkos_CXX_COMPILER.
  # The problem is that we do not want this for the whole project and with
  # CMake we cannot set the CXX_COMPILER for a single target. The solution is
  # to move the adios2 module that uses Kokkos to its independent subdir and
  # set there CMAKE_CXX_COMPILER, which is possible (and scoped to that subdir)
  # in cmake.
  add_subdirectory(helper/kokkos)
  target_link_libraries(adios2_core PRIVATE adios2_core_kokkos)
  set(maybe_adios2_core_kokkos adios2_core_kokkos)
endif()

target_include_directories(adios2_core
  PUBLIC
  $<BUILD_INTERFACE:${ADIOS2_SOURCE_DIR}/source>
  $<BUILD_INTERFACE:${ADIOS2_BINARY_DIR}/source>
  PRIVATE
  $<BUILD_INTERFACE:${ADIOS2_SOURCE_DIR}/bindings/CXX>
)
target_link_libraries(adios2_core PRIVATE
  adios2sys_interface
  adios2::thirdparty::pugixml
  adios2::thirdparty::yaml-cpp
  adios2::thirdparty::nlohmann_json
  adios2::thirdparty::perfstubs-interface
  adios2::thirdparty::ffs
)
target_link_libraries(adios2_core PUBLIC ${CMAKE_THREAD_LIBS_INIT})
target_compile_features(adios2_core PUBLIC "$<BUILD_INTERFACE:${ADIOS2_CXX11_FEATURES}>")

target_sources(adios2_core PRIVATE toolkit/transport/file/FilePOSIX.cpp)
target_sources(adios2_core PRIVATE toolkit/transport/file/FileHTTP.cpp)

if(ADIOS2_HAVE_AWSSDK)
  target_sources(adios2_core PRIVATE toolkit/transport/file/FileAWSSDK.cpp)
  target_link_libraries(adios2_core PRIVATE ${AWSSDK_LINK_LIBRARIES})
endif()

if(ADIOS2_HAVE_OpenSSL)
  target_link_libraries(adios2_core PRIVATE OpenSSL::Crypto OpenSSL::SSL)
endif()

if(ADIOS2_HAVE_XRootD)
  # Native XRootD (XrdSsi) remote, plus the XrdCl HTTP-lane backend (uses libXrdCl,
  # the CLIENT component, to reach a Pelican federation or an HTTPS origin)
  target_sources(adios2_core PRIVATE toolkit/remote/XrootdRemote.cpp toolkit/remote/XrdClBackend.cpp)
  target_include_directories(adios2_core PRIVATE ${XROOTD_INCLUDE_DIRS})
  target_link_libraries(adios2_core PRIVATE ${XROOTD_CLIENT_LIBRARIES} ${XROOTD_UTILS_LIBRARIES} ${XROOTD_SSI_LIBRARIES})
endif()

if(ADIOS2_HAVE_CURL)
  # libcurl HTTP-lane backend
  target_sources(adios2_core PRIVATE toolkit/remote/LibcurlBackend.cpp)
  target_sources(adios2_core PRIVATE toolkit/transport/file/FileHTTPS.cpp)
  target_link_libraries(adios2_core PRIVATE CURL::libcurl)
endif()

if(ADIOS2_HAVE_CURL OR ADIOS2_HAVE_XRootD)
  # HTTP-lane remote: path-encoded request grammar + response framing, served by
  # a libcurl or XrdCl backend (alternative to the native XRootD protocol)
  target_sources(adios2_core PRIVATE toolkit/remote/XrootdHttpRemote.cpp)
endif()

if(ADIOS2_HAVE_SST)
  # EVPath-enabled remote file transport
  target_sources(adios2_core PRIVATE toolkit/remote/remote_common.cpp toolkit/transport/file/FileRemote.cpp toolkit/remote/EVPathRemote.cpp)
  target_link_libraries(adios2_core PRIVATE adios2::thirdparty::EVPath)
  add_subdirectory(toolkit/remote)
endif()

if(ADIOS2_HAVE_KVCACHE)
  target_sources(adios2_core PRIVATE toolkit/kvcache/KVCacheCommon.cpp)
  target_link_libraries(adios2_core PRIVATE hiredis::hiredis)
endif()

if(ADIOS2_HAVE_Campaign)
  target_sources(adios2_core PRIVATE
    engine/campaign/CampaignIndexReader.cpp
    engine/campaign/CampaignReader.cpp
    engine/campaign/CampaignReader.tcc
    engine/campaign/CampaignData.cpp
    engine/campaign/CampaignManager.cpp)
  target_link_libraries(adios2_core PRIVATE SQLite3::SQLite3 ZLIB::ZLIB)
  find_path(CAMPAIGN_ZSTD_INCLUDE_DIR zstd.h)
  find_library(CAMPAIGN_ZSTD_LIBRARY NAMES zstd)
  if(CAMPAIGN_ZSTD_INCLUDE_DIR AND CAMPAIGN_ZSTD_LIBRARY)
    target_include_directories(adios2_core PRIVATE ${CAMPAIGN_ZSTD_INCLUDE_DIR})
    target_link_libraries(adios2_core PRIVATE ${CAMPAIGN_ZSTD_LIBRARY})
    target_compile_definitions(adios2_core PRIVATE ADIOS2_CAMPAIGN_HAVE_ZSTD)
  endif()

  foreach(codec IN ITEMS LZMA BZIP2 LZ4)
    if(codec STREQUAL "LZMA")
      set(codec_header lzma.h)
      set(codec_library lzma)
    elseif(codec STREQUAL "BZIP2")
      set(codec_header bzlib.h)
      set(codec_library bz2)
    else()
      set(codec_header lz4frame.h)
      set(codec_library lz4)
    endif()
    find_path(CAMPAIGN_${codec}_INCLUDE_DIR ${codec_header})
    find_library(CAMPAIGN_${codec}_LIBRARY NAMES ${codec_library})
    if(CAMPAIGN_${codec}_INCLUDE_DIR AND CAMPAIGN_${codec}_LIBRARY)
      target_include_directories(adios2_core PRIVATE ${CAMPAIGN_${codec}_INCLUDE_DIR})
      target_link_libraries(adios2_core PRIVATE ${CAMPAIGN_${codec}_LIBRARY})
      target_compile_definitions(adios2_core PRIVATE ADIOS2_CAMPAIGN_HAVE_${codec})
    endif()
  endforeach()

  if(ADIOS2_HAVE_Sodium)
    target_link_libraries(adios2_core PRIVATE sodium)
  endif(ADIOS2_HAVE_Sodium)
endif(ADIOS2_HAVE_Campaign)

if(ADIOS2_HAVE_DAOS)
  target_sources(adios2_core PRIVATE toolkit/transport/file/FileDaos.cpp
    toolkit/format/buffer/chunk/DaosChunkV.cpp
    engine/daos/DaosEngine.cpp
    engine/daos/DaosReader.cpp engine/daos/DaosReader.tcc
    engine/daos/DaosWriter.cpp engine/daos/DaosWriter.tcc)
  set(maybe_CaliperLib)
  if (ADIOS2_HAVE_Caliper)
     set (maybe_CaliperLib Caliper::Caliper)
  endif()
  target_link_libraries(adios2_core PRIVATE DAOS::DAOS ${maybe_CaliperLib})
endif()

if(ADIOS2_HAVE_MPI)
  add_library(adios2_core_mpi
    core/IOMPI.cpp
    helper/adiosCommMPI.h helper/adiosCommMPI.cpp
    helper/adiosMpiHandshake.h helper/adiosMpiHandshake.cpp
  )
  if(ADIOS2_HAVE_SSC)
    target_sources(adios2_core_mpi PRIVATE
      engine/ssc/SscHelper.cpp
      engine/ssc/SscWriter.cpp
      engine/ssc/SscWriterBase.cpp
      engine/ssc/SscWriterGeneric.cpp
      engine/ssc/SscWriterNaive.cpp
      engine/ssc/SscReader.cpp
      engine/ssc/SscReaderBase.cpp
      engine/ssc/SscReaderGeneric.cpp
      engine/ssc/SscReaderNaive.cpp
    )
  endif()
  set_property(TARGET adios2_core_mpi PROPERTY EXPORT_NAME core_mpi)
  set_property(TARGET adios2_core_mpi PROPERTY OUTPUT_NAME adios2${ADIOS2_LIBRARY_SUFFIX}_core_mpi)
  target_link_libraries(adios2_core_mpi PUBLIC adios2_core MPI::MPI_CXX PRIVATE adios2::thirdparty::perfstubs-interface)
  target_compile_definitions(adios2_core_mpi PUBLIC "$<BUILD_INTERFACE:ADIOS2_USE_MPI>")

  add_library(adios2_core_mpi_c INTERFACE)
  set_property(TARGET adios2_core_mpi_c PROPERTY EXPORT_NAME core_mpi_c)
  target_link_libraries(adios2_core_mpi_c INTERFACE adios2_core_mpi MPI::MPI_C)
endif()

if(ADIOS2_HAVE_SysVShMem)
  target_sources(adios2_core PRIVATE toolkit/format/buffer/ipc/BufferSystemV.cpp)

  target_sources(adios2_core PRIVATE toolkit/transport/shm/ShmSystemV.cpp)
endif()

if(ADIOS2_HAVE_ZeroMQ)
  target_sources(adios2_core PRIVATE
    toolkit/zmq/zmqreqrep/ZmqReqRep.cpp
    toolkit/zmq/zmqpubsub/ZmqPubSub.cpp
  )
  target_link_libraries(adios2_core PRIVATE libzmq)
endif()

if(ADIOS2_HAVE_DataMan)
  target_sources(adios2_core PRIVATE
    toolkit/query/JsonWorker.cpp
    toolkit/format/dataman/DataManSerializer.cpp
    toolkit/format/dataman/DataManSerializer.tcc
    engine/dataman/DataManMonitor.cpp
    engine/dataman/DataManReader.cpp
    engine/dataman/DataManReader.tcc
    engine/dataman/DataManWriter.cpp
    engine/dataman/DataManWriter.tcc
  )
endif()

if(ADIOS2_HAVE_MHS)
  target_sources(adios2_core PRIVATE
    engine/mhs/MhsWriter.cpp
    engine/mhs/MhsWriter.tcc
    engine/mhs/MhsReader.cpp
    engine/mhs/MhsReader.tcc
  )
endif()

if(ADIOS2_HAVE_SST)
  add_subdirectory(toolkit/sst)
  target_sources(adios2_core PRIVATE
    engine/sst/SstReader.cpp
    engine/sst/SstWriter.cpp
    engine/sst/SstParamParser.cpp
  )
  target_link_libraries(adios2_core PRIVATE sst)
endif()

if(ADIOS2_HAVE_DataSpaces)
  add_subdirectory(toolkit/dataspaces)
  target_sources(adios2_core_mpi PRIVATE
    toolkit/dataspaces/ds_writer.c
    engine/dataspaces/DataSpacesWriter.cpp engine/dataspaces/DataSpacesWriter.tcc
    engine/dataspaces/DataSpacesReader.cpp engine/dataspaces/DataSpacesReader.tcc
  )
  target_link_libraries(adios2_core_mpi PRIVATE DataSpaces::DataSpaces)
endif()

if(ADIOS2_HAVE_BigWhoop)
  target_sources(adios2_core PRIVATE operator/compress/CompressBigWhoop.cpp)
  target_link_libraries(adios2_core PRIVATE bwc::bwclib)
endif()

if(ADIOS2_HAVE_CAESAR)
  target_sources(adios2_core PRIVATE operator/compress/CompressCAESAR.cpp)
  target_link_libraries(adios2_core PRIVATE caesar::caesar)
endif()

set(maybe_adios2_blosc2)

if(ADIOS2_HAVE_Blosc2)
  target_sources(adios2_core PRIVATE operator/compress/CompressBlosc.cpp)
  target_link_libraries(adios2_core PRIVATE adios2_blosc2)
  set(maybe_adios2_blosc2 adios2_blosc2)
endif()

if(ADIOS2_HAVE_BZip2)
  target_sources(adios2_core PRIVATE operator/compress/CompressBZIP2.cpp)
  target_link_libraries(adios2_core PRIVATE BZip2::BZip2)
endif()

if(ADIOS2_HAVE_ZFP)
  target_sources(adios2_core PRIVATE operator/compress/CompressZFP.cpp)
  target_link_libraries(adios2_core PRIVATE zfp::zfp)
endif()

if(ADIOS2_HAVE_SZ)
  target_sources(adios2_core PRIVATE operator/compress/CompressSZ.cpp)
  target_link_libraries(adios2_core PRIVATE SZ::SZ)
endif()

if(ADIOS2_HAVE_SZ3)
  target_sources(adios2_core PRIVATE operator/compress/CompressSZ3.cpp)
  target_link_libraries(adios2_core PRIVATE SZ3::SZ3)
endif()

if(ADIOS2_HAVE_LIBPRESSIO)
  target_sources(adios2_core PRIVATE operator/compress/CompressLibPressio.cpp)
  target_link_libraries(adios2_core PRIVATE LibPressio::libpressio)
endif()

if(ADIOS2_HAVE_MGARD)
  target_sources(adios2_core PRIVATE operator/compress/CompressMGARDPlus.cpp)
  target_sources(adios2_core PRIVATE operator/compress/CompressMGARD.cpp)
  target_sources(adios2_core PRIVATE operator/compress/CompressMGARDComplex.cpp)

  if(ADIOS2_HAVE_MGARD_MDR)
    target_sources(adios2_core PRIVATE operator/refactor/RefactorMDR.cpp)
  endif()

  target_link_libraries(adios2_core PRIVATE mgard::mgard)
endif()

if(ADIOS2_HAVE_PRODM)
  target_sources(adios2_core PRIVATE operator/refactor/RefactorProDM.cpp)
  target_link_libraries(adios2_core PRIVATE ProDM::ProDM)
endif()

if(ADIOS2_HAVE_PNG)
  target_sources(adios2_core PRIVATE operator/compress/CompressPNG.cpp)
  target_link_libraries(adios2_core PRIVATE PNG::PNG)
endif()

if(ADIOS2_HAVE_MHS)
  target_sources(adios2_core PRIVATE operator/compress/CompressSirius.cpp)
endif()

if(ADIOS2_HAVE_HDF5)
  add_library(adios2_hdf5 OBJECT
    core/IOHDF5.cpp
    engine/hdf5/HDF5ReaderP.cpp
    engine/hdf5/HDF5WriterP.cpp
    toolkit/interop/hdf5/HDF5Common.cpp
    toolkit/interop/hdf5/HDF5Common.tcc
    toolkit/interop/hdf5/HDF5TransportVFD.cpp
  )
  target_link_libraries(adios2_core PRIVATE adios2_hdf5)
  set_property(TARGET adios2_hdf5 PROPERTY EXPORT_NAME hdf5)
  set_property(TARGET adios2_hdf5 PROPERTY OUTPUT_NAME adios2${ADIOS2_LIBRARY_SUFFIX}_hdf5)

  set(adios2_hdf5_objs adios2_hdf5)

  if(HDF5_IS_PARALLEL)
    list(APPEND adios2_hdf5_objs adios2_hdf5_mpi)
    set_property(SOURCE core/IOMPI.cpp APPEND PROPERTY
      COMPILE_DEFINITIONS ADIOS2_HAVE_HDF5_PARALLEL
    )
    add_library(adios2_hdf5_mpi OBJECT
      toolkit/interop/hdf5/HDF5CommonMPI.cpp
    )
    target_compile_definitions(adios2_hdf5_mpi PRIVATE ADIOS2_USE_MPI)
    target_link_libraries(adios2_core_mpi PRIVATE adios2_hdf5_mpi)
    set_property(TARGET adios2_hdf5_mpi PROPERTY EXPORT_NAME hdf5_mpi)
    set_property(TARGET adios2_hdf5_mpi PROPERTY
      OUTPUT_NAME adios2${ADIOS2_LIBRARY_SUFFIX}_hdf5_mpi
    )
  endif()

  foreach(lib IN LISTS adios2_hdf5_objs)
    target_link_libraries(${lib} PRIVATE ${HDF5_C_LIBRARIES})

    if(HDF5_IS_PARALLEL)
      target_link_libraries(${lib} PRIVATE $<BUILD_INTERFACE:MPI::MPI_CXX>)
    endif()

    if(BUILD_SHARED_LIBS)
      set_property(TARGET ${lib} PROPERTY POSITION_INDEPENDENT_CODE 1)
    else()
      # When this is included in a static library we must export the
      # target so that consumers know the link dependencies.
      install(TARGETS ${lib} EXPORT adios2Exports)
    endif()

    target_include_directories(${lib} PRIVATE
      ${ADIOS2_SOURCE_DIR}/source
      ${ADIOS2_BINARY_DIR}/source
    )

    if(HDF5_C_INCLUDE_DIRS)
      target_include_directories(${lib} PRIVATE ${HDF5_C_INCLUDE_DIRS})
    else()
      target_include_directories(${lib} PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()

    if(CMAKE_VERSION VERSION_LESS 3.14)
      # CMake < 3.14 forgets to propagate private dependencies of object
      # libraries.  Propagate them the same way CMake >= 3.14 do.
      # FIXME: Drop this workaround when we require CMake 3.14.
      get_property(deps TARGET ${lib} PROPERTY LINK_LIBRARIES)

      foreach(dep ${deps})
        target_link_libraries(${lib} INTERFACE "$<LINK_ONLY:${dep}>")
      endforeach()
    endif()
  endforeach()

  # Add dependencies to HDF5 engine here
  target_link_libraries(adios2_hdf5 PRIVATE adios2sys_interface)

  if(ADIOS2_HAVE_XRootD)
    target_include_directories(adios2_hdf5 PRIVATE ${XROOTD_INCLUDE_DIRS})
  endif()

  if(ADIOS2_HAVE_SST)
    target_link_libraries(adios2_hdf5 PRIVATE adios2::thirdparty::EVPath)
  endif()

  if(ADIOS2_HAVE_KVCACHE)
    target_link_libraries(adios2_hdf5 PRIVATE hiredis::hiredis)
  endif()
endif()

if(ADIOS2_HAVE_IME)
  target_sources(adios2_core PRIVATE toolkit/transport/file/FileIME.cpp)
  target_link_libraries(adios2_core PRIVATE IME::IME)
endif()

if("${CMAKE_CXX_COMPILER_ID}" MATCHES "^Intel")
  target_link_libraries(adios2_core PUBLIC stdc++fs)
endif()

if(ADIOS2_HAVE_MPI)
  set(maybe_adios2_c_mpi adios2_c_mpi)
  set(maybe_adios2_cxx_mpi adios2_cxx_mpi)
  set(maybe_adios2_core_mpi adios2_core_mpi)
  set(maybe_adios2_core_mpi_c adios2_core_mpi_c)
else()
  set(maybe_adios2_c_mpi)
  set(maybe_adios2_cxx_mpi)
  set(maybe_adios2_core_mpi)
  set(maybe_adios2_core_mpi_c)
endif()

# The main "adios2" target provides all interfaces.
add_library(adios2 INTERFACE)
target_link_libraries(adios2 INTERFACE
  ${maybe_adios2_c_mpi} adios2_c
  ${maybe_adios2_cxx_mpi} adios2_cxx
)

# Set library version information
set_target_properties(
  adios2_core ${maybe_adios2_core_mpi}
  PROPERTIES
  VERSION ${ADIOS2_LIBRARY_VERSION}
  SOVERSION ${ADIOS2_LIBRARY_SOVERSION}
)

install(FILES common/ADIOSBaseTypes.h common/ADIOSMacros.h common/ADIOSTypes.h common/ADIOSTypes.inl common/Selection.h
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/adios2/common COMPONENT adios2_core-development
)

install(DIRECTORY plugin/
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/adios2/plugin COMPONENT adios2_core-development
  FILES_MATCHING PATTERN "*.h"
)


# Library installation
install(TARGETS adios2_core ${maybe_adios2_core_mpi} ${maybe_adios2_core_mpi_c} ${maybe_adios2_core_cuda} ${maybe_adios2_core_kokkos} ${maybe_adios2_core_derived} EXPORT adios2Exports
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT adios2_core-runtime
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT adios2_core-libraries NAMELINK_COMPONENT adios2_core-development
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT adios2_core-development
)
