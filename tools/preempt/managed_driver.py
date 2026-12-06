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

"""LLVM 23.1 managed C driver, including mandatory final-link checks."""

from __future__ import annotations

from collections.abc import Iterator, Sequence
from dataclasses import dataclass, field
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

from managed_verify import VerificationError, installed_verifier, require, run_native_verifier, seal_and_verify


LTO_FLAGS = {"-flto": "full", "-flto=full": "full", "-flto=thin": "thin"}
UBSAN_TRAP = {"-fsanitize=undefined", "-fsanitize-trap=undefined"}
UBSAN_REPORT = {"-fsanitize=undefined", "-fsanitize-minimal-runtime", "-fno-sanitize-recover=all"}
FIBER_SANITIZER_FLAGS = {"-fsanitize=address", "-fsanitize=thread"}
SANITIZER_FLAGS = UBSAN_TRAP | UBSAN_REPORT | FIBER_SANITIZER_FLAGS
SAFE_ICF_FLAG = "-Wl,--icf=safe"


@dataclass
class Invocation:
    llvm: Path
    mode: str = "required"
    plugin: Path = field(init=False)
    output: Path = field(init=False)
    compile_only: bool = False
    lto: str | None = None
    selector: str | None = None
    sources: list[Path] = field(default_factory=list)
    objects: list[str] = field(default_factory=list)
    compile_flags: list[str] = field(default_factory=list)
    link_flags: list[str] = field(default_factory=list)


def validate_driver_flags(arguments: list[str]) -> None:
    forbidden = re.compile(r"(@|flto|fpass-plugin|fplugin|ffunction-sections|fdata-sections|"
                           r"f(?:no-)?sanitize|fprofile|fpatchable-function|fno-pic|fno-PIC|"
                           r"--icf|--gc-sections|-dead_strip|--emit-relocs|--relax|--section-start|"
                           r"-order_file|--symbol-ordering-file|--script|-T,|--defsym|--wrap)")
    profile = SANITIZER_FLAGS.intersection(arguments)
    require(not profile or profile == UBSAN_TRAP or profile == UBSAN_REPORT
            or (len(profile) == 1 and profile <= FIBER_SANITIZER_FLAGS),
            "select one managed sanitizer profile; UBSan requires trap or the fatal minimal runtime")
    qualified = LTO_FLAGS.keys() | SANITIZER_FLAGS | {SAFE_ICF_FLAG}
    require(not any(forbidden.search(arg) for arg in arguments if arg not in qualified),
            "instrumentation, section rewriting, interposition and link folding require another qualified profile")


def find_llvm(llvm: Path) -> Path:
    if llvm == Path("."):
        clang = shutil.which(os.environ.get("LLAM_CLANG", "clang"))
        require(clang is not None, "clang is unavailable")
        llvm = Path(clang).resolve().parent
    return llvm


def find_managed_plugin(plugin_value: str) -> Path:
    if not plugin_value:
        here = Path(__file__).resolve().parent
        prefix = here.parent.parent
        suffixes = (".so", ".dylib", ".dll")
        candidates = [base / ("llam_managed_pass" + suffix)
                      for base in (here, prefix / "build-preempt-tools") for suffix in suffixes]
        library_dirs = [prefix / "lib" / "llam", prefix / "lib64" / "llam",
                        *sorted(prefix.glob("lib/*/llam"))]
        candidates.extend(directory / ("llam_managed_pass" + suffix)
                          for directory in library_dirs for suffix in suffixes)
        plugin_value = str(next((p for p in candidates if p.is_file()), ""))
    plugin = Path(plugin_value)
    require(plugin.is_file(), "LLVM managed pass is unavailable; set LLAM_MANAGED_PLUGIN")
    return plugin.resolve()


