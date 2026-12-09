# SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
#
# SPDX-License-Identifier: Apache-2.0

# ------------------------------------------------------------------------------#
# Distributed under the OSI-approved Apache License, Version 2.0.  See
# accompanying file Copyright.txt for details.
# ------------------------------------------------------------------------------#
include(ADIOSFunctions)

set(BP3_DIR ${CMAKE_CURRENT_BINARY_DIR}/bp3)
set(BP4_DIR ${CMAKE_CURRENT_BINARY_DIR}/bp4)
set(BP5_DIR ${CMAKE_CURRENT_BINARY_DIR}/bp5)
set(DAOS_DIR ${CMAKE_CURRENT_BINARY_DIR}/daos)
set(XROOTD_DIR ${CMAKE_CURRENT_BINARY_DIR}/xrootd)
set(XROOTD_HTTPS_DIR ${CMAKE_CURRENT_BINARY_DIR}/xrootd-https)
set(KVCACHE_DIR ${CMAKE_CURRENT_BINARY_DIR}/kvcache)
set(FS_DIR ${CMAKE_CURRENT_BINARY_DIR}/filestream)
file(MAKE_DIRECTORY ${BP3_DIR})
file(MAKE_DIRECTORY ${BP4_DIR})
file(MAKE_DIRECTORY ${BP5_DIR})
file(MAKE_DIRECTORY ${DAOS_DIR})
file(MAKE_DIRECTORY ${XROOTD_DIR})
file(MAKE_DIRECTORY ${XROOTD_HTTPS_DIR})
file(MAKE_DIRECTORY ${KVCACHE_DIR})
file(MAKE_DIRECTORY ${FS_DIR})

set(BP5_ASYNC_DIR ${BP5_DIR}/async)
file(MAKE_DIRECTORY ${BP5_ASYNC_DIR}/tls-guided)
file(MAKE_DIRECTORY ${BP5_ASYNC_DIR}/tls-naive)
file(MAKE_DIRECTORY ${BP5_ASYNC_DIR}/ews-guided)
file(MAKE_DIRECTORY ${BP5_ASYNC_DIR}/ews-naive)
file(MAKE_DIRECTORY ${BP5_ASYNC_DIR}/dsb-guided)
file(MAKE_DIRECTORY ${BP5_ASYNC_DIR}/dsb-naive)

# Subdirectories for BP5 tests
set(EWS_DIR ${BP5_DIR}/ews)
set(EW_DIR ${BP5_DIR}/ew)
set(TLS_DIR ${BP5_DIR}/tls)
set(DSB_DIR ${BP5_DIR}/dsb)
set(RR_DIR ${BP5_DIR}/rr)
file(MAKE_DIRECTORY ${EWS_DIR})
file(MAKE_DIRECTORY ${EW_DIR})
file(MAKE_DIRECTORY ${TLS_DIR})
file(MAKE_DIRECTORY ${DSB_DIR})
file(MAKE_DIRECTORY ${RR_DIR})

set(DAOS_DISABLED_TESTS
  # Following a file while its writer runs is not a DAOS use case.
  "BPActiveFlag\\."
  "BPWriteFlushRead\\.ADIOS2BPWrite1D2D(stdio|fstream)\\."
  # The engine refuses AppendAfterSteps.
  "BPAppendAfterStepsP\\."
  # Checks BP5's own file descriptors.
  "BPMetadataFDClose\\."
  # The engine writes no data files, so it has no DataFileTransport.
  "ADIOSReadDirectIOTest\\.InvalidDataFileTransportIsRejected\\."
  # Not implemented: file UUID, GetMetadata, GetContext, Get with a Selection.
  "BPFileUUID\\."
  "BPOpenWithMetadata\\."
  "BPGetContextIsolation\\.(TwoIndependentContexts|ConcurrentGetsOnSameEngine)\\."
  "BPSelectionGetTest\\.(GlobalArray2D|LocalArrayBlock|DeferredGet|StreamingAll)\\."
  "BPSelectionGetTest\\.(MultiStepPlacementStaysWithinSelectionSize|BlockSelectionSizeMatchesSelectedBlock)\\."
  "BPSelectionGetTest\\.(AllUsesPerStepShape|MultiStepAllAcrossChangingShapeThrows)\\."
  "BPSelectionGetTest\\.RemoteAccuracy\\."
)

macro(bp5_gtest_add_tests_helper testname mpi)
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .BP5
    WORKING_DIRECTORY ${BP5_DIR} EXTRA_ARGS "BP5"
  )
  daos_gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. WORKING_DIRECTORY ${DAOS_DIR})
endmacro()

macro(bp3_bp4_gtest_add_tests_helper testname mpi)
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .BP3
    WORKING_DIRECTORY ${BP3_DIR} EXTRA_ARGS "BP3"
  )
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .BP4
    WORKING_DIRECTORY ${BP4_DIR} EXTRA_ARGS "BP4"
  )
endmacro()

