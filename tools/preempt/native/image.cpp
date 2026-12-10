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

#include "image.h"

#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/COFF.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/FileSystem.h"

#include <algorithm>
#include <limits>
#include <optional>

namespace llam::verify {

using namespace llvm;
using namespace llvm::object;

uint64_t address_add(uint64_t address, uint64_t offset) {
    require(offset <= UINT64_MAX - address, "image address overflow");
    return address + offset;
}

bool Region::contains(uint64_t start, uint64_t extent) const {
    return start >= address && extent <= size && start - address <= size - extent;
}

template <class Pred>
static const Region &uniqueRegion(const std::vector<Region> &regions, Pred predicate, StringRef diagnostic) {
    const Region *found = nullptr;
    for (const Region &region : regions) {
        if (!predicate(region)) continue;
        require(found == nullptr, diagnostic);
        found = &region;
    }
    require(found != nullptr, diagnostic);
    return *found;
}

const Region &Image::metadata() const {
    const auto &section = uniqueRegion(sections, [](const Region &s) {
        return s.name == ".llam.managed" || s.name == "__llam_managed" || s.name == ".llamm";
    }, "missing or duplicate LLPM v2 section");
    require(!section.executable && !section.writable && section.size <= LLAM_LLPM2_MAX_IMAGE_BYTES &&
            section.size == section.fileSize, "metadata section permissions or size are unqualified");
    return section;
}

const Region &Image::executable(uint64_t address, uint64_t size) const {
    return uniqueRegion(sections, [=](const Region &s) {
        return s.executable && !s.writable && s.contains(address, size) &&
               size <= s.fileSize && address - s.address <= s.fileSize - size;
    }, "PC extent is not uniquely executable");
}

void Image::checkImmutable(uint64_t address, uint64_t size) const {
    (void)uniqueRegion(sections, [=](const Region &s) {
        return !s.executable && (!s.writable || s.relro) && s.contains(address, size) &&
               size <= s.fileSize && address - s.address <= s.fileSize - size;
    }, "guard bindings are not in uniquely immutable image data");
}

void Image::checkManagedImport(uint64_t address) const {
    if (format != Format::Pe) return;
    const auto *iat = cast<COFFObjectFile>(*object).getDataDirectory(COFF::IAT);
    require(iat && iat->RelativeVirtualAddress && iat->Size >= 8, "managed PE import requires an eager import table");
    const uint64_t first = address_add(base, iat->RelativeVirtualAddress);
    require(address >= first && (address - first) % 8 == 0 && address - first <= uint64_t(iat->Size) - 8,
            "managed PE binding is outside the eager import table");
}

uint64_t fnvBytes(uint64_t hash, StringRef bytes) {
    for (uint8_t byte : bytes.bytes()) hash = (hash ^ byte) * UINT64_C(1099511628211);
    return hash;
}

uint64_t Image::identity() const {
    std::vector<Region> regions = executableSegments.empty() ? sections : executableSegments;
    llvm::sort(regions, [](const Region &a, const Region &b) { return a.address < b.address; });
    uint64_t hash = UINT64_C(14695981039346656037), end = base;
    bool found = false;
    for (const Region &section : regions) {
        if (!section.executable || !section.size) continue;
        require(section.address >= end && !section.writable &&
                section.size == section.fileSize && section.size <= LLAM_LLPM2_MAX_BYTES * 32ULL,
                "overlapping, writable or zero-fill executable mapping");
        end = address_add(section.address, section.size);
        char span[16];
        support::endian::write64le(span, section.address - base);
        support::endian::write64le(span + 8, section.size);
        hash = fnvBytes(hash, StringRef(span, sizeof(span)));
        hash = fnvBytes(hash, slice(bytes(), section.offset, section.size));
        found = true;
    }
    require(found, "no executable sections");
    return hash;
}

StringRef Image::formatName() const {
    switch (format) {
    case Format::Elf: return "elf";
    case Format::MachO: return "macho";
    case Format::Pe: return "pe";
    }
    llvm_unreachable("unrecognized object format");
}

bool isAnchor(StringRef name) {
    return name.consume_front(AnchorPrefix) && name.size() == 32 &&
        llvm::all_of(name, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::string hexBytes(ArrayRef<uint8_t> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (uint8_t byte : bytes) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 15U]);
    }
    return result;
}

