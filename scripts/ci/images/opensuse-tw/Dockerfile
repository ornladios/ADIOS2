# SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
#
# SPDX-License-Identifier: Apache-2.0

# Sanitizer CI images, see build-images-opensuse-tw for the targets:
#   system        ASan and UBSan, which only need system packages
#   instrumented  MSan or TSan (SANITIZER=msan|tsan), with libc++ and the
#                 dependencies built with the sanitizer under /opt/<SANITIZER>

ARG TUMBLEWEED_TAG=latest

FROM opensuse/tumbleweed:${TUMBLEWEED_TAG} AS base
ARG LLVM_VERSION=22

RUN zypper refresh && \
    zypper update -y && \
    zypper install -y --no-recommends \
      awk \
      bzip2 \
      gzip \
      bzip3-devel \
      clang${LLVM_VERSION} \
      cmake \
      curl \
      file \
      gcc \
      gcc-c++ \
      git \
      git-lfs \
      hdf5-devel \
      libffi-devel \
      libpng16-devel \
      libunwind-devel \
      llvm${LLVM_VERSION} \
      make \
      ninja \
      patch \
      python3-devel \
      python3-numpy \
      tar \
      xz \
      zeromq-devel \
      zlib-devel \
      && \
    zypper clean --all

# The packages only install versioned names
RUN for tool in clang clang++ llvm-symbolizer; do \
      ln -sf "${tool}-${LLVM_VERSION}" "/usr/bin/${tool}" || exit 1; \
    done && \
    clang --version

FROM base AS system
ARG LLVM_VERSION=22
RUN zypper install -y --no-recommends libasan8 libomp${LLVM_VERSION}-devel libubsan1 zfp-devel && \
    zypper clean --all

FROM base AS deps
ARG SANITIZER
COPY build-stack.sh toolchain.cmake.in /tmp/stack/
RUN /tmp/stack/build-stack.sh "${SANITIZER}" "/opt/${SANITIZER}"

FROM base AS instrumented
ARG SANITIZER
COPY --from=deps /opt/${SANITIZER} /opt/${SANITIZER}
