// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

// Their file lives at runtime/vm/shorebird.cc while its header is at
// runtime/vm/shorebird/shorebird.h -- an odd pairing, kept because their DWARF
// names both paths and matching them keeps the dSYM line differential usable.

#include "vm/shorebird/shorebird.h"

#include "include/dart_api.h"
#include "vm/image_snapshot.h"
#include "vm/isolate.h"
#include "vm/shorebird/wrapper.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace dart {

// 3.12 的偏移表与 3.14 的 SBLT 共用相同的页对齐。
static constexpr size_t kEntryCountSize = 4;
static constexpr size_t kEntrySize = 8;

// A table larger than this is taken as corruption rather than trusted into an
// allocation. Their linker emits ~1052 entries for a small program; four orders
// of magnitude of headroom is enough that a legitimate table never trips it,
// and it keeps a hostile count from turning into a multi-gigabyte reserve. The
// datastream lesson applies: a bound that is only an ASSERT is no bound at all
// in a product build, so this is a plain `if`.
static constexpr int64_t kMaxEntries = 1 << 24;

// The pad the header comment above describes. It is not cosmetic: the value
// ReadHeaderSize returns is handed straight to the loader as the ELF's file
// offset, and Dart_LoadELF rejects an offset that is not page-aligned with
// "File offset must be page-aligned." (measured on device 2026-08-14, recorded
// in tools/linker.py). 16384 rather than 4096 because that is the iOS arm64
// page size, and the writer rounds to it.
static constexpr size_t kSnapshotAlignment = 16384;

int32_t LinkOracle::int32_in(const uint8_t* buffer, size_t offset) {
  int32_t value;
  memcpy(&value, buffer + offset, sizeof(value));
  return value;
}

int32_t LinkOracle::int32_at(size_t offset) const {
  return int32_in(backing_.get(), offset);
}

// 读取至多五个字节的有符号或无符号 LEB128，拒绝截断和溢出。
static bool ReadLinkValue(const uint8_t*& cursor,
                          const uint8_t* end,
                          bool is_signed,
                          int64_t* result) {
  int64_t value = 0;
  for (int shift = 0; shift < 32 && cursor < end; shift += 7) {
    const uint8_t byte = *cursor++;
    value |= static_cast<int64_t>(byte & 0x7f) << shift;
    if ((byte & 0x80) != 0) continue;
    if (is_signed && (byte & 0x40) != 0) {
      value -= int64_t{1} << (shift + 7);
    }
    *result = value;
    return is_signed ? value >= INT32_MIN && value <= INT32_MAX
                     : value <= UINT32_MAX;
  }
  return false;
}

bool LinkOracle::DecodeRuns(const uint8_t* buffer,
                            size_t size,
                            std::vector<Run>* runs) {
  constexpr size_t kFixedSize = 12;
  if (size < kFixedSize) return false;
  const size_t length = int32_in(buffer, 4);
  const int32_t count = int32_in(buffer, 8);
  if (length < kFixedSize || length > size || count < 0 ||
      count > kMaxEntries ||
      static_cast<size_t>(count) > (length - kFixedSize) / 3) {
    return false;
  }
  const uint8_t* patch = buffer + kFixedSize;
  const uint8_t* end = buffer + length;
  // 三列依次为 patch 间隔、base 间隔和段长减一。先定位列边界，
  // 再同步解码，避免偏移查询为不可信的段数分配内存。
  const uint8_t* cursor = patch;
  int64_t value;
  for (int32_t i = 0; i < count; ++i) {
    if (!ReadLinkValue(cursor, end, false, &value)) return false;
  }
  const uint8_t* base = cursor;
  for (int32_t i = 0; i < count; ++i) {
    if (!ReadLinkValue(cursor, end, true, &value)) return false;
  }
  int64_t patch_end = 0;
  int64_t base_end = 0;
  for (int32_t i = 0; i < count; ++i) {
    int64_t patch_gap, base_gap, last;
    if (!ReadLinkValue(patch, end, false, &patch_gap) ||
        !ReadLinkValue(base, end, true, &base_gap) ||
        !ReadLinkValue(cursor, end, false, &last))
      return false;
    const int64_t patch_start = patch_end + patch_gap;
    const int64_t base_start = base_end + base_gap;
    patch_end = patch_start + last + 1;
    base_end = base_start + last + 1;
    if (base_start < 0 || patch_end > INT32_MAX || base_end > INT32_MAX) {
      return false;
    }
    if (runs != nullptr) {
      runs->push_back({static_cast<int32_t>(patch_start),
                       static_cast<int32_t>(base_start),
                       static_cast<int32_t>(last + 1)});
    }
  }
  return cursor == end;
}

size_t LinkOracle::ReadHeaderSize(const uint8_t* buffer, size_t size) {
  if (buffer == nullptr || size < kEntryCountSize) return 0;
  const int32_t first = int32_in(buffer, 0);
  size_t length;
  if (first == kMagic) {
    if (!DecodeRuns(buffer, size, nullptr)) return 0;
    length = int32_in(buffer, 4);
  } else {
    if (first < 0 || first > kMaxEntries) return 0;
    length = kEntryCountSize + static_cast<size_t>(first) * kEntrySize;
  }
  const size_t padded =
      (length + kSnapshotAlignment - 1) & ~(kSnapshotAlignment - 1);
  return padded <= size && padded <= INT32_MAX ? padded : 0;
}

LinkOracle::RunTargetOffset LinkOracle::RunTargetFromPatchIndex(
    intptr_t index) const {
  auto it = std::upper_bound(
      runs_.begin(), runs_.end(), index,
      [](intptr_t key, const Run& run) { return key < run.patch; });
  if (it != runs_.begin()) {
    --it;
    const intptr_t delta = index - it->patch;
    if (delta < it->length) return {it->base + delta, RunTarget::cpu};
  }
  return {index, RunTarget::sim};
}