static void readMachAnchors(Image &image, const MachOObjectFile &macho) {
    for (const SymbolRef &symbol : macho.symbols()) {
        StringRef name = checked(symbol.getName());
        if (!name.consume_front("_") || !isAnchor(name)) continue;
        uint32_t flags = checked(symbol.getFlags());
        if (!(flags & SymbolRef::SF_Global) || (flags & SymbolRef::SF_Undefined)) continue;
        require(image.anchors.try_emplace(name, Anchor{checked(symbol.getAddress())}).second,
                "duplicate Mach-O image anchor");
    }
}

static bool contains(uint64_t base, uint64_t length, uint64_t start, uint64_t size) {
    return start >= base && size <= length && start - base <= length - size;
}

static void readMachSegment(Image &image, const MachOObjectFile &macho,
                            const MachOObjectFile::LoadCommandInfo &command, bool relocatable) {
    const auto segment = macho.getSegment64LoadCommand(command);
    require(command.C.cmdsize >= 72 && segment.nsects <= MaxSections - image.sections.size() &&
            segment.nsects <= (command.C.cmdsize - 72) / 80 && segment.filesize <= segment.vmsize,
            "invalid Mach-O segment extent");
    (void)slice(image.bytes(), segment.fileoff, segment.filesize);
    if (segment.initprot && segment.vmsize) image.base = std::min(image.base, segment.vmaddr);
    require(relocatable || (segment.initprot & 6) != 6, "writable executable Mach-O segment");
    for (uint32_t i = 0; i < segment.nsects; ++i) {
        const auto section = macho.getSection64(command, i);
        const unsigned type = section.flags & MachO::SECTION_TYPE;
        const bool zero = type == MachO::S_ZEROFILL || type == MachO::S_GB_ZEROFILL ||
                          type == MachO::S_THREAD_LOCAL_ZEROFILL;
        const bool code = (section.flags & (MachO::S_ATTR_PURE_INSTRUCTIONS | MachO::S_ATTR_SOME_INSTRUCTIONS));
        if (!relocatable && section.size) {
            require(contains(segment.vmaddr, segment.vmsize, section.addr, section.size) &&
                    (segment.initprot & 1) && (!code || (segment.initprot & 4)),
                    "Mach-O section is outside its loader segment or has different permissions");
            require(zero || (contains(segment.vmaddr, segment.filesize, section.addr, section.size) &&
                    section.offset == address_add(segment.fileoff, section.addr - segment.vmaddr)),
                    "Mach-O section bytes differ from their loader mapping");
        }
        // The section name belongs to MemoryBuffer, not the copied descriptor.
        const auto *row = command.Ptr + 72 + static_cast<size_t>(i) * 80;
        StringRef name = StringRef(row, 16).split('\0').first;
        bool relro = StringRef(segment.segname, 16).split('\0').first == "__DATA_CONST" && (segment.flags & 0x10);
        image.sections.push_back({name, section.addr, section.offset, section.size, zero ? 0 : section.size,
                                  code, !relocatable && (segment.initprot & 2), relro});
    }
}

static void readMach(Image &image, const MachOObjectFile &macho, bool relocatable) {
    require(macho.is64Bit() && macho.isLittleEndian(), "requires little-endian 64-bit Mach-O");
    auto header = macho.getHeader64();
    require((relocatable ? header.filetype == MachO::MH_OBJECT :
             (header.filetype == MachO::MH_EXECUTE || header.filetype == MachO::MH_DYLIB)) &&
            header.ncmds <= MaxSections, "unsupported Mach-O format");
    image.format = Format::MachO;
    image.abi = LLAM_LLPM2_ABI_DARWIN;
    image.base = UINT64_MAX;
    bool uuid = false;
    for (const auto &command : macho.load_commands()) {
        if (command.C.cmd == MachO::LC_SEGMENT_64) readMachSegment(image, macho, command, relocatable);
        if (command.C.cmd == MachO::LC_UUID) {
            require(command.C.cmdsize == 24 && !uuid, "invalid or duplicate Mach-O UUID");
            const auto value = macho.getUuidCommand(command);
            std::copy_n(value.uuid, 16, image.buildId.begin());
            uuid = true;
        }
    }
    if (image.base == UINT64_MAX) image.base = 0;
    readMachAnchors(image, macho);
}

