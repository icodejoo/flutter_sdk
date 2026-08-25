// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_VM_SHOREBIRD_LINKER_H_
#define RUNTIME_VM_SHOREBIRD_LINKER_H_

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "platform/globals.h"
#include "vm/shorebird/dd_voting.h"
#include "vm/shorebird/link_info.h"

namespace dart {

// NOTE: dd_voting.h pulls in vm/datastream.h, so ReadStream is already a
// complete type here. The forward declaration below is retained because the
// readers' signatures only need the declaration and the include could change.
class ReadStream;

// ShorebirdLinker is the central aggregation point for all link-info
// structures produced by a base snapshot and consumed by a patch link.
// It is a function-local static singleton (not a global) — `shared()` uses
// __cxa_guard_acquire/release, as confirmed by disassembly.
//
// NAMESPACE: plain `dart`, NOT `dart::shorebird`, even though this file lives
// in runtime/vm/shorebird/. Measured, not a style choice: their symbols
// demangle to `dart::ShorebirdLinker::...`, and the only things they place in
// `dart::shorebird::` are the WrapperAllocator/WrapperLayout family. Putting
// this class in `dart::shorebird` would compile fine while silently diverging
// from their ABI, and would defeat any symbol-level check against their binary.
//
// Field layout (measured from their gen_snapshot.arm64 disassembly; see
// LINKER_RECON.md §3):
//
//   +0x00  unique_ptr<ClassTableLinkInfo>    base_class_table_
//   +0x08  unique_ptr<ClassTableLinkInfo>    patch_class_table_
//   +0x10  (8-byte gap — not accessed by any measured function)
//   +0x18  unique_ptr<ObjectPoolLinkInfo>    base_object_pool_  [OUT OF SCOPE]
//   +0x20  unique_ptr<ObjectPoolLinkInfo>    patch_object_pool_ [OUT OF SCOPE]
//   +0x28  (8-byte gap — not accessed by any measured function)
//   +0x30  unique_ptr<FieldTableLinkInfo>    base_field_table_
//   +0x38  unique_ptr<DispatchTableLinkInfo> base_dispatch_table_
//   +0x40  unique_ptr<DDSlotMapping>         dd_slot_mapping_   [OUT OF SCOPE]
//   +0x48  unique_ptr<DDSlotVoters>          dd_slot_voters_    [OUT OF SCOPE]
//   +0x50  DDSlotResolution*                 resolution_        [OUT OF SCOPE]
//   +0x58  (32 bytes — inferred: a libc++ unordered_map; NOT VERIFIED)
//   +0x78  float                             (initial value 1.0f, inferred:
//                                             hash-table load factor)
//   +0x80  uint8_t                           flag byte (set to 1 in
//                                             InitWithClassTableLinkInfo)
//   +0x81  padding to 0x88
//
// sizeof(ShorebirdLinker) = 0x88 = 136 bytes (from malloc(1, 0x88) in shared()).
// The static_assert below enforces this. A size match is weak evidence — same-
// width substitutions sail through it — but it is still better than nothing.
//
// IMPORTANT: The gap fields at +0x10 and +0x28 are placeholders with the
// correct *width* but unknown *type*. The inferred unordered_map at +0x58 is
// marked as inferred and NOT verified from disassembly. Use uint8_t arrays as
// padding until the types are recovered.
class ShorebirdLinker {
 public:
  // Returns the process-wide singleton, creating it on first call.
  static ShorebirdLinker* shared();

  // Stores the class-table link info (base + patch). Asserts both slots are
  // null before storing. Called from _main, before DoCompileAll.
  void InitializeWithClassTableLinkInfo(
      std::unique_ptr<ClassTableLinkInfo> base,
      std::unique_ptr<ClassTableLinkInfo> patch);

  // Stores field-table link info (base only). Asserts slot is null.
  void InitializeWithFieldTableLinkInfo(
      std::unique_ptr<FieldTableLinkInfo> base);

  // Stores dispatch-table link info (base only). Asserts slot is null.
  void InitializeWithDispatchTableLinkInfo(
      std::unique_ptr<DispatchTableLinkInfo> base);

  // Stores DDSlotVoters. Asserts the slot is null. Called from _main after
  // reading the --dd_slot_mapping file's DDSlotVoters section, which comes
  // before any DDSlotMapping in the stream.
  void InitializeWithDDSlotVoters(std::unique_ptr<DDSlotVoters> voters);

  // Stores DDSlotMapping. Asserts the slot is null. Called from _main after
  // DDSlotVoters, reading from the same stream.
  void InitializeWithDDSlotMapping(std::unique_ptr<DDSlotMapping> mapping);

