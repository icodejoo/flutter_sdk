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

// Their `LinkedValue<T>`: one thing from the base snapshot beside the thing in
// the patch it was matched to. Both mappers' link results are a vector of it.
//
// It has no symbol of its own -- it is a template, and every use is inlined --
// but two independent element sizes give it away, each read out of the exact
// division libc++ compiles vector::size() into:
//
//   class table, 0x10019a75c:   sub, asr #4, then multiply by 7's modular
//                               inverse 0x6db6db6db6db6db7 -> element size 112,
//                               against sizeof(ClassInfo) == 0x38 == 56
//   object pool, 0x10019dba8:   sub, asr #4, and no multiply -> element size 16,
//                               against sizeof(uword) == 8
//
// Both are exactly double, from two unrelated instantiations, which is what
// makes "a base T and a patch T" a reading rather than a guess. The member
// order is fixed by their stage 1: 0x10019a4f8 reads the base cid at +0x00 and
// the patch cid at +0x38, then 0x10019a500 does mapping[patch] = base.
//
// The class table's instantiation carries whole ClassInfo records rather than
// the two cids the mapper actually uses -- that 0x70 stride and the +0x38 are
// what say so. Narrowing at the point of use instead of at the point of
// production is theirs, and following it keeps our stride and offsets equal to
// theirs instead of merely equivalent.
template <typename T>
struct LinkedValue {
  T base;
  T patch;
};

// Their `dart::ObjectPoolMappingsAggregator`, which decides which base pool
// index each patch pool index maps to when the evidence is ambiguous.
//
// GetBestMapping has no symbol of its own -- it is fully inlined, exactly
// once, into ShorebirdLinker::InitializeWithObjectPoolLinkInfo. The eight nm
// hits for the name are std::sort's outlined internals, whose mangled names
// contain `GetBestMapping(unsigned long)::'lambda'(...)` because the
// comparator is a local class of that member function. Grepping the raw table
// for the method itself returns nothing. The name and the parameter type are
// all the symbol table gives; the body below is disassembled.
//
// Layout, proven by the inlined constructor at 0x10019be10-0x10019be28, which
// zero-initialises exactly 64 contiguous bytes:
//
//   +0x00, 40B  unordered_map<uword, unordered_map<uword, double>> votes_
//   +0x28, 24B  vector<uword>                                      used_
//
// `used_` is a vector rather than a set: 8-byte stride, a 4x-unrolled *linear*
// search, and a push_back with a capacity check (0x10019d278-0x10019d382). A
// set would not disassemble that way.
//
// The member names are inferred -- nothing in gen_snapshot names them, and the
// mapper types are absent from the engine dSYM (ShorebirdLinker has 0 symbols
// and 0 DWARF hits there), so the trick that recovered link_info.h's field
// names does not reach here. What is proven is that the 64 bytes are one
// contiguous zero-initialised block, which is why there are exactly two.
class ObjectPoolMappingsAggregator {
 public:
  // votes_[patch_index][base_index] += weight.
  //
  // Read off 0x10019ca3c-0x10019ca58: an emplace into the outer map, `add x0,
  // x0, #0x18` to reach the node's value, an emplace into the inner map, then
  // ldr/fadd/str against the inner node's double at +0x18.
  //
  // ⚠️ The method's real name is unrecoverable: it is inlined into the caller
  // and produces no symbol. Only GetBestMapping is named, and only because its
  // lambda leaked through the sort templates. This name is ours.
  void AddVote(uintptr_t patch_index, uintptr_t base_index, double weight);

  // Returns the base pool index this patch index should map to, or -1.
  //
  // The candidate list is sorted by descending score; ties go to the candidate
  // whose index equals the key, i.e. the identity mapping. The first candidate
  // not already handed out wins, and is recorded so that no base index is ever
  // returned twice -- `used_` is never cleared between calls, so injectivity
  // is global across the whole link, not per call.
  intptr_t GetBestMapping(uintptr_t patch_index);

  // Returned when every candidate has already been taken, or there were none.
  // Their `mov x19, #-1` at 0x10019d340, checked by the caller's `cmn x19,
  // #0x1` at 0x10019d378. The signedness of the return is inferred from those
  // two instructions; the Itanium ABI does not encode return types.
  static constexpr intptr_t kNoMapping = -1;

  // For tests: how many distinct base indices have been handed out.
  intptr_t used_count() const { return static_cast<intptr_t>(used_.size()); }