using Elf = ELFFile<ELF64LE>;
using ElfSection = ELF64LE::Shdr;

struct ElfMappings {
    std::vector<Region> loads, tls, relro;
    std::optional<Region> dynamic;
};

static ElfMappings readElfMappings(Image &image, const Elf &elf) {
    ElfMappings mappings;
    auto headers = checked(elf.program_headers());
    require(headers.size() <= MaxSections, "ELF segment table exceeds budget");
    image.base = UINT64_MAX;
    for (const auto &p : headers) {
        if (p.p_type == ELF::PT_GNU_RELRO) {
            mappings.relro.push_back({{}, p.p_vaddr, 0, p.p_memsz, 0, false, false});
            continue;
        }
        if (p.p_type != ELF::PT_LOAD && p.p_type != ELF::PT_TLS && p.p_type != ELF::PT_DYNAMIC) continue;
        require(p.p_filesz <= p.p_memsz, "invalid ELF loader mapping");
        (void)address_add(p.p_vaddr, p.p_memsz);
        (void)slice(image.bytes(), p.p_offset, p.p_filesz);
        const bool exec = p.p_flags & ELF::PF_X, writable = p.p_flags & ELF::PF_W;
        Region region{{}, p.p_vaddr, p.p_offset, p.p_memsz, p.p_filesz, exec, writable,
                      bool(p.p_flags & ELF::PF_R)};
        if (p.p_type == ELF::PT_DYNAMIC) {
            require(!mappings.dynamic && p.p_filesz && p.p_filesz == p.p_memsz && !exec,
                    "invalid ELF dynamic loader mapping");
            mappings.dynamic = region;
        } else if (p.p_type == ELF::PT_TLS) {
            mappings.tls.push_back(region);
        } else if (p.p_memsz) {
            require(!exec || (!writable && region.relro && p.p_filesz == p.p_memsz),
                    "invalid executable ELF segment permissions or extent");
            mappings.loads.push_back(region);
            if (exec) image.executableSegments.push_back(region);
            image.base = std::min<uint64_t>(image.base, p.p_vaddr);
        }
    }
    if (mappings.dynamic) {
        const auto &dynamic = *mappings.dynamic;
        (void)uniqueRegion(mappings.loads, [&](const Region &load) {
            return !load.executable && load.contains(dynamic.address, dynamic.size) &&
                   dynamic.size <= load.fileSize && dynamic.address - load.address <= load.fileSize - dynamic.size &&
                   dynamic.offset == address_add(load.offset, dynamic.address - load.address);
        }, "ELF dynamic table differs from its loader mapping");
    }
    if (image.base == UINT64_MAX) image.base = 0;
    return mappings;
}

static void readElfSymbols(Image &image, const Elf &elf, const ElfSection &table) {
    auto symbols = checked(elf.symbols(&table));
    require(symbols.size() <= 262144, "ELF dynamic symbol table budget exceeded");
    StringRef strings = checked(elf.getStringTableForSymtab(table));
    for (const auto &symbol : symbols) {
        if (symbol.st_shndx == ELF::SHN_UNDEF) continue;
        StringRef name = checked(symbol.getName(strings));
        if (!name.starts_with(AnchorPrefix)) continue;
        require(isAnchor(name) && symbol.getType() == ELF::STT_OBJECT &&
                (symbol.getBinding() == ELF::STB_GLOBAL || symbol.getBinding() == ELF::STB_WEAK) &&
                (symbol.getVisibility() == ELF::STV_DEFAULT || symbol.getVisibility() == ELF::STV_PROTECTED) &&
                symbol.st_size && symbol.st_size <= LLAM_LLPM2_MAX_BYTES, "invalid ELF image anchor symbol");
        require(image.anchors.try_emplace(name, Anchor{symbol.st_value, symbol.st_size}).second,
                "duplicate ELF image anchor export");
    }
}