macro(bp4_bp5_gtest_add_tests_helper testname mpi)
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .BP4
    WORKING_DIRECTORY ${BP4_DIR} EXTRA_ARGS "BP4"
  )
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .BP5
    WORKING_DIRECTORY ${BP5_DIR} EXTRA_ARGS "BP5"
  )
  daos_gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. WORKING_DIRECTORY ${DAOS_DIR})
endmacro()

macro(bp_gtest_add_tests_helper testname mpi)
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .BP3
    WORKING_DIRECTORY ${BP3_DIR} EXTRA_ARGS "BP3"
  )
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .BP4
    WORKING_DIRECTORY ${BP4_DIR} EXTRA_ARGS "BP4"
  )
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .BP5
    WORKING_DIRECTORY ${BP5_DIR} EXTRA_ARGS "BP5"
  )
  daos_gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. WORKING_DIRECTORY ${DAOS_DIR})
endmacro()

macro(async_gtest_add_tests_helper testname mpi)
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .Async.BP5.TLS.Guided
    WORKING_DIRECTORY ${BP5_ASYNC_DIR}/tls-guided EXTRA_ARGS "BP5" "AggregationType=TwoLevelShm,AsyncWrite=Guided"
  )
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .Async.BP5.TLS.Naive
    WORKING_DIRECTORY ${BP5_ASYNC_DIR}/tls-naive EXTRA_ARGS "BP5" "AggregationType=TwoLevelShm,AsyncWrite=Naive"
  )
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .Async.BP5.EWS.Guided
    WORKING_DIRECTORY ${BP5_ASYNC_DIR}/ews-guided EXTRA_ARGS "BP5" "AggregationType=EveryoneWritesSerial,AsyncWrite=Guided"
  )
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .Async.BP5.EWS.Naive
    WORKING_DIRECTORY ${BP5_ASYNC_DIR}/ews-naive EXTRA_ARGS "BP5" "AggregationType=EveryoneWritesSerial,AsyncWrite=Naive"
  )
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .Async.BP5.DSB.Guided
    WORKING_DIRECTORY ${BP5_ASYNC_DIR}/dsb-guided EXTRA_ARGS "BP5" "AggregationType=DataSizeBased,AsyncWrite=Guided"
  )
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BP. .Async.BP5.DSB.Naive
    WORKING_DIRECTORY ${BP5_ASYNC_DIR}/dsb-naive EXTRA_ARGS "BP5" "AggregationType=DataSizeBased,AsyncWrite=Naive"
  )
endmacro()

if(ADIOS2_HAVE_Fortran)
  macro(bp_gtest_add_tests_helper_Fortran testname mpi)
    # message(STATUS "Creating Fortran test ${testname} ${mpi}")
    gtest_add_tests_helper_Fortran(${testname} ${mpi} BP Engine.BP. .BP3
      ${BP3_DIR} "BP3"
    )
    gtest_add_tests_helper_Fortran(${testname} ${mpi} BP Engine.BP. .BP4
      ${BP4_DIR} "BP4"
    )
    gtest_add_tests_helper_Fortran(${testname} ${mpi} BP Engine.BP. .BP5
      ${BP5_DIR} "BP5"
    )
    daos_gtest_add_tests_helper_Fortran(${testname} BP Engine.BP. ${DAOS_DIR})
  endmacro()
else()
  macro(bp_gtest_add_tests_helper_Fortran testname mpi)
    message(STATUS "Skip creating Fortran test ${testname} ${mpi}")
  endmacro()
endif()

add_subdirectory(operations)

# These tests should be *very* fast
set(CTEST_TEST_TIMEOUT 10)

bp_gtest_add_tests_helper(WriteReadADIOS2 MPI_ALLOW)
async_gtest_add_tests_helper(WriteReadADIOS2 MPI_ALLOW)

gtest_add_tests_helper(WriteReadFlatten MPI_ONLY BP Engine.BP. .BP5 WORKING_DIRECTORY ${BP5_DIR} EXTRA_ARGS "BP5" )
daos_gtest_add_tests_helper(WriteReadFlatten MPI_ONLY BP Engine.BP. WORKING_DIRECTORY ${DAOS_DIR})

