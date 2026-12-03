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

if [[ $# != 2 || -z ${LLAM_LLVM_BIN:-} ]]; then
    echo "usage: LLAM_LLVM_BIN=... bash $0 <producer build> <test build root>" >&2
    exit 2
fi
source_root="$(cd "$(dirname "$0")/.." && pwd)"
producer="$(cd "$1" && pwd)"
output_root="$2"
export LLAM_MANAGED_PLUGIN="$producer/llam_managed_pass.so"
export LLAM_MANAGED_NATIVE_VERIFY="$producer/llam-managed-verify"
export PYTHONDONTWRITEBYTECODE=1
export ASAN_OPTIONS="${ASAN_OPTIONS:-halt_on_error=1:detect_stack_use_after_return=1}"
export TSAN_OPTIONS="${TSAN_OPTIONS:-halt_on_error=1}"

case "$(uname -s)" in
    Darwin)
        extension=dylib
        harness=test_managed_async_compiler
        library_flags=(-dynamiclib -Wl,-undefined,dynamic_lookup -fno-register-global-dtors-with-atexit)
        ;;
    Linux)
        extension=so
        case "$(uname -m)" in
            x86_64) harness=test_managed_linux_compiler ;;
            *) harness=test_managed_async_compiler ;;
        esac
        library_flags=(-shared)
        ;;
    *) echo "this test requires Linux or macOS" >&2; exit 2 ;;
esac

for sanitizer in address thread; do
    build="$output_root/$sanitizer"
    echo "Qualifying $sanitizer with LLVM at $LLAM_LLVM_BIN"
    cmake -S "$source_root" -B "$build" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_C_COMPILER="$LLAM_LLVM_BIN/clang" \
        -DCMAKE_C_FLAGS="-fsanitize=$sanitizer -fno-omit-frame-pointer" \
        -DLLAM_MANAGED_TOOLING=off -DLLAM_PREEMPT_TOOLING=off \
        -DLLAM_EXPERIMENTAL_ASYNC_PREEMPT=ON
    cmake --build "$build" --parallel 4 --target \
        test_managed_scheduler_internal "$harness"
    "$build/test_managed_scheduler_internal" --sanitizer-fibers

    image="$build/managed-image-$sanitizer.$extension"
    python3 "$source_root/tools/preempt/managed_driver.py" \
        "-fsanitize=$sanitizer" "${library_flags[@]}" \
        "$source_root/tests/fixtures/managed/image_library.c" -o "$image"
    "$LLAM_MANAGED_NATIVE_VERIFY" "$image"
    python3 - "$build/$harness" "$image" <<'PY'
import os
import shutil
import subprocess
import sys

for arguments in ([], ["--migration"]):
    with subprocess.Popen([*sys.argv[1:], *arguments]) as test:
        try:
            result = test.wait(timeout=90)
        except subprocess.TimeoutExpired:
            try:
                if sys.platform == "linux" and os.getenv("GITHUB_ACTIONS") == "true" and shutil.which("gdb"):
                    subprocess.run(["sudo", "-n", "gdb", "-nx", "-batch", "-ex",
                                    "thread apply all bt", "-p", str(test.pid)], check=False, timeout=20)
            finally:
                test.kill()
            raise
        if result:
            raise subprocess.CalledProcessError(result, test.args)
PY
done