static bool inRelro(const ElfMappings &mappings, const Region &section) {
    return llvm::any_of(mappings.relro, [&](const Region &segment) { return segment.contains(section.address, section.size); });
}

static void readElfSection(Image &image, StringRef name, const ElfSection &s,
                           const ElfMappings &mappings, bool relocatable) {
    if (!(s.sh_flags & ELF::SHF_ALLOC) || !s.sh_size) return;
    require(!(s.sh_flags & ELF::SHF_COMPRESSED), "compressed allocated ELF section");
    bool exec = s.sh_flags & ELF::SHF_EXECINSTR, writable = s.sh_flags & ELF::SHF_WRITE;
    const bool zero = s.sh_type == ELF::SHT_NOBITS;
    if (zero && (s.sh_flags & ELF::SHF_TLS)) {
        require(!exec, "executable ELF TLS template");
        if (!relocatable) (void)uniqueRegion(mappings.tls, [&](const Region &segment) {
            return segment.contains(s.sh_addr, s.sh_size) && s.sh_addr - segment.address >= segment.fileSize;
        }, "ELF TLS zero-fill has no unique template");
        return;
    }
    Region section{name, s.sh_addr, s.sh_offset, s.sh_size, zero ? 0UL : uint64_t(s.sh_size), exec, writable};
    section.relro = inRelro(mappings, section);
    if (!relocatable) {
        const auto &mapping = uniqueRegion(mappings.loads, [&](const Region &m) {
            return m.contains(section.address, section.size);
        }, "ELF allocated section has no unique loader mapping");
        require(mapping.relro && exec == mapping.executable && (!writable || mapping.writable) &&
                (writable || !mapping.writable || section.relro), "ELF section/segment permissions disagree");
        require(zero || (section.size <= mapping.fileSize &&
                section.address - mapping.address <= mapping.fileSize - section.size &&
                section.offset == address_add(mapping.offset, section.address - mapping.address)),
                "ELF section bytes differ from their loader mapping");
    }
    image.sections.push_back(section);
}

static void readElfIdentity(Image &image, StringRef note) {
    const uint64_t nameSize = read<uint32_t>(note, 0), descSize = read<uint32_t>(note, 4);
    require(read<uint32_t>(note, 8) == 3 && slice(note, 12, nameSize) == StringRef("GNU\0", 4) &&
            descSize >= 16, "invalid ELF build identity");
    auto identity = slice(note, 12 + ((nameSize + 3) & ~UINT64_C(3)), descSize);
    std::copy_n(identity.bytes_begin(), 16, image.buildId.begin());
}

static void checkElfDynamic(StringRef data) {
    require(data.size() % 16 == 0, "malformed ELF dynamic table");
    for (size_t i = 0; i < data.size(); i += 16) {
        const uint64_t tag = read<uint64_t>(data, i);
        if (tag == ELF::DT_NULL) return;
        require(tag != ELF::DT_TEXTREL && !(tag == ELF::DT_FLAGS && (read<uint64_t>(data, i + 8) & ELF::DF_TEXTREL)),
                "ELF text relocation");
    }
    throw std::runtime_error("unterminated ELF dynamic table");
}

