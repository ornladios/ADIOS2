# SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
#
# SPDX-License-Identifier: Apache-2.0


# This file contains the option and dependency logic.  The configuration
# options are designed to be tertiary: ON, OFF, or AUTO.  If AUTO, we try to
# determine if dependencies are available and enable the option if we find
# them, otherwise we disable it.  If explicitly ON then a failure to find
# dependencies is an error,

# Helper function to extract a common prefix from two strings
function(string_get_prefix in0 in1 outVar)
  string(LENGTH "${in0}" len0)
  string(LENGTH "${in1}" len1)
  set(lenMax ${len0})
  if(len1 LESS len0)
    set(lenMax ${len1})
  endif()
  set(lenPfx 0)
  if(lenMax GREATER 0)
    foreach(len RANGE 1 ${lenMax})
      string(SUBSTRING "${in0}" 0 ${len} sub0)
      string(SUBSTRING "${in1}" 0 ${len} sub1)
      if(NOT (sub0 STREQUAL sub1))
        break()
      endif()
      set(lenPfx ${len})
    endforeach()
  endif()
  string(SUBSTRING "${in0}" 0 ${lenPfx} outTmp)
  set(${outVar} "${outTmp}" PARENT_SCOPE)
endfunction()

# Helper function to strip a common prefix off an input string
function(string_strip_prefix pfx in outVar)
  string(LENGTH "${pfx}" lenPfx)
  string(LENGTH "${in}" lenIn)
  if(lenPfx GREATER lenIn)
    set(${outVar} "" PARENT_SCOPE)
    return()
  endif()
  string(SUBSTRING "${in}" 0 ${lenPfx} inPfx)
  if(NOT pfx STREQUAL inPfx)
    set(${outVar} "" PARENT_SCOPE)
    return()
  endif()
  string(SUBSTRING "${in}" ${lenPfx} -1 outTmp)
  set(${outVar} "${outTmp}" PARENT_SCOPE)
endfunction()

# Extract the common prefix from a collection of variables
function(lists_get_prefix listVars outVar)
  foreach(l IN LISTS listVars)
    foreach(d IN LISTS ${l})
      if(NOT prefix)
        set(prefix "${d}")
        continue()
      endif()
      string_get_prefix("${prefix}" "${d}" prefix)
      if(NOT prefix)
        set(${outVar} "" PARENT_SCOPE)
        return()
      endif()
    endforeach()
  endforeach()
  set(${outVar} "${prefix}" PARENT_SCOPE)
endfunction()

# Multithreading
find_package(Threads REQUIRED)

# BigWhoop
if(ADIOS2_USE_BigWhoop STREQUAL AUTO)
 find_package(BWC CONFIG)
elseif(ADIOS2_USE_BigWhoop)
  find_package(BWC REQUIRED CONFIG)
endif()
if(BWC_FOUND)
  set(ADIOS2_HAVE_BigWhoop TRUE)
endif()

# Blosc2
# Blosc2 declares SameMajorVersion compatibility, so search each supported
# major separately, newest first.  The installed config repeats the match.
if(ADIOS2_USE_Blosc2)
  set(ADIOS2_Blosc2_FIND_VERSION 3)
  set(_blosc2_dir "${Blosc2_DIR}")
  find_package(Blosc2 ${ADIOS2_Blosc2_FIND_VERSION} QUIET)
  if(NOT Blosc2_FOUND)
    # The failed search may have replaced a user-supplied Blosc2_DIR
    if(_blosc2_dir)
      set(Blosc2_DIR "${_blosc2_dir}" CACHE PATH "" FORCE)
    else()
      unset(Blosc2_DIR CACHE)
    endif()
    set(ADIOS2_Blosc2_FIND_VERSION 2.10.1)
    if(ADIOS2_USE_Blosc2 STREQUAL AUTO)
      find_package(Blosc2 ${ADIOS2_Blosc2_FIND_VERSION} QUIET)
    else()
      find_package(Blosc2 ${ADIOS2_Blosc2_FIND_VERSION} REQUIRED)
    endif()
  endif()