# LargeBlocks exercises ~4GB blocks, which cannot exist in a 32-bit address space
# (and its RequiredDiskSpace constexpr overflows a 32-bit size_t), so build it 64-bit only.
if(UNIX AND CMAKE_SIZEOF_VOID_P GREATER_EQUAL 8)
  gtest_add_tests_helper(LargeBlocks MPI_NONE BP Engine.BP. .BP5 WORKING_DIRECTORY ${BP5_DIR} EXTRA_ARGS "BP5" )
  set_tests_properties(Engine.BP.LargeBlocks.MultiBlock.BP5.Serial PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP:" RUN_SERIAL TRUE)
  daos_gtest_add_tests_helper(LargeBlocks MPI_NONE BP Engine.BP. WORKING_DIRECTORY ${DAOS_DIR})
  if(TEST Engine.BP.LargeBlocks.MultiBlock.DAOS.Serial)
    set_tests_properties(Engine.BP.LargeBlocks.MultiBlock.DAOS.Serial PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP:" RUN_SERIAL TRUE)
  endif()
endif()

# Interleaved reads from two files open at once (also run remotely below)
bp5_gtest_add_tests_helper(RemoteMultiFileRead MPI_NONE)

# Transport tests (parameterized for stdio and fstream)
bp_gtest_add_tests_helper(WriteReadADIOS2Transport MPI_ALLOW)
bp_gtest_add_tests_helper(WriteReadAsStreamADIOS2 MPI_ALLOW)
bp_gtest_add_tests_helper(WriteReadAsStreamADIOS2_Threads MPI_ALLOW)
bp_gtest_add_tests_helper(WriteReadAttributes MPI_ALLOW)
bp_gtest_add_tests_helper(FStreamWriteReadHighLevelAPI MPI_ALLOW)
bp_gtest_add_tests_helper(WriteFlushRead MPI_ALLOW)
bp_gtest_add_tests_helper(WriteMultiblockRead MPI_ALLOW)
bp_gtest_add_tests_helper(WriteReadMultiblock MPI_ALLOW)
bp_gtest_add_tests_helper(WriteReadVector MPI_ALLOW)
bp_gtest_add_tests_helper(WriteReadAttributesMultirank MPI_ALLOW)
bp_gtest_add_tests_helper(LargeMetadata MPI_ALLOW)
bp5_gtest_add_tests_helper(WriteStatsOnly MPI_ALLOW)
bp5_gtest_add_tests_helper(SelectionGet MPI_NONE)
bp_gtest_add_tests_helper(BlockStepsVarying MPI_ALLOW)
bp5_gtest_add_tests_helper(GetContextIsolation MPI_NONE)
bp5_gtest_add_tests_helper(FileUUID MPI_NONE)
bp5_gtest_add_tests_helper(WriteReadHostLayout MPI_NONE)

if (ADIOS2_HAVE_MPI)
  # Extra arguments: engine parameters, number of timesteps
  gtest_add_tests_helper(DataSizeAggregate MPI_ONLY BP Engine.BP. .BP5.DSB
    WORKING_DIRECTORY ${DSB_DIR}
    EXTRA_ARGS
      "AggregationType=DataSizeBased,EnableWriterRerouting=false,NumSubFiles=3,verbose=2" "5"
  )
  gtest_add_tests_helper(DataSizeAggregate MPI_ONLY BP Engine.BP. .BP5.DSB.Rerouting
    WORKING_DIRECTORY ${RR_DIR}
    EXTRA_ARGS
      "AggregationType=DataSizeBased,EnableWriterRerouting=true,NumSubFiles=3,verbose=2" "5"
  )
endif()

set(BP5LargeMeta "Engine.BP.BPLargeMetadata.BPWrite1D_LargeMetadata.BP5.Serial")

if ((NOT WIN32) AND ADIOS2_HAVE_SST)
   # prototype for remote server testing
   # (we don't really use SST here, just EVPath, but ADIOS2_HAVE_SST is the most relevant conditional)

   macro(add_get_remote_tests_helper testname)
      add_test(NAME "Remote.BP${testname}.GetRemote" COMMAND Test.Engine.BP.${testname}.Serial bp5 RemoteGet)
      set_tests_properties(Remote.BP${testname}.GetRemote PROPERTIES FIXTURES_REQUIRED Server ENVIRONMENT "DoRemote=1"  WORKING_DIRECTORY ${REMOTE_DIR})
   endmacro()

   macro(add_file_remote_tests_helper testname)
      add_test(NAME "Remote.BP${testname}.FileRemote" COMMAND Test.Engine.BP.${testname}.Serial bp5 RemoteFile)
      set_tests_properties(Remote.BP${testname}.FileRemote PROPERTIES FIXTURES_REQUIRED Server ENVIRONMENT "DoFileRemote=1" WORKING_DIRECTORY ${REMOTE_DIR})
   endmacro()

   add_test(NAME remoteServerSetup   COMMAND adios2_remote_server -background -v -l /tmp/server_output)
   set_tests_properties(remoteServerSetup         PROPERTIES FIXTURES_SETUP    Server WORKING_DIRECTORY ${REMOTE_DIR})

   add_test(NAME remoteServerCleanup COMMAND adios2_remote_server -kill_server -d /tmp/server_output)
   set_tests_properties(remoteServerCleanup         PROPERTIES FIXTURES_CLEANUP    Server WORKING_DIRECTORY ${REMOTE_DIR})

  if (ADIOS2_HAVE_KVCACHE)
    add_test(NAME redisServerSetup COMMAND ${REDIS_SERVER_BINARY} --daemonize yes)
    set_tests_properties(redisServerSetup PROPERTIES FIXTURES_SETUP RedisServer WORKING_DIRECTORY ${KVCACHE_DIR})

    add_test(NAME redisServerCleanup COMMAND ${REDIS_CLI_BINARY} shutdown)
    set_tests_properties(redisServerCleanup PROPERTIES FIXTURES_CLEANUP RedisServer WORKING_DIRECTORY ${KVCACHE_DIR})

    macro(add_get_kvcache_tests_helper testname)
      add_test(NAME "Remote.BP${testname}.GetKVCache" COMMAND Test.Engine.BP.${testname}.Serial bp5)
      set_tests_properties(Remote.BP${testname}.GetKVCache PROPERTIES FIXTURES_REQUIRED "Server;RedisServer" ENVIRONMENT "DoRemote=1;useKVCache=1" WORKING_DIRECTORY ${KVCACHE_DIR})

    endmacro()

    add_get_kvcache_tests_helper(WriteReadADIOS2Transport)
    add_get_kvcache_tests_helper(WriteMemorySelectionRead)
  endif()

   ##### add remote tests below this line
   add_get_remote_tests_helper(WriteReadADIOS2Transport)
   add_get_remote_tests_helper(WriteMemorySelectionRead)
   add_file_remote_tests_helper(WriteMemorySelectionRead)
   add_get_remote_tests_helper(RemoteMultiFileRead)
   # the default-selection cases resolve the shape per step, which the remote
   # path has to do the same way the local one does
   add_get_remote_tests_helper(ChangingShape)
endif()

if (ADIOS2_HAVE_XRootD)
   macro(add_get_xrremote_tests_helper testname)
      add_test(NAME "Remote.BP${testname}.GetXRRemote" COMMAND Test.Engine.BP.${testname}.Serial bp5)
      set_tests_properties(Remote.BP${testname}.GetXRRemote PROPERTIES FIXTURES_REQUIRED XRServer ENVIRONMENT "DoXRootD=1" WORKING_DIRECTORY ${XROOTD_DIR})
   endmacro()

   # Server access logs, read by RemoteAccuracy.  In /tmp because a root CI
   # run drops the server to an unprivileged user; tagged by build dir.
   string(MD5 XROOTD_LOG_HASH "${CMAKE_BINARY_DIR}")
   string(SUBSTRING "${XROOTD_LOG_HASH}" 0 8 XROOTD_LOG_TAG)
   set(XROOTD_ACCESS_LOG /tmp/adios2-xroot-access-${XROOTD_LOG_TAG}.log)
   set(XROOTD_HTTPS_ACCESS_LOG /tmp/adios2-xroot-https-access-${XROOTD_LOG_TAG}.log)

   add_test(NAME generateXRootDConfig COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/generateXRootDConfig.sh $<TARGET_FILE:adios2_xrootd>  )
   add_test(NAME remoteXRServerSetup COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/start_xrootd.sh ${XROOTD_SERVER_BINARY} ${CMAKE_CURRENT_BINARY_DIR})

   set_tests_properties(remoteXRServerSetup PROPERTIES FIXTURES_SETUP XRServer WORKING_DIRECTORY ${XROOTD_DIR}
      ENVIRONMENT "ADIOS2_XROOTD_ACCESSLOG=${XROOTD_ACCESS_LOG}")
   set_tests_properties(remoteXRServerSetup PROPERTIES DEPENDS "generateXRootDConfig")

   add_test(NAME remoteXRServerCleanup COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/kill_xrootd.sh )
   set_tests_properties(remoteXRServerCleanup         PROPERTIES FIXTURES_CLEANUP    XRServer)

   # Raw byte-range reads (campaign image/text replicas) through
   # GetRemoteSimpleFile(); registered once per XRootD lane below.
   add_executable(Test.Engine.BP.XRootDSimpleFile.Serial TestBPXRootDSimpleFile.cpp)
   target_link_libraries(Test.Engine.BP.XRootDSimpleFile.Serial
      adios2::cxx adios2_core adios2::thirdparty::gtest)

   ##### add remote tests below this line
   add_get_xrremote_tests_helper(WriteReadADIOS2Transport)
   add_get_xrremote_tests_helper(WriteMemorySelectionRead)
   add_get_xrremote_tests_helper(XRootDSimpleFile)
   add_test(NAME "Remote.BPSelectionGet.RemoteAccuracy.GetXRRemote"
      COMMAND Test.Engine.BP.SelectionGet.Serial --gtest_filter=BPSelectionGetTest.RemoteAccuracy bp5)
   set_tests_properties(Remote.BPSelectionGet.RemoteAccuracy.GetXRRemote PROPERTIES
      FIXTURES_REQUIRED XRServer
      ENVIRONMENT "DoXRootD=1;XRootDAccessLog=${XROOTD_ACCESS_LOG}"
      WORKING_DIRECTORY ${XROOTD_DIR})
endif()

# HTTPS-based remote tests (requires both XRootD for server and CURL for client)
if (ADIOS2_HAVE_XRootD AND ADIOS2_HAVE_CURL)
   # Generate unique ports based on build directory hash to avoid conflicts in parallel CI
   # Use string hash of build directory to create a port offset (range 0-999)
   string(MD5 BUILD_DIR_HASH "${CMAKE_BINARY_DIR}")
   string(SUBSTRING "${BUILD_DIR_HASH}" 0 4 PORT_HASH_HEX)
   # Convert hex to decimal and mod 1000 for port offset
   math(EXPR XROOTD_PORT_OFFSET "0x${PORT_HASH_HEX} % 1000" OUTPUT_FORMAT DECIMAL)
   math(EXPR XROOTD_XRD_PORT "11094 + ${XROOTD_PORT_OFFSET}")
   math(EXPR XROOTD_HTTP_PORT "8443 + ${XROOTD_PORT_OFFSET}")
   message(STATUS "XRootD HTTPS test ports: XRD=${XROOTD_XRD_PORT}, HTTP=${XROOTD_HTTP_PORT} (offset=${XROOTD_PORT_OFFSET})")

   macro(add_get_xrhttps_tests_helper testname)
      add_test(NAME "Remote.BP${testname}.GetXRHttps" COMMAND Test.Engine.BP.${testname}.Serial bp5)
      set_tests_properties(Remote.BP${testname}.GetXRHttps PROPERTIES
         FIXTURES_REQUIRED XRHttpsServer
         ENVIRONMENT "DoXRootDHttps=1;XRootDHttpsNoVerify=1;XRootDHttpsHost=localhost:${XROOTD_HTTP_PORT}"
         WORKING_DIRECTORY ${XROOTD_HTTPS_DIR})
   endmacro()

   # Opt-in XrdCl-client variant: reader fetches via the xrdcl-curl plugin.
   # Needs the prebuilt plugin: -DXRDCL_CURL_PLUGIN=<path/to/libXrdClCurl.dylib>.
   set(XRDCL_CURL_PLUGIN "" CACHE FILEPATH "xrdcl-curl plugin for the XrdCl remote test")
   if (XRDCL_CURL_PLUGIN)
      set(XRDCL_PLUGIN_CONFDIR ${XROOTD_HTTPS_DIR}/xrdcl-plugins)
      file(MAKE_DIRECTORY ${XRDCL_PLUGIN_CONFDIR})
      file(WRITE ${XRDCL_PLUGIN_CONFDIR}/curl-plugin.conf
         "url = http://*;https://*\nlib = ${XRDCL_CURL_PLUGIN}\nenable = true\n")
      # Own working dir so .bp filenames don't alias the libcurl GetXRHttps tests.
      set(XRDCL_WORK_DIR ${XROOTD_HTTPS_DIR}/xrdcl)
      file(MAKE_DIRECTORY ${XRDCL_WORK_DIR})
      macro(add_get_xrhttps_xrdcl_tests_helper testname)
         add_test(NAME "Remote.BP${testname}.GetXRHttpsXrdCl" COMMAND Test.Engine.BP.${testname}.Serial bp5)
         set_tests_properties(Remote.BP${testname}.GetXRHttpsXrdCl PROPERTIES
            FIXTURES_REQUIRED XRHttpsServer
            ENVIRONMENT "DoXRootDXrdCl=1;XRootDHttpsHost=localhost:${XROOTD_HTTP_PORT};XRD_PLUGINCONFDIR=${XRDCL_PLUGIN_CONFDIR};X509_CERT_FILE=${XROOTD_HTTPS_DIR}/xroot-http/certs/server.crt"
            WORKING_DIRECTORY ${XRDCL_WORK_DIR})
      endmacro()
   else()
      macro(add_get_xrhttps_xrdcl_tests_helper testname)
      endmacro()
   endif()

   # LEGACY WIRE-FORMAT REGRESSION TEST.  Released clients up through v2.12.x
   # encode requests as a query string (?get&Varname=...); the current client
   # speaks the path-encoded form.  This test hand-builds the legacy form and
   # checks the server still answers it correctly.  Remove the test (and
   # TestBPXRootDHttpLegacyWire.cpp) when legacy query-string support is
   # retired from the server.
   add_executable(Test.Engine.BP.XRootDHttpLegacyWire.Serial TestBPXRootDHttpLegacyWire.cpp)
   target_link_libraries(Test.Engine.BP.XRootDHttpLegacyWire.Serial
      adios2::cxx adios2_core adios2::thirdparty::gtest CURL::libcurl)
   # Own working dir so .bp filenames don't alias other tests' server-side engines.
   set(XROOTD_LEGACY_DIR ${XROOTD_HTTPS_DIR}/legacy-wire)
   file(MAKE_DIRECTORY ${XROOTD_LEGACY_DIR})
   add_test(NAME "Remote.BPXRootDHttpLegacyWire.GetXRHttps"
      COMMAND Test.Engine.BP.XRootDHttpLegacyWire.Serial)
   set_tests_properties(Remote.BPXRootDHttpLegacyWire.GetXRHttps PROPERTIES
      FIXTURES_REQUIRED XRHttpsServer
      ENVIRONMENT "XRootDHttpsHost=localhost:${XROOTD_HTTP_PORT}"
      WORKING_DIRECTORY ${XROOTD_LEGACY_DIR})

   # HEAD support on data-request URLs: headers with the exact GET
   # Content-Length, no body.
   add_executable(Test.Engine.BP.XRootDHttpHead.Serial TestBPXRootDHttpHead.cpp)
   target_link_libraries(Test.Engine.BP.XRootDHttpHead.Serial
      adios2::cxx adios2_core adios2::thirdparty::gtest CURL::libcurl)
   # Own working dir so .bp filenames don't alias other tests' server-side engines.
   set(XROOTD_HEAD_DIR ${XROOTD_HTTPS_DIR}/head-req)
   file(MAKE_DIRECTORY ${XROOTD_HEAD_DIR})
   add_test(NAME "Remote.BPXRootDHttpHead.GetXRHttps"
      COMMAND Test.Engine.BP.XRootDHttpHead.Serial)
   set_tests_properties(Remote.BPXRootDHttpHead.GetXRHttps PROPERTIES
      FIXTURES_REQUIRED XRHttpsServer
      ENVIRONMENT "XRootDHttpsHost=localhost:${XROOTD_HTTP_PORT}"
      WORKING_DIRECTORY ${XROOTD_HEAD_DIR})

   # Client-side serverpath (URL prefix) plumbing: a prefix matching the
   # server's default /adios works end to end, a non-matching one must fail.
   add_executable(Test.Engine.BP.XRootDServerPath.Serial TestBPXRootDServerPath.cpp)
   target_link_libraries(Test.Engine.BP.XRootDServerPath.Serial
      adios2::cxx adios2_core adios2::thirdparty::gtest)
   # Own working dir so .bp filenames don't alias other tests' server-side engines.
   set(XROOTD_SERVERPATH_DIR ${XROOTD_HTTPS_DIR}/serverpath)
   file(MAKE_DIRECTORY ${XROOTD_SERVERPATH_DIR})
   add_test(NAME "Remote.BPXRootDServerPath.GetXRHttps"
      COMMAND Test.Engine.BP.XRootDServerPath.Serial)
   set_tests_properties(Remote.BPXRootDServerPath.GetXRHttps PROPERTIES
      FIXTURES_REQUIRED XRHttpsServer
      ENVIRONMENT "DoXRootDHttps=1;XRootDHttpsNoVerify=1;XRootDHttpsHost=localhost:${XROOTD_HTTP_PORT}"
      WORKING_DIRECTORY ${XROOTD_SERVERPATH_DIR})

   add_test(NAME generateXRootDHttpConfig COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/generateXRootDHttpConfig.sh $<TARGET_FILE:adios2_xrootd> $<TARGET_FILE:adios2_xrootd_http> ${XROOTD_XRD_PORT} ${XROOTD_HTTP_PORT})
   set_tests_properties(generateXRootDHttpConfig PROPERTIES WORKING_DIRECTORY ${XROOTD_HTTPS_DIR})

   add_test(NAME remoteXRHttpsServerSetup COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/start_xrootd_http.sh ${XROOTD_SERVER_BINARY} ${XROOTD_HTTPS_DIR} ${XROOTD_HTTP_PORT})
   set_tests_properties(remoteXRHttpsServerSetup PROPERTIES FIXTURES_SETUP XRHttpsServer WORKING_DIRECTORY ${XROOTD_HTTPS_DIR} TIMEOUT 60
      ENVIRONMENT "ADIOS2_XROOTD_ACCESSLOG=${XROOTD_HTTPS_ACCESS_LOG}")
   set_tests_properties(remoteXRHttpsServerSetup PROPERTIES DEPENDS "generateXRootDHttpConfig")

   add_test(NAME remoteXRHttpsServerCleanup COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/kill_xrootd_http.sh /tmp/xrootd-http-${XROOTD_HTTP_PORT}.pid)
   set_tests_properties(remoteXRHttpsServerCleanup PROPERTIES FIXTURES_CLEANUP XRHttpsServer)

   ##### add HTTPS remote tests below this line
   add_get_xrhttps_tests_helper(WriteReadADIOS2Transport)
   add_get_xrhttps_tests_helper(WriteMemorySelectionRead)
   add_get_xrhttps_tests_helper(XRootDSimpleFile)
   add_get_xrhttps_xrdcl_tests_helper(WriteReadADIOS2Transport)
   add_get_xrhttps_xrdcl_tests_helper(WriteMemorySelectionRead)
   add_get_xrhttps_xrdcl_tests_helper(XRootDSimpleFile)
   add_test(NAME "Remote.BPSelectionGet.RemoteAccuracy.GetXRHttps"
      COMMAND Test.Engine.BP.SelectionGet.Serial --gtest_filter=BPSelectionGetTest.RemoteAccuracy bp5)
   set_tests_properties(Remote.BPSelectionGet.RemoteAccuracy.GetXRHttps PROPERTIES
      FIXTURES_REQUIRED XRHttpsServer
      ENVIRONMENT "DoXRootDHttps=1;XRootDHttpsNoVerify=1;XRootDHttpsHost=localhost:${XROOTD_HTTP_PORT};XRootDAccessLog=${XROOTD_HTTPS_ACCESS_LOG}"
      WORKING_DIRECTORY ${XROOTD_HTTPS_DIR})
endif()

if(ADIOS2_HAVE_MPI)
  list(APPEND BP5LargeMeta "Engine.BP.BPLargeMetadata.BPWrite1D_LargeMetadata.BP5.MPI" "Engine.BP.BPLargeMetadata.ManyLongStrings.BP5.MPI")
endif()

set_tests_properties(${BP5LargeMeta} PROPERTIES RUN_SERIAL TRUE)

bp_gtest_add_tests_helper(MultiSpan MPI_NONE)
bp_gtest_add_tests_helper(WriteMemorySelectionRead MPI_ALLOW)
# test hadn't been run with bp3/4, needs adapting
bp5_gtest_add_tests_helper(WriteReadLocalVariables MPI_ALLOW)
bp_gtest_add_tests_helper(WriteReadLocalVariablesSel MPI_ALLOW)
bp_gtest_add_tests_helper(WriteReadLocalVariablesSelHighLevel MPI_ALLOW)
bp_gtest_add_tests_helper(ChangingShape MPI_ALLOW)
bp_gtest_add_tests_helper(ChangingShapeWithinStep MPI_ALLOW)
bp_gtest_add_tests_helper(WriteReadBlockInfo MPI_ALLOW)
bp_gtest_add_tests_helper(WriteReadVariableSpan MPI_ALLOW)
bp3_bp4_gtest_add_tests_helper(TimeAggregation MPI_ALLOW)
bp_gtest_add_tests_helper(NoXMLRecovery MPI_ALLOW)
bp3_bp4_gtest_add_tests_helper(StepsFileGlobalArray MPI_ALLOW)
bp_gtest_add_tests_helper(StepsFileLocalArray MPI_ALLOW)

bp_gtest_add_tests_helper(SelectionsOnRowMajorData MPI_NONE)
bp_gtest_add_tests_helper(SelectionsOnColumnMajorData MPI_NONE)
bp_gtest_add_tests_helper(NdSelections MPI_NONE)

# Fortran writer C++ reader test
if(ADIOS2_HAVE_Fortran)
  bp_gtest_add_tests_helper_Fortran(FortranToCppWriter MPI_ONLY)
  bp_gtest_add_tests_helper(FortranToCppReader MPI_ONLY)

  # Reader tests depend on writer tests completing first (MPI_ONLY tests)
  if(ADIOS2_HAVE_MPI)
    set_tests_properties(Engine.BP.BPFortranToCppRead.ADIOS2BPFortranToCppRead.BP3.MPI PROPERTIES
      DEPENDS Engine.BP.BPFortranToCppWriter.BP3.MPI)
    set_tests_properties(Engine.BP.BPFortranToCppRead.ADIOS2BPFortranToCppRead.BP4.MPI PROPERTIES
      DEPENDS Engine.BP.BPFortranToCppWriter.BP4.MPI)
    set_tests_properties(Engine.BP.BPFortranToCppRead.ADIOS2BPFortranToCppRead.BP5.MPI PROPERTIES
      DEPENDS Engine.BP.BPFortranToCppWriter.BP5.MPI)
    if(TEST Engine.BP.BPFortranToCppRead.ADIOS2BPFortranToCppRead.DAOS.MPI)
      set_tests_properties(Engine.BP.BPFortranToCppRead.ADIOS2BPFortranToCppRead.DAOS.MPI PROPERTIES
        DEPENDS Engine.BP.BPFortranToCppWriter.DAOS.MPI)
    endif()
  endif()

endif(ADIOS2_HAVE_Fortran)

if(NOT MSVC)
  bp_gtest_add_tests_helper(BufferSize MPI_NONE)
endif()

if(ADIOS2_HAVE_MPI)
  bp_gtest_add_tests_helper(WriteAggregateRead MPI_ONLY)
endif()

macro(bp5agg_gtest_add_tests testname mpi)
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BPAGG. .BP5.EWS
    WORKING_DIRECTORY ${EWS_DIR}
    EXTRA_ARGS "BP5" "AggregationType=EveryoneWritesSerial")
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BPAGG. .BP5.EW
    WORKING_DIRECTORY ${EW_DIR}
    EXTRA_ARGS "BP5" "AggregationType=EveryoneWrites")
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BPAGG. .BP5.TLS
    WORKING_DIRECTORY ${TLS_DIR}
    EXTRA_ARGS "BP5" "AggregationType=TwoLevelShm")
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BPAGG. .BP5.DSB
    WORKING_DIRECTORY ${DSB_DIR}
    EXTRA_ARGS "BP5" "AggregationType=DataSizeBased,EnableWriterRerouting=false")
  gtest_add_tests_helper(${testname} ${mpi} BP Engine.BPAGG. .BP5.DSB.RR
    WORKING_DIRECTORY ${RR_DIR}
    EXTRA_ARGS "BP5" "AggregationType=DataSizeBased,EnableWriterRerouting=true")
  daos_gtest_add_tests_helper(${testname} ${mpi} BP Engine.BPAGG. WORKING_DIRECTORY ${DAOS_DIR})