static void readElf(Image &image, const ELF64LEObjectFile &object, bool relocatable) {
    const Elf &elf = object.getELFFile();
    const auto type = elf.getHeader().e_type;
    require(relocatable ? type == ELF::ET_REL : (type == ELF::ET_EXEC || type == ELF::ET_DYN), "unsupported ELF type");
    image.format = Format::Elf;
    image.abi = LLAM_LLPM2_ABI_SYSV;
    const ElfMappings mappings = readElfMappings(image, elf);
    const auto sections = checked(elf.sections());
    require(!sections.empty() && sections.size() <= MaxSections, "ELF section table budget exceeded");
    const StringRef names = checked(elf.getSectionStringTable(sections));
    for (const auto &section : sections) {
        StringRef name = checked(elf.getSectionName(section, names));
        readElfSection(image, name, section, mappings, relocatable);
        if (section.sh_type == ELF::SHT_NOTE && name == ".note.gnu.build-id")
            readElfIdentity(image, slice(image.bytes(), section.sh_offset, section.sh_size));
        if (section.sh_type == ELF::SHT_DYNAMIC)
            require(mappings.dynamic && section.sh_addr == mappings.dynamic->address &&
                    section.sh_offset == mappings.dynamic->offset && section.sh_size == mappings.dynamic->size,
                    "ELF dynamic section disagrees with the loader segment");
        if (!relocatable && section.sh_type == ELF::SHT_DYNSYM) readElfSymbols(image, elf, section);
    }
    if (relocatable) return;
    if (mappings.dynamic) checkElfDynamic(slice(image.bytes(), mappings.dynamic->offset, mappings.dynamic->size));
    const auto &metadata = image.metadata();
    require(!llvm::any_of(image.executableSegments, [&](const Region &segment) {
        return segment.contains(metadata.address);
    }), "ELF metadata must be in a nonexecutable segment");
}

static uint64_t fromRva(const Image &image, uint64_t rva, uint64_t size) {
    const uint64_t address = address_add(image.base, rva);
    const auto &section = uniqueRegion(image.sections, [=](const Region &s) {
        return s.contains(address, size) && size <= s.fileSize && address - s.address <= s.fileSize - size;
    }, "PE RVA has no unique file mapping");
    return address_add(section.offset, address - section.address);
}

static void readPeRelocations(const Image &image, StringRef blocks) {
    for (uint64_t cursor = 0; cursor < blocks.size();) {
        const uint64_t page = read<uint32_t>(blocks, cursor);
        const uint64_t length = read<uint32_t>(blocks, cursor + 4);
        require(length >= 8 && length % 2 == 0 && length <= blocks.size() - cursor, "invalid PE relocation block");
        for (uint64_t i = cursor + 8; i < cursor + length; i += 2) {
            const auto item = read<uint16_t>(blocks, i);
            if (!(item >> 12)) continue;
            const uint64_t target = address_add(image.base, page + (item & 4095));
            require(!llvm::any_of(image.sections, [&](const Region &s) { return s.executable && s.contains(target); }),
                    "PE executable relocation");
        }
        cursor += length;
    }
}

static void readPeIdentity(Image &image, StringRef directory) {
    require(directory.size() % 28 == 0 && directory.size() <= 28 * MaxSections, "invalid PE debug directory");
    bool found = false;
    for (uint64_t row = 0; row < directory.size(); row += 28) {
        if (read<uint32_t>(directory, row + 12) != 2 || read<uint32_t>(directory, row + 16) < 24) continue;
        const auto offset = read<uint32_t>(directory, row + 24);
        if (slice(image.bytes(), offset, 4) != "RSDS") continue;
        require(!found, "duplicate PE CodeView identity");
        const auto id = slice(image.bytes(), uint64_t(offset) + 4, 16);
        std::copy_n(id.bytes_begin(), 16, image.buildId.begin());
        found = true;
    }
}

static void readPeExports(Image &image, uint64_t rva, uint64_t size) {
    const auto bytes = image.bytes();
    const uint64_t offset = fromRva(image, rva, 40);
    const uint64_t functions = read<uint32_t>(bytes, offset + 20), names = read<uint32_t>(bytes, offset + 24);
    const uint64_t functionRva = read<uint32_t>(bytes, offset + 28), namesRva = read<uint32_t>(bytes, offset + 32);
    const uint64_t ordinalRva = read<uint32_t>(bytes, offset + 36);
    require(names <= functions && functions <= 65536, "PE export budget exceeded");
    for (uint64_t i = 0; i < names; ++i) {
        const auto nameRva = read<uint32_t>(bytes, fromRva(image, namesRva + i * 4, 4));
        const auto nameOffset = fromRva(image, nameRva, 1);
        if (!bytes.substr(nameOffset).starts_with(AnchorPrefix)) continue;
        StringRef name = slice(bytes, fromRva(image, nameRva, AnchorPrefix.size() + 33), AnchorPrefix.size() + 33);
        require(name.consume_back(StringRef("\0", 1)) && isAnchor(name), "malformed PE image anchor export");
        const auto ordinal = read<uint16_t>(bytes, fromRva(image, ordinalRva + i * 2, 2));
        require(ordinal < functions, "invalid PE export ordinal");
        const uint64_t address = read<uint32_t>(bytes, fromRva(image, functionRva + uint64_t(ordinal) * 4, 4));
        require(!contains(rva, size, address, 1) &&
                image.anchors.try_emplace(name, Anchor{address_add(image.base, address)}).second,
                "forwarded or duplicate PE image anchor");
    }
}

