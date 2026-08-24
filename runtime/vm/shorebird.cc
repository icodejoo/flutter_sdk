// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

// Their file lives at runtime/vm/shorebird.cc while its header is at
// runtime/vm/shorebird/shorebird.h -- an odd pairing, kept because their DWARF
// names both paths and matching them keeps the dSYM line differential usable.

#include "vm/shorebird/shorebird.h"

#include <cstring>
#include <utility>

namespace dart {

// The `.vmcode` header, established byte by byte against their own linker
// output in spikes/b_route_phase2_groundtruth/GROUND_TRUTH.md §1:
//
//   0x0000  uint32 LE  entry_count
//   0x0004  8 * count  { uint32 LE patch_offset, uint32 LE base_offset }
//           zero pad up to the snapshot alignment
//   0x4000  the patch ELF
//
// There is no magic and no version field; that was checked, and the WrongMagic
// / WrongVersion strings in the engine belong to the Dart snapshot header
// inside the ELF, not to this container.
static constexpr size_t kEntryCountSize = 4;
static constexpr size_t kEntrySize = 8;

// A table larger than this is taken as corruption rather than trusted into an
// allocation. Their linker emits ~1052 entries for a small program; four orders
// of magnitude of headroom is enough that a legitimate table never trips it,
// and it keeps a hostile count from turning into a multi-gigabyte reserve. The
// datastream lesson applies: a bound that is only an ASSERT is no bound at all
// in a product build, so this is a plain `if`.
static constexpr int64_t kMaxEntries = 1 << 24;

int32_t LinkOracle::int32_in(const uint8_t* buffer, size_t offset) {
  int32_t value;
  memcpy(&value, buffer + offset, sizeof(value));
  return value;
}

int32_t LinkOracle::int32_at(size_t offset) const {
  return int32_in(backing_.get(), offset);
}

size_t LinkOracle::ReadHeaderSize(const uint8_t* buffer, size_t size) {
  if (buffer == nullptr) return 0;
  if (size < kEntryCountSize) return 0;

  const int32_t count = int32_in(buffer, 0);
  if (count < 0 || count > kMaxEntries) return 0;

  const size_t header_size =
      kEntryCountSize + static_cast<size_t>(count) * kEntrySize;
  // The declared table has to fit in what we were actually handed.
  if (header_size > size) return 0;
  return header_size;
}

LinkOracle::LinkOracle(std::unique_ptr<uint8_t[]> backing, size_t header_size)
    : backing_(std::move(backing)), header_size_(header_size) {
  BuildCaches();
}

std::unique_ptr<LinkOracle> LinkOracle::fromBuffer(const uint8_t* buffer,
                                                   size_t size) {
  const size_t header_size = ReadHeaderSize(buffer, size);
  if (header_size == 0) return nullptr;

  // Only the header is retained. The ELF that follows it is mapped separately
  // by the loader, so copying it here would double the patch's memory cost.
  std::unique_ptr<uint8_t[]> backing(new uint8_t[header_size]);
  memcpy(backing.get(), buffer, header_size);
  return std::unique_ptr<LinkOracle>(
      new LinkOracle(std::move(backing), header_size));
}

intptr_t LinkOracle::entry_count() const {
  if (header_size_ < kEntryCountSize) return 0;
  return static_cast<intptr_t>((header_size_ - kEntryCountSize) / kEntrySize);
}

void LinkOracle::BuildCaches() {
  const intptr_t count = entry_count();
  for (intptr_t i = 0; i < count; i++) {
    const size_t entry = kEntryCountSize + static_cast<size_t>(i) * kEntrySize;
    const int32_t patch_offset = int32_at(entry);
    const int32_t base_offset = int32_at(entry + 4);
    // Both columns are unique across a well-formed table -- verified on their
    // output, 1052/1052 -- so a repeat means a malformed file. Keep the first
    // pairing rather than letting a later row silently redirect a function.
    patch_to_cpu_offset_.emplace(patch_offset, base_offset);
    cpu_to_patch_offset_.emplace(base_offset, patch_offset);
  }
}

bool LinkOracle::HasPatch() const {
  return backing_ != nullptr && entry_count() > 0;
}

LinkOracle::RunTargetOffset LinkOracle::RunTargetFromPatchOffset(
    int64_t patch_offset) const {
  const auto it = patch_to_cpu_offset_.find(static_cast<int>(patch_offset));
  if (it != patch_to_cpu_offset_.end()) {
    return RunTargetOffset{static_cast<int64_t>(it->second), RunTarget::cpu};
  }
  return RunTargetOffset{patch_offset, RunTarget::sim};
}

LinkOracle::RunTargetOffset LinkOracle::RunTargetFromBaseOffset(
    int64_t base_offset) const {
  const auto it = cpu_to_patch_offset_.find(static_cast<int>(base_offset));
  if (it != cpu_to_patch_offset_.end()) {
    return RunTargetOffset{static_cast<int64_t>(it->second), RunTarget::sim};
  }
  return RunTargetOffset{base_offset, RunTarget::cpu};
}

// The singleton. Their `shared()` returns a bare pointer, so ownership stays
// here for the life of the process.
static std::unique_ptr<LinkOracle>* shared_oracle() {
  static std::unique_ptr<LinkOracle> instance;
  return &instance;
}

LinkOracle* LinkOracle::shared() {
  return shared_oracle()->get();
}

void LinkOracle::Install(std::unique_ptr<LinkOracle> oracle) {
  *shared_oracle() = std::move(oracle);
}

}  // namespace dart