  // Resolves every DD slot in dd_slot_voters_ by plurality vote over its
  // voters, storing the outcome in resolution_.
  //
  // Called twice from Precompiler::DoCompileAll(). On the second call the first
  // call's decisions are preserved rather than replaced, which is what keeps
  // slot ownership stable across the two passes; a disagreement only logs
  // "WOULD HAVE FLIPPED". No-op when no voters were supplied.
  void ResolveDDSlots(Thread* thread, Zone* zone);

  // Honours --print_dd_resolution_to, writing the per-slot outcome as TSV.
  // Called at the end of ResolveDDSlots, so the file reflects the last pass.
  void PrintDDResolutionIfRequested(Thread* thread, Zone* zone);

  // Shorebird's class table mapper, decoded from
  // InitializeWithClassTableLinkInfo at 0x10019a448..0x10019a608. See the
  // definition for how each step was read; the counters it fills are the four
  // their report prints.
  //
  // A link result pairs a base class with a patch class. Their container is
  // `vector<LinkedValue<ClassInfo>>`, where LinkedValue<T> holds a base T then
  // a patch T -- established by the element size their own vector::size()
  // division reveals: 112 bytes against sizeof(ClassInfo) == 56, and 16 bytes
  // against sizeof(uword) on the object pool side.
  struct ClassIdPair {
    intptr_t base_cid;
    intptr_t patch_cid;
  };

  struct MappingCounts {
    intptr_t link_results = 0;
    intptr_t from_link_results = 0;
    intptr_t from_pair_constraints = 0;
    intptr_t from_backfill = 0;
  };

  // Returns mapping[patch_cid] -> base_cid for every patch cid below
  // `num_patch_cids`. Static and free of linker state, so it can be tested
  // directly against the numbers their own report prints.
  static std::vector<intptr_t> ComputeClassTableMapping(
      const std::vector<ClassIdPair>& link_results,
      intptr_t num_patch_cids,
      MappingCounts* counts);

  // Shorebird's object pool mapper, decoded from
  // InitializeWithObjectPoolLinkInfo at 0x10019d6e8..0x10019da88. Unlike the
  // class table's, this one has all three stages: its pair-constraint counter
  // is written at 0x10019d828 and their report shows it reaching 292.
  //
  // `link_results` is their vector<LinkedValue<uword>> -- a base index then a
  // patch index, 16 bytes -- and `pair_constraints` is ObjectPoolLinkInfo's own
  // index list, which the mapper reads at 0x10019d7c0.
  struct PoolIndexPair {
    intptr_t base_index;
    intptr_t patch_index;
  };

  static std::vector<intptr_t> ComputeObjectPoolMapping(
      const std::vector<PoolIndexPair>& link_results,
      const std::vector<int32_t>& pair_constraints,
      intptr_t num_pool_entries,
      MappingCounts* counts);

  // Pool slots below this are never mapped: their stage 1 skips a pair unless
  // both sides are >= 8 (0x10019d72c, a cmp/ccmp against 8).
  static constexpr intptr_t kFirstMappablePoolIndex = 8;

  // Their `dart::groupBy<T>`, which is an out-of-line symbol in their
  // gen_snapshot (0x10019aa08) and therefore fully readable:
  //
  //   unordered_map<string, vector<T>> groupBy(const vector<T>&,
  //                                            string (T::*key)() const)
  //
  // The body strides sizeof(T) and appends each item to the bucket its key
  // names. We take a plain function rather than a member pointer -- the
  // template argument is the only thing that differs and their two call sites
  // both constant-fold it, so a member pointer would buy nothing but syntax.
  template <typename T, typename KeyFn>
  static std::unordered_map<std::string, std::vector<T>> GroupBy(
      const std::vector<T>& items,
      KeyFn key) {
    std::unordered_map<std::string, std::vector<T>> groups;
    for (const T& item : items) {
      groups[key(item)].push_back(item);
    }
    return groups;
  }

  // The link results the three stages consume: base/patch class pairs that the
  // two link-info files agree on unambiguously.
  //
  // Decoded from the first half of InitializeWithClassTableLinkInfo. Both sides
  // are grouped by ClassInfo's hash (0x10019aa70 reads the string at +0x20,
  // which is class_hash_, not class_name_ at +0x08), and a group is only usable
  // when it holds exactly one class -- the patch side checked at 0x100199ad4
  // and the base side at 0x100199dd4. A hash naming two classes on either side
  // is ambiguous, so it pairs nothing.
  static std::vector<ClassIdPair> ComputeClassTableLinkResults(
      const ClassTableLinkInfo& base,
      const ClassTableLinkInfo& patch);

  // Runs the producer and the three stages, and honours --print_shorebird_info
  // by printing their four report lines. Returns mapping[patch_cid].
  std::vector<intptr_t> LinkClassTables(MappingCounts* counts) const;