static void readPe(Image &image, const COFFObjectFile &object, bool relocatable) {
    image.format = Format::Pe;
    image.abi = LLAM_LLPM2_ABI_WIN64;
    require(image.arch == LLAM_PREEMPT_METADATA_ARCH_X86_64, "requires PE/COFF x86-64");
    const auto *header = object.getPE32PlusHeader();
    require(relocatable || header, "requires PE32+ executable");
    image.base = header ? uint64_t(header->ImageBase) : 0;
    for (const auto &section : object.sections()) {
        const auto &raw = *object.getCOFFSection(section);
        uint64_t actual = raw.VirtualSize ? uint64_t(raw.VirtualSize) : uint64_t(raw.SizeOfRawData);
        require(image.sections.size() < MaxSections, "PE section budget exceeded");
        const bool executable = raw.Characteristics & COFF::IMAGE_SCN_MEM_EXECUTE;
        const bool writable = raw.Characteristics & COFF::IMAGE_SCN_MEM_WRITE;
        image.sections.push_back({checked(section.getName()), address_add(image.base, raw.VirtualAddress),
                                  raw.PointerToRawData, actual, std::min<uint64_t>(raw.SizeOfRawData, actual),
                                  executable, writable});
    }
    if (!header) return;
    require(header->NumberOfRvaAndSize <= 16, "invalid PE data directories");
    if (const auto *dir = object.getDataDirectory(COFF::EXPORT_TABLE); dir && dir->Size)
        readPeExports(image, dir->RelativeVirtualAddress, dir->Size);
    if (const auto *dir = object.getDataDirectory(COFF::BASE_RELOCATION_TABLE); dir && dir->Size)
        readPeRelocations(image, slice(image.bytes(), fromRva(image, dir->RelativeVirtualAddress, dir->Size), dir->Size));
    if (const auto *dir = object.getDataDirectory(COFF::DEBUG_DIRECTORY); dir && dir->Size)
        readPeIdentity(image, slice(image.bytes(), fromRva(image, dir->RelativeVirtualAddress, dir->Size), dir->Size));
}

Image readImage(StringRef path, bool relocatable) {
    Image image{};
    uint64_t size = 0;
    auto ec = sys::fs::file_size(path, size);
    require(!ec && size <= UINT64_C(1024) * 1024 * 1024, "file unavailable or exceeds verifier budget");
    auto storage = MemoryBuffer::getFile(path, false, false, true);
    if (!storage) throw std::runtime_error(storage.getError().message());
    image.storage = std::move(*storage);
    require(image.bytes().size() == size, "image size changed during read");
    image.object = checked(ObjectFile::createObjectFile(image.storage->getMemBufferRef()));
    require(relocatable == image.object->isRelocatableObject(), relocatable ?
            "object pre-verification requires a relocatable object" : "final verification requires a linked image");
    const auto arch = image.object->getArch();
    require(arch == Triple::aarch64 || arch == Triple::x86_64, "unsupported image architecture");
    image.arch = arch == Triple::aarch64 ? LLAM_PREEMPT_METADATA_ARCH_AARCH64 : LLAM_PREEMPT_METADATA_ARCH_X86_64;
    if (auto *elf = dyn_cast<ELF64LEObjectFile>(image.object.get())) readElf(image, *elf, relocatable);
    else if (auto *macho = dyn_cast<MachOObjectFile>(image.object.get())) readMach(image, *macho, relocatable);
    else if (auto *coff = dyn_cast<COFFObjectFile>(image.object.get())) readPe(image, *coff, relocatable);
    else throw std::runtime_error("unsupported object format");
    return image;
}

}
