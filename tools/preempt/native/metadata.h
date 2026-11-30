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

#ifndef LLAM_NATIVE_VERIFY_METADATA_H
#define LLAM_NATIVE_VERIFY_METADATA_H

#include "image.h"

namespace llam::verify {

struct Shape {
    uint64_t size, rangesOffset, callsOffset;
    uint32_t entries, ranges, calls, flags, addressMode;
};

enum class FieldKind { Instruction, End, Immutable, ManagedBinding, DirectTarget };
struct AddressField {
    uint64_t offset;
    FieldKind kind;
    bool optionalEnd = false;
};

struct ParsedRecord {
    void operator()(llam_llpm2_t *record) const;
};
using RecordData = std::unique_ptr<llam_llpm2_t, ParsedRecord>;

struct Record {
    uint64_t offset;
    uint64_t size;
    RecordData data;
    std::string normalized;
};

struct EntryView {
    const llam_llpm2_entry_t &entry;
    ArrayRef<llam_llpm2_range_t> ranges;
    ArrayRef<llam_llpm2_call_t> calls;
};

Shape validateShape(StringRef record, const Image &image, bool allowUnsealedAddresses);
std::vector<AddressField> addressFields(StringRef record, const Shape &shape);
RecordData parseRecord(const Image &image, StringRef record, uint64_t address);
std::vector<Record> readRecords(const Image &image, bool seal, uint64_t identity);
void sealRecords(const Image &image, ArrayRef<Record> records, uint64_t identity, std::string &file);
std::vector<EntryView> orderedEntries(ArrayRef<Record> records);
void verifyBindings(const Image &image, const EntryView &view);

}

#endif