def collect_compiler_input(inv: Invocation, arg: str, args: Iterator[str]) -> None:
    if arg in ("-I", "-D", "-U", "-include", "-isystem", "-iquote", "-idirafter", "-MF", "-MT", "-MQ"):
        inv.compile_flags.extend((arg, next(args)))
    elif arg in ("-target", "--target", "-isysroot", "--sysroot", "-arch"):
        value = next(args)
        inv.compile_flags.extend((arg, value))
        inv.link_flags.extend((arg, value))
    elif arg in ("-L", "-l", "-framework", "-F"):
        inv.link_flags.extend((arg, next(args)))
    elif arg.startswith(("-Wl,", "-L", "-l", "-F", "-fuse-ld=")) or arg in (
            "-shared", "-dynamiclib", "-static", "-pie", "-rdynamic", "-pthread",
            "-nostdlib", "-nostartfiles", "-nodefaultlibs"):
        inv.link_flags.append(arg)
        if arg == "-pthread":
            inv.compile_flags.append(arg)
    elif arg.startswith(("--target=", "--sysroot=", "-mmacosx-version-min=", "-mios-version-min=")):
        inv.compile_flags.append(arg)
        inv.link_flags.append(arg)
    elif arg in SANITIZER_FLAGS:
        inv.compile_flags.append(arg)
        inv.link_flags.append(arg)
    elif arg.endswith(".c") and not arg.startswith("-"):
        inv.sources.append(Path(arg))
    elif not arg.startswith("-") and (
            arg.endswith((".o", ".obj", ".bc", ".a", ".so", ".dylib", ".lib")) or
            re.fullmatch(r".+\.so(?:\.[0-9]+)+", Path(arg).name)):
        inv.objects.append(arg)
    elif (arg in ("-MD", "-MMD", "-MP") or
          arg.startswith(("-O", "-g", "-D", "-I", "-U", "-W", "-std=", "-m", "-f"))):
        inv.compile_flags.append(arg)
    else:
        raise VerificationError(f"unsupported driver argument: {arg}")


def parse(arguments: list[str]) -> Invocation:
    validate_driver_flags(arguments)
    inv = Invocation(llvm=Path(os.environ.get("LLAM_LLVM_BIN", "")))
    plugin_value = os.environ.get("LLAM_MANAGED_PLUGIN", "")
    output = None
    args = iter(arguments)
    for arg in args:
        if arg.startswith("--llam-managed="):
            inv.mode = arg.partition("=")[2]
            require(inv.mode in ("auto", "required"), "managed mode must be auto or required")
        elif arg.startswith("--llam-llvm-bin="):
            inv.llvm = Path(arg.partition("=")[2])
        elif arg.startswith("--llam-managed-plugin="):
            plugin_value = arg.partition("=")[2]
        elif arg in LTO_FLAGS:
            inv.lto = LTO_FLAGS[arg]
        elif arg.startswith("--llam-isel="):
            inv.selector = arg.partition("=")[2]
            require(inv.selector in ("fast", "global", "dag"), "unknown managed instruction selector")
        elif arg == "-o":
            output = Path(next(args))
        elif arg.startswith("-o") and len(arg) > 2:
            output = Path(arg[2:])
        elif arg == "-c":
            inv.compile_only = True
        else:
            collect_compiler_input(inv, arg, args)

    require(bool(inv.sources or inv.objects), "no C sources or object inputs")
    require(not inv.compile_only or (len(inv.sources) == 1 and not inv.objects), "-c requires exactly one C source")
    require("-O0" not in inv.compile_flags, "managed profile requires -O1 or higher")
    if not any(arg.startswith("-O") for arg in inv.compile_flags):
        inv.compile_flags.append("-O2")
    inv.llvm, inv.plugin = find_llvm(inv.llvm), find_managed_plugin(plugin_value)
    if output is None:
        output = inv.sources[0].with_suffix(".o") if inv.compile_only else Path("a.out")
    require(output.parent.is_dir() and not output.is_symlink(), "output parent must exist; symlink output refused")
    inv.output = output
    return inv


def run(command: Sequence[str | Path], env: dict[str, str]) -> None:
    subprocess.run(command, env=env, check=True)


def target_triple(clang: Path, link_flags: list[str]) -> str:
    target_flags = []
    i = 0
    while i < len(link_flags):
        arg = link_flags[i]
        if arg in ("-target", "--target", "-arch"):
            target_flags.extend(link_flags[i:i + 2])
            i += 1
        elif arg.startswith("--target="):
            target_flags.append(arg)
        i += 1
    triple = subprocess.run([str(clang), *target_flags, "-dumpmachine"], check=True, text=True,
                            stdout=subprocess.PIPE).stdout
    require(re.search(r"^[^-]+-[^-]+-(?:freebsd|openbsd|netbsd|dragonfly(?:bsd)?)(?:[0-9.]|-|$)",
                      triple, re.IGNORECASE) is None,
            "BSD support ended in LLAM 3.0.0; use versioned 2.x sources/tooling.")
    return triple


def check_toolchain(plugin: Path, tools: tuple[Path, ...]) -> None:
    stamp = plugin.with_name(plugin.name + ".llvm-version")
    version = stamp.read_text(encoding="ascii").strip() if stamp.is_file() else "23.1.2"
    require(re.fullmatch(r"23\.1\.\d+", version) is not None and int(version.split(".")[-1]) >= 2,
            f"unqualified LLVM toolchain: {version!r}")
    pattern = r"\b(?:version|LLD)\s+" + re.escape(version) + r"(?=\s|$)"
    for tool in tools:
        result = subprocess.run([str(tool), "--version"], check=False, text=True, capture_output=True)
        require(result.returncode == 0, f"{tool} --version failed ({result.returncode}): {result.stderr.strip()}")
        require(re.search(pattern, result.stdout) is not None, f"{tool.name} must match plugin LLVM {version}")


