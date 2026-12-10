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

#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/FormatVariadic.h"

#include <array>
#include <set>
#include <tuple>

namespace llam::verify {

using namespace llvm;

static constexpr unsigned Guards = LLAM_LLPM2_CALL_GUARD_ENTER | LLAM_LLPM2_CALL_GUARD_LEAVE;
static constexpr unsigned ThunkCalls = LLAM_LLPM2_CALL_NATIVE_THUNK | LLAM_LLPM2_CALL_RUNTIME_BODY;

struct Provenance {
    ValueKind kind;
    uint64_t address;
    bool operator<(const Provenance &other) const {
        return std::tie(kind, address) < std::tie(other.kind, other.address);
    }
};

using Registers = std::array<std::optional<Provenance>, 32>;

struct State {
    uint64_t pc;
    bool entered = false;
    bool called = false;
    Registers registers{};
    bool operator<(const State &other) const {
        return std::tie(pc, entered, called, registers) <
               std::tie(other.pc, other.entered, other.called, other.registers);
    }
};

static std::optional<uint64_t> addressOf(const Registers &registers, const AddressOperand &operand) {
    if (operand.base < 0) return operand.absolute ? std::optional<uint64_t>(operand.absolute) : std::nullopt;
    const auto &base = registers[operand.base];
    return base && base->kind == ValueKind::Address ? displaced(base->address, operand.displacement) : std::nullopt;
}

static std::optional<Provenance> assign(const Assignment &assignment, const Registers &registers) {
    if (assignment.kind == ValueKind::Copy) return registers[assignment.source.base];
    auto address = addressOf(registers, assignment.source);
    return address ? std::optional<Provenance>({assignment.kind, *address}) : std::nullopt;
}

static void forget(Registers &registers, uint32_t mask) {
    while (mask) {
        const unsigned reg = llvm::countr_zero(mask);
        registers[reg] = std::nullopt;
        mask &= mask - 1;
    }
}

static void advanceRegisters(State &state, const Instruction &inst) {
    std::optional<Provenance> next;
    if (inst.assignment) next = assign(*inst.assignment, state.registers);
    forget(state.registers, inst.definitions);
    if (inst.assignment) state.registers[inst.assignment->dest] = next;
}

static uint32_t callerSaved(const Image &image) {
    if (image.arch == LLAM_PREEMPT_METADATA_ARCH_AARCH64)
        return ((UINT32_C(1) << 19) - 1) | (UINT32_C(1) << 30);
    uint32_t mask = (UINT32_C(1) << 0) | (UINT32_C(1) << 1) | (UINT32_C(1) << 2) |
                    (UINT32_C(0xf) << 8);
    if (image.abi != LLAM_LLPM2_ABI_WIN64) mask |= (UINT32_C(1) << 6) | (UINT32_C(1) << 7);
    return mask;
}

static bool usesSlot(const State &state, const Instruction &inst, uint64_t slot) {
    if (inst.target) return false;
    if (inst.indirectReg >= 0) {
        const auto &value = state.registers[inst.indirectReg];
        return value && value->kind == ValueKind::Slot && value->address == slot;
    }
    return addressOf(state.registers, inst.indirectAddress) == slot;
}

struct Thunk {
    TextSpan span;
    bool boundary;
    bool runtime;
    bool noreturn;
    DenseMap<uint64_t, const llam_llpm2_call_t *> calls;
};

static Thunk readThunk(const EntryView &view, const Instructions &code) {
    const auto &e = view.entry;
    bool boundary = e.flags & LLAM_LLPM2_ENTRY_NATIVE_BOUNDARY;
    bool runtime = e.flags & LLAM_LLPM2_ENTRY_RUNTIME_BRIDGE;
    bool noreturn = e.flags & LLAM_LLPM2_ENTRY_NORETURN;
    Thunk thunk{boundary || runtime ? TextSpan{e.code_begin, e.code_end} :
                                     TextSpan{e.native_entry, e.native_end}, boundary, runtime, noreturn, DenseMap<uint64_t, const llam_llpm2_call_t *>{}};
    SmallVector<unsigned, 3> sequence;
    for (const auto &call : view.calls) {
        if (!(call.flags & ThunkCalls)) continue;
        sequence.push_back(call.flags & Guards);
        require(thunk.calls.try_emplace(call.site, &call).second, "duplicate thunk call");
    }
    const unsigned runtimeSequence[] = {0};
    const unsigned guardSequence[] = {LLAM_LLPM2_CALL_GUARD_ENTER, 0, LLAM_LLPM2_CALL_GUARD_LEAVE};
    require(ArrayRef<unsigned>(sequence) ==
            (runtime ? ArrayRef<unsigned>(runtimeSequence) : ArrayRef<unsigned>(guardSequence, noreturn ? 2 : 3)),
            "native thunk guard protocol is incomplete");

    size_t witnessed = 0;
    for (uint64_t pc = thunk.span.begin; pc < thunk.span.end;) {
        const Instruction &inst = at(code, pc);
        require(inst.size <= thunk.span.end - pc, "native thunk ends inside an instruction");
        if (inst.flow == Flow::Call) {
            require(thunk.calls.contains(pc), "unrecorded native thunk call");
            ++witnessed;
        }
        require(!noreturn || inst.flow != Flow::Return, "noreturn native thunk contains a return");
        pc += inst.size;
    }
    require(witnessed == thunk.calls.size(), "native thunk call witness is missing");
    return thunk;
}

static bool transferCall(const Thunk &thunk, const EntryView &view, State &state,
                         const Instruction &inst, const llam_llpm2_call_t &call) {
    const auto &entry = view.entry;
    const auto guard = call.flags & Guards;
    if (thunk.runtime || guard) {
        require(usesSlot(state, inst, call.native_target), "native guard call is detached from its immutable binding");
        if (thunk.runtime) {
            require(!state.entered && !state.called, "runtime bridge operation executes out of order");
            state.called = true;
        } else if (guard == LLAM_LLPM2_CALL_GUARD_ENTER) {
            require(!state.entered && !state.called, "native enter guard executes out of order");
            state.entered = true;
        } else {
            require(state.entered && state.called, "native leave guard executes out of order");
            state.entered = false;
        }
        return false;
    }
    require(state.entered && !state.called, "body can be reached without the native enter guard");
    if (thunk.boundary) {
        // Linker relaxation may turn the foreign operation into a direct call.
        require(call.flags & LLAM_LLPM2_CALL_FOREIGN_BODY, "foreign boundary lacks a guarded operation");
    } else {
        require(inst.target == entry.managed_entry && call.native_target == entry.native_entry,
                "native thunk calls the wrong managed body");
    }
    state.called = true;
    return thunk.noreturn;
}

enum class ThunkStep { Next, Branch, Stop };

static ThunkStep examineThunkPC(const Thunk &thunk, const EntryView &view, State &state,
                               const Instruction &inst, uint32_t callerMask) {
    switch (inst.flow) {
    case Flow::Call: {
        const auto &call = *thunk.calls.lookup(state.pc);
        if (transferCall(thunk, view, state, inst, call)) return ThunkStep::Stop;
        forget(state.registers, callerMask);
        return ThunkStep::Next;
    }
    case Flow::Return:
        require(!state.entered && state.called && inst.qualifiedReturn, "unqualified native thunk return");
        return ThunkStep::Stop;
    case Flow::ConditionalBranch:
    case Flow::DirectBranch:
        require(inst.target, "unresolved native thunk branch");
        checkOrdinary(inst, view.entry, state.pc);
        return ThunkStep::Branch;
    case Flow::IndirectBranch:
    case Flow::Trap:
        throw std::runtime_error("native thunk has unqualified control flow");
    case Flow::Plain:
        checkOrdinary(inst, view.entry, state.pc);
        advanceRegisters(state, inst);
        return ThunkStep::Next;
    }
    llvm_unreachable("unknown instruction flow");
}

void checkThunk(const Image &image, const EntryView &view, const Instructions &code) {
    const auto &entry = view.entry;
    if (!entry.native_end && !(entry.flags & (LLAM_LLPM2_ENTRY_NATIVE_BOUNDARY | LLAM_LLPM2_ENTRY_RUNTIME_BRIDGE))) return;
    const Thunk thunk = readThunk(view, code);
    SmallVector<State, 4> work{State{thunk.span.begin}};
    std::set<State> visited;
    unsigned terminals = 0;
    const uint32_t callerMask = callerSaved(image);
    while (!work.empty()) {
        State state = work.pop_back_val();
        require(state.pc >= thunk.span.begin && state.pc < thunk.span.end, "native thunk branches outside its extent");
        if (!visited.insert(state).second) continue;
        require(visited.size() <= 32768, "native thunk control-flow budget exceeded");
        const auto &inst = at(code, state.pc);
        const auto step = examineThunkPC(thunk, view, state, inst, callerMask);
        if (step == ThunkStep::Stop) {
            ++terminals;
            continue;
        }
        if (step == ThunkStep::Branch) {
            State branched = state;
            branched.pc = inst.target;
            work.push_back(std::move(branched));
            if (inst.flow == Flow::DirectBranch) continue;
        }
        state.pc += inst.size;
        work.push_back(std::move(state));
    }
    require(terminals > 0, "native thunk has no checked terminal path");
}

static const llam_llpm2_entry_t &verifyDirectCall(const llam_llpm2_entry_t &entry, const llam_llpm2_call_t &call,
                                                 const Instruction &inst, const NativeEntries &entries) {
    auto target = entries.find(call.native_target);
    require(target != entries.end() && target->second->type_id == call.type_id,
            "typed call target is absent from the immutable image");
    const auto &callee = *target->second;
    const bool managed = call.effect == LLAM_LLPM2_EFFECT_MANAGED;
    const uint64_t expected = managed && callee.managed_entry ? callee.managed_entry :
                              managed ? callee.code_begin : callee.native_entry;
    require(inst.target && inst.target == expected, "final call target changed after certification");
    if (managed) {
        const bool imported = callee.flags & LLAM_LLPM2_ENTRY_MANAGED_IMPORT;
        require(imported || callee.execution_class || ((call.flags & LLAM_LLPM2_CALL_NATIVE_THUNK) && &callee == &entry),
                "managed call target has the wrong class");
        require(imported || entry.execution_class != LLAM_LLPM2_PORTABLE || callee.execution_class == LLAM_LLPM2_PORTABLE,
                "portable caller reaches native-affine callee");
    } else {
        require(!callee.execution_class && (callee.effects & (1U << call.effect)) &&
                (callee.flags & (LLAM_LLPM2_ENTRY_NATIVE_BOUNDARY | LLAM_LLPM2_ENTRY_RUNTIME_BRIDGE)),
                "foreign or runtime bridge type/effect mismatch");
    }
    return callee;
}

const Instruction &checkCallInstruction(const Instructions &code, const llam_llpm2_call_t &call) {
    const auto &inst = at(code, call.site);
    require(inst.flow == Flow::Call && inst.size == call.continuation - call.site,
            "call boundary changed after certification");
    return inst;
}

static BodyCalls verifyCalls(const EntryView &view, const Instructions &code, const NativeEntries &entries) {
    BodyCalls bodyCalls;
    for (const auto &call : view.calls) {
        const auto &inst = checkCallInstruction(code, call);
        if (call.flags & (Guards | LLAM_LLPM2_CALL_RUNTIME_BODY | LLAM_LLPM2_CALL_FOREIGN_BODY)) continue;
        const auto &callee = verifyDirectCall(view.entry, call, inst, entries);
        if (!(call.flags & LLAM_LLPM2_CALL_NATIVE_THUNK))
            bodyCalls.try_emplace(call.site, bool(callee.flags & LLAM_LLPM2_ENTRY_NORETURN));
    }
    return bodyCalls;
}

static void verifyInstruction(const llam_llpm2_entry_t &entry, const Instruction &inst,
                              const llam_llpm2_range_t *range, uint64_t pc, bool callWitness) {
    if (!range) {
        require(inst.nop, "unwitnessed managed body instruction");
        return;
    }
    switch (inst.flow) {
    case Flow::Call:
        require(callWitness && range->kind == LLAM_LLPM2_UNSAFE_FOREIGN, "unrecorded managed body call");
        break;
    case Flow::Return:
        require(inst.qualifiedReturn && range->kind == LLAM_LLPM2_UNSAFE_NATIVE_ENTRY &&
                !(entry.flags & LLAM_LLPM2_ENTRY_NORETURN), "unqualified managed body return");
        break;
    case Flow::Trap:
        require(range->kind == LLAM_LLPM2_UNSAFE_NO_PREEMPT, "trap is outside its unsafe range");
        break;
    case Flow::IndirectBranch:
        throw std::runtime_error("indirect managed body branch");
    default:
        checkOrdinary(inst, entry, pc);
        break;
    }
}

uint64_t verifyManagedBody(const EntryView &view, const Instructions &code, const BodyCalls &calls) {
    const auto &entry = view.entry;
    if (!entry.execution_class) return 0;
    size_t row = 0, callsSeen = 0;
    uint64_t safe = 0;
    bool afterNoreturn = false;
    for (uint64_t pc = entry.code_begin; pc < entry.code_end;) {
        const Instruction &inst = at(code, pc);
        const uint64_t next = address_add(pc, inst.size);
        require(next <= entry.code_end, "managed body ends inside an instruction");
        while (row < view.ranges.size() && view.ranges[row].end <= pc) ++row;
        const llam_llpm2_range_t *range = row < view.ranges.size() ? &view.ranges[row] : nullptr;
        if (range && (range->begin > pc || range->end < next)) range = nullptr;
        const auto call = calls.find(pc);
        if (inst.windowsNoreturnPadding) {
            require(afterNoreturn && pc != entry.managed_entry,
                    "Win64 call padding lacks a preceding noreturn call");
        }
        verifyInstruction(entry, inst, range, pc, call != calls.end());
        if (inst.flow == Flow::Call) ++callsSeen;
        if (range && range->kind == LLAM_LLPM2_SAFE) {
            checkOrdinary(inst, entry, pc);
            ++safe;
        }
        if (inst.flow == Flow::DirectBranch || inst.flow == Flow::ConditionalBranch) {
            require(inst.target >= entry.code_begin && inst.target < entry.code_end && code.contains(inst.target),
                    "managed branch escapes its body or enters an instruction");
            require(!at(code, inst.target).windowsNoreturnPadding, "managed branch reaches Win64 call padding");
        }
        afterNoreturn = call != calls.end() && call->second;
        if (next == entry.code_end && inst.flow != Flow::Return &&
            inst.flow != Flow::DirectBranch && inst.flow != Flow::Trap && !afterNoreturn) {
            throw std::runtime_error(
                formatv("managed body falls through its extent at 0x{0:x-} ({1})", pc, inst.opcode).str());
        }
        pc = next;
    }
    require(callsSeen == calls.size() && code.contains(entry.managed_entry), "managed entry or call is missing");
    return safe;
}

static void checkRangeBoundaries(const EntryView &view, const Instructions &code, const NativeEntries &entries) {
    for (const auto &range : view.ranges) {
        for (uint64_t pc = range.begin; pc < range.end;) {
            const Instruction &inst = at(code, pc);
            require(inst.size <= range.end - pc, "range ends inside an instruction");
            pc += inst.size;
        }
        if (range.kind != LLAM_LLPM2_SAFE) continue;
        for (auto it = entries.lower_bound(range.begin); it != entries.end() && it->first < range.end; ++it)
            require(it->second->flags & LLAM_LLPM2_ENTRY_INTERNAL, "native entry in SAFE");
    }
}

uint64_t verifyCode(const Image &image, ArrayRef<EntryView> entries) {
    NativeEntries lookup;
    SmallVector<TextSpan, 64> spans;
    for (const auto &view : entries) {
        const auto &e = view.entry;
        verifyBindings(image, view);
        require(lookup.try_emplace(e.native_entry, &e).second, "duplicate native entry or folded code");
        if (e.execution_class || e.flags & (LLAM_LLPM2_ENTRY_NATIVE_BOUNDARY | LLAM_LLPM2_ENTRY_RUNTIME_BRIDGE))
            spans.push_back({e.code_begin, e.code_end});
        if (e.native_end) spans.push_back({e.native_entry, e.native_end});
    }

    const Instructions decoded = decodeSections(image, spans);
    uint64_t safe = 0;
    for (const auto &view : entries) {
        checkRangeBoundaries(view, decoded, lookup);
        safe += verifyManagedBody(view, decoded, verifyCalls(view, decoded, lookup));
        checkThunk(image, view, decoded);
    }
    return safe;
}

}