endif()
if(Blosc2_FOUND)
  if (CMAKE_VERSION VERSION_LESS 3.18)
    message(FATAL_ERROR "Blosc2 dependency requires CMake>=3.18.")
  endif()

  set(ADIOS2_HAVE_Blosc2 TRUE)
  if(TARGET Blosc2::blosc2_shared)
    set(blosc2_shlib_available ON)
  endif()

  if(TARGET Blosc2::blosc2_static)
    set(blosc2_slib_available ON)
  endif()

  if (blosc2_shlib_available AND (NOT blosc2_slib_available OR ADIOS2_Blosc2_PREFER_SHARED))
    set(adios2_blosc2_tgt Blosc2::blosc2_shared)
  elseif(blosc2_slib_available)
    set(adios2_blosc2_tgt Blosc2::blosc2_static)
  else()
    message(FATAL_ERROR "Blosc2 cmake package found but no targets exists inside it.")
  endif()

  add_library(adios2_blosc2 ALIAS ${adios2_blosc2_tgt})
endif()

# BZip2
if(ADIOS2_USE_BZip2 STREQUAL AUTO)
  find_package(BZip2)
elseif(ADIOS2_USE_BZip2)
  find_package(BZip2 REQUIRED)
endif()
if(BZIP2_FOUND)
  set(ADIOS2_HAVE_BZip2 TRUE)
endif()

# ZFP
if(ADIOS2_USE_ZFP)
  find_package(ZFP 1.0.0 CONFIG QUIET)
  if(NOT ZFP_FOUND)
    if(ADIOS2_USE_ZFP STREQUAL AUTO)
      find_package(ZFP 0.5.3 CONFIG)
    else()
      find_package(ZFP 0.5.3 REQUIRED CONFIG)
    endif()
  endif()
endif()
if(ZFP_FOUND)
  set(ADIOS2_HAVE_ZFP TRUE)
  set(ADIOS2_HAVE_ZFP_CUDA ${ZFP_WITH_CUDA})

  # Older versions of ZFP
  if(NOT ADIOS2_HAVE_ZFP_CUDA)
    get_target_property(ZFP_INCLUDE_DIRECTORIES zfp::zfp INTERFACE_INCLUDE_DIRECTORIES)
    set(CMAKE_REQUIRED_INCLUDES ${ZFP_INCLUDE_DIRECTORIES})
    set(CMAKE_REQUIRED_LIBRARIES zfp::zfp)
    include(CheckCSourceRuns)
    check_c_source_runs("
    #include <zfp.h>

    int main()
    {
      zfp_stream* stream = zfp_stream_open(NULL);
      return !zfp_stream_set_execution(stream, zfp_exec_cuda);
    }"
    ADIOS2_HAVE_ZFP_CUDA)
    unset(CMAKE_REQUIRED_INCLUDES)
    unset(CMAKE_REQUIRED_LIBRARIES)
  endif()

  if(ADIOS2_HAVE_ZFP_CUDA)
    add_compile_definitions(ADIOS2_HAVE_ZFP_CUDA)
  endif()
endif()

# SZ
if(ADIOS2_USE_SZ STREQUAL AUTO)
  find_package(SZ)
elseif(ADIOS2_USE_SZ)
  find_package(SZ REQUIRED)
endif()
if(SZ_FOUND)
  set(ADIOS2_HAVE_SZ TRUE)
endif()

# SZ3
if(ADIOS2_USE_SZ3 STREQUAL AUTO)
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(ZSTD QUIET IMPORTED_TARGET libzstd)
  endif()
  find_package(SZ3 QUIET CONFIG)
elseif(ADIOS2_USE_SZ3)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(ZSTD REQUIRED IMPORTED_TARGET libzstd)
  find_package(SZ3 REQUIRED CONFIG)
endif()
if(SZ3_FOUND)
  set(ADIOS2_HAVE_SZ3 TRUE)
endif()

# LIBPRESSIO
if(ADIOS2_USE_LIBPRESSIO STREQUAL AUTO)
 find_package(LibPressio QUIET CONFIG)
 find_package(std_compat QUIET CONFIG)
elseif(ADIOS2_USE_LIBPRESSIO)
  find_package(LibPressio REQUIRED CONFIG)
  find_package(std_compat REQUIRED CONFIG)
endif()
if(TARGET LibPressio::libpressio)
  set(ADIOS2_HAVE_LIBPRESSIO TRUE)
endif()

# MGARD
if(ADIOS2_USE_MGARD STREQUAL AUTO)
  find_package(mgard CONFIG)
elseif(ADIOS2_USE_MGARD)
  find_package(mgard REQUIRED CONFIG)