endmacro()

# BP5 only for now, so test all the aggregators while we're at it
bp5agg_gtest_add_tests(ParameterSelectSteps MPI_ALLOW)
bp5agg_gtest_add_tests(AppendAfterSteps MPI_ALLOW)
bp5agg_gtest_add_tests(DirectIO MPI_NONE)
bp5agg_gtest_add_tests(ReadMultithreaded MPI_NONE)
bp5agg_gtest_add_tests(NewFileAppendMode MPI_NONE)
bp5agg_gtest_add_tests(StepsFileGlobalArray MPI_ALLOW)

# Only a single test is enough, pick the latest engine
gtest_add_tests_helper(AccuracyDefaults MPI_NONE BP Engine.BP. .BP5
  WORKING_DIRECTORY ${BP5_DIR} EXTRA_ARGS "BP5"
)
daos_gtest_add_tests_helper(AccuracyDefaults MPI_NONE BP Engine.BP. WORKING_DIRECTORY ${DAOS_DIR})

# BP5 only: S3ObjectPath and the s3.json sidecar are BP5's
gtest_add_tests_helper(MovedStream MPI_NONE BP Engine.BP. .BP5
  WORKING_DIRECTORY ${BP5_DIR} EXTRA_ARGS "BP5"
)

# BP3 only for now
gtest_add_tests_helper(WriteNull MPI_ALLOW BP Engine.BP. .BP3
  WORKING_DIRECTORY ${BP3_DIR} EXTRA_ARGS "BP3"
)