  // Stores the object-pool link info (base + patch) and links them, the way
  // InitializeWithClassTableLinkInfo does for classes.
  void InitializeWithObjectPoolLinkInfo(
      std::unique_ptr<ObjectPoolLinkInfo> base,
      std::unique_ptr<ObjectPoolLinkInfo> patch);

  // The object pool's link results.
  //
  // Decoded the same way as the class table's, from the first half of
  // InitializeWithObjectPoolLinkInfo: both sides are grouped by CodeInfo's
  // op_subgraph_hash_ (0x10019bdc4 strides 0x60 = sizeof(CodeInfo) and reads
  // the string at +0x18, not self_hash_ at +0x00), a group is usable only when
  // it holds exactly one code object, and each surviving pair contributes the
  // element-wise pairing of the two sides' pool-index vectors, deduplicated.
  //
  // ⚠️ The fixture cannot say WHICH index vector: self_pp_indices_,
  // subgraph_pp_indices_ and their union all yield the same 1121 pairs on it.
  // self_pp_indices_ is used because it is the code's own pool references;
  // that choice is unverified and this comment is the record of it.
  static std::vector<PoolIndexPair> ComputeObjectPoolLinkResults(
      const ObjectPoolLinkInfo& base,
      const ObjectPoolLinkInfo& patch);

  std::vector<intptr_t> LinkObjectPools(MappingCounts* counts) const;

  const ObjectPoolLinkInfo* base_object_pool() const {
    return base_object_pool_.get();
  }
  const ObjectPoolLinkInfo* patch_object_pool() const {
    return patch_object_pool_.get();
  }

  // Accessors for tests and diagnostics. Return raw pointers — ownership stays
  // with the linker.
  const ClassTableLinkInfo* base_class_table() const {
    return base_class_table_.get();
  }
  const ClassTableLinkInfo* patch_class_table() const {
    return patch_class_table_.get();
  }
  const FieldTableLinkInfo* base_field_table() const {
    return base_field_table_.get();
  }
  const DispatchTableLinkInfo* base_dispatch_table() const {
    return base_dispatch_table_.get();
  }
  const DDSlotVoters* dd_slot_voters() const { return dd_slot_voters_.get(); }
  const DDSlotMapping* dd_slot_mapping() const {
    return dd_slot_mapping_.get();
  }
  const DDSlotResolution* resolution() const { return resolution_; }

 private:
  // Private constructor — use shared().
  ShorebirdLinker();

  // +0x00 / +0x08
  std::unique_ptr<ClassTableLinkInfo> base_class_table_;
  std::unique_ptr<ClassTableLinkInfo> patch_class_table_;

  // +0x10: 8-byte gap. Type unknown; not accessed by any measured function.
  // Placeholder preserves the field layout so subsequent offsets are correct.
  uint8_t gap0_[8];

  // +0x18 / +0x20: ObjectPoolLinkInfo — OUT OF SCOPE (fully private subsystem,
  // no output flag to produce a fixture). The 16 bytes are reserved so FT/DT
  // land at the correct offsets.
  std::unique_ptr<ObjectPoolLinkInfo> base_object_pool_;   // +0x18
  std::unique_ptr<ObjectPoolLinkInfo> patch_object_pool_;  // +0x20

  // +0x28: 8-byte gap. Same situation as gap0_.
  uint8_t gap1_[8];

  // +0x30 / +0x38
  std::unique_ptr<FieldTableLinkInfo> base_field_table_;
  std::unique_ptr<DispatchTableLinkInfo> base_dispatch_table_;

  // +0x40: unique_ptr<DDSlotMapping> dd_slot_mapping_
  // +0x48: unique_ptr<DDSlotVoters>  dd_slot_voters_
  // Offsets confirmed by LINKER_RECON §3: ldr x9,[x0,#0x40] in
  // InitializeWithDDSlotMapping's null check; ldr x8,[x0,#0x48] in
  // InitializeWithDDSlotVoters and in ResolveDDSlots.
  std::unique_ptr<DDSlotMapping> dd_slot_mapping_;
  std::unique_ptr<DDSlotVoters> dd_slot_voters_;

  // +0x50: DDSlotResolution* resolution_
  // Stored by str x20,[x8,#0x50] in ResolveDDSlots; loaded after call 2 in
  // DoCompileAll. A RAW pointer, not unique_ptr: their ResolveDDSlots frees and
  // replaces it on the second call. Ownership is therefore manual and lives in
  // ResolveDDSlots (Slice 2b); nothing in this slice allocates it.
  DDSlotResolution* resolution_;