 private:
  std::unordered_map<uintptr_t, std::unordered_map<uintptr_t, double>> votes_;
  std::vector<uintptr_t> used_;
};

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

  // Which DD slots the IL pass actually sent a call site through.
  //
  // This is the `rewritten` column of --print_dd_resolution_to, and of their
  // "DD table: N slots, N retained, N rewritten, ..." line. It is a property of
  // the emitted code, not of the vote, so it can only be recorded where the
  // rewrite happens: AotCallSpecializer::ReplaceStaticCallsWithIndirectStatic-
  // Calls calls Note() once per rewritten call site.
  //
  // STATIC, not a member, and that is forced rather than chosen: sizeof(Shore-
  // birdLinker) is pinned to their 0x88 by a static_assert in linker.cc, so
  // bookkeeping of ours that has no counterpart in their layout cannot live in
  // the object. The singleton is process-wide anyway, so file-scope storage is
  // the same lifetime. Reset() exists because run_vm_tests runs many cases in
  // one process; gen_snapshot never needs it.
  static void NoteDDSlotRewritten(long slot);
  static bool DDSlotWasRewritten(long slot);
  static void ResetDDSlotRewrites();

  // Resets DD slot state on the singleton so that a subsequent test can call
  // InitializeWithDDSlotVoters again.  TEST-ONLY: gen_snapshot never needs
  // this.  run_vm_tests runs every case in a single process, so tests that
  // call InitializeWithDDSlotVoters must call this before the next test can
  // do so.
  //
  // When keep_resolution is false (the default), resolution_ is also deleted
  // and nulled, restoring fully-fresh state.  When keep_resolution is true,
  // the existing resolution_ is preserved so that the next ResolveDDSlots call
  // sees it as a previous resolution — the mechanism needed to exercise the
  // verify-only and rescue paths in tests.
  //
  // Does NOT reset g_dd_rewritten_slots; use ResetDDSlotRewrites() for that.
  void ResetDDSlotsForTest(bool keep_resolution = false);

  // Shorebird's class table mapper, decoded from
  // InitializeWithClassTableLinkInfo at 0x10019a448..0x10019a608. See the
  // definition for how each step was read; the counters it fills are the four
  // their report prints.
  //
  // A link result pairs a base class with a patch class: their
  // `vector<LinkedValue<ClassInfo>>`. The whole records travel, and stage 1
  // narrows them to cids where it uses them -- see LinkedValue's own comment
  // for the stride and offsets that establish that.
  using ClassLink = LinkedValue<ClassInfo>;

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
      const std::vector<ClassLink>& link_results,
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
  //
  // uword rather than intptr_t because that is the instantiation their symbol
  // table names. Only resolved indices are ever stored, so the -1 that
  // GetBestMapping returns never reaches this type.
  using PoolLink = LinkedValue<uword>;

  static std::vector<intptr_t> ComputeObjectPoolMapping(
      const std::vector<PoolLink>& link_results,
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
  static std::vector<ClassLink> ComputeClassTableLinkResults(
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
  // Decoded from the first half of InitializeWithObjectPoolLinkInfo
  // (0x10019bd8c, 8184 bytes). Unlike the class table's producer, this one does
  // not pair groups directly: it accumulates weighted votes and then resolves
  // each patch index with ObjectPoolMappingsAggregator::GetBestMapping.
  //
  // Their loop, at the addresses that pin each step:
  //
  //   for each (subgraph_hash, patch_codes) in groupBy(patch, op_subgraph_hash_)
  //     base_buffer = groupBy(base, op_subgraph_hash_)[subgraph_hash]
  //     use_self_pp = false                              // 0x10019c4d4
  //     for each pC in patch_codes:                      // 0x10019c4f0
  //       if base_buffer.empty():                        // 0x10019c50c
  //         base_buffer += groupBy(base, self_hash_)[pC.self_hash_]
  //         use_self_pp = true                           // 0x10019c688, sticky
  //       off = use_self_pp ? self_pp_indices_ : subgraph_pp_indices_
  //       w = 1.0 / (base_buffer.size() + patch_codes.size())     // 0x10019c854
  //       for each bC in base_buffer:                    // 0x10019c878
  //         for i in [0, pIdx.size()):                   // 0x10019c8c8
  //           votes_[pIdx[i]][bIdx[i]] += w              // 0x10019ca50
  //
  // Then GetBestMapping is called once per distinct patch index, in ascending
  // order (their std::set<uword> at 0x10019c6d8), which is what makes the
  // greedy selection deterministic.
  //
  // ⚠️ THREE THINGS THIS DOES NOT COPY, each deliberate:
  //
  // 1. There is no "group holds exactly one code object" filter. An earlier
  //    version of this function had one, and it was wrong: every encoding such
  //    a test could take was enumerated against the whole function and none is
  //    present (a cmp against #0x60, an iterator bump compared to the end, an
  //    asr #5 division followed by cmp #1, or a cmp #0x1 on a precomputed size
  //    -- the single cmp #0x1 in the function is a loop-trip clamp on an index
  //    vector). Ambiguous groups are kept and voted on.
  //
  // 2. Their inner loop bound is max(patch_indices.size(), 1) and it indexes
  //    BOTH vectors (0x10019c828-0x10019c834, 0x10019c8c8), which reads out of
  //    bounds when the base vector is shorter or the patch vector is empty. In
  //    practice the two are parallel, so the bug is latent. We bound by the
  //    shorter of the two. Reproducing an out-of-bounds read to stay faithful
  //    would be trading a real memory bug for a fidelity we cannot even
  //    observe.
  //
  // 3. Their comparator captures the key by reference; ours takes it by value.
  //    The double load at 0x10019f22c-0x10019f230 proves the capture mode, but
  //    it has no observable consequence.
  static std::vector<PoolLink> ComputeObjectPoolLinkResults(
      const ObjectPoolLinkInfo& base,
      const ObjectPoolLinkInfo& patch);

  std::vector<intptr_t> LinkObjectPools(MappingCounts* counts) const;

  // The mapping InitializeWithObjectPoolLinkInfo computed, or nullptr when no
  // object pool link info was supplied. ImageWriter::Write consults this to
  // decide whether there is anything to rewrite.
  const std::vector<intptr_t>* object_pool_mapping() const {
    return object_pool_mapping_.get();
  }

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

  // +0x28: the object pool's old-index -> new-index table.
  //
  // Recovered from how ImageWriter::Write reaches it: their sp+0x70 comes from
  // [[0x1005214b0] + 0x28], then [x8], then x8[index]. 0x1005214b0 is the
  // ShorebirdLinker singleton pointer -- the same address shared() guards --
  // so the table hangs off this object at +0x28. Two dereferences before the
  // index means the slot holds a pointer to something whose first word is the
  // array base, which is what a vector is; a bare array would need one.
  //
  // Recon (c)5 recorded this slot as "plainly old index -> new index, but
  // which object owns it is not established". This is that answer.
  std::unique_ptr<std::vector<intptr_t>> object_pool_mapping_;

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