endif()
if(mgard_FOUND)
  set(ADIOS2_HAVE_MGARD TRUE)
  if(ADIOS2_USE_MGARD_MDR STREQUAL AUTO)
    set(ADIOS2_HAVE_MGARD_MDR ${MGARD_ENABLE_MDR})
  elseif(ADIOS2_USE_MGARD_MDR)
    if(NOT MGARD_ENABLE_MDR)
      message(SEND_ERROR "ADIOS2_USE_MGARD_MDR turned on but MGARD not built with MDR")
    endif()
    set(ADIOS2_HAVE_MGARD_MDR TRUE)
  else()
    set(ADIOS2_HAVE_MGARD_MDR FALSE)
  endif()
endif()

# CAESAR 
set(ADIOS2_HAVE_CAESAR FALSE)
if(ADIOS2_USE_CAESAR STREQUAL AUTO)
  find_package(CAESAR CONFIG QUIET)
elseif(ADIOS2_USE_CAESAR)
  find_package(CAESAR REQUIRED CONFIG)
endif()

if(CAESAR_FOUND)
  set(ADIOS2_HAVE_CAESAR TRUE)
endif()

# PRODM
set(ADIOS2_HAVE_PRODM FALSE)
if(ADIOS2_USE_PRODM STREQUAL AUTO)
  find_package(ProDM CONFIG)
elseif(ADIOS2_USE_PRODM)
  find_package(ProDM REQUIRED CONFIG)
endif()
if(ProDM_FOUND)
  set(ADIOS2_HAVE_PRODM TRUE)
endif()

# PNG
if(ADIOS2_USE_PNG STREQUAL AUTO)
  find_package(PNG 1.6.0)
elseif(ADIOS2_USE_PNG)
  find_package(PNG 1.6.0 REQUIRED)
endif()
if(PNG_FOUND)
  set(ADIOS2_HAVE_PNG TRUE)
endif()

set(mpi_find_components C)

if(ADIOS2_USE_Derived_Variable)
    set(ADIOS2_HAVE_Derived_Variable TRUE)
endif()

if(ADIOS2_USE_Kokkos AND ADIOS2_USE_CUDA)
  message(FATAL_ERROR "ADIOS2_USE_Kokkos is incompatible with ADIOS2_USE_CUDA")
endif()

# Kokkos
if(ADIOS2_USE_Kokkos)
  if(ADIOS2_USE_Kokkos STREQUAL AUTO)
    find_package(Kokkos 3.7 QUIET)
  else()
    find_package(Kokkos 3.7 REQUIRED)
  endif()
  if(Kokkos_FOUND)
    set(ADIOS2_HAVE_Kokkos TRUE)
    if(Kokkos_ENABLE_CUDA OR Kokkos_ENABLE_HIP OR Kokkos_ENABLE_SYCL)
      if(Kokkos_ENABLE_CUDA)
        set(ADIOS2_HAVE_Kokkos_CUDA TRUE)
        enable_language(CUDA)
      endif()
      if(Kokkos_ENABLE_HIP)
        set(ADIOS2_HAVE_Kokkos_HIP TRUE)
        enable_language(HIP)
      endif()
      if(Kokkos_ENABLE_SYCL)
        set(ADIOS2_HAVE_Kokkos_SYCL TRUE)
      endif()
      set(ADIOS2_HAVE_GPU_Support TRUE)
    endif()
  endif()
endif()

# CUDA
if(ADIOS2_USE_CUDA)
  include(CheckLanguage)
  check_language(CUDA)
  if(ADIOS2_USE_CUDA STREQUAL AUTO)
    find_package(CUDAToolkit QUIET)
  else()
    find_package(CUDAToolkit REQUIRED)
  endif()
  if(CMAKE_CUDA_COMPILER AND CUDAToolkit_FOUND)
    enable_language(CUDA)
    set(ADIOS2_HAVE_CUDA TRUE)
    set(ADIOS2_HAVE_GPU_Support TRUE)
  endif()
endif()

if(ADIOS2_HAVE_Kokkos AND ADIOS2_HAVE_CUDA)
    message(FATAL_ERROR "The Kokkos and CUDA backends cannot be active concurrently")
endif()

# Fortran
if(ADIOS2_USE_Fortran STREQUAL AUTO)
  include(CheckLanguage)
  check_language(Fortran)
  if(CMAKE_Fortran_COMPILER)
    enable_language(Fortran)
  endif()