def target_profile_flags(inv: Invocation, triple: str) -> list[str]:
    if "apple" in triple and sys.platform == "darwin" and not any(
            arg in ("-isysroot", "--sysroot") or arg.startswith("--sysroot=") for arg in inv.compile_flags):
        sdk = os.environ.get("SDKROOT") or subprocess.run(
            ["xcrun", "--show-sdk-path"], check=True, text=True, stdout=subprocess.PIPE).stdout.strip()
        inv.compile_flags.extend(("-isysroot", sdk))
        inv.link_flags.extend(("-isysroot", sdk))
    # A complete frame pointer also avoids LLVM 23's unroundtrippable unnamed
    # CFI label on AArch64 frameless stack leaves. Keep the CFI and physical
    # prologue intact; never repair a witness by deleting unwind directives.
    profile_flags = ["-fno-omit-frame-pointer", "-mno-omit-leaf-frame-pointer"]
    if "windows" not in triple and "mingw" not in triple:
        # TLS models and dso_local IR facts are selected by Clang, before llc's
        # relocation model takes effect. Compile-only objects must remain valid
        # inputs to the same qualified shared-image link path.
        profile_flags.append("-fPIC")
    if triple.startswith(("aarch64", "arm64")):
        # Ordinary LDAPR loads have a CPU feature contract. The newer unscaled
        # encodings still use baseline forms in the managed profile.
        profile_flags.extend(("-Xclang", "-target-feature", "-Xclang", "-rcpc-immo"))
        # An LL/SC reservation cannot survive capture, and outlined atomics
        # introduce native helper calls. Emit LSE where an atomic needs it.
        profile_flags.extend(("-Xclang", "-target-feature", "-Xclang", "+lse"))
    elif triple.startswith("x86_64-apple-") and not any(flag.startswith("-march=") for flag in inv.compile_flags):
        # Clang defaults to Penryn on Intel Darwin, which can select SSE4.1
        # instructions outside the baseline managed opcode profile.
        profile_flags.append("-march=x86-64")
    return profile_flags


def llvm_tool(inv: Invocation, name: str) -> Path:
    return inv.llvm / (name + (".exe" if os.name == "nt" else ""))


def compile_source(inv: Invocation, source: Path, ir: Path, profile: list[str], env: dict[str, str]) -> None:
    fiber_sanitizer = FIBER_SANITIZER_FLAGS.intersection(inv.compile_flags)
    raw = ir.with_suffix(".instrumented.ll") if fiber_sanitizer else ir
    if fiber_sanitizer:
        action = ["-S"]
        if "-fsanitize=address" in fiber_sanitizer:
            action.extend(["-mllvm", "-asan-stack-dynamic-alloca=false"])
    else:
        action = ["-c", "-flto=" + inv.lto] if inv.lto else ["-S", "-fpass-plugin=" + str(inv.plugin)]
    run([str(llvm_tool(inv, "clang")), *inv.compile_flags, *profile, "-fno-crash-diagnostics", *action,
         "-emit-llvm", str(source), "-o", str(raw)], env)
    if fiber_sanitizer:
        opt = llvm_tool(inv, "opt")
        check_toolchain(inv.plugin, (opt,))
        run([str(opt), "-load-pass-plugin=" + str(inv.plugin),
             "-passes=llam-managed,simplifycfg,verify", "-S", str(raw), "-o", str(ir)], env)


_MIR_REGISTER_DEF = rb"(?:[a-z-]+ +)*\$[a-zA-Z0-9_]+"
_MIR_INSTR_FLAGS = rb"(?:[a-z][a-z0-9-]* +)*"
_MIR_NOMERGE = re.compile(
    rb"^([ \t]+(?:" + _MIR_REGISTER_DEF + rb"(?:, " + _MIR_REGISTER_DEF + rb")* = )?" +
    _MIR_INSTR_FLAGS + rb")nomerge +(?=" + _MIR_INSTR_FLAGS + rb"[A-Z])")


