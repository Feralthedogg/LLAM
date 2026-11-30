#!/usr/bin/env bash
# Copyright 2026 Feralthedogg
# SPDX-License-Identifier: Apache-2.0
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     https://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
# See LICENSE.

set -euo pipefail

if [[ $# != 1 || $(uname -s)-$(uname -m) != Darwin-x86_64 ]]; then
    echo "Usage on Intel macOS: bash $0 <LLVM work directory>" >&2
    exit 2
fi

version=23.1.2
digest=c98bbef08a2b4c2613cd50e9aa9ae7b69b1fe6c16b2c40373bc0ab6116fdf78a
mkdir -p "$1"
work=$(cd "$1" && pwd -P)
archive=$(mktemp "$work/llvm-download.XXXXXX")
trap 'rm -f -- "$archive"' EXIT
curl --fail --location --retry 3 --output "$archive" \
    "https://github.com/llvm/llvm-project/releases/download/llvmorg-$version/llvm-project-$version.src.tar.xz"
printf '%s  %s\n' "$digest" "$archive" | shasum -a 256 --check
mkdir "$work/source"
tar -xf "$archive" --strip-components=1 -C "$work/source"
rm -f -- "$archive"
trap - EXIT

cmake -S "$work/source/llvm" -B "$work/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=x86_64 \
    '-DCMAKE_C_FLAGS_RELEASE=-O2 -DNDEBUG' '-DCMAKE_CXX_FLAGS_RELEASE=-O2 -DNDEBUG' \
    '-DLLVM_ENABLE_PROJECTS=clang;lld' '-DLLVM_TARGETS_TO_BUILD=X86;AArch64' \
    -DLLVM_ENABLE_PLUGINS=ON -DLLVM_EXPORT_SYMBOLS_FOR_PLUGINS=ON \
    -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF \
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF \
    -DLLVM_PARALLEL_LINK_JOBS=2
cmake --build "$work/build" --parallel "$(sysctl -n hw.logicalcpu)" --target \
    clang++ ld64.lld opt llc llvm-config llvm-link llvm-objcopy llvm-objdump llvm-nm
test "$("$work/build/bin/llvm-config" --version)" = "$version"
test "$(lipo -archs "$work/build/bin/opt")" = x86_64
"$work/build/bin/clang++" --version
"$work/build/bin/ld64.lld" --version