elseif(ADIOS2_USE_Fortran)
  enable_language(Fortran)
endif()
if(CMAKE_Fortran_COMPILER_LOADED)
  set(ADIOS2_HAVE_Fortran TRUE)
  list(APPEND mpi_find_components Fortran)

  include(CheckFortranSourceCompiles)
  check_fortran_source_compiles("
    program testargs
      integer :: n
      character(len=256) :: v
      n = command_argument_count()
      call get_command_argument(0, v)
    end program testargs"
    ADIOS2_HAVE_FORTRAN_F03_ARGS
    SRC_EXT F90
  )
  check_fortran_source_compiles("
    program testargs
      integer :: n
      character(len=256) :: v
      n = iargc()
      call getarg(0, v)
    end program testargs"
    ADIOS2_HAVE_FORTRAN_GNU_ARGS
    SRC_EXT F90
  )
endif()

# MPI
list(APPEND mpi_find_components OPTIONAL_COMPONENTS CXX)
if(ADIOS2_USE_MPI STREQUAL AUTO)
  find_package(MPI COMPONENTS ${mpi_find_components})
elseif(ADIOS2_USE_MPI)
  find_package(MPI COMPONENTS ${mpi_find_components} REQUIRED)
endif()
if(MPI_FOUND)
  set(ADIOS2_HAVE_MPI TRUE)
endif()

# ZeroMQ
if(ADIOS2_USE_ZeroMQ STREQUAL AUTO)
  find_package(ZeroMQ 4.1 CONFIG QUIET)
  if(NOT ZeroMQ_FOUND)
    find_package(ZeroMQ 4.1 MODULE)
  endif()
elseif(ADIOS2_USE_ZeroMQ)
  find_package(ZeroMQ 4.1 CONFIG QUIET)
  if(NOT ZeroMQ_FOUND)
    find_package(ZeroMQ 4.1 MODULE REQUIRED)
  endif()
endif()
if(ZeroMQ_FOUND)
    set(ADIOS2_HAVE_ZeroMQ TRUE)
endif()

# DataMan
if(ZeroMQ_FOUND)
    if(ADIOS2_USE_DataMan STREQUAL AUTO)
        set(ADIOS2_HAVE_DataMan TRUE)
    elseif(ADIOS2_USE_DataMan)
        set(ADIOS2_HAVE_DataMan TRUE)
    endif()
endif()

# MHS
if(ADIOS2_USE_MHS STREQUAL AUTO)
    set(ADIOS2_HAVE_MHS TRUE)
elseif(ADIOS2_USE_MHS)
    set(ADIOS2_HAVE_MHS TRUE)
endif()

# SSC (requires MPI)
if(MPI_FOUND)
    if(ADIOS2_USE_SSC STREQUAL AUTO)
        set(ADIOS2_HAVE_SSC TRUE)
    elseif(ADIOS2_USE_SSC)
        set(ADIOS2_HAVE_SSC TRUE)
    endif()
endif()

# DataSpaces
if(MPI_FOUND)
    if(ADIOS2_USE_DataSpaces STREQUAL AUTO)
        find_package(DataSpaces 2.1.1)
    elseif(ADIOS2_USE_DataSpaces)
        find_package(DataSpaces 2.1.1 REQUIRED)
    endif()
    if(DATASPACES_FOUND)
        set(ADIOS2_HAVE_DataSpaces TRUE)
    endif()
endif()

# HDF5
if(ADIOS2_USE_HDF5 STREQUAL AUTO)
  find_package(HDF5 COMPONENTS C)
elseif(ADIOS2_USE_HDF5)
  find_package(HDF5 REQUIRED COMPONENTS C)
endif()

if (HDF5_FOUND)
  if(HDF5_IS_PARALLEL AND NOT ADIOS2_HAVE_MPI)
    message(FATAL_ERROR "MPI is disabled but parallel HDF5 is detected.")
  endif()
  set(ADIOS2_HAVE_HDF5 TRUE)

  # HDF5 VOL requires 1.13+
  if(ADIOS2_USE_HDF5_VOL AND ADIOS2_HAVE_HDF5)
    if(HDF5_VERSION GREATER_EQUAL 1.14)
      set(ADIOS2_HAVE_HDF5_VOL TRUE)
    else()
      set(ADIOS2_HAVE_HDF5_VOL FALSE)
      if(ADIOS2_USE_HDF5_VOL STREQUAL ON)
        message(FATAL_ERROR "ADIOS HDF5_VOL requires HDF5>=1.14+")
      endif()
    endif()
  endif()
