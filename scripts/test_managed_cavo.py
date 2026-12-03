#!/usr/bin/env python3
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

"""Test Cavo's native integration against a clean, exact LLAM SDK build."""

from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


def replace_once(text: str, pattern: str, replacement: str) -> str:
    updated, count = re.subn(pattern, replacement, text, flags=re.MULTILINE)
    if count != 1:
        raise ValueError(f"unexpected Cavo SDK source layout for {pattern}")
    return updated


def copy_cavo(source: Path, destination: Path) -> None:
    destination.mkdir()
    for name in ("Cargo.toml", "Cargo.lock"):
        shutil.copy2(source / name, destination / name)
    for name in ("compiler", "examples", "benchmarks/abstractions"):
        tree = source / name
        if tree.exists():
            shutil.copytree(tree, destination / name, symlinks=True,
                            ignore=shutil.ignore_patterns(".git", ".DS_Store", "target"))
    (destination / "target").mkdir()


def update_sdk_sources(text: str, llam: Path) -> str:
    pattern = r'^const SOURCE_FILES: \[\(&str, &str, &str\); [0-9]+\] = \[\n([\s\S]*?)^\];'
    table = re.search(pattern, text, flags=re.MULTILINE)
    if table is None:
        raise ValueError("Cavo SDK source pin table is missing")
    pairs = re.findall(r'"([^"\n]+)",\s*"([^"\n]+)",\s*"sha256:[0-9a-f]{64}"', table[1])
    allowed = {"include/llam/runtime.h", "include/llam/io.h", "include/llam/managed.h",
               "include/llam/platform.h", "tools/preempt/managed_verify.py",
               "tools/preempt/managed_runtime_contracts.def"}
    if not pairs or any(name not in allowed for name, _ in pairs):
        raise ValueError("unrecognized Cavo SDK source pins")
    effect_table = "tools/preempt/managed_runtime_contracts.def"
    if not any(name == effect_table for name, _ in pairs):
        pairs.append((effect_table, "libexec/llam/managed_runtime_contracts.def"))
    rows = []
    for name, install_path in pairs:
        digest = hashlib.sha256((llam / name).read_bytes()).hexdigest()
        rows.append(f'    ("{name}", "{install_path}", "sha256:{digest}"),')
    updated = f"const SOURCE_FILES: [(&str, &str, &str); {len(rows)}] = [\n" + "\n".join(rows) + "\n];"
    return text[:table.start()] + updated + text[table.end():]


def repin_sdk(cavo: Path, llam: Path, llvm: Path, ref: str) -> str:
    revision = subprocess.check_output(["git", "-C", str(llam), "rev-parse", "--verify",
                                        "--end-of-options", f"{ref}^{{commit}}"], text=True).strip()
    if re.fullmatch(r"[0-9a-f]{40}", revision) is None:
        raise ValueError("LLAM revision is not an exact commit")
    version = subprocess.check_output([str(llvm / "llvm-config"), "--version"], text=True).strip()
    if re.fullmatch(r"23\.1\.[0-9]+", version) is None:
        raise ValueError("Cavo integration needs an LLVM 23.1 SDK")
    source = cavo / "compiler/src/native/sdk.rs"
    text = source.read_text(encoding="utf-8")
    cmake = (llam / "CMakeLists.txt").read_text(encoding="utf-8")
    product = re.search(r"^project\(llam VERSION ([0-9]+\.[0-9]+\.[0-9]+) ", cmake, re.MULTILINE)
    if product is None:
        raise ValueError("LLAM release version is missing")
    text = replace_once(text, r'^pub const LLAM_RELEASE: &str = "[0-9.]+";',
                        f'pub const LLAM_RELEASE: &str = "{product[1]}";')
    text = replace_once(text, r'^pub const LLAM_SDK_DIRECTORY: &str = "[^"\n]+";',
                        f'pub const LLAM_SDK_DIRECTORY: &str = "llam-{product[1]}-{revision[:8]}";')
    text = replace_once(text, r'^pub const LLAM_REVISION: &str = "[0-9a-f]{40}";',
                        f'pub const LLAM_REVISION: &str = "{revision}";')
    llvm_pin = (
        r'^pub const LLVM_VERSION: &str = (?:"[0-9.]+"|'
        r'if cfg!\(windows\)\s*\{\s*"[0-9.]+"\s*\}\s*else\s*\{\s*"[0-9.]+"\s*\});$'
    )
    text = replace_once(text, llvm_pin, f'pub const LLVM_VERSION: &str = "{version}";')
    source.write_text(update_sdk_sources(text, llam), encoding="utf-8")
    pin_host_abi(cavo, llam, product[1])
    pin_doctor_test(cavo, product[1])
    return revision


