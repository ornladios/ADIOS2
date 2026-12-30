#!/bin/bash

# SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
#
# SPDX-License-Identifier: Apache-2.0

# Build libc++ and the ADIOS2 dependencies instrumented with a sanitizer.
# Usage: build-stack.sh <msan|tsan> <prefix>

set -euo pipefail

usage() {
  echo "usage: ${0##*/} <msan|tsan> <prefix>" >&2
  exit 1
}

# download <url> <directory>: unpack a release archive into <directory>
download() {
  local url=$1 dir=$2
  mkdir -p "${dir}"
  curl -fsSL --retry 3 -o "${dir}.tar" "${url}"
  tar -xf "${dir}.tar" -C "${dir}" --strip-components=1
  rm "${dir}.tar"
}

# clone <url> <tag> <directory>
clone() {
  local url=$1 tag=$2 dir=$3
  git clone --depth 1 --branch "${tag}" "${url}" "${dir}"
}

# cmake_install <directory> [cmake options...]
cmake_install() {
  local src=$1
  shift
  cmake -G Ninja -S "${src}" -B "${src}-build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="${prefix}/toolchain.cmake" \
    -DCMAKE_INSTALL_PREFIX="${prefix}" \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    "$@"
  cmake --build "${src}-build"
  cmake --install "${src}-build"
}

# autotools_install <directory> [configure options...]
autotools_install() (
  cd "$1"
  shift
  ./configure --prefix="${prefix}" "$@"
  make -j "$(nproc)" install
)

# libc++ has to match the compiler and comes first, the toolchain uses it
build_libcxx() {
  local version
  version=$(clang -dumpversion)
  download "https://github.com/llvm/llvm-project/releases/download/llvmorg-${version}/llvm-project-${version}.src.tar.xz" llvm
  CC=clang CXX=clang++ cmake -G Ninja -S llvm/runtimes -B llvm-build \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="${prefix}" \
    -DLLVM_ENABLE_RUNTIMES="libcxx;libcxxabi" \
    -DLIBCXXABI_USE_LLVM_UNWINDER=OFF \
    -DLLVM_USE_SANITIZER="${llvm_sanitizer}"
  cmake --build llvm-build --target install-cxxabi install-cxx
}

write_toolchain() {
  sed -e "s|@PREFIX@|${prefix}|g" -e "s|@SANITIZER_FLAGS@|${sanitizer_flags}|g" \
    "${script_dir}/toolchain.cmake.in" > "${prefix}/toolchain.cmake"
}

# bzip2 only has Makefiles, variables given to make override the ones they set
build_bzip2() (
  clone https://github.com/libarchive/bzip2.git bzip2-1.0.8 bzip2
  cd bzip2
  local -r vars=(
    CC=/usr/bin/clang
    CFLAGS="-fPIC -Wall -Winline -O2 -D_FILE_OFFSET_BITS=64 ${sanitizer_flags}"
    LDFLAGS="${sanitizer_flags}"
    PREFIX="${prefix}"
  )
  make -f Makefile-libbz2_so "${vars[@]}"
  make install "${vars[@]}"
  install libbz2.so.1.0.8 "${prefix}/lib"
  ln -sfn libbz2.so.1.0.8 "${prefix}/lib/libbz2.so.1.0"
  ln -sfn libbz2.so.1.0 "${prefix}/lib/libbz2.so"
)

build_cmake_projects() {
  clone https://github.com/madler/zlib.git v1.3.1 zlib
  cmake_install zlib

  clone https://github.com/zeromq/libzmq.git v4.3.5 zeromq
  cmake_install zeromq

  clone https://git.code.sf.net/p/libpng/code.git v1.6.43 libpng
  cmake_install libpng

  clone https://github.com/HDFGroup/hdf5.git hdf5-1_14_3 hdf5
  cmake_install hdf5 -DBUILD_TESTING=OFF
}

# The autotools projects take the toolchain flags through the environment
build_autotools_projects() (
  local -r link_flags="-L${prefix}/lib -Wl,-rpath,${prefix}/lib -Wno-unused-command-line-argument"
  export CC="/usr/bin/clang ${sanitizer_flags} ${link_flags}"
  export CXX="/usr/bin/clang++ ${sanitizer_flags} ${link_flags} -nostdinc++ -isystem ${prefix}/include/c++/v1 -stdlib=libc++"

  download https://github.com/ofiwg/libfabric/releases/download/v1.18.1/libfabric-1.18.1.tar.bz2 libfabric
  autotools_install libfabric --disable-efa --disable-shm --disable-verbs

  download https://github.com/libffi/libffi/releases/download/v3.4.6/libffi-3.4.6.tar.gz libffi
  autotools_install libffi
)

main() {
  [[ $# -eq 2 ]] || usage

  case $1 in
    msan)
      llvm_sanitizer=MemoryWithOrigins
      sanitizer_flags="-fsanitize=memory -fsanitize-memory-track-origins"
      ;;
    tsan)
      llvm_sanitizer=Thread
      sanitizer_flags="-fsanitize=thread"
      ;;
    *) usage ;;
  esac
  prefix=$2
  script_dir=$(dirname "$(readlink -f "$0")")
  work_dir=$(mktemp -d)
  readonly llvm_sanitizer sanitizer_flags prefix script_dir work_dir
  trap 'rm -rf "${work_dir}"' EXIT

  set -x
  mkdir -p "${prefix}"
  cd "${work_dir}"

  build_libcxx
  write_toolchain
  build_bzip2
  build_cmake_projects
  build_autotools_projects
}

main "$@"
