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

#include <algorithm>

namespace llam::verify {

using namespace llvm;

void ParsedRecord::operator()(llam_llpm2_t *record) const {
    llam_llpm2_destroy(record);
    delete record;
}

static bool validAddressMode(const Image &image, const Shape &shape, bool allowUnsealedAddresses) {
    if (shape.addressMode == 0) return true;
    if (!allowUnsealedAddresses || (shape.flags & LLAM_LLPM2_LINK_VERIFIED)) return false;
    if (shape.addressMode == LLAM_LLPM2_ADDRESS_PE_RVA) return image.format == Format::Pe;
    return shape.addressMode == LLAM_LLPM2_ADDRESS_MACH_CALLREF && image.format == Format::MachO &&
        image.arch == LLAM_PREEMPT_METADATA_ARCH_X86_64;
}

Shape validateShape(StringRef record, const Image &image, bool allowUnsealedAddresses) {
    (void)slice(record, 0, LLAM_LLPM2_HEADER_BYTES);
    require(read<uint32_t>(record, 0) == LLAM_PREEMPT_METADATA_MAGIC &&
            read<uint16_t>(record, 4) == LLAM_LLPM2_VERSION &&
            read<uint16_t>(record, 6) == LLAM_LLPM2_HEADER_BYTES &&
            read<uint16_t>(record, 28) == LLAM_LLPM2_ENTRY_BYTES &&
            read<uint16_t>(record, 30) == LLAM_LLPM2_RANGE_BYTES &&
            read<uint16_t>(record, 32) == LLAM_LLPM2_CALL_BYTES, "unknown LLPM v2 record layout");
    require(read<uint16_t>(record, 34) == image.arch && read<uint16_t>(record, 36) == image.abi &&
            read<uint16_t>(record, 38) == 1 && read<uint16_t>(record, 40) == 0 &&
            read<uint16_t>(record, 42) == 2 && read<uint16_t>(record, 44) == 2 &&
            read<uint16_t>(record, 46) == 1, "LLPM target or ABI mismatch");
    Shape s{};
    s.size = read<uint64_t>(record, 8);
    s.entries = read<uint32_t>(record, 16);
    s.ranges = read<uint32_t>(record, 20);
    s.calls = read<uint32_t>(record, 24);
    s.flags = read<uint32_t>(record, 48);
    s.addressMode = read<uint32_t>(record, 52);
    constexpr uint32_t compilerFlags = LLAM_LLPM2_MACHINE_VERIFIED | LLAM_LLPM2_IMMUTABLE_TEXT | LLAM_LLPM2_IMAGE_ANCHOR;
    require(read<uint64_t>(record, 72) == LLAM_LLPM2_PROFILE_LLVM23 &&
            (s.flags & compilerFlags) == compilerFlags && !(s.flags & ~63U) &&
            validAddressMode(image, s, allowUnsealedAddresses) &&
            (read<uint64_t>(record, 112) || read<uint64_t>(record, 120)), "unqualified LLPM compiler contract");
    require(s.entries > 0 && s.entries <= LLAM_LLPM2_MAX_ENTRIES && s.ranges <= LLAM_LLPM2_MAX_RANGES &&
            s.calls <= LLAM_LLPM2_MAX_CALLS && s.size <= LLAM_LLPM2_MAX_BYTES && s.size <= record.size(),
            "invalid LLPM record size");
    s.rangesOffset = LLAM_LLPM2_HEADER_BYTES + uint64_t(s.entries) * LLAM_LLPM2_ENTRY_BYTES;
    s.callsOffset = s.rangesOffset + uint64_t(s.ranges) * LLAM_LLPM2_RANGE_BYTES;
    require(read<uint64_t>(record, 80) == LLAM_LLPM2_HEADER_BYTES && read<uint64_t>(record, 88) == s.rangesOffset &&
            read<uint64_t>(record, 96) == s.callsOffset && s.size == s.callsOffset + uint64_t(s.calls) * LLAM_LLPM2_CALL_BYTES,
            "LLPM tables overlap or have inconsistent sizes");
    return s;
}

std::vector<AddressField> addressFields(StringRef record, const Shape &shape) {
    std::vector<AddressField> fields;
    for (uint64_t i = 0; i < shape.entries; ++i) {
        const uint64_t row = LLAM_LLPM2_HEADER_BYTES + i * LLAM_LLPM2_ENTRY_BYTES;
        fields.push_back({row, FieldKind::Instruction});
        if (read<uint32_t>(record, row + 32)) fields.push_back({row + 8, FieldKind::Instruction});
        fields.push_back({row + 16, FieldKind::Instruction});
        fields.push_back({row + 24, FieldKind::End});
        if (shape.flags & LLAM_LLPM2_GUARD_BINDINGS) fields.push_back({row + 80, FieldKind::Immutable});
        fields.push_back({row + 88, FieldKind::End, true});
    }
    for (uint64_t i = 0; i < shape.ranges; ++i) {
        const uint64_t row = shape.rangesOffset + i * LLAM_LLPM2_RANGE_BYTES;
        fields.push_back({row + 8, FieldKind::Instruction});
        fields.push_back({row + 16, FieldKind::End});
    }
    for (uint64_t i = 0; i < shape.calls; ++i) {
        const uint64_t row = shape.callsOffset + i * LLAM_LLPM2_CALL_BYTES;
        const uint16_t flags = read<uint16_t>(record, row + 6);
        fields.push_back({row + 8, FieldKind::Instruction});
        fields.push_back({row + 16, FieldKind::End});
        if ((flags & LLAM_LLPM2_CALL_RUNTIME_BODY) && read<uint16_t>(record, row + 4) == LLAM_LLPM2_EFFECT_MANAGED)
            fields.push_back({row + 24, FieldKind::ManagedBinding});
        else if (flags & (LLAM_LLPM2_CALL_GUARD_ENTER | LLAM_LLPM2_CALL_GUARD_LEAVE | LLAM_LLPM2_CALL_RUNTIME_BODY))
            fields.push_back({row + 24, FieldKind::Immutable});
        else if (!(flags & LLAM_LLPM2_CALL_INDIRECT))
            fields.push_back({row + 24, FieldKind::DirectTarget});
    }
    return fields;
}

static std::string convertPeAddresses(const Image &image, StringRef raw, const Shape &shape, uint64_t address) {
    std::string record = raw.str();
    for (const auto &field : addressFields(raw, shape)) {
        const auto rva = read<uint64_t>(raw, field.offset);
        if (field.optionalEnd && !rva) continue;
        require(rva <= UINT32_MAX, "noncanonical COFF RVA64");
        const auto target = address_add(image.base, rva);
        write(record, field.offset, target - address_add(address, field.offset));
    }
    write<uint32_t>(record, 52, 0);
    return record;
}

static std::string convertMachCallReferences(const Image &image, StringRef raw, const Shape &shape, uint64_t address) {
    std::string record = raw.str();
    bool found = false;
    for (const auto &field : addressFields(raw, shape)) {
        if (field.kind != FieldKind::DirectTarget) continue;
        const uint64_t origin = address_add(address, field.offset);
        const auto reference = displaced(origin, read<int64_t>(raw, field.offset));
        require(reference.has_value(), "Mach-O call reference address overflow");
        const auto &section = image.executable(*reference, 5);
        require(section.name == LLAM_LLPM2_MACH_CALLREF_SECTION, "Mach-O call reference is outside its section");
        const auto bytes = slice(image.bytes(), address_add(section.offset, *reference - section.address), 5);
        require(read<uint8_t>(bytes, 0) == 0xe8, "invalid Mach-O call reference opcode");
        const auto target = displaced(address_add(*reference, 5), read<int32_t>(bytes, 1));
        require(target.has_value(), "Mach-O call reference target overflow");
        (void)image.executable(*target, 1);
        write(record, field.offset, *target - origin);
        found = true;
    }
    require(found, "Mach-O record has no direct call reference");
    write<uint32_t>(record, 52, 0);
    return record;
}

RecordData parseRecord(const Image &image, StringRef record, uint64_t address) {
    llam_llpm2_requirements_t requirements{};
    requirements.architecture = image.arch;
    requirements.native_abi = image.abi;
    requirements.runtime_major = 2;
    requirements.runtime_minor = 2;
    requirements.toolchain_id = LLAM_LLPM2_PROFILE_LLVM23;
    requirements.available_isa = LLAM_LLPM2_ISA_BASE | LLAM_LLPM2_ISA_FP_SIMD;
    if (image.arch == LLAM_PREEMPT_METADATA_ARCH_AARCH64)
        requirements.available_isa |= LLAM_LLPM2_ISA_LSE | LLAM_LLPM2_ISA_RCPC;
    RecordData parsed(new llam_llpm2_t{});
    size_t consumed = 0;
    const auto result = llam_llpm2_parse(record.data(), record.size(), address, 0, 0, &requirements, parsed.get(), &consumed);
    require(result == LLAM_PREEMPT_METADATA_OK && consumed == record.size(), "invalid or unsupported LLPM wire contract");
    return parsed;
}

static void checkAnchors(const Image &image, ArrayRef<Record> records) {
    struct Span { uint64_t begin, end; };
    StringMap<Span> spans;
    for (const Record &record : records) {
        const auto name = AnchorPrefix.str() + hexBytes(record.data->header.anchor_id);
        auto [iterator, fresh] = spans.try_emplace(name, Span{record.offset, record.offset});
        (void)fresh;
        require(iterator->second.end == record.offset, "LLPM anchor contribution is not contiguous");
        iterator->second.end += record.size;
    }
    const Region &section = image.metadata();
    for (const auto &pair : spans) {
        const auto anchor = image.anchors.find(pair.first());
        const Span span = pair.second;
        require(anchor != image.anchors.end() && anchor->second.address == address_add(section.address, span.begin - section.offset),
                "anchor does not identify its LLPM metadata contribution");
        require(image.format != Format::Elf || anchor->second.size == span.end - span.begin,
                "ELF image anchor size does not cover its metadata contribution");
    }
}

std::vector<Record> readRecords(const Image &image, bool seal, uint64_t identity) {
    const Region &section = image.metadata();
    require(llvm::any_of(image.buildId, [](uint8_t byte) { return byte != 0; }), "missing loader build identity");
    const StringRef bytes = slice(image.bytes(), section.offset, section.size);
    std::vector<Record> records;
    for (uint64_t cursor = 0; cursor < bytes.size();) {
        const Shape shape = validateShape(bytes.substr(cursor), image, seal);
        const uint64_t address = address_add(section.address, cursor);
        const StringRef raw = bytes.substr(cursor, shape.size);
        std::string normalized;
        if (shape.addressMode == LLAM_LLPM2_ADDRESS_PE_RVA)
            normalized = convertPeAddresses(image, raw, shape, address);
        else if (shape.addressMode == LLAM_LLPM2_ADDRESS_MACH_CALLREF)
            normalized = convertMachCallReferences(image, raw, shape, address);
        auto data = parseRecord(image, normalized.empty() ? raw : StringRef(normalized), address);
        const auto &header = data->header;
        if (!seal) {
            require((header.required_flags & LLAM_LLPM2_LINK_VERIFIED) &&
                    ArrayRef<uint8_t>(header.build_id) == ArrayRef<uint8_t>(image.buildId) &&
                    header.executable_identity == identity, "linked code or build identity does not match its seal");
        }
        records.push_back({section.offset + cursor, shape.size, std::move(data), std::move(normalized)});
        cursor += shape.size;
    }
    require(!records.empty(), "no LLPM metadata records");
    checkAnchors(image, records);
    return records;
}

void sealRecords(const Image &image, ArrayRef<Record> records, uint64_t identity, std::string &file) {
    for (const Record &record : records) {
        const auto offset = record.offset;
        if (!record.normalized.empty()) file.replace(offset, record.size, record.normalized);
        write<uint32_t>(file, offset + 48, record.data->header.required_flags | LLAM_LLPM2_LINK_VERIFIED);
        std::copy(image.buildId.begin(), image.buildId.end(), file.begin() + offset + 56);
        write<uint64_t>(file, offset + 104, identity);
    }
}

std::vector<EntryView> orderedEntries(ArrayRef<Record> records) {
    std::vector<EntryView> entries;
    SmallVector<std::pair<uint64_t, uint64_t>, 64> spans;
    for (const auto &record : records) {
        const auto &data = *record.data;
        const ArrayRef<llam_llpm2_range_t> ranges(data.ranges, data.range_count);
        const ArrayRef<llam_llpm2_call_t> calls(data.calls, data.call_count);
        for (const auto &entry : ArrayRef<llam_llpm2_entry_t>(data.entries, data.entry_count)) {
            entries.push_back({entry, ranges.slice(entry.first_range, entry.range_count),
                               calls.slice(entry.first_call, entry.call_count)});
            spans.emplace_back(entry.code_begin, entry.code_end);
            if (entry.native_end) spans.emplace_back(entry.native_entry, entry.native_end);
        }
    }
    llvm::sort(spans);
    for (size_t i = 1; i < spans.size(); ++i)
        require(spans[i - 1].second <= spans[i].first, "cross-record managed code overlap or folding");
    return entries;
}

void verifyBindings(const Image &image, const EntryView &view) {
    const auto &e = view.entry;
    (void)image.executable(e.native_entry, 1);
    (void)image.executable(e.code_begin, e.code_end - e.code_begin);
    if (e.native_end) (void)image.executable(e.native_entry, e.native_end - e.native_entry);
    if (e.guard_bindings) image.checkImmutable(e.guard_bindings, 16);
    for (const auto &call : view.calls) {
        require(call.effect < LLAM_LLPM2_EFFECT_UNKNOWN, "unqualified call effect");
        if (call.flags & LLAM_LLPM2_CALL_RUNTIME_BODY) {
            image.checkImmutable(call.native_target, 8);
            if (e.flags & LLAM_LLPM2_ENTRY_MANAGED_IMPORT) image.checkManagedImport(call.native_target);
        }
        else if (!(call.flags & LLAM_LLPM2_CALL_INDIRECT)) (void)image.executable(call.native_target, 1);
    }
}

}
