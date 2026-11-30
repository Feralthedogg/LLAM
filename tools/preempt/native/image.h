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

#ifndef LLAM_NATIVE_VERIFY_IMAGE_H
#define LLAM_NATIVE_VERIFY_IMAGE_H

#include "../metadata_v2.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MemoryBuffer.h"

#include <array>
#include <stdexcept>
#include <vector>

namespace llam::verify {

using llvm::ArrayRef;
using llvm::StringRef;

inline constexpr size_t MaxSections = 4096;
inline constexpr StringRef AnchorPrefix = "__llam_managed_anchor_";

inline void require(bool valid, const llvm::Twine &message) {
    if (!valid) throw std::runtime_error(message.str());
}

template <class T> T checked(llvm::Expected<T> result) {
    if (!result) throw std::runtime_error(llvm::toString(result.takeError()));
    return std::move(*result);
}

inline void checked(llvm::Error result) {
    if (result) throw std::runtime_error(llvm::toString(std::move(result)));
}

inline StringRef slice(StringRef bytes, uint64_t offset, uint64_t size) {
    require(offset <= bytes.size() && size <= bytes.size() - offset, "truncated image");
    return bytes.substr(static_cast<size_t>(offset), static_cast<size_t>(size));
}

template <class T> T read(StringRef bytes, uint64_t offset) {
    return llvm::support::endian::read<T, llvm::endianness::little>(
        slice(bytes, offset, sizeof(T)).data());
}

template <class T> void write(std::string &bytes, uint64_t offset, T value) {
    (void)slice(bytes, offset, sizeof(T));
    llvm::support::endian::write<T, llvm::endianness::little>(bytes.data() + offset, value);
}

uint64_t address_add(uint64_t address, uint64_t offset);

enum class Format { Elf, MachO, Pe };

struct Region {
    StringRef name;
    uint64_t address, offset, size, fileSize;
    bool executable, writable, relro = false;
    bool contains(uint64_t start, uint64_t extent = 1) const;
};

struct Anchor {
    uint64_t address;
    uint64_t size = 0;
};

struct Image {
    // Keep the object and its borrowed StringRefs backed by the same bytes.
    std::unique_ptr<llvm::MemoryBuffer> storage;
    std::unique_ptr<llvm::object::ObjectFile> object;
    Format format;
    uint16_t arch = 0;
    uint16_t abi = 0;
    uint64_t base = 0;
    std::array<uint8_t, 16> buildId{};
    std::vector<Region> sections;
    std::vector<Region> executableSegments;
    llvm::StringMap<Anchor> anchors;

    StringRef bytes() const { return storage->getBuffer(); }
    const Region &metadata() const;
    const Region &executable(uint64_t address, uint64_t size) const;
    void checkImmutable(uint64_t address, uint64_t size) const;
    void checkManagedImport(uint64_t address) const;
    uint64_t identity() const;
    StringRef formatName() const;
};

Image readImage(StringRef path, bool relocatable);
bool isAnchor(StringRef name);
std::string hexBytes(ArrayRef<uint8_t> bytes);
uint64_t fnvBytes(uint64_t hash, StringRef bytes);

}

#endif