  // +0x58..+0x77 (32 bytes): INFERRED — looks like a libc++ unordered_map
  // (default max_load_factor = 1.0f matches the float stored at +0x78 in
  // shared()). This inference is NOT verified from disassembly. Reserved as
  // opaque bytes.
  uint8_t unordered_map_reserved_[32];

  // +0x78: float, initial value 1.0f (stored by shared() at init).
  // Inferred to be a hash-table load factor. Not verified further.
  float load_factor_;

  // +0x7C: padding between float and uint8_t flag
  uint8_t pad_[4];

  // +0x80: flag byte. Set to 1 early in InitializeWithClassTableLinkInfo
  // (strb at 0x10019995c in their binary).
  uint8_t initialized_flag_;

  // +0x81..+0x87: implicit padding to reach sizeof = 0x88.
  uint8_t pad2_[7];

  DISALLOW_COPY_AND_ASSIGN(ShorebirdLinker);
};

// Readers for the three link-info wire formats.
//
// Each format comes in two overloads. The ReadStream* form is the PRIMARY
// decoder; the const char* form reads the file into memory and delegates to it.
// One decoder, two entry points -- so the production path (a file named by a
// gen_snapshot option) and the test path (bytes straight from the real encoder)
// cannot drift apart.
//
// All three decoders are COUNT-DRIVEN, never read-until-EOF. Both the class and
// field formats put a scalar LAST (num_cids / max_field_id) rather than in the
// header, so a parser that loops until the buffer is exhausted consumes that
// trailer as a phantom final entry and then reports a clean full-buffer parse --
// a false pass this project has already been bitten by once, caught only by
// diffing against Shorebird's own JSON output. Read the count, loop exactly that
// many times, then read the trailer.
//
// Objects are allocated with plain `new` (heap, not Zone) so they can be created
// before an isolate exists, matching the _main call-site pattern in their
// binary. These types deliberately do NOT derive from ZoneObject -- see the note
// in link_info.h -- which is exactly what makes unique_ptr's default deleter
// correct here.
//
// Because the overloads are both on pointer types, calling these with a bare
// `nullptr` is ambiguous; callers passing a null path must cast explicitly.
//
// THE `ok` OUT-PARAMETER MATTERS. On failure these return an *empty* object
// rather than null, so a caller that only checks the pointer cannot distinguish
// a correct parse of an empty table from a missing file, an unreadable file, or
// malformed data. Anything driven by a user-supplied path -- i.e. the
// gen_snapshot options -- must pass `ok` and treat false as fatal; otherwise a
// mistyped filename silently yields an empty link table and the compile still
// reports success. Pass nullptr only where a silent empty result is genuinely
// acceptable.
//
// Malformed input is rejected rather than trusted: ReadStream's bounds checks
// are ASSERTs that compile out in Release and Product, so every decoded count
// and string length is validated against the bytes actually remaining before
// any allocation or loop runs. See linker.cc.

// count:u, { id:u, name:str, hash:str } * count, num_cids:u
std::unique_ptr<ClassTableLinkInfo> ReadClassTableLinkInfo(ReadStream* stream,
                                                           bool* ok = nullptr);

// Reads the file produced by --print_class_table_link_info_to. Returns an empty
// object and sets *ok=false on a null path, an unreadable or empty file, or
// malformed content. Never returns null.
std::unique_ptr<ClassTableLinkInfo> ReadClassTableLinkInfo(const char* path,
                                                           bool* ok = nullptr);

// Reads the file produced by --print_object_pool_link_info_to, i.e. what
// --base_op_link_data and --patch_op_link_data name.
std::unique_ptr<ObjectPoolLinkInfo> ReadObjectPoolLinkInfo(const char* path,
                                                           bool* ok = nullptr);

// count:u, { id:u, name:str, hash:str } * count, max_field_id:u
std::unique_ptr<FieldTableLinkInfo> ReadFieldTableLinkInfo(ReadStream* stream,
                                                           bool* ok = nullptr);

// Reads the file produced by --print_field_table_link_info_to.
std::unique_ptr<FieldTableLinkInfo> ReadFieldTableLinkInfo(const char* path,
                                                           bool* ok = nullptr);

// count:u, { offset:u, hash:str, nranges:u, (lo:u, hi:u)*nranges } * count
// No trailing scalar -- the end of the entry loop is the end of the data.
std::unique_ptr<DispatchTableLinkInfo> ReadDispatchTableLinkInfo(
    ReadStream* stream,
    bool* ok = nullptr);

// Reads the file produced by --print_dispatch_table_link_info_to.
std::unique_ptr<DispatchTableLinkInfo> ReadDispatchTableLinkInfo(
    const char* path,
    bool* ok = nullptr);

}  // namespace dart

#endif  // RUNTIME_VM_SHOREBIRD_LINKER_H_
