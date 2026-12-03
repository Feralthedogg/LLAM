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

#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/SHA256.h"

#include <map>

namespace llam::verify {

using namespace llvm;
using namespace llvm::object;

struct ObjectSection {
    SectionRef section;
    StringRef bytes;
    uint64_t address;
    bool text;

    bool contains(uint64_t start, uint64_t length) const {
        return start >= address && length <= bytes.size() && start - address <= bytes.size() - length;
    }
};

struct SymbolAddress {
    uint64_t address;
    bool external;
};

class ObjectLayout {
public:
    explicit ObjectLayout(const Image &object);
    const ObjectSection &metadata() const;
    const ObjectSection &section(SectionRef section) const;
    SymbolAddress resolve(RelocationRef reloc, bool externalAllowed);
    SymbolAddress resolveMachCallReference(uint64_t address);
    bool contains(uint64_t address, uint64_t length, bool executable) const;
    Instructions decode() const;
    size_t unresolved() const { return externals.size(); }

private:
    const Image &image;
    std::vector<ObjectSection> sections;
    DenseMap<uint64_t, size_t> indices;
    StringMap<uint64_t> externals;
    std::optional<size_t> callReferenceSection;
    DenseMap<uint64_t, RelocationRef> callReferenceRelocations;
};

ObjectLayout::ObjectLayout(const Image &object) : image(object) {
    uint64_t address = 0x10000;
    for (const SectionRef &s : object.object->sections()) {
        if (s.isVirtual()) continue;
        const StringRef bytes = checked(s.getContents());
        if (bytes.empty()) continue;
        require(sections.size() < MaxSections, "object section count exceeds budget");
        if (image.format == Format::MachO && image.arch == LLAM_PREEMPT_METADATA_ARCH_X86_64 &&
            checked(s.getName()) == LLAM_LLPM2_MACH_CALLREF_SECTION) {
            require(!callReferenceSection && s.isText(), "ambiguous or non-executable Mach-O call reference section");
            callReferenceSection = sections.size();
            for (const auto &reloc : s.relocations())
                require(callReferenceRelocations.try_emplace(reloc.getOffset(), reloc).second,
                        "duplicate Mach-O call reference relocation");
        }
        indices.try_emplace(s.getIndex(), sections.size());
        sections.push_back({s, bytes, address, s.isText()});
        address = alignTo(address_add(address, bytes.size()), 4096) + 4096;
    }
}

const ObjectSection &ObjectLayout::metadata() const {
    const StringRef name = image.metadata().name;
    const ObjectSection *found = nullptr;
    for (const auto &s : sections) {
        if (checked(s.section.getName()) != name) continue;
        require(!found && !s.text, "ambiguous or executable object metadata");
        found = &s;
    }
    require(found, "object has no LLPM metadata");
    return *found;
}

const ObjectSection &ObjectLayout::section(SectionRef s) const {
    const auto index = indices.find(s.getIndex());
    require(index != indices.end(), "object relocation references a non-file-backed section");
    return sections[index->second];
}

SymbolAddress ObjectLayout::resolve(RelocationRef reloc, bool externalAllowed) {
    auto symbol = reloc.getSymbol();
    require(symbol != image.object->symbol_end(), "unsupported local relocation without a symbol");
    auto in = checked(symbol->getSection());
    if (in == image.object->section_end()) {
        const auto flags = checked(symbol->getFlags());
        require(externalAllowed && (flags & SymbolRef::SF_Undefined), "undefined object witness target");
        const StringRef name = checked(symbol->getName());
        require(!name.empty(), "empty external call symbol");
        const auto [it, added] = externals.try_emplace(name, UINT64_C(0x400000000000) + externals.size() * 16);
        (void)added;
        return {it->second, true};
    }
    const auto &mapped = section(*in);
    const auto address = checked(symbol->getAddress());
    require(address >= in->getAddress() && address - in->getAddress() <= mapped.bytes.size(),
            "object symbol is outside its section");
    return {address_add(mapped.address, address - in->getAddress()), false};
}

SymbolAddress ObjectLayout::resolveMachCallReference(uint64_t address) {
    require(callReferenceSection.has_value(), "missing Mach-O call reference section");
    const auto &section = sections[*callReferenceSection];
    require(section.contains(address, 5), "Mach-O call reference is outside its section");
    const uint64_t offset = address - section.address;
    require(read<uint8_t>(section.bytes, offset) == 0xe8 && read<uint32_t>(section.bytes, offset + 1) == 0,
            "invalid Mach-O call reference encoding");
    const auto it = callReferenceRelocations.find(offset + 1);
    require(it != callReferenceRelocations.end(), "missing Mach-O call reference relocation");
    const auto &macho = cast<MachOObjectFile>(*image.object);
    const auto relocation = macho.getRelocation(it->second.getRawDataRefImpl());
    require(it->second.getType() == MachO::X86_64_RELOC_BRANCH && macho.getPlainRelocationExternal(relocation) &&
            macho.getAnyRelocationPCRel(relocation) && macho.getAnyRelocationLength(relocation) == 2,
            "invalid Mach-O call reference relocation attributes");
    const auto target = resolve(it->second, true);
    require(target.external || contains(target.address, 1, true), "Mach-O call target is outside executable object sections");
    return target;
}

bool ObjectLayout::contains(uint64_t address, uint64_t length, bool executable) const {
    return llvm::any_of(sections, [=](const ObjectSection &s) {
        return s.text == executable && s.contains(address, length);
    });
}

Instructions ObjectLayout::decode() const {
    Instructions result;
    for (const auto &s : sections) {
        if (!s.text) continue;
        const auto code = decodeObjectSection(image, s.section, s.bytes, s.address);
        result.insert(code.begin(), code.end());
    }
    return result;
}

using Relocations = std::map<uint64_t, SmallVector<RelocationRef, 2>>;

static Relocations metadataRelocations(const Image &image, const ObjectSection &metadata) {
    Relocations result;
    if (image.format != Format::Elf) {
        for (const auto &reloc : metadata.section.relocations())
            result[reloc.getOffset()].push_back(reloc);
        return result;
    }
    for (const auto &section : image.object->sections()) {
        if (section.relocation_begin() == section.relocation_end()) continue;
        const auto target = checked(section.getRelocatedSection());
        if (target == image.object->section_end() || *target != metadata.section) continue;
        for (const auto &reloc : section.relocations())
            result[reloc.getOffset()].push_back(reloc);
    }
    return result;
}

static SymbolAddress resolveElf(const Image &image, ObjectLayout &layout,
                                ArrayRef<RelocationRef> rows, bool external) {
    const auto type = image.arch == LLAM_PREEMPT_METADATA_ARCH_AARCH64 ?
        uint64_t(ELF::R_AARCH64_PREL64) : uint64_t(ELF::R_X86_64_PC64);
    require(rows.size() == 1 && rows.front().getType() == type, "unsupported LLPM ELF relocation");
    auto target = layout.resolve(rows.front(), external);
    auto resolved = displaced(target.address, checked(ELFRelocationRef(rows.front()).getAddend()));
    require(resolved.has_value(), "ELF LLPM relocation overflow");
    target.address = *resolved;
    return target;
}

static SymbolAddress resolveMach(const Image &image, ObjectLayout &layout,
                                 ArrayRef<RelocationRef> rows, uint64_t field, int64_t addend, bool external) {
    const bool arm = image.arch == LLAM_PREEMPT_METADATA_ARCH_AARCH64;
    const uint64_t subtractor = arm ? uint64_t(MachO::ARM64_RELOC_SUBTRACTOR) : uint64_t(MachO::X86_64_RELOC_SUBTRACTOR);
    require(rows.size() == 2 && rows[0].getType() == subtractor && rows[1].getType() == 0,
            "unsupported Mach-O LLPM relocation pair");
    const auto &macho = cast<MachOObjectFile>(*image.object);
    for (const auto &row : rows) {
        const auto data = macho.getRelocation(row.getRawDataRefImpl());
        require(!macho.getAnyRelocationPCRel(data) && macho.getAnyRelocationLength(data) == 3 &&
                macho.getPlainRelocationExternal(data), "invalid Mach-O LLPM relocation attributes");
    }
    const auto origin = layout.resolve(rows[0], false);
    auto target = layout.resolve(rows[1], external);
    require(field >= origin.address && field - origin.address <= INT64_MAX, "Mach-O LLPM subtractor is outside contribution");
    const auto adjusted = displaced(address_add(target.address, field - origin.address), addend);
    require(adjusted.has_value(), "Mach-O LLPM relocation overflow");
    target.address = *adjusted;
    return target;
}

static SymbolAddress resolveCoff(ObjectLayout &layout, ArrayRef<RelocationRef> rows, uint64_t raw, FieldKind kind) {
    require(rows.size() == 1 && rows.front().getType() == COFF::IMAGE_REL_AMD64_ADDR32NB && raw <= UINT32_MAX,
            "unsupported COFF LLPM relocation");
    const bool managed = kind == FieldKind::ManagedBinding;
    auto target = layout.resolve(rows.front(), managed || kind == FieldKind::DirectTarget);
    if (managed) {
        const StringRef name = checked(rows.front().getSymbol()->getName());
        require(target.external && raw == 0 && name.starts_with(LLAM_LLPM2_PE_IMPORT_PREFIX),
                "managed COFF binding must reference an imported managed symbol");
    }
    target.address = address_add(target.address, raw);
    return target;
}

static SymbolAddress resolveField(const Image &image, ObjectLayout &layout,
                                  ArrayRef<RelocationRef> rows, uint64_t field, uint64_t raw, FieldKind kind) {
    const bool external = kind == FieldKind::DirectTarget;
    SymbolAddress target{};
    switch (image.format) {
    case Format::Elf:
        target = resolveElf(image, layout, rows, external);
        break;
    case Format::MachO:
        target = resolveMach(image, layout, rows, field, int64_t(raw), external);
        break;
    case Format::Pe:
        target = resolveCoff(layout, rows, raw, kind);
        break;
    }
    if (!target.external) {
        const bool data = kind == FieldKind::Immutable || kind == FieldKind::ManagedBinding;
        const size_t size = kind == FieldKind::End ? 0 : data ? 8 : 1;
        require(layout.contains(target.address, size, !data), "LLPM object relocation resolves outside its expected section");
    }
    return target;
}

static std::string relocateRecord(const Image &image, ObjectLayout &layout, StringRef raw,
                                  const Shape &shape, const ObjectSection &metadata, uint64_t offset,
                                  Relocations &relocations) {
    std::string normalized = raw.str();
    const uint64_t recordAddress = metadata.address + offset;
    bool foundMachCall = false;
    for (const auto &field : addressFields(raw, shape)) {
        const uint64_t value = read<uint64_t>(raw, field.offset);
        auto it = relocations.find(offset + field.offset);
        if (it == relocations.end() && field.optionalEnd && !value) continue;
        require(it != relocations.end(), "missing LLPM object relocation");
        const uint64_t fieldAddress = recordAddress + field.offset;
        auto target = resolveField(image, layout, it->second, fieldAddress, value, field.kind);
        if (shape.addressMode == LLAM_LLPM2_ADDRESS_MACH_CALLREF && field.kind == FieldKind::DirectTarget) {
            require(!target.external, "external Mach-O call reference location");
            target = layout.resolveMachCallReference(target.address);
            foundMachCall = true;
        }
        write(normalized, field.offset, target.address - fieldAddress);
        relocations.erase(it);
    }
    require(shape.addressMode != LLAM_LLPM2_ADDRESS_MACH_CALLREF || foundMachCall,
            "Mach-O record has no direct call reference");
    write<uint32_t>(normalized, 52, 0);
    return normalized;
}

static std::vector<Record> readObjectRecords(const Image &image, ObjectLayout &layout) {
    const auto &metadata = layout.metadata();
    auto relocations = metadataRelocations(image, metadata);
    std::vector<Record> records;
    for (uint64_t cursor = 0; cursor < metadata.bytes.size();) {
        const auto shape = validateShape(metadata.bytes.substr(cursor), image, true);
        require(!(shape.flags & LLAM_LLPM2_LINK_VERIFIED) &&
                (image.format != Format::Pe || shape.addressMode == LLAM_LLPM2_ADDRESS_PE_RVA),
                "object metadata has an invalid address mode or seal");
        auto normalized = relocateRecord(image, layout, metadata.bytes.substr(cursor, shape.size),
                                          shape, metadata, cursor, relocations);
        auto parsed = parseRecord(image, normalized, metadata.address + cursor);
        records.push_back({cursor, shape.size, std::move(parsed), {}});
        cursor += shape.size;
    }
    require(relocations.empty() && !records.empty(), "unexpected object relocation or empty LLPM contribution");
    return records;
}

static uint64_t precheckObjectEntry(const EntryView &view, const Instructions &code) {
    for (const auto &range : view.ranges) {
        for (uint64_t pc = range.begin; pc < range.end;) {
            const auto &inst = at(code, pc);
            require(inst.size <= range.end - pc, "object witness ends inside an instruction");
            pc += inst.size;
        }
    }
    BodyCalls bodyCalls;
    for (const auto &call : view.calls) {
        (void)checkCallInstruction(code, call);
        // The linker decides the callee and its noreturn contract. Validate
        // intra-body flow now and leave that terminal call proof to the seal.
        if (call.site >= view.entry.code_begin && call.site < view.entry.code_end)
            bodyCalls.try_emplace(call.site, true);
    }
    return verifyManagedBody(view, code, bodyCalls);
}

json::Object verifyObject(StringRef path, bool optional) {
    const Image image = readImage(path, true);
    if (optional && llvm::none_of(image.sections, [](const Region &s) {
            return s.name == ".llam.managed" || s.name == "__llam_managed" || s.name == ".llamm";
        })) return json::Object{{"records", 0}, {"requires_link_verification", true}};
    ObjectLayout layout(image);
    const auto records = readObjectRecords(image, layout);
    const auto entries = orderedEntries(records);
    const auto decoded = layout.decode();
    uint64_t safe = 0;
    for (const auto &entry : entries) safe += precheckObjectEntry(entry, decoded);
    return json::Object{{"format", image.formatName()}, {"architecture", image.arch},
            {"object_sha256", hexBytes(SHA256::hash(image.bytes().bytes()))}, {"requires_link_verification", true},
            {"records", int64_t(records.size())}, {"entries", int64_t(entries.size())},
            {"unresolved_symbols", int64_t(layout.unresolved())}, {"safe_instructions", int64_t(safe)}};
}

}