# BP4 and BP5 but NOT BP3
bp4_bp5_gtest_add_tests_helper(WriteAppendReadADIOS2 MPI_ALLOW)
bp4_bp5_gtest_add_tests_helper(JoinedArray MPI_ALLOW)
bp4_bp5_gtest_add_tests_helper(OpenWithMetadata MPI_NONE)
if(NOT WIN32)
  bp5_gtest_add_tests_helper(MetadataFDClose MPI_NONE)
endif()
bp4_bp5_gtest_add_tests_helper(ActiveFlag MPI_NONE)
bp5_gtest_add_tests_helper(GetOutsideStep MPI_NONE)

# BP4 only for now
# gtest_add_tests_helper(WriteAppendReadADIOS2 MPI_ALLOW BP Engine.BP. .BP4
# WORKING_DIRECTORY ${BP4_DIR} EXTRA_ARGS "BP4"
# )
gtest_add_tests_helper(StepsInSituGlobalArray MPI_ALLOW BP Engine.BP. .BP4
  WORKING_DIRECTORY ${BP4_DIR} EXTRA_ARGS "BP4"
)
gtest_add_tests_helper(StepsInSituLocalArray MPI_ALLOW BP Engine.BP. .BP4
  WORKING_DIRECTORY ${BP4_DIR} EXTRA_ARGS "BP4"
)
# BP5 read-while-write (reader follows a still-active writer via the activeFlag)
gtest_add_tests_helper(StepsInSituGlobalArray MPI_ALLOW BP Engine.BP. .BP5
  WORKING_DIRECTORY ${BP5_DIR} EXTRA_ARGS "BP5"
)
gtest_add_tests_helper(StepsInSituLocalArray MPI_ALLOW BP Engine.BP. .BP5
  WORKING_DIRECTORY ${BP5_DIR} EXTRA_ARGS "BP5"
)
#gtest_add_tests_helper(JoinedArray MPI_ALLOW BP Engine.BP. .BP4
#  WORKING_DIRECTORY ${BP4_DIR} EXTRA_ARGS "BP4"
#)

