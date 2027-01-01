#!/bin/bash

# SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
#
# SPDX-License-Identifier: Apache-2.0

# Run from the root of the project; inputs come from action.yml.

set -euo pipefail

if ! tag=$(git describe --tags --abbrev=0 --match "${BASELINE:?}" \
  --exclude '*-rc*'); then
  echo "No release matches ${BASELINE}, nothing to compare against"
  exit 0
fi
echo "Comparing against ${tag}"

source_dir=$PWD
work_dir=${RUNNER_TEMP:?}/abi
read -r -a libs <<< "${LIBRARIES:?}"
cmake_args=()
if [[ -n ${CMAKE_ARGS:-} ]]; then
  mapfile -t cmake_args <<< "${CMAKE_ARGS%$'\n'}"
fi

# build_and_dump <source dir> <old|new> <version label>
build_and_dump() {
  local build_dir=${work_dir}/build-$2
  local prefix=${work_dir}/install-$2
  local lib

  cmake -S "$1" -B "${build_dir}" -G Ninja \
    "${cmake_args[@]}" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_C_FLAGS=-Og \
    -DCMAKE_CXX_FLAGS=-Og \
    -DCMAKE_INSTALL_PREFIX="${prefix}" \
    -DCMAKE_INSTALL_LIBDIR=lib
  cmake --build "${build_dir}"
  cmake --install "${build_dir}"

  for lib in "${libs[@]}"; do
    abi-dumper "${prefix}/lib/lib${lib}.so" -lver "$3" \
      -public-headers "${prefix}/include" -o "${work_dir}/$2/${lib}.dump"
  done
}

# Job summary table and error annotations, from the metadata comments that
# abi-compliance-checker writes at the top of each report
summarize() {
  local lib kind line re verdict removed problems key

  echo "### ABI/API compatibility with ${tag}"
  echo
  echo "| Library | Check | Verdict | Added | Removed | Problems |"
  echo "|---|---|---|---|---|---|"
  for lib in "${libs[@]}"; do
    for kind in binary source; do
      line=$(grep -m1 "kind:${kind};" "${work_dir}/report/${lib}.html" \
        2>/dev/null) || line=
      re='verdict:([a-z]+);.*;added:([0-9]+);removed:([0-9]+)'
      if [[ ! ${line} =~ ${re} ]]; then
        echo "| ${lib} | ${kind} | no report | | | |"
        echo "::error title=ABI/API check::${lib}: no ${kind} report" >&2
        continue
      fi
      verdict=${BASH_REMATCH[1]}
      removed=${BASH_REMATCH[3]}
      echo -n "| ${lib} | ${kind} | ${verdict} | ${BASH_REMATCH[2]} "
      problems=0
      for key in type_problems_high type_problems_medium \
        interface_problems_high interface_problems_medium; do
        re="${key}:([0-9]+)"
        if [[ ${line} =~ ${re} ]]; then
          problems=$((problems + BASH_REMATCH[1]))
        fi
      done
      echo "| ${removed} | ${problems} |"
      if [[ ${verdict} != compatible ]]; then
        echo "::error title=ABI/API check::${lib}: ${kind} ${verdict} with" \
          "${tag} (${removed} removed, ${problems} problems)" >&2
      fi
    done
  done
}

rm -rf "${work_dir}"
mkdir -p "${work_dir}/src-old"
git archive "${tag}" | tar -x -C "${work_dir}/src-old"

build_and_dump "${work_dir}/src-old" old "${tag}"
build_and_dump "${source_dir}" new "$(git rev-parse --short HEAD)"

status=0
mkdir -p "${work_dir}/report"
for lib in "${libs[@]}"; do
  abi-compliance-checker -l "${lib}" \
    -old "${work_dir}/old/${lib}.dump" \
    -new "${work_dir}/new/${lib}.dump" \
    -report-path "${work_dir}/report/${lib}.html" || status=1
done

summarize >>"${GITHUB_STEP_SUMMARY:-/dev/stdout}"
exit "${status}"