def pin_host_abi(cavo: Path, llam: Path, product: str) -> None:
    header = (llam / "include/llam/runtime.h").read_text(encoding="utf-8")
    minor = re.search(r'^#define LLAM_ABI_VERSION_MINOR ([0-9]+)[uU]?$', header, re.MULTILINE)
    if minor is None:
        raise ValueError("LLAM runtime header does not define a numeric ABI minor")
    host = cavo / "compiler/runtime/host.c"
    host_text = replace_once(host.read_text(encoding="utf-8"),
                             r'^(#if LLAM_ABI_VERSION_MAJOR != 2 \|\| LLAM_ABI_VERSION_MINOR) (?:!=|<) [0-9]+$',
                             rf'\g<1> != {minor[1]}')
    major, minor, patch = product.split(".")
    host_text = replace_once(
        host_text,
        r'^#if LLAM_VERSION_MAJOR != [0-9]+ \|\| LLAM_VERSION_MINOR != [0-9]+ \|\| LLAM_VERSION_PATCH != [0-9]+$',
        f"#if LLAM_VERSION_MAJOR != {major} || LLAM_VERSION_MINOR != {minor} || LLAM_VERSION_PATCH != {patch}",
    )
    host_text = re.sub(r'^#error Cavo requires the pinned LLAM [0-9.]+ runtime SDK$',
                       f"#error Cavo requires the pinned LLAM {product} runtime SDK",
                       host_text, flags=re.MULTILINE)
    host.write_text(host_text, encoding="utf-8")


def pin_doctor_test(cavo: Path, product: str) -> None:
    test = cavo / "compiler/tests/native_cli.rs"
    text = test.read_text(encoding="utf-8")
    # Older pinned consumers embed the literal rather than use LLAM_RELEASE.
    text = re.sub(r'"LLAM: [0-9]+\.[0-9]+\.[0-9]+"', f'"LLAM: {product}"', text)
    test.write_text(text, encoding="utf-8")


def test_sdk(args: argparse.Namespace, scratch: Path) -> None:
    cavo = scratch / "cavo"
    copy_cavo(args.cavo, cavo)
    revision = repin_sdk(cavo, args.llam_source, args.llvm_bin, args.llam_revision)
    sdk = scratch / "sdk"
    verifier = args.llam_build / "llam-managed-verify"
    if not verifier.is_file():
        raise FileNotFoundError(verifier)
    env = dict(os.environ, CARGO_TARGET_DIR=str(cavo / "target"), CAVO_LLVM_BIN=str(args.llvm_bin),
               CAVO_LLAM_SDK=str(sdk), CAVO_NATIVE_REQUIRED="1", CAVO_MANAGED_REQUIRED="1",
               PYTHONDONTWRITEBYTECODE="1", LLAM_MANAGED_NATIVE_VERIFY=str(verifier))
    print(f"Cavo tests with LLAM revision {revision}", flush=True)
    build = ["cargo", "build", "--release", "--locked", "--offline", "--bin", "cavoite"]
    subprocess.run(build, cwd=cavo, env=env, check=True, timeout=300)
    subprocess.run([str(cavo / "target/release/cavoite"), "sdk", "--llam-source", str(args.llam_source),
                    "--llam-build", str(args.llam_build), "-o", str(sdk)],
                   cwd=cavo, env=env, check=True, timeout=30)
    tests = ["cargo", "test", "--release", "--locked", "--offline", "--no-fail-fast"]
    cases = args.test or ["native"]
    for case in cases:
        tests.extend(("--test", case))
    subprocess.run([*tests, "--", f"--test-threads={args.test_threads}"], cwd=cavo, env=env,
                   check=True, timeout=900)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("--cavo", "--llam-source", "--llam-build", "--llvm-bin"):
        parser.add_argument(name, required=True, type=lambda value: Path(value).resolve(strict=True))
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--llam-revision", default="HEAD")
    parser.add_argument("--test", action="append")
    parser.add_argument("--test-threads", type=int, default=1)
    args = parser.parse_args()
    if args.test_threads < 1:
        parser.error("--test-threads must be at least one")
    with tempfile.TemporaryDirectory(prefix="llam-cavo-tests-", dir=args.scratch) as scratch:
        test_sdk(args, Path(scratch).resolve())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