# InquireVaribleException only for BP4 because BP5 works differently
gtest_add_tests_helper(InquireVariableException MPI_ALLOW BP Engine.BP. .BP4
  WORKING_DIRECTORY ${BP4_DIR} EXTRA_ARGS "BP4"
)

gtest_add_tests_helper(InquireDefine MPI_ALLOW BP Engine.BP. .BP5
  WORKING_DIRECTORY ${BP5_DIR} EXTRA_ARGS "BP5"
)
daos_gtest_add_tests_helper(InquireDefine MPI_ALLOW BP Engine.BP. WORKING_DIRECTORY ${DAOS_DIR})

gtest_add_tests_helper(InquireDefine MPI_ALLOW BP Engine.BP. .BP4
  WORKING_DIRECTORY ${BP4_DIR} EXTRA_ARGS "BP4"
)

# FileStream writer produces BP5; the reader conforms to the file's version
gtest_add_tests_helper(StepsInSituGlobalArray MPI_ALLOW BP Engine.BP. .FileStream
  WORKING_DIRECTORY ${FS_DIR} EXTRA_ARGS "FileStream"
)
gtest_add_tests_helper(StepsInSituLocalArray MPI_ALLOW BP Engine.BP. .FileStream
  WORKING_DIRECTORY ${FS_DIR} EXTRA_ARGS "FileStream"
)
