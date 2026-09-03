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

size_t LinkOracle::ReadHeaderSize(const uint8_t* buffer, size_t size) {
  if (buffer == nullptr) return 0;
  if (size < kEntryCountSize) return 0;

  const int32_t count = int32_in(buffer, 0);
  if (count < 0 || count > kMaxEntries) return 0;

  const size_t table_size =
      kEntryCountSize + static_cast<size_t>(count) * kEntrySize;
  // The declared table has to fit in what we were actually handed.
  if (table_size > size) return 0;

  // Round up to where the writer actually put the ELF. Reading this back
  // unpadded was a real bug, not a hypothetical: it pointed the loader at the
  // zero pad instead of the ELF, and the only symptom was the engine reporting
  // "patch N failed to launch" while it silently fell back to the base. At
  // least one page even when the table is empty, matching the writer.
  const size_t pages =
      (table_size + kSnapshotAlignment - 1) / kSnapshotAlignment;
  const size_t header_size = (pages == 0 ? 1 : pages) * kSnapshotAlignment;
  // And the ELF has to start inside the buffer, not past its end.
  if (header_size >= size) return 0;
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
  // Read the stored count, do not derive it from header_size_. It used to be
  // derivable because header_size_ was exactly 4 + 8n; now that it is rounded
  // up to the page the ELF starts on, (header_size_ - 4) / 8 answers 2047 for
  // every table that fits in one page.
  if (backing_ == nullptr || header_size_ < kEntryCountSize) return 0;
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

// The base snapshot the running patch was linked against. Four file-scope
// pointers, matching the four theirs carries in this file -- their DWARF names
// them base_app_snapshot_data, base_app_snapshot_instructions,
// base_vm_snapshot_data and base_vm_snapshot_instructions.
//
// Pointers, not copies: the embedder maps these out of the app binary and keeps
// them alive for the life of the process.
static const uint8_t* base_app_snapshot_data = nullptr;
static const uint8_t* base_app_snapshot_instructions = nullptr;
static const uint8_t* base_vm_snapshot_data = nullptr;
static const uint8_t* base_vm_snapshot_instructions = nullptr;

// The raw mappings Shorebird_SetBaseSnapshots was handed. The isolate ones are
// the pair a base instructions table has to be built over.
const uint8_t* BaseSnapshotData() {
  return base_app_snapshot_data;
}
const uint8_t* BaseSnapshotInstructionsBuffer() {
  return base_app_snapshot_instructions;
}

// Their name, from the DWARF (runtime/vm/shorebird.cc:161), returning uword.
// The base instructions image starts at its own buffer: upstream's
// ImageReader::GetBareInstructionsAt(0) is exactly `instructions_image + 0`.
uword BaseSnapshotInstructions() {
  return base_app_snapshot_instructions == nullptr
             ? 0
             : reinterpret_cast<uword>(Auth(base_app_snapshot_instructions));
}

// The other end of the same range. Upstream's GetBareInstructionsEnd, which
// needs only the instructions image -- no data image, no ImageReader state.
uword BaseSnapshotInstructionsEnd() {
  if (base_app_snapshot_instructions == nullptr) return 0;
  TextImage image(base_app_snapshot_instructions);
  return reinterpret_cast<uword>(image.object_start()) + image.object_size();
}

static bool BaseSnapshotsAreSet() {
  return base_app_snapshot_data != nullptr &&
         base_app_snapshot_instructions != nullptr &&
         base_vm_snapshot_data != nullptr &&
         base_vm_snapshot_instructions != nullptr;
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

bool InBaseSnapshot(IsolateGroup* group, uword pc) {
  return PcInImage(base_app_snapshot_instructions, pc);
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

DART_EXPORT void Shorebird_SetBaseSnapshots(
    const uint8_t* isolate_snapshot_data,
    const uint8_t* isolate_snapshot_instructions,
    const uint8_t* vm_snapshot_data,
    const uint8_t* vm_snapshot_instructions) {
  dart::base_app_snapshot_data = isolate_snapshot_data;
  dart::base_app_snapshot_instructions = isolate_snapshot_instructions;
  dart::base_vm_snapshot_data = vm_snapshot_data;
  dart::base_vm_snapshot_instructions = vm_snapshot_instructions;
}

// Theirs ands three things (0x7ba16c): the oracle, and two of the base-snapshot
// globals. Which two is not recoverable -- they are file-scope statics with no
// symbols -- but SetBaseSnapshots writes all four in one call, so "those two
// are set" and "all four are set" cannot disagree at runtime.
DART_EXPORT bool Shorebird_UsingLinking(void) {
  return dart::LinkOracle::shared() != nullptr && dart::BaseSnapshotsAreSet();
}

DART_EXPORT int Shorebird_ReadLinkHeader(const uint8_t* buffer, size_t size) {
  std::unique_ptr<dart::LinkOracle> oracle =
      dart::LinkOracle::fromBuffer(buffer, size);
  if (oracle == nullptr) {
    // No usable header. Zero tells the caller to load the file as a plain ELF,
    // which is what their PatchCacheEntry::Create does with the return value.
    return 0;
  }
  const int elf_offset = static_cast<int>(oracle->header_size());
  dart::LinkOracle::Install(std::move(oracle));
  return elf_offset;
}
