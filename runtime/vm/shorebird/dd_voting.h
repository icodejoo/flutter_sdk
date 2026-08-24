// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_VM_SHOREBIRD_DD_VOTING_H_
#define RUNTIME_VM_SHOREBIRD_DD_VOTING_H_

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "platform/globals.h"
#include "vm/datastream.h"

namespace dart {

class Class;
class Function;

// FunctionKey: 32-byte identity for a Dart function or allocation stub.
//
// Source: DWARF from Flutter.framework.dSYM — field names, offsets, and sizes
// are directly measured; not inferred. Serialised as exactly five unsigned
// varints in struct-field order, matching FunctionKey::ReadFromStream.
//
// Namespace: plain dart::, NOT dart::shorebird:: — their symbols demangle to
// dart::FunctionKey::... (same rule as ShorebirdLinker).
struct FunctionKey {
  intptr_t library_kernel_offset;      // 0x00
  intptr_t owner_class_kernel_offset;  // 0x08
  intptr_t kernel_offset;              // 0x10
  uint8_t  kind;                       // 0x18   UntaggedFunction::Kind
  // 3 bytes implicit padding here due to uint32_t 4-byte alignment
  uint32_t signature_hash;             // 0x1c   base-31 Horner over param counts

  // Kind value for a class allocation stub (ForAllocStub). DWARF const value.
  static constexpr uint8_t kAllocStubKind = 255;

  // True when all five fields are zero. Used during carry-over / rescue phase.
  bool IsZero() const {
    return library_kernel_offset == 0 && owner_class_kernel_offset == 0 &&
           kernel_offset == 0 && kind == 0 && signature_hash == 0;
  }

  bool operator==(const FunctionKey& o) const {
    return library_kernel_offset == o.library_kernel_offset &&
           owner_class_kernel_offset == o.owner_class_kernel_offset &&
           kernel_offset == o.kernel_offset && kind == o.kind &&
           signature_hash == o.signature_hash;
  }
  bool operator!=(const FunctionKey& o) const { return !(*this == o); }

  // Reads five unsigned varints from *stream in struct-field order.
  // Pre-condition: stream has at least 5 bytes remaining (caller validates).
  void ReadFromStream(ReadStream* stream);

  // Writes five unsigned varints to *stream in struct-field order.
  void WriteToStream(BaseWriteStream* stream) const;

  // Computes the signature_hash from parameter counts, matching their
  // FunctionKey::FromFunction disassembly:
  //   h = num_fixed*29791 + num_optional_positional*961
  //       + num_optional_named*31 + num_type_params
  static uint32_t ComputeSignatureHash(uint32_t num_fixed,
                                       uint32_t num_optional_positional,
                                       uint32_t num_optional_named,
                                       uint32_t num_type_params);

  // Builds the key for a Dart function.
  //
  // library_kernel_offset carries the *library index*, not a byte offset: in
  // their base.ddid it takes only 15 small dense values (0, 1, 7, 9, 12, 20,
  // ...) over 1266 rows, with dart:core == 20 and dart:async == 1. A byte
  // offset into the kernel binary cannot look like that. The field name is
  // theirs (DWARF); the value is Library::kernel_library_index().
  static FunctionKey FromFunction(const Function& function);

  // Builds the key for a class allocation stub. Measured over all 87 alloc-stub
  // rows of their base.ddid: kernel_offset and signature_hash are zero in every
  // one, and owner_class_kernel_offset is distinct per class (87/87).
  static FunctionKey ForAllocStub(const Class& cls);
};

// Hash functor so FunctionKey can be used as an unordered_map key.
struct FunctionKeyHash {
  size_t operator()(const FunctionKey& k) const;
};

// Equality functor for unordered_map.
struct FunctionKeyEqual {
  bool operator()(const FunctionKey& a, const FunctionKey& b) const {
    return a == b;
  }
};

// SlotVoter: one (caller_key, target_key) pair for an indirect-call site.
// From DWARF: 64 bytes; caller_key at 0x00, target_key at 0x20.
struct SlotVoter {
  FunctionKey caller_key;  // 0x00–0x1F
  FunctionKey target_key;  // 0x20–0x3F
};
static_assert(sizeof(SlotVoter) == 64, "SlotVoter must be 64 bytes");

// DDSlotVoters: one (caller_key, target_key) pair per indirect-call site per
// slot. Produced by the closed aot-tools.dill and consumed here.
//
// Wire format (magic/version are raw u32 LE — the only fixed-width prefix in
// this family; everything else is varints):
//   u32 magic = 0xDDCA7E55
//   u32 version = 2   (== kVersion)
//   uvar num_slots
//   repeat num_slots:
//       uvar slot_id
//       uvar num_voters
//       repeat num_voters:   -- SlotVoter, 64 bytes
//           FunctionKey caller_key   -- 5 unsigned varints
//           FunctionKey target_key   -- 5 unsigned varints
//
// Namespace: plain dart::. Their symbols demangle to dart::DDSlotVoters::.
class DDSlotVoters {
 public:
  // Magic and version. Confirmed by disassembly (LINKER_RECON §6):
  //   mov w10,#0x7e55; movk w10,#0xddca,lsl#16   checked at 0x100198824
  static constexpr uint32_t kMagic   = 0xDDCA7E55u;
  static constexpr uint32_t kVersion = 2u;