endif()

# IME
if(ADIOS2_USE_IME STREQUAL AUTO)
  find_package(IME)
elseif(ADIOS2_USE_IME)
  find_package(IME REQUIRED)
endif()
if(IME_FOUND)
  set(ADIOS2_HAVE_IME TRUE)
endif()


# Python

# Not supported on PGI
if(CMAKE_CXX_COMPILER_ID STREQUAL PGI)
  if(ADIOS2_USE_Python STREQUAL ON)
    message(FATAL_ERROR "Python bindings are not supported with the PGI compiler")
  elseif(ADIOS2_USE_Python STREQUAL AUTO)
    message(WARNING "Disabling python bindings as they are not supported with the PGI compiler")
    set(ADIOS2_USE_Python OFF)
  endif()
endif()

# Not supported without shared libs
if(NOT SHARED_LIBS_SUPPORTED)
  if(ADIOS2_USE_Python STREQUAL ON)
    message(FATAL_ERROR "Python bindings are not supported without shared library support")
  elseif(ADIOS2_USE_Python STREQUAL AUTO)
    message(WARNING "Disabling python bindings since no shared library support was detected.")
    set(ADIOS2_USE_Python OFF)
  endif()
endif()

# nanobind requires Python >= 3.9. Stable ABI (abi3) support requires >= 3.12.
option(ADIOS2_USE_PythonStableABI
  "Build Python bindings as a stable-ABI extension (.abi3.so) compatible with \
any Python >= 3.12. Requires CMake >= 3.26 and Python >= 3.12." OFF)

if(ADIOS2_USE_PythonStableABI)
  if(CMAKE_VERSION VERSION_LESS "3.26")
    message(FATAL_ERROR "ADIOS2_USE_PythonStableABI requires CMake >= 3.26 "
      "(found ${CMAKE_VERSION})")
  endif()
  set(adios2_python_min_ver 3.12)
  set(maybe_python_sabi_component Development.SABIModule)
else()
  set(adios2_python_min_ver 3.9)
  set(maybe_python_sabi_component)
endif()

if(ADIOS2_USE_PIP)
  find_package(Python ${adios2_python_min_ver} REQUIRED
    COMPONENTS Interpreter Development.Module ${maybe_python_sabi_component})
  if(ADIOS2_HAVE_MPI)
    find_package(PythonModule REQUIRED COMPONENTS mpi4py mpi4py/mpi4py.h)
  endif()
  set(ADIOS2_HAVE_PIP TRUE)
elseif(ADIOS2_USE_Python STREQUAL AUTO)
  find_package(Python ${adios2_python_min_ver}
    COMPONENTS Interpreter Development.Module ${maybe_python_sabi_component})
  if(Python_FOUND AND ADIOS2_HAVE_MPI)
    find_package(PythonModule COMPONENTS mpi4py mpi4py/mpi4py.h)
  endif()
elseif(ADIOS2_USE_Python)
  find_package(Python ${adios2_python_min_ver} REQUIRED
    COMPONENTS Interpreter Development.Module ${maybe_python_sabi_component})
  if(ADIOS2_HAVE_MPI)
    find_package(PythonModule REQUIRED COMPONENTS mpi4py mpi4py/mpi4py.h)
  endif()
endif()
if(Python_FOUND)
  if(ADIOS2_HAVE_MPI)
    if(PythonModule_mpi4py_FOUND)
      set(ADIOS2_HAVE_Python ON)
    endif()
  else()
    set(ADIOS2_HAVE_Python ON)
  endif()
endif()

# Python free-threaded (no-GIL) support (requires Python >= 3.13 with --disable-gil)
if(ADIOS2_HAVE_Python AND
   (ADIOS2_USE_PythonFreeThreaded STREQUAL AUTO OR ADIOS2_USE_PythonFreeThreaded))
  string(REGEX REPLACE "[^-]*-([^-]*)-.*" "\\1" _adios2_py_abi "${Python_SOABI}")
  if(_adios2_py_abi MATCHES "[0-9]t")
    set(ADIOS2_HAVE_PythonFreeThreaded TRUE)
  elseif(NOT ADIOS2_USE_PythonFreeThreaded STREQUAL AUTO)
    message(FATAL_ERROR
      "ADIOS2_USE_PythonFreeThreaded requires a free-threaded Python build "
      "(Python >= 3.13 compiled with --disable-gil), but the detected Python "
      "${Python_VERSION} does not support it.")
  endif()
  unset(_adios2_py_abi)