LinkOracle::LinkOracle(std::unique_ptr<uint8_t[]> backing, size_t header_size)
    : backing_(std::move(backing)), header_size_(header_size) {}

std::unique_ptr<LinkOracle> LinkOracle::fromBuffer(const uint8_t* buffer,
                                                   size_t size) {
  const size_t header_size = ReadHeaderSize(buffer, size);
  if (header_size == 0) return nullptr;

  // Only the header is retained. The ELF that follows it is mapped separately
  // by the loader, so copying it here would double the patch's memory cost.
  std::unique_ptr<uint8_t[]> backing(new uint8_t[header_size]);
  memcpy(backing.get(), buffer, header_size);
  auto result = std::unique_ptr<LinkOracle>(
      new LinkOracle(std::move(backing), header_size));
  if (result->uses_indices()) {
    if (!DecodeRuns(result->header(), header_size, &result->runs_)) {
      return nullptr;
    }
  } else {
    result->BuildCaches();
  }
  return result;
}

intptr_t LinkOracle::entry_count() const {
  // Read the stored count, do not derive it from header_size_. It used to be
  // derivable because header_size_ was exactly 4 + 8n; now that it is rounded
  // up to the page the ELF starts on, (header_size_ - 4) / 8 answers 2047 for
  // every table that fits in one page.
  if (backing_ == nullptr || header_size_ < kEntryCountSize) return 0;
  if (uses_indices()) return static_cast<intptr_t>(runs_.size());
  const int32_t count = int32_at(0);
  if (count < 0) return 0;
  return static_cast<intptr_t>(count);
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

uword BaseSnapshotInstructions(const IsolateGroup* group) {
  const auto* base = group->source()->flags.base_snapshot_instructions;
  return base == nullptr ? 0 : reinterpret_cast<uword>(Auth(base));
}

uword BaseSnapshotInstructionsEnd(const IsolateGroup* group) {
  const auto* base = group->source()->flags.base_snapshot_instructions;
  if (base == nullptr) return 0;
  TextImage image(base);
  return reinterpret_cast<uword>(image.object_start()) + image.object_size();
}

// Range of an instructions image, the same two bounds BaseSnapshotInstructions
// and BaseSnapshotInstructionsEnd give: the image starts at its own buffer and
// ends an Image away.
static bool PcInImage(const uint8_t* image, uword pc) {
  if (image == nullptr) return false;
  TextImage parsed(image);
  const uword start = parsed.instructions_address();
  const uword end =
      reinterpret_cast<uword>(parsed.object_start()) + parsed.object_size();
  return pc >= start && pc < end;
}

// 按非符号化栈的 virt 规则计算调用地址在指定镜像中的偏移。
static bool StackFrameOffset(const uint8_t* text, uword pc, uint64_t* offset) {
  if (text == nullptr) return false;
  const TextImage image(text);
  if (!image.contains(pc)) return false;
  *offset = pc - image.instructions_address();
  if (image.compiled_to_shared_object()) {
    *offset += image.instructions_relocated_address();
  }
  return true;
}

Dart_StackFrameImage SnapshotFrameOffset(const IsolateGroup* group,
                                         uword pc,
                                         uint64_t* offset) {
  const auto* source = group->source();
  if (StackFrameOffset(source->snapshot_text, pc, offset)) {
    return Dart_StackFrameImage_Isolate;
  }
  if (StackFrameOffset(source->flags.base_snapshot_instructions, pc, offset)) {
    return Dart_StackFrameImage_Base;
  }
  *offset = 0;
  return Dart_StackFrameImage_None;
}

bool InBaseSnapshot(IsolateGroup* group, uword pc) {
  return group != nullptr &&
         PcInImage(group->source()->flags.base_snapshot_instructions, pc);
}

bool InPatchSnapshot(IsolateGroup* group, uword pc) {
  if (group == nullptr || group->source() == nullptr) return false;
  return PcInImage(group->source()->snapshot_text, pc);
}

// Whether an address is one of the wrappers handed out for this group, and if
// so what it stands for. Both directions, because a pc can be either.
//
// The non-creating accessors on purpose: this runs on addresses that mostly
// are not wrappers, and building an allocator to answer "no" would map pages
// for every miss.
bool UnwrapEntryPoint(IsolateGroup* group, uword entry_point, uword& target) {
  if (group == nullptr) return false;
  if (auto* const cpu_to_sim = group->shorebird_cpu_to_sim_wrappers_if_created()) {
    if (cpu_to_sim->ContainsEntryPoint(entry_point, &target)) return true;
  }
  if (auto* const sim_to_cpu = group->shorebird_sim_to_cpu_wrappers_if_created()) {
    if (sim_to_cpu->ContainsEntryPoint(entry_point, &target)) return true;
  }
  return false;
}

}  // namespace dart

// 返回补丁 ELF 的文件偏移，普通 ELF 或空输入返回 0，损坏的头返回 -1。
DART_EXPORT int Shorebird_LinkHeaderOffset(const uint8_t* buffer,
                                           intptr_t buffer_size) {
  if (buffer_size < 0) return -1;
  if (buffer == nullptr || buffer_size == 0) return 0;
  if (buffer_size >= 4 && memcmp(buffer,
                                 "\x7f"
                                 "ELF",
                                 4) == 0)
    return 0;
  const size_t offset = dart::LinkOracle::ReadHeaderSize(buffer, buffer_size);
  return offset == 0 || offset >= static_cast<size_t>(buffer_size)
             ? -1
             : static_cast<int>(offset);
}