  // Reads a DDSlotVoters stream from *stream.  Returns true on success.
  // On failure, leaves *this in a defined empty state.
  bool ReadFromStream(ReadStream* stream);

  // Adds a (caller, target) voter for slot_id. Used by tests and by any future
  // producer code. Records the voter in voters_ and adds its index to slots_.
  void AddVoter(intptr_t slot_id,
                const FunctionKey& caller,
                const FunctionKey& target);

  // Serialises to stream in the wire format (magic + version as raw u32 LE,
  // then varints). This is the REAL encoder — round-trip tests must drive this
  // rather than hand-assembling bytes, so that a writer/reader disagreement is
  // caught instead of being masked by the test carrying its own copy of the
  // format. Format cross-checked against
  // spikes/shorebird_linkinfo_oracle/write_dd_slot_voters.py, whose output
  // their gen_snapshot accepts.
  void WriteToStream(BaseWriteStream* stream) const;

  // Number of distinct slot ids recorded.
  size_t slot_count() const { return slots_.size(); }

  // Voter indices for a given slot_id. Returns nullptr if slot_id is unknown.
  const std::vector<size_t>* voters_for_slot(intptr_t slot_id) const;

  // The contiguous voter array.
  const std::vector<SlotVoter>& voters() const { return voters_; }

  // Every slot id that has an entry, ascending. Sorted rather than exposing the
  // map directly: iteration order of the underlying unordered_map is not stable
  // across runs, and the resolution report and TSV are both per-slot output.
  std::vector<intptr_t> sorted_slot_ids() const;

 private:
  // Contiguous storage; voters_[i] is the i-th recorded SlotVoter.
  std::vector<SlotVoter> voters_;

  // slot_id → indices into voters_.
  std::unordered_map<intptr_t, std::vector<size_t>> slots_;
};

// DDSlotMapping: the resolved base→patch slot mapping.
// Produced by the closed aot-tools.dill after running the voting algorithm.
// We receive it from a file that may also contain DDSlotVoters before it.
//
// From make_unique<DDSlotMapping>(unordered_map<long,long>,
// unordered_map<long,long>): two maps. Their operator new asks for 0x50 = 80
// bytes, which is exactly two 40-byte libc++ hash tables and no other member,
// so these two maps are the whole object.
//
// Wire format, from DDSlotMapping::ReadFromStream at 0x100198fb0 (664 bytes):
//
//     N = varint
//     repeat N times:
//         a = varint;  b = varint;  c = varint
//         map_a[a] = b
//         if (c >= 1)  map_b[c] = b
//
// No magic and no version: it continues the stream DDSlotVoters left off in,
// and the disassembly reads a varint as its very first action.
//
// An earlier guess recorded here — "plausibly base_slot → patch_slot and
// patch_slot → base_slot" — is REFUTED by that loop. The two maps do not point
// at each other; they share the same value column b, so they are two different
// keys addressing one value. Whatever a and c are, they are alternative
// identities for the same b.
//
// Column semantics, traced 2026-08-24. The chain, each link measured:
//
//   1. DDTableBuilder (local to Precompiler::FinalizeIndirectStaticCallTable,
//      which is inlined into DoCompileAll) is built at 0x10021b420 with its
//      +0x10 member set from `ldr x19, [x26, #0x40]`, and skips the entire
//      table build when that pointer is null.
//   2. x26 comes from `ldr x26, [x23, #0x4b0]` at 0x10021b2a4, with x23 set by
//      `adrp x23, 0x100521000` at 0x10021b1a4 — i.e. it loads 0x1005214b0.
//   3. ShorebirdLinker::shared() loads its singleton from that exact address,
//      same page and same offset. So x26 IS the ShorebirdLinker.
//   4. ShorebirdLinker+0x40 is dd_slot_mapping_, established independently in
//      LINKER_RECON §3 from InitializeWithDDSlotMapping's own null check.
//   5. Therefore DDTableBuilder's +0x10 is a DDSlotMapping*, and the map it
//      reads at pointee+0x28 is map_b_ (map_a_ occupies 0x00..0x28).
//   6. VisitCode keys that map by the owning Function's kernel_offset_ and uses
//      the result as an index into the table it is building, tracking the
//      maximum to size it.
//
// So: b is the dd_slot (the name their own IL printer gives the field this
// indexes, via " %s<%ld> [dd_slot=%ld]"), and c is a Function's kernel_offset_.
//
// STILL NOT ESTABLISHED: what column a keys on. It maps to the same b, so it is
// a second identity for the same slot. In a base↔patch linker the obvious guess
// is "the other build's kernel_offset", and that is exactly why it is not
// written down as fact here — nothing measured so far distinguishes it from any
// other per-function identity.
class DDSlotMapping {
 public:
  // Reads a DDSlotMapping from *stream. Returns true on success.
  bool ReadFromStream(ReadStream* stream);

