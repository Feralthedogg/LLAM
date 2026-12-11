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

#include "llvm-c/Target.h"
#include "llvm/MC/MCAsmInfo.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCDisassembler/MCDisassembler.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCInstPrinter.h"
#include "llvm/MC/MCInstrAnalysis.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCTargetOptions.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/Regex.h"

#include <set>

namespace llam::verify {

using namespace llvm;

#define LLAM_OPCODE_PROFILE(name, value) static const Regex name(value);
#include "opcode_profile.def"
#undef LLAM_OPCODE_PROFILE

static bool beginsNumber(StringRef name) {
    return !name.empty() && name.front() >= '0' && name.front() <= '9';
}

static int armGpr(StringRef name) {
    if (name == "FP") return 29;
    if (name == "LR") return 30;
    if (name == "SP" || name == "WSP") return 31;
    unsigned index = 0;
    if ((name.consume_front("X") || name.consume_front("W")) && !name.getAsInteger(10, index) && index < 31)
        return static_cast<int>(index);
    return -1;
}

static constexpr StringRef X86Gprs[] = {
    "RAX", "RCX", "RDX", "RBX", "RSP", "RBP", "RSI", "RDI",
    "R8", "R9", "R10", "R11", "R12", "R13", "R14", "R15"
};

static bool forbiddenRegister(StringRef name, bool arm, uint16_t abi) {
    if (arm) {
        if (name == "FFR" || name == "ZA" || name.starts_with("ZT")) return true;
        if (name.starts_with("Z") || name.starts_with("P"))
            return beginsNumber(name.drop_front());
        return abi != LLAM_LLPM2_ABI_SYSV && (name == "X18" || name == "W18");
    }
    return name.starts_with("YMM") || name.starts_with("ZMM") || name.starts_with("TMM") ||
           name.starts_with("MM") || name.starts_with("ST") || name == "PKRU" || name == "SSP" ||
           name == "FS" || name == "GS" || name == "CS" || name == "DS" || name == "ES" || name == "SS" ||
           ((name.starts_with("CR") || name.starts_with("DR")) && beginsNumber(name.drop_front(2))) ||
           (name.starts_with("K") && beginsNumber(name.drop_front()));
}

static Flow classify(const MCInstrAnalysis &analysis, const MCInst &inst, bool sanTrap) {
    if (sanTrap) return Flow::Trap;
    if (analysis.isCall(inst)) return Flow::Call;
    if (analysis.isReturn(inst)) return Flow::Return;
    if (analysis.isIndirectBranch(inst)) return Flow::IndirectBranch;
    if (analysis.isConditionalBranch(inst)) return Flow::ConditionalBranch;
    if (analysis.isUnconditionalBranch(inst) || analysis.isBranch(inst)) return Flow::DirectBranch;
    return Flow::Plain;
}

std::optional<uint64_t> displaced(uint64_t base, int64_t delta) {
    if (delta >= 0) {
        if (uint64_t(delta) <= UINT64_MAX - base) return base + uint64_t(delta);
    } else {
        const uint64_t magnitude = UINT64_C(0) - uint64_t(delta);
        if (magnitude <= base) return base - magnitude;
    }
    return std::nullopt;
}

static int64_t signExtend(unsigned bits, uint32_t raw) {
    const uint32_t sign = uint32_t(1) << (bits - 1);
    return int64_t(raw ^ sign) - sign;
}

static std::optional<Assignment> armAssignment(uint32_t word, uint64_t pc) {
    const unsigned dest = word & 31U;
    const int source = (word >> 5) & 31U;
    if (dest == 31) return std::nullopt;
    if ((word & UINT32_C(0x1f000000)) == UINT32_C(0x10000000)) {
        const int64_t imm = signExtend(21, ((word >> 29) & 3U) | ((word >> 3) & 0x1ffffcU));
        const bool page = word >> 31;
        auto address = displaced(page ? pc & ~UINT64_C(4095) : pc, page ? imm * 4096 : imm);
        if (address) return Assignment{dest, ValueKind::Address, {-1, 0, *address}};
    } else if ((word & UINT32_C(0xff800000)) == UINT32_C(0x91000000) && source != 31) {
        const int64_t off = ((word >> 10) & 4095U) << ((word & (1U << 22)) ? 12 : 0);
        return Assignment{dest, ValueKind::Address, {source, off, 0}};
    } else if ((word & UINT32_C(0xffc00000)) == UINT32_C(0xf9400000) && source != 31) {
        return Assignment{dest, ValueKind::Slot, {source, int64_t((word >> 10) & 4095U) * 8, 0}};
    } else if ((word & UINT32_C(0xff000000)) == UINT32_C(0x58000000)) {
        auto address = displaced(pc, signExtend(19, (word >> 5) & 0x7ffffU) * 4);
        if (address) return Assignment{dest, ValueKind::Slot, {-1, 0, *address}};
    } else if ((word & UINT32_C(0xffe0ffe0)) == UINT32_C(0xaa0003e0)) {
        const int from = (word >> 16) & 31U;
        if (from != 31) return Assignment{dest, ValueKind::Copy, {from, 0, 0}};
    }
    return std::nullopt;
}

class Decoder {
public:
    explicit Decoder(const Image &image);
    Instruction readOne(StringRef remaining, uint64_t pc, uint64_t &length);

private:
    bool arm;
    uint16_t abi;
    std::unique_ptr<MCRegisterInfo> registers;
    std::unique_ptr<MCAsmInfo> assembly;
    std::unique_ptr<MCSubtargetInfo> subtarget;
    std::unique_ptr<MCInstrInfo> opcodes;
    std::unique_ptr<MCInstrAnalysis> analysis;
    std::unique_ptr<MCContext> context;
    std::unique_ptr<MCDisassembler> disassembler;
    std::unique_ptr<MCInstPrinter> printer;
    std::vector<int> gpr;
    std::vector<bool> forbidden;
    StringMap<bool> profileCache;