endif()

# Even if no python support, we still want the interpreter for tests
if(BUILD_TESTING AND NOT Python_Interpreter_FOUND)
  find_package(Python REQUIRED COMPONENTS Interpreter)
endif()

if(Python_Interpreter_FOUND)
  # Setup output directories
  if(Python_Development_FOUND)
    lists_get_prefix("Python_INCLUDE_DIRS;Python_LIBRARIES;Python_SITEARCH" _Python_DEVPREFIX)
  else()
    lists_get_prefix("Python_EXECUTABLE;Python_SITEARCH" _Python_DEVPREFIX)
  endif()
  string_strip_prefix(
    "${_Python_DEVPREFIX}" "${Python_SITEARCH}" CMAKE_INSTALL_PYTHONDIR_DEFAULT
  )
  set(CMAKE_INSTALL_PYTHONDIR "${CMAKE_INSTALL_PYTHONDIR_DEFAULT}"
    CACHE PATH "Install directory for python modules"
  )
  mark_as_advanced(CMAKE_INSTALL_PYTHONDIR)
  set(CMAKE_PYTHON_OUTPUT_DIRECTORY
    ${PROJECT_BINARY_DIR}/${CMAKE_INSTALL_PYTHONDIR}
  )
endif()

# Sst
if(ADIOS2_USE_SST AND NOT WIN32)
  set(ADIOS2_HAVE_SST TRUE)
  find_package(LIBFABRIC 1.6)
  if(LIBFABRIC_FOUND)
    set(ADIOS2_SST_HAVE_LIBFABRIC TRUE)
    find_package(CrayDRC)
    if(CrayDRC_FOUND)
      set(ADIOS2_SST_HAVE_CRAY_DRC TRUE)
    endif()

    try_compile(ADIOS2_SST_HAVE_CRAY_CXI
      ${ADIOS2_BINARY_DIR}/check_libfabric_cxi
      ${ADIOS2_SOURCE_DIR}/cmake/check_libfabric_cxi.c
      CMAKE_FLAGS
        "-DINCLUDE_DIRECTORIES=${LIBFABRIC_INCLUDE_DIRS}"
        "-DLINK_DIRECTORIES=${LIBFABRIC_LIBRARIES}")
    message(STATUS "Libfabric support for the HPE CXI provider: ${ADIOS2_SST_HAVE_CRAY_CXI}")
  endif()
  if (ADIOS2_HAVE_MPI)
    set(CMAKE_REQUIRED_LIBRARIES "MPI::MPI_CXX;Threads::Threads")
    include(CheckCXXSourceRuns)
    check_cxx_source_runs([=[
        #include <chrono>
        #include <future>
        #include <mpi.h>
        #include <thread>
        #include <stdlib.h>

        #if !defined(MPICH)
        #error "MPICH is the only supported library"
        #endif

        int main()
        {
          // Timeout after 5 second
          auto task = std::async(std::launch::async, []() {
                                 std::this_thread::sleep_for(std::chrono::seconds(5));
                                 exit(EXIT_FAILURE);
          });

          char* port_name = new char[MPI_MAX_PORT_NAME];
          MPI_Init_thread(NULL, NULL, MPI_THREAD_MULTIPLE, NULL);
          MPI_Open_port(MPI_INFO_NULL, port_name);
          MPI_Close_port(port_name);
          MPI_Finalize();
          exit(EXIT_SUCCESS);
        }]=]
    ADIOS2_SST_HAVE_MPI_DP_HEURISTICS_PASSED)
    unset(CMAKE_REQUIRED_LIBRARIES)
  endif()

  # UCX
  if(ADIOS2_USE_UCX STREQUAL AUTO)
    find_package(UCX 1.9.0)
  elseif(ADIOS2_USE_UCX)
    find_package(UCX 1.9.0)
  endif()
  if(UCX_FOUND)
    set(ADIOS2_SST_HAVE_UCX TRUE)
    set(ADIOS2_HAVE_UCX TRUE)
  endif()

  # Mercury
  if(ADIOS2_USE_Mercury STREQUAL AUTO)
    find_package(MERCURY 2.0.0 QUIET)
    find_package(MARGO QUIET)
  elseif(ADIOS2_USE_Mercury)
    find_package(MERCURY 2.0.0 REQUIRED)
    find_package(MARGO REQUIRED)
  endif()
  if(MERCURY_FOUND AND MARGO_FOUND)
    set(ADIOS2_SST_HAVE_MERCURY TRUE)
    set(ADIOS2_HAVE_MERCURY TRUE)
  endif()
