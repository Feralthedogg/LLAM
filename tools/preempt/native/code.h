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

#ifndef LLAM_NATIVE_VERIFY_CODE_H
#define LLAM_NATIVE_VERIFY_CODE_H

#include "metadata.h"
#include "llvm/ADT/DenseMap.h"

#include <map>
#include <optional>

namespace llam::verify {

enum class Flow { Plain, DirectBranch, ConditionalBranch, IndirectBranch, Call, Return, Trap };

struct AddressOperand {
    int base = -1;
    int64_t displacement = 0;
    uint64_t absolute = 0;
    explicit operator bool() const { return base >= 0 || absolute != 0; }
};

enum class ValueKind { Address, Slot, Copy };
struct Assignment {
    unsigned dest;
    ValueKind kind;
    AddressOperand source;
};

struct Instruction {
    StringRef opcode;
    uint8_t size = 0;
    Flow flow = Flow::Plain;
    bool qualified = false;
    bool nop = false;
    uint32_t requiredIsa = 0;
    bool qualifiedReturn = false;
    bool windowsNoreturnPadding = false;
    uint64_t target = 0;
    uint32_t definitions = 0;
    int indirectReg = -1;
    AddressOperand indirectAddress;
    std::optional<Assignment> assignment;
};

struct TextSpan {
    uint64_t begin, end;
};

using Instructions = llvm::DenseMap<uint64_t, Instruction>;
using NativeEntries = std::map<uint64_t, const llam_llpm2_entry_t *>;
using BodyCalls = llvm::DenseMap<uint64_t, bool>;

Instructions decodeSections(const Image &image, ArrayRef<TextSpan> spans);
Instructions decodeObjectSection(const Image &image, const llvm::object::SectionRef &section,
                                 StringRef bytes, uint64_t address);
const Instruction &at(const Instructions &code, uint64_t pc);
void checkOrdinary(const Instruction &instruction, const llam_llpm2_entry_t &entry, uint64_t pc);
const Instruction &checkCallInstruction(const Instructions &code, const llam_llpm2_call_t &call);
uint64_t verifyManagedBody(const EntryView &view, const Instructions &code, const BodyCalls &calls);
void checkThunk(const Image &image, const EntryView &view, const Instructions &code);
uint64_t verifyCode(const Image &image, ArrayRef<EntryView> entries);
std::optional<uint64_t> displaced(uint64_t base, int64_t delta);

}

#endif