def normalize_mir_flags(path: Path) -> None:
    source = path.read_bytes()
    if b" nomerge " not in source:
        return
    lines = source.splitlines(keepends=True)
    in_body = changed = False
    for index, line in enumerate(lines):
        if line.startswith(b"body:"):
            in_body = line[5:].strip() == b"|"
        elif not line.startswith((b" ", b"\t", b"\r", b"\n")):
            in_body = False
        elif in_body and b" nomerge " in line:
            lines[index], count = _MIR_NOMERGE.subn(rb"\1", line, count=1)
            changed |= count != 0
    if changed:
        path.write_bytes(b"".join(lines))


def emit_managed_object(inv: Invocation, ir: Path, obj: Path, env: dict[str, str]) -> None:
    llc = str(llvm_tool(inv, "llc"))
    mir, labelled = (ir.with_suffix(suffix) for suffix in (".mir", ".labelled.mir"))
    selection = {"fast": ["--fast-isel"], "global": ["--global-isel", "--global-isel-abort=0"],
                 "dag": ["--global-isel=false", "--fast-isel=false"]}
    base = [llc, "--enable-new-pm=0", "-relocation-model=pic", *selection.get(inv.selector, [])]
    run([*base, "-O2", "-stop-after=unpack-mi-bundles", str(ir), "-o", str(mir)], env)
    # LLVM 23 prints the nomerge MI flag but its MIR reader cannot parse it.
    # Keep it through optimization and remove it only after block placement.
    normalize_mir_flags(mir)
    run([*base, "-load=" + str(inv.plugin), "-run-pass=llam-managed-machine",
         "-verify-machineinstrs", str(mir), "-o", str(labelled)], env)
    run([*base, "-start-after=unpack-mi-bundles", "-verify-machineinstrs",
         "-filetype=obj", str(labelled), "-o", str(obj)], env)
    if verifier := installed_verifier():
        run_native_verifier(verifier, obj, "--verify-object-if-managed")


def is_bitcode(path: str) -> bool:
    with Path(path).open("rb") as stream:
        return stream.read(4) in (b"BC\xc0\xde", b"\xde\xc0\x17\x0b")


def qualify_lto_module(inv: Invocation, optimized: Path, output: Path, env: dict[str, str]) -> str:
    qualified = output.with_suffix(".qualified.bc")
    run([str(llvm_tool(inv, "opt")), "-load-pass-plugin=" + str(inv.plugin),
         "-passes=elim-avail-extern,llam-managed,verify", str(optimized), "-o", str(qualified)], env)
    emit_managed_object(inv, qualified, output, env)
    return str(output)


def link_full_lto(inv: Invocation, root: Path, inputs: list[Path], env: dict[str, str]) -> list[str]:
    link, opt = (llvm_tool(inv, tool) for tool in ("llvm-link", "opt"))
    check_toolchain(inv.plugin, (link, opt))
    linked, optimized = (root / (name + ".bc") for name in ("linked", "optimized"))
    run([str(link), *inputs, "-o", str(linked)], env)
    # Qualify after whole-module optimization. Neither the native linker nor an
    # optimization pass may rewrite code after the final-machine certificates.
    run([str(opt), "-passes=verify,lto<O2>,verify", str(linked), "-o", str(optimized)], env)
    return [qualify_lto_module(inv, optimized, root / "managed-lto.o", env)]


def link_thin_lto(inv: Invocation, root: Path, inputs: list[Path], native: list[str],
                  triple: str, env: dict[str, str]) -> list[str]:
    darwin = "apple" in triple
    require(darwin or "linux" in triple, "managed ThinLTO requires a Mach-O or ELF LLD target")
    linker = llvm_tool(inv, "ld64.lld" if darwin else "ld.lld")
    if not linker.is_file():
        found = shutil.which(linker.name)
        require(found is not None, f"managed ThinLTO requires {linker.name}")
        linker = Path(found).absolute()
    check_toolchain(inv.plugin, (linker, llvm_tool(inv, "opt")))

    staged = []
    for index, bitcode in enumerate(inputs):
        # LLD names its ThinLTO snapshots beside the input object. Stage only
        # bitcode that this invocation owns, even for a separately compiled TU.
        path = root / f"{root.name}-thin-{index}.o"
        if bitcode.parent == root:
            bitcode.rename(path)
        else:
            shutil.copyfile(bitcode, path)
        staged.append(path)

    names = ",".join(path.name for path in staged)
    save = "-save-temps" if darwin else "--save-temps=opt"
    # Resolve weak, exported and native definitions with the actual link inputs.
    # Filter LLD's snapshots to the staged modules so linked libraries never
    # acquire adjacent temporary files. Stop the backend before native codegen.
    prefix = "_" if darwin else ""
    # These guards are referenced by qualification, after the ThinLTO
    # optimizer has decided which definitions must survive.
    retain = f"-Wl,-u,{prefix}llam_managed_native_enter,-u,{prefix}llam_managed_native_leave"
    run([llvm_tool(inv, "clang"), *staged, *native, *inv.link_flags, *native_link_flags(inv, triple),
         retain, "--ld-path=" + str(linker), f"-Wl,{save},--lto-emit-llvm",
         "-Xlinker", "-mllvm", "-Xlinker", "-filter-save-modules=" + names,
         "-o", str(root / "thin-link")], env)

    outputs = []
    for index, module in enumerate(staged):
        optimized = module.with_name(module.name + ".4.opt.bc")
        require(optimized.is_file(), "ThinLTO link requires ThinLTO bitcode for each managed input")
        outputs.append(qualify_lto_module(inv, optimized, root / f"managed-thin-{index}.o", env))
    return outputs