    void indexRegisters();
    Instruction describe(const MCInst &inst, StringRef encoding, uint64_t pc, bool locked);
    bool ordinary(StringRef mnemonic, const MCInst &inst, bool locked);
    uint32_t definitions(const MCInst &inst) const;
    AddressOperand x86Address(const MCInst &inst, unsigned first, uint64_t next) const;
    std::optional<Assignment> x86Assignment(const MCInst &inst, StringRef opcode, uint64_t next) const;
};

static void initializeTargets() {
#ifdef LLAM_VERIFY_AARCH64
    LLVMInitializeAArch64TargetInfo();
    LLVMInitializeAArch64TargetMC();
    LLVMInitializeAArch64Disassembler();
#endif
#ifdef LLAM_VERIFY_X86
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86Disassembler();
#endif
}

Decoder::Decoder(const Image &image) : arm(image.arch == LLAM_PREEMPT_METADATA_ARCH_AARCH64), abi(image.abi) {
    static const bool initialized = (initializeTargets(), true);
    (void)initialized;
    Triple triple = image.object->makeTriple();
    std::string error;
    const auto *target = TargetRegistry::lookupTarget(triple, error);
    require(target != nullptr, error);
    MCTargetOptions options;
    registers.reset(target->createMCRegInfo(triple));
    assembly.reset(target->createMCAsmInfo(*registers, triple, options));
    const StringRef features = arm ? "+lse,+pauth,+rcpc" : "";
    subtarget.reset(target->createMCSubtargetInfo(triple, "", features));
    opcodes.reset(target->createMCInstrInfo());
    analysis.reset(target->createMCInstrAnalysis(opcodes.get()));
    context = std::make_unique<MCContext>(triple, *assembly, *registers, *subtarget);
    disassembler.reset(target->createMCDisassembler(*subtarget, *context));
    printer.reset(target->createMCInstPrinter(triple, assembly->getAssemblerDialect(), *assembly, *opcodes, *registers));
    require(analysis && disassembler && printer, "LLVM decoder unavailable for image");
    printer->setPrintImmHex(true);
    indexRegisters();
}

void Decoder::indexRegisters() {
    gpr.resize(registers->getNumRegs(), -1);
    forbidden.resize(registers->getNumRegs());
    for (unsigned reg = 1; reg < gpr.size(); ++reg) {
        StringRef name = registers->getName(MCRegister(reg));
        forbidden[reg] = forbiddenRegister(name, arm, abi);
        if (arm) {
            gpr[reg] = armGpr(name);
            continue;
        }
        for (auto full : registers->superregs_inclusive(MCRegister(reg))) {
            const auto *found = llvm::find(X86Gprs, StringRef(registers->getName(full)));
            if (found != std::end(X86Gprs)) {
                gpr[reg] = int(found - std::begin(X86Gprs));
                break;
            }
        }
    }
}

uint32_t Decoder::definitions(const MCInst &inst) const {
    uint32_t mask = 0;
    const auto &desc = opcodes->get(inst.getOpcode());
    const auto add = [&](MCRegister reg) {
        const int index = gpr[reg.id()];
        if (index >= 0) mask |= UINT32_C(1) << index;
    };
    for (unsigned i = 0; i < std::min(inst.getNumOperands(), desc.getNumDefs()); ++i)
        if (inst.getOperand(i).isReg()) add(inst.getOperand(i).getReg());
    for (const auto reg : desc.implicit_defs()) add(MCRegister(reg));
    return mask;
}

AddressOperand Decoder::x86Address(const MCInst &inst, unsigned first, uint64_t next) const {
    if (inst.getNumOperands() < first + 5) return {};
    const auto &base = inst.getOperand(first);
    const auto &scale = inst.getOperand(first + 1);
    const auto &index = inst.getOperand(first + 2);
    const auto &disp = inst.getOperand(first + 3);
    const auto &segment = inst.getOperand(first + 4);
    if (!base.isReg() || !scale.isImm() || scale.getImm() != 1 || !index.isReg() || index.getReg() ||
        !disp.isImm() || !segment.isReg() || segment.getReg() || !base.getReg()) return {};
    StringRef name = registers->getName(base.getReg());
    if (name == "RIP") return {-1, 0, displaced(next, disp.getImm()).value_or(0)};
    int slot = gpr[base.getReg().id()];
    if (slot < 0 || name != X86Gprs[slot]) return {};
    return {slot, disp.getImm(), 0};
}

std::optional<Assignment> Decoder::x86Assignment(const MCInst &inst, StringRef opcode, uint64_t next) const {
    if (opcode != "MOV64rm" && opcode != "LEA64r" && opcode != "MOV64rr" && opcode != "MOV64rr_REV")
        return std::nullopt;
    if (!inst.getNumOperands() || !inst.getOperand(0).isReg()) return std::nullopt;
    int dest = gpr[inst.getOperand(0).getReg().id()];
    if (dest < 0) return std::nullopt;
    if (opcode == "MOV64rr" || opcode == "MOV64rr_REV") {
        if (inst.getNumOperands() == 2 && inst.getOperand(1).isReg()) {
            int source = gpr[inst.getOperand(1).getReg().id()];
            if (source >= 0) return Assignment{unsigned(dest), ValueKind::Copy, {source, 0, 0}};
        }
        return std::nullopt;
    }
    auto memory = x86Address(inst, 1, next);
    if (!memory) return std::nullopt;
    return Assignment{unsigned(dest), opcode == "LEA64r" ? ValueKind::Address : ValueKind::Slot, memory};
}

bool Decoder::ordinary(StringRef mnemonic, const MCInst &inst, bool locked) {
    if (locked) {
        static const Regex lockable("^(add|adc|sub|sbb|and|or|xor|inc|dec|neg|not|xadd|xchg|cmpxchg)[bwlq]?$|^cmpxchg(8b|16b)$");
        if (!lockable.match(mnemonic) || !opcodes->get(inst.getOpcode()).mayStore()) return false;
    }
    if (arm) {
        if (mnemonic == "xpaci" && abi != LLAM_LLPM2_ABI_DARWIN) return false;
        auto [base, suffix] = mnemonic.split('.');
        static constexpr StringRef lanes[] = {"8b", "16b", "4h", "8h", "2s", "4s", "1d", "2d"};
        static constexpr StringRef laneMoves[] = {"mov", "ins", "dup", "umov", "smov", "ld1", "st1"};
        const bool laneOp = llvm::is_contained(lanes, suffix);
        const bool laneMove = llvm::is_contained(laneMoves, base) && suffix.size() == 1 &&
                              StringRef("bhsd").contains(suffix);
        const bool laneMultiply = base == "fmul" && (suffix == "s" || suffix == "d");
        if (laneOp || laneMove || laneMultiply) mnemonic = base;
    }
    auto [it, fresh] = profileCache.try_emplace(mnemonic, false);
    if (fresh) it->second = (arm ? ARM_SAFE : X86_SAFE).match(mnemonic);
    if (!it->second) return false;
    for (const auto &operand : inst)
        if (operand.isReg() && forbidden[operand.getReg().id()]) return false;
    return true;
}

Instruction Decoder::describe(const MCInst &inst, StringRef encoding, uint64_t pc, bool locked) {
    SmallString<80> rendered;
    raw_svector_ostream output(rendered);
    const uint64_t next = address_add(pc, encoding.size());
    printer->printInst(&inst, arm ? pc : next, "", *subtarget, output);
    StringRef text = StringRef(rendered).trim();
    if (text.consume_front("lock")) {
        locked = true;
        text = text.ltrim();
    }
    auto mnemonic = text.take_until([](char c) { return c == ' ' || c == '\t'; });
    const StringRef operands = text.drop_front(mnemonic.size()).trim();
    const auto opcode = opcodes->getName(inst.getOpcode());
    const uint32_t word = arm ? read<uint32_t>(encoding, 0) : 0;
    const uint32_t armImmediate = (word >> 5) & 0xffffU;
    const bool trap = arm ? opcode == "BRK" && (armImmediate == 1 || (armImmediate & 0xff00U) == 0x5500U)
                          : (mnemonic == "ud1" || mnemonic == "ud1l");
    Instruction info;
    // MCInstrInfo's generated opcode-name table has static storage.
    info.opcode = opcode;
    info.size = static_cast<uint8_t>(encoding.size());
    info.windowsNoreturnPadding = abi == LLAM_LLPM2_ABI_WIN64 && opcode == "INT3";
    info.flow = classify(*analysis, inst, trap || info.windowsNoreturnPadding);
    info.qualified = ordinary(mnemonic, inst, locked);
    info.nop = mnemonic == "nop" || mnemonic == "nopw" || mnemonic == "nopl" || mnemonic == "nopq";
    if (arm && (mnemonic.starts_with("ldadd") || mnemonic.starts_with("ldclr") ||
        mnemonic.starts_with("ldeor") || mnemonic.starts_with("ldset") ||
        mnemonic.starts_with("swp") || mnemonic.starts_with("cas"))) info.requiredIsa = LLAM_LLPM2_ISA_LSE;
    if (arm && (mnemonic == "ldapr" || mnemonic == "ldaprb" || mnemonic == "ldaprh"))
        info.requiredIsa = LLAM_LLPM2_ISA_RCPC;
    info.qualifiedReturn = arm ? opcode == "RET" && (operands.empty() || operands == "x30" || operands == "lr") :
                                       opcode == "RET64" && operands.empty();
    info.definitions = definitions(inst);
    if (info.flow == Flow::DirectBranch || info.flow == Flow::ConditionalBranch || info.flow == Flow::Call)
        (void)analysis->evaluateBranch(inst, pc, encoding.size(), info.target);
    if (info.flow == Flow::Call && !info.target) {
        if ((arm && opcode == "BLR") || (!arm && opcode == "CALL64r"))
            info.indirectReg = gpr[inst.getOperand(0).getReg().id()];
        if (!arm && opcode == "CALL64m") info.indirectAddress = x86Address(inst, 0, next);
    }
    if (info.flow == Flow::Plain) info.assignment = arm ? armAssignment(word, pc) : x86Assignment(inst, opcode, next);
    return info;
}

Instruction Decoder::readOne(StringRef remaining, uint64_t pc, uint64_t &length) {
    MCInst inst;
    auto status = disassembler->getInstruction(inst, length, remaining.bytes(), pc, nulls());
    if (status != MCDisassembler::Success || !length) return {};
    if (!arm && opcodes->getName(inst.getOpcode()) == "LOCK_PREFIX") {
        const uint64_t prefix = length;
        uint64_t rest = 0;
        auto statusAfter = disassembler->getInstruction(inst, rest, remaining.drop_front(prefix).bytes(),
                                                        address_add(pc, prefix), nulls());
        length += rest;
        if (statusAfter != MCDisassembler::Success || !rest || length > 15) return {};
        return describe(inst, remaining.take_front(length), pc, true);
    }
    return describe(inst, remaining.take_front(length), pc, false);
}

using FunctionStarts = DenseMap<uint64_t, SmallVector<uint64_t, 16>>;

static FunctionStarts functionStarts(const Image &image) {
    FunctionStarts starts;
    if ((image.format != Format::Elf && image.format != Format::MachO) ||
        image.arch != LLAM_PREEMPT_METADATA_ARCH_X86_64) return starts;
    // X86 compilers may store data such as UBSan type prefixes between
    // functions. Use executable function symbols as decode boundaries.
    for (const auto &symbol : image.object->symbols()) {
        if (checked(symbol.getType()) != object::SymbolRef::ST_Function) continue;
        const auto section = checked(symbol.getSection());
        if (section == image.object->section_end() || !section->isText()) continue;
        const uint64_t address = checked(symbol.getAddress());
        const uint64_t base = section->getAddress();
        const bool inSection = address >= base && address - base < section->getSize();
        // Mach-O also assigns the executable header and end labels to text.
        if (image.format == Format::MachO && !inSection) continue;
        require(inSection, "function symbol outside executable section");
        starts[section->getIndex()].push_back(address - base);
    }
    for (auto &row : starts) {
        llvm::sort(row.second);
        row.second.erase(std::unique(row.second.begin(), row.second.end()), row.second.end());
    }
    return starts;
}

static void decode(Decoder &decoder, Instructions &result, StringRef bytes, uint64_t base,
                   ArrayRef<TextSpan> spans, ArrayRef<uint64_t> starts) {
    uint64_t offset = 0;
    auto next = starts.begin();
    for (const TextSpan &span : spans) {
        while (offset < bytes.size() && base + offset < span.end) {
            while (next != starts.end() && *next <= offset) ++next;
            const uint64_t pc = base + offset;
            const uint64_t limit = next == starts.end() ? bytes.size() : *next;
            const auto remaining = slice(bytes, offset, limit - offset);
            uint64_t length = 0;
            const Instruction inst = decoder.readOne(remaining, pc, length);
            if (pc >= span.begin && inst.size)
                require(result.try_emplace(pc, inst).second, "ambiguous decoded instruction location");
            require(length <= remaining.size(), "decoder overran executable bytes");
            offset += length ? length : 1;
        }
    }
}

Instructions decodeSections(const Image &image, ArrayRef<TextSpan> spans) {
    Decoder decoder(image);
    Instructions decoded;
    const auto functions = functionStarts(image);
    for (const Region &section : image.sections) {
        if (!section.executable || !section.size) continue;
        SmallVector<TextSpan, 32> contained;
        for (const auto &span : spans)
            if (section.contains(span.begin, span.end - span.begin)) contained.push_back(span);
        if (contained.empty()) continue;
        llvm::sort(contained, [](const TextSpan &a, const TextSpan &b) { return a.begin < b.begin; });
        ArrayRef<uint64_t> starts;
        if (!functions.empty()) {
            for (const auto &native : image.object->sections()) {
                if (native.getAddress() == section.address && checked(native.getName()) == section.name) {
                    if (auto entry = functions.find(native.getIndex()); entry != functions.end()) starts = entry->second;
                    break;
                }
            }
        }
        decode(decoder, decoded, slice(image.bytes(), section.offset, section.fileSize), section.address, contained, starts);
    }
    return decoded;
}

Instructions decodeObjectSection(const Image &image, const object::SectionRef &section,
                                 StringRef bytes, uint64_t address) {
    Decoder decoder(image);
    Instructions decoded;
    const auto functions = functionStarts(image);
    auto entry = functions.find(section.getIndex());
    ArrayRef<uint64_t> starts;
    if (entry != functions.end()) starts = entry->second;
    const TextSpan span{address, address_add(address, bytes.size())};
    decode(decoder, decoded, bytes, address, {span}, starts);
    return decoded;
}

const Instruction &at(const Instructions &code, uint64_t pc) {
    auto found = code.find(pc);
    if (found == code.end()) throw std::runtime_error(
        formatv("PC 0x{0:x-} is not on a decoded instruction boundary", pc).str());
    return found->second;
}

void checkOrdinary(const Instruction &inst, const llam_llpm2_entry_t &entry, uint64_t pc) {
    if (!inst.qualified || (inst.requiredIsa & ~entry.required_isa) != 0)
        throw std::runtime_error(
            formatv("unqualified final opcode or continuation register at 0x{0:x-} ({1})",
                    pc, inst.opcode).str());
}

}