endif()

# DAOS
if(ADIOS2_USE_DAOS STREQUAL AUTO)
  find_package(DAOS)
  if(DAOS_FOUND)
    set(ADIOS2_HAVE_DAOS TRUE)
    find_package(Caliper)
    if(Caliper_FOUND)
      set(ADIOS2_HAVE_Caliper TRUE)
    endif()
  endif()
elseif(ADIOS2_USE_DAOS)
  find_package(DAOS REQUIRED)
  set(ADIOS2_HAVE_DAOS TRUE)
  find_package(Caliper)
  if(Caliper_FOUND)
    set(ADIOS2_HAVE_Caliper TRUE)
  endif()
endif()

#SysV IPC
set(ADIOS2_HAVE_SysVShMem OFF)
if(ADIOS2_USE_SysVShMem)
  if(UNIX)
    include(CheckSymbolExists)
    CHECK_SYMBOL_EXISTS(shmget "sys/ipc.h;sys/shm.h" HAVE_shmget)
  endif()
  if(HAVE_shmget)
    set(ADIOS2_HAVE_SysVShMem ON)
  elseif(NOT ADIOS2_USE_SysVShMem STREQUAL AUTO)
    message(FATAL_ERROR "ADIOS2_USE_SysVShMem=ON but SysV shared memory (shmget) is unavailable")
  endif()
endif()

#Profiling
if(ADIOS2_USE_Profiling STREQUAL AUTO)
  if(BUILD_SHARED_LIBS)
    set(ADIOS2_HAVE_Profiling ON)
  else()
    set(ADIOS2_HAVE_Profiling OFF)
  endif()
elseif(ADIOS2_USE_Profiling)
  set(ADIOS2_HAVE_Profiling ON)
endif()

# Sodium for EncryptionOperator
if(ADIOS2_USE_Sodium STREQUAL AUTO)
  find_package(Sodium 1.0.4)
elseif(ADIOS2_USE_Sodium)
  find_package(Sodium 1.0.4 REQUIRED)
endif()
if(Sodium_FOUND)
  set(ADIOS2_HAVE_Sodium TRUE)
endif()

if(ADIOS2_USE_SealKeygen)
  set(ADIOS2_HAVE_SealKeygen TRUE)
endif()

# Catalyst stub library for ParaViewFidesEngine plugin for in situ vis
if(ADIOS2_USE_Catalyst STREQUAL AUTO)
  find_package(catalyst 2.0 QUIET)
elseif(ADIOS2_USE_Catalyst)
  find_package(catalyst 2.0 REQUIRED)
endif()
if(catalyst_FOUND)
  set(ADIOS2_HAVE_Catalyst TRUE)
endif()

# AWS S3
if(ADIOS2_USE_AWSSDK STREQUAL AUTO)
    find_package(AWSSDK 1.10.15 COMPONENTS s3)
elseif(ADIOS2_USE_AWSSDK)
    find_package(AWSSDK 1.10.15 REQUIRED COMPONENTS s3)
endif()
if(AWSSDK_FOUND)
    set(ADIOS2_HAVE_AWSSDK TRUE)
endif(AWSSDK_FOUND)

# OpenSSL
if(ADIOS2_USE_OpenSSL STREQUAL AUTO)
  find_package(OpenSSL COMPONENTS Crypto SSL)
elseif(ADIOS2_USE_OpenSSL)
  find_package(OpenSSL REQUIRED COMPONENTS Crypto SSL)
endif()
if(OpenSSL_FOUND)
  set(ADIOS2_HAVE_OpenSSL TRUE)
endif()

# XRootD
if(ADIOS2_USE_XRootD STREQUAL AUTO)
  find_package(XRootD QUIET COMPONENTS CLIENT UTILS SSI)
elseif(ADIOS2_USE_XRootD)
  find_package(XRootD REQUIRED COMPONENTS CLIENT UTILS SSI)
