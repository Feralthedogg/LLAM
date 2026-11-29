/*
 * Copyright 2026 Feralthedogg
 * SPDX-License-Identifier: Apache-2.0
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 * See LICENSE.
 */

#include "code.h"

#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/raw_ostream.h"

namespace llam::verify {

using namespace llvm;

json::Object verifyObject(StringRef path, bool optional);

static void replaceImage(StringRef path, StringRef bytes) {
    auto permissions = sys::fs::getPermissions(path);
    require(bool(permissions), "cannot read image permissions");
#if defined(_WIN32)
    require((*permissions & sys::fs::all_write) != 0, "cannot seal a read-only image");
#endif
    auto file = checked(sys::fs::TempFile::create(Twine(path) + ".llpm-%%%%%%%%", *permissions));
    try {
        {
            raw_fd_ostream output(file.FD, false);
            output << bytes;
            output.flush();
            if (output.has_error()) {
                const auto message = output.error().message();
                output.clear_error();
                throw std::runtime_error(message);
            }
        }
#if !defined(_WIN32)
        const auto mode = sys::fs::setPermissions(file.TmpName, *permissions);
        require(!mode, Twine("cannot preserve image permissions: ") + mode.message());
#endif
        checked(file.keep(path));
    } catch (...) {
        consumeError(file.discard());
        throw;
    }
}

static json::Object inspectImage(StringRef path, std::string *stagedSeal) {
    const Image image = readImage(path, false);
    const uint64_t identity = image.identity();
    const auto records = readRecords(image, stagedSeal != nullptr, identity);
    const auto entries = orderedEntries(records);
    const auto safe = verifyCode(image, entries);
    if (stagedSeal) {
        *stagedSeal = image.bytes().str();
        sealRecords(image, records, identity, *stagedSeal);
    }
    return json::Object{{"format", image.formatName()}, {"architecture", image.arch},
            {"build_id", hexBytes(image.buildId)},
            {"executable_identity", formatv("{0:x-16}", identity).str()},
            {"records", int64_t(records.size())}, {"entries", int64_t(entries.size())},
            {"managed_entries", int64_t(llvm::count_if(entries, [](const EntryView &v) { return v.entry.execution_class != 0; }))},
            {"safe_instructions", int64_t(safe)}};
}

static json::Object run(StringRef path, bool seal) {
    std::string stagedSeal;
    auto report = inspectImage(path, seal ? &stagedSeal : nullptr);
    // Release the source image's mapping before replacing it on Windows.
    if (seal) replaceImage(path, stagedSeal);
    return report;
}

static json::Object sealAndVerify(StringRef path) {
    const auto report = run(path, true);
#if defined(__APPLE__)
    if (report.getString("format") == StringRef("macho")) {
        StringRef signer = "/usr/bin/codesign";
        std::string error;
        const int result = sys::ExecuteAndWait(signer, {signer, "--force", "--sign", "-", path},
                                               std::nullopt, {}, 0, 0, &error);
        require(result == 0, Twine("Mach-O signing failed: ") + error);
    }
#endif
    return run(path, false);
}

}

int main(int argc, char **argv) {
    using namespace llam::verify;
    try {
        bool seal = false, combined = false, object = false, optional = false;
        llvm::StringRef path;
        for (int i = 1; i < argc; ++i) {
            llvm::StringRef arg(argv[i]);
            if (arg == "--help") {
                llvm::outs() << "usage: llam-managed-verify [--seal | --seal-and-verify | --verify-object] FILE\n";
                return 0;
            }
            if (arg == "--seal") seal = true;
            else if (arg == "--seal-and-verify") combined = true;
            else if (arg == "--verify-object" || arg == "--verify-object-if-managed") {
                object = true;
                optional = arg == "--verify-object-if-managed";
            }
            else {
                require(!arg.starts_with("-") && path.empty(), "unexpected verifier argument");
                path = arg;
            }
        }
        require(!path.empty() && unsigned(seal) + unsigned(combined) + unsigned(object) <= 1,
                "provide one file and at most one verification option");
        auto report = object ? verifyObject(path, optional) : combined ? sealAndVerify(path) : run(path, seal);
        llvm::outs() << llvm::formatv("{0}\n", llvm::json::Value(std::move(report)));
        return 0;
    } catch (const std::exception &error) {
        llvm::errs() << "llam-managed-verify: " << error.what() << '\n';
        return 1;
    }
}