  size_t size() const { return map_a_.size(); }

  // Accessors exist for tests: size() alone cannot distinguish a reader that
  // put the right count of wrong pairs in the map from a correct one.
  const std::unordered_map<long, long>& map_a() const { return map_a_; }
  const std::unordered_map<long, long>& map_b() const { return map_b_; }

  // Named for what step 6 above established. The underlying map is map_b_; this
  // spelling exists so call sites read as what they mean rather than as "b".
  // Returns -1 when the function has no slot, matching VisitCode's own
  // treatment of a negative value as "skip this Code".
  long SlotForKernelOffset(long kernel_offset) const {
    auto it = map_b_.find(kernel_offset);
    return it == map_b_.end() ? -1 : it->second;
  }

 private:
  // Keyed by wire column a; value is column b, the dd_slot. Every row
  // contributes. What a keys on is not established — see above.
  std::unordered_map<long, long> map_a_;
  // Keyed by wire column c, a Function's kernel_offset_; value is the same
  // column b. Rows with c == 0 are skipped, so this is a subset of map_a_'s
  // rows under a different key. This is the map DDTableBuilder::VisitCode
  // consults. Kept named map_b_ rather than renamed to its meaning: their field
  // names are not recoverable, and inventing one would read as reproduced when
  // it is ours.
  std::unordered_map<long, long> map_b_;
};

// DDSlotResolution: the output of ResolveDDSlots. Holds the per-slot winner
// chosen by plurality vote.
//
// Layout from DWARF (Flutter.framework.dSYM, 128 bytes = 0x80):
//   +0x00  unordered_map<long, uword>       slot_to_owner_   (0x28 bytes)
//   +0x28  unordered_map<uword, long>        owner_to_slot_   (0x28 bytes)
//   +0x50  unordered_map<long, FunctionKey>  slot_to_key_     (0x28 bytes)
//   +0x78  long                              max_slot_ = -1   (8 bytes)
// Total: 3 * 0x28 + 8 = 128.  Enforced by static_assert in dd_voting.cc.
//
// Note on unordered_map<long, FunctionKey>: FunctionKey is 32 bytes, so each
// map node is larger than the other two maps' nodes. The map's bucket/chain
// overhead is still 0x28 = 40 bytes on libc++ (same as the others) because
// that is the *header* size independent of value type.
//
// owner in slot_to_owner_ is a raw FunctionPtr for regular functions and a raw
// CodePtr for allocation stubs (FACT from README §algorithm). This asymmetry
// is intentional — do not try to unify them.
class DDSlotResolution {
 public:
  DDSlotResolution() : max_slot_(-1) {}

  // Records slot→owner, owner→slot, slot→key.
  // Overwrites on collision (i.e. later votes can overwrite earlier ones;
  // the winning logic is in ResolveDDSlots, not here).
  // Bumps max_slot_ if slot > max_slot_.
  void SetSlotOwner(long slot, uword owner, const FunctionKey& key);

  // True if this resolution has recorded a winner for slot.
  bool HasSlot(long slot) const;

  // Returns the owner (FunctionPtr or CodePtr) for slot, or 0 if not found.
  uword OwnerForSlot(long slot) const;

  // Returns the stored FunctionKey for slot. Returns IsZero() key if not found.
  FunctionKey KeyForSlot(long slot) const;

  // Returns the slot for a given owner, or -1 if not found.
  long SlotForOwner(uword owner) const;

  long max_slot() const { return max_slot_; }
  size_t slot_count() const { return slot_to_owner_.size(); }

 private:
  std::unordered_map<long,  uword>       slot_to_owner_;  // @0x00
  std::unordered_map<uword, long>        owner_to_slot_;  // @0x28
  std::unordered_map<long,  FunctionKey> slot_to_key_;    // @0x50
  long                                   max_slot_;       // @0x78
};

}  // namespace dart

#endif  // RUNTIME_VM_SHOREBIRD_DD_VOTING_H_