endif()
if(XRootD_FOUND)
  set(ADIOS2_HAVE_XRootD TRUE)
  find_program(XROOTD_SERVER_BINARY xrootd
               HINTS
               ${XROOTD_DIR}
               $ENV{XROOTD_DIR}
               /usr
               /opt/xrootd
               PATH_SUFFIXES bin
  )

endif()

# CURL (for HTTPS remote access to XRootD SSI services)
if(ADIOS2_USE_CURL STREQUAL AUTO)
  find_package(CURL QUIET)
elseif(ADIOS2_USE_CURL)
  find_package(CURL REQUIRED)
endif()
if(CURL_FOUND)
  set(ADIOS2_HAVE_CURL TRUE)
endif()

# Campaign Management
if(ADIOS2_USE_Campaign STREQUAL AUTO)
  find_package(SQLite3)
  if (SQLite3_FOUND)
    find_package(ZLIB)
  endif()
  if (SQLite3_FOUND AND ZLIB_FOUND)
    message(STATUS "Sqlite3 and ZLIB found. Turn on Campaign Management")
    set(ADIOS2_HAVE_Campaign TRUE)
  endif()
elseif(ADIOS2_USE_Campaign)
  find_package(SQLite3 REQUIRED)
  if (SQLite3_FOUND)
    find_package(ZLIB REQUIRED)
  endif()
  if (SQLite3_FOUND AND ZLIB_FOUND)
    message(STATUS "Sqlite3 and ZLIB found. Turn on Campaign Management")
    set(ADIOS2_HAVE_Campaign TRUE)
  endif()
endif()

# Optional codecs for compressed Campaign files.
if(ADIOS2_HAVE_Campaign)
  adios2_find_campaign_codec(ZSTD zstd.h zstd)
  adios2_find_campaign_codec(LZMA lzma.h lzma)
  adios2_find_campaign_codec(BZIP2 bzlib.h bz2)
  adios2_find_campaign_codec(LZ4 lz4frame.h lz4)
endif()

# FindSQLite3 provided SQLite::SQLite3 prior to CMake 4.3, which renamed it
# to SQLite3::SQLite3: https://cmake.org/cmake/help/latest/module/FindSQLite3.html
if(SQLite3_FOUND AND NOT TARGET SQLite3::SQLite3) # CMake < 4.3
  add_library(SQLite3::SQLite3 ALIAS SQLite::SQLite3)
endif()

# KVCache
if(ADIOS2_USE_KVCACHE STREQUAL AUTO)
    find_package(hiredis QUIET)
elseif(ADIOS2_USE_KVCACHE)
    find_package(hiredis REQUIRED)
endif()
if (hiredis_FOUND)
  message(STATUS "hiredis found. Turn on KVCache")
  set(ADIOS2_HAVE_KVCACHE TRUE)
  FIND_PROGRAM(REDIS_SERVER_BINARY redis-server
    HINTS
    ${REDIS_DIR}
    $ENV{REDIS_DIR}
    /usr
    /opt/redis
    PATH_SUFFIXES src
  )
  message(STATUS "redis server binary is ${REDIS_SERVER_BINARY}")
  FIND_PROGRAM(REDIS_CLI_BINARY redis-cli
    HINTS
    ${REDIS_DIR}
    $ENV{REDIS_DIR}
    /usr
    /opt/redis
    PATH_SUFFIXES src
  )
  message(STATUS "redis cli binary is ${REDIS_CLI_BINARY}")
endif()

# Multithreading
find_package(Threads REQUIRED)

# Floating point detection
include(CheckTypeRepresentation)

#check_float_type_representation(float FLOAT_TYPE_C)
#check_float_type_representation(double DOUBLE_TYPE_C)
#check_float_type_representation("long double" LONG_DOUBLE_TYPE_C)

if(ADIOS2_HAVE_Fortran)
  #check_float_type_representation(real REAL_TYPE_Fortran LANGUAGE Fortran)
  #check_float_type_representation("real(kind=4)" REAL4_TYPE_Fortran LANGUAGE Fortran)
  #check_float_type_representation("real(kind=8)" REAL8_TYPE_Fortran LANGUAGE Fortran)
  #check_float_type_representation("real(kind=16)" REAL16_TYPE_Fortran LANGUAGE Fortran)

  include(CheckFortranCompilerFlag)
  check_fortran_compiler_flag("-fallow-argument-mismatch -w" ADIOS2_USE_Fortran_flag_argument_mismatch)
endif()
