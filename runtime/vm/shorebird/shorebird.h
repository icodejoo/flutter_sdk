// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_VM_SHOREBIRD_SHOREBIRD_H_
#define RUNTIME_VM_SHOREBIRD_SHOREBIRD_H_

#include <cstdint>
#include <memory>
#include <unordered_map>

#include "platform/globals.h"

namespace dart {

// The runtime reader of the `.vmcode` link table.
//
// Reproduced from their `runtime/vm/shorebird/shorebird.h` (their file, their
// class name), whose full shape -- byte size, member order, member offsets,
// method set, signatures, enumerator values and declaration lines -- comes from
// the DWARF their `Flutter.framework.dSYM` ships. Declaration lines from their
// header are quoted per member so a future dSYM line-table differential has
// something to compare against.
//
// Why it exists: a Shorebird patch is compiled by a *simulator* `gen_snapshot`,
// so patch code cannot execute on the real CPU. The linker pairs every patch
// function whose subgraph hash is unchanged with the base function it matches,
// and writes those pairs into the `.vmcode` header. At load time this class
// answers, per code offset, "does this run on the CPU or under the simulator" --
// linked functions run the base's native code, everything else is simulated.
//
// The consumer is the deserializer: their `app_snapshot.cc:891` calls
// `RunTargetFromPatchOffset`, and `Deserializer::WrapperForRunTarget`
// (`app_snapshot.cc:894`, called from 944/951/993) turns the answer into the
// entry-point wrapper that `WrapperAllocator::AllocateMetadata` hands out.
// The base snapshot's instruction image bounds. Set by
// Shorebird_SetBaseSnapshots; zero until then. Their DWARF names the first of
// these BaseSnapshotInstructions (runtime/vm/shorebird.cc:161).
uword BaseSnapshotInstructions();
uword BaseSnapshotInstructionsEnd();
const uint8_t* BaseSnapshotData();
const uint8_t* BaseSnapshotInstructionsBuffer();

class LinkOracle {                                         // their :27
 public:
  // their :77. A 4-byte enum, not a bool: the DWARF gives the underlying type
  // as `unsigned int` and both enumerator values.
  enum RunTarget : uint32_t {
    cpu = 0,
    sim = 1,
  };

  // their :79, 0x10 bytes. `offset` really is const in their DWARF, which makes
  // the struct non-assignable; that is reproduced rather than smoothed over.
  struct RunTargetOffset {
    const int64_t offset;  // their :80, @0x00
    RunTarget target;      // their :81, @0x08

    bool is_cpu() const { return target == RunTarget::cpu; }  // their :83
    bool is_sim() const { return target == RunTarget::sim; }  // their :84
  };

  // their :53. Takes ownership of the header bytes; `header_size` is the value
  // `ReadHeaderSize` computed for them.
  LinkOracle(std::unique_ptr<uint8_t[]> backing, size_t header_size);

  // their :59. Parses the front of a `.vmcode` image. Returns nullptr when the
  // buffer cannot hold the table it declares, so a truncated or hostile file is
  // rejected here rather than read out of bounds later.
  static std::unique_ptr<LinkOracle> fromBuffer(const uint8_t* buffer,
                                                size_t size);

  // their :63. The ELF's file offset: `4 + 8 * entry_count` rounded up to the
  // snapshot alignment, because that is where the writer puts the ELF and
  // Dart_LoadELF refuses an offset that is not page-aligned. 0 when `size`
  // cannot even hold the count, cannot hold the table the count declares, or
  // leaves no room for the ELF after the pad.
  static size_t ReadHeaderSize(const uint8_t* buffer, size_t size);

  // their :56. False for a table that pairs nothing -- a patch in which every
  // function changed still produces a well-formed header with zero entries.
  bool HasPatch() const;

  // their :58. Process-wide singleton, the same idiom as
  // ShorebirdLinker::shared(). Null until Install() runs.
  static LinkOracle* shared();

  // Ours, not theirs: their installer lives in code we have not recovered, and
  // a singleton nothing can populate is not testable. Takes ownership and
  // replaces any previous oracle.
  static void Install(std::unique_ptr<LinkOracle> oracle);

  // their :75.
  size_t header_size() const { return header_size_; }

  // Number of (patch, base) pairs the header carries.
  intptr_t entry_count() const;

  // their :97. Patch-side offset in, run target out. A hit means the linker
  // proved this function unchanged, so the base's native code at the paired
  // offset runs on the CPU; a miss means the patch's own code must be simulated
  // at the offset it came in on.
  RunTargetOffset RunTargetFromPatchOffset(int64_t patch_offset) const;

  // their :104. The reverse query.
  //
  // NOT EXERCISED BY THEM: the DWARF has the declaration and no inlined
  // instance anywhere in their engine, and `nm` finds no out-of-line copy, so
  // in the build we can see it is dead -- the same situation as
  // `print_dispatch_table_debug_info_to` in gen_snapshot. Its behaviour here is
  // the symmetric reading of the same table and cannot be confirmed against
  // them; do not treat it as verified.
  RunTargetOffset RunTargetFromBaseOffset(int64_t base_offset) const;

 private:
  // their :31. Little-endian, matching the writer in tools/linker.py.
  static int32_t int32_in(const uint8_t* buffer, size_t offset);

  // their :35.
  int32_t int32_at(size_t offset) const;

  // their :39. Fills both direction caches from the header bytes.
  void BuildCaches();

  std::unique_ptr<uint8_t[]> backing_;                  // their :28, @0x00
  size_t header_size_;                                  // their :29, @0x08
  std::unordered_map<int, int> patch_to_cpu_offset_;    // their :44, @0x10
  std::unordered_map<int, int> cpu_to_patch_offset_;    // their :50, @0x38

  DISALLOW_COPY_AND_ASSIGN(LinkOracle);
};

}  // namespace dart

#endif  // RUNTIME_VM_SHOREBIRD_SHOREBIRD_H_