def native_link_flags(inv: Invocation, triple: str) -> list[str]:
    if "linux" in triple:
        return ["-Wl,--build-id=uuid", "-Wl,-z,separate-code,-z,relro,-z,now",
                "-Wl,--export-dynamic-symbol=__llam_managed_anchor_*"]
    if "windows" in triple or "mingw" in triple:
        return ["-Wl,--build-id"]
    if "apple" in triple:
        if any(flag in ("-shared", "-dynamiclib") for flag in inv.link_flags):
            if not any("-install_name" in flag.split(",") for flag in inv.link_flags):
                return ["-Xlinker", "-install_name", "-Xlinker", "@rpath/" + inv.output.name]
        else:
            return ["-Wl,-export_dynamic"]
    return []


def compile_invocation(inv: Invocation) -> None:
    clang, llc, objdump = (llvm_tool(inv, name) for name in ("clang", "llc", "llvm-objdump"))
    check_toolchain(inv.plugin, (clang, llc, objdump))
    env = os.environ.copy()
    env.pop("LLAM_MANAGED_REQUIRED", None)
    if inv.mode == "required":
        env["LLAM_MANAGED_REQUIRED"] = "1"
    triple = target_triple(clang, inv.link_flags)
    if UBSAN_REPORT.issubset(inv.compile_flags):
        require("linux" in triple or "apple" in triple,
                "managed minimal UBSan runtime is qualified on Linux and macOS")
    if FIBER_SANITIZER_FLAGS.intersection(inv.compile_flags):
        require("linux" in triple or "apple" in triple,
                "managed ASan and TSan require a Linux or macOS fiber runtime")
        require(not inv.lto, "managed ASan and TSan require per-module instruction qualification")
    profile_flags = target_profile_flags(inv, triple)
    platform_flags = native_link_flags(inv, triple)
    with tempfile.TemporaryDirectory(prefix=".llam-managed-", dir=inv.output.parent) as temp:
        root = Path(temp)
        compiled = []
        modules = []
        for index, source in enumerate(inv.sources):
            ir = root / f"{index}.{'bc' if inv.lto else 'll'}"
            compile_source(inv, source, ir, profile_flags, env)
            modules.append(ir)
            if not inv.lto:
                obj = ir.with_suffix(".o")
                emit_managed_object(inv, ir, obj, env)
                compiled.append(str(obj))
        if inv.compile_only:
            os.replace(modules[0] if inv.lto else compiled[0], inv.output)
            return
        native = []
        for path in inv.objects:
            if inv.lto and is_bitcode(path):
                modules.append(Path(path).absolute())
            else:
                native.append(path)
        if inv.lto:
            require(bool(modules), "LTO requires managed source or bitcode inputs")
            compiled = (link_thin_lto(inv, root, modules, native, triple, env)
                        if inv.lto == "thin" else link_full_lto(inv, root, modules, env))
        result = root / ("linked-image.exe" if "windows" in triple or "mingw" in triple else "linked-image")
        run([str(clang), *compiled, *native, *inv.link_flags, *platform_flags,
             "-o", str(result)], env)
        verifier = installed_verifier()
        report = run_native_verifier(verifier, result, "--seal-and-verify") if verifier else seal_and_verify(result, objdump)
        require(inv.mode != "required" or report["managed_entries"] > 0, "no eligible managed entries")
        os.replace(result, inv.output)


def main(arguments: list[str]) -> int:
    if arguments == ["--help"]:
        print(__doc__)
        print("usage: llam-managed-clang [--llam-managed=auto|required] [clang flags] sources/objects -o output")
        return 0
    try:
        compile_invocation(parse(arguments))
        return 0
    except (VerificationError, OSError, UnicodeError, StopIteration) as error:
        print(f"llam-managed-clang: {error}", file=sys.stderr)
        return 2
    except subprocess.CalledProcessError as error:
        return error.returncode if error.returncode > 0 else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
