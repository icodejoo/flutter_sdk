// Copyright (c) 2012, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_VM_COMPILER_ASSEMBLER_OBJECT_POOL_BUILDER_H_
#define RUNTIME_VM_COMPILER_ASSEMBLER_OBJECT_POOL_BUILDER_H_

#include "platform/assert.h"
#include "platform/globals.h"
#include "vm/bitfield.h"
#include "vm/hash_map.h"

namespace dart {

class Object;

namespace compiler {

class ExternalLabel;

bool IsSameObject(const Object& a, const Object& b);

struct ObjectPoolBuilderEntry {
  enum Patchability {
    kPatchable = 0,
    kNotPatchable,
  };

  enum SnapshotBehavior {
    kSnapshotable,

    // This should never be snapshot. Typically an memory address in the current
    // process.
    kNotSnapshotable,

    // Set the value to StubCode::CallBootstrapNative() on snapshot reading.
    kResetToBootstrapNative,

    // Only used in AOT. Every switchable call site will put (`ic_data`,
    // [kTaggedObject] `code`) into the object pool. The `code` is initialized
    // (at AOT compile-time) to be [StubCode::SwitchableCallMiss].
    //
    // The extra indirection via the `code` object is removed by storing
    // (`ic_data`, [kImmediate] `entrypoint`) in the object pool instead on
    // deserialization.
    kResetToSwitchableCallMissEntryPoint,

    // Set the value to 0 on snapshot writing.
    kSetToZero,
    // Reset an arm64 lazy-native call's Smi-tagged Thread offset. A JIT
    // snapshot may be written after its trampoline was patched, while the
    // native-function entry resets to LinkNativeCall when loaded.
    kResetToBootstrapNativeThreadOffset,
  };

  enum EntryType {
    kImmediate = 0,
    kTaggedObject,
    kNativeFunction,

  // Used only during object pool building to find duplicates. Become multiple
  // kImmediate in the final pool.
#if defined(TARGET_ARCH_IS_32_BIT)
    kImmediate64,
#endif
    kImmediate128,
  };

  // flutter_hot_patcher: Shorebird's pair marker.
  //
  // Several code sequences need two pool slots to stay ADJACENT -- the
  // `ASSERT((x_index + 1) == y_index)` sites in the flow graph compiler. Their
  // linker has to keep those two slots together when it remaps a patch's pool
  // onto a base's, so the constraint has to survive into the snapshot. It does,
  // as two bits per entry, and `analyze_snapshot --dump_object_pool_link_data`
  // reports every index carrying kPairFirst.
  //
  // 🔑 Read out of their binaries, not invented:
  //   * the LAYOUT below is confirmed three independent times --
  //     `ObjectPool::NewFromBuilder` tests the type with `and #0xc; cmp #4`
  //     (gen_snapshot 0x10015d884), `Dart_DumpObjectPoolAsJson` decodes it with
  //     `ubfx w8,w8,#2,#2` (analyze_snapshot 0x10024e128), and
  //     `ObjectPoolBuilder::AddObject` splits a kImmediate128 into entries whose
  //     entry_bits are the constants 0x11 and 0x12 (gen_snapshot 0x100255684 /
  //     0x1002556a4). Type at bits 2..3 and this field at bits 0..1 is the only
  //     reading consistent with all three.
  //   * the VALUES come from the same three places: 0x11/0x12 are (first,
  //     second) of the kImmediate128 split, `LoadNativeEntry` builds an entry
  //     with entry_bits 0x9 = (first, kNativeFunction, kPatchable)
  //     (0x10024e68c), and `EmitInstanceCallAOT` writes 0x05/0x65 then 0x06
  //     (0x10027e23c / 0x10027e258).
  //
  // ⚠️ 32-bit targets keep the upstream layout. Their eight bits are already
  // full there (kImmediate64 pushes EntryType to four bits) and analyze_snapshot
  // is 64-bit only -- SUPPORT_ANALYZE_SNAPSHOT requires TARGET_ARCH_IS_64_BIT --
  // so nothing can read a 32-bit pool's pair marks anyway. What their own
  // 32-bit build does here is not observable from anything we have.
  enum PairPosition {
    kNotInPair = 0,
    kPairFirst,
    kPairSecond,
  };

#if defined(TARGET_ARCH_IS_32_BIT)
  using TypeBits = BitField<uint8_t, EntryType, 0, 4>;
#else
  using PairBits = BitField<uint8_t, PairPosition, 0, 2>;
  using TypeBits = BitField<uint8_t, EntryType, PairBits::kNextBit, 2>;
#endif
  using PatchableBit = BitField<uint8_t, Patchability, TypeBits::kNextBit, 1>;
  using SnapshotBehaviorBits =
      BitField<uint8_t, SnapshotBehavior, PatchableBit::kNextBit, 3>;

  static inline uint8_t EncodeTraits(
      EntryType type,
      Patchability patchable,
      SnapshotBehavior snapshot_behavior = SnapshotBehavior::kSnapshotable,
      PairPosition pair_position = kNotInPair) {
    return TypeBits::encode(type) | PatchableBit::encode(patchable) |
           PatchableBit::encode(patchable) |
           SnapshotBehaviorBits::encode(snapshot_behavior) |
           EncodePairPosition(pair_position);
  }

  static inline uint8_t EncodePairPosition(PairPosition pair_position) {
#if defined(TARGET_ARCH_IS_32_BIT)
    return 0;
#else
    return PairBits::encode(pair_position);
#endif
  }

  static inline PairPosition DecodePairPosition(uint8_t entry_bits) {
#if defined(TARGET_ARCH_IS_32_BIT)
    return kNotInPair;
#else
    return PairBits::decode(entry_bits);
#endif
  }

  ObjectPoolBuilderEntry() : imm128_(), entry_bits_(0), equivalence_() {}
  ObjectPoolBuilderEntry(const Object* obj,
                         Patchability patchable,
                         SnapshotBehavior snapshot_behavior = kSnapshotable,
                         PairPosition pair_position = kNotInPair)
      : ObjectPoolBuilderEntry(obj,
                               obj,
                               patchable,
                               snapshot_behavior,
                               pair_position) {}
  ObjectPoolBuilderEntry(const Object* obj,
                         const Object* eqv,
                         Patchability patchable,
                         SnapshotBehavior snapshot_behavior = kSnapshotable,
                         PairPosition pair_position = kNotInPair)
      : obj_(obj),
        entry_bits_(EncodeTraits(kTaggedObject,
                                 patchable,
                                 snapshot_behavior,
                                 pair_position)),
        equivalence_(eqv) {}
  ObjectPoolBuilderEntry(
      uword value,
      EntryType info,
      Patchability patchable,
      SnapshotBehavior snapshot_behavior = SnapshotBehavior::kSnapshotable,
      PairPosition pair_position = kNotInPair)
      : imm_(value),
        entry_bits_(
            EncodeTraits(info, patchable, snapshot_behavior, pair_position)),
        equivalence_() {}
#if defined(ARCH_IS_32_BIT)
  ObjectPoolBuilderEntry(uint64_t value, EntryType info, Patchability patchable)
      : imm64_(value),
        entry_bits_(EncodeTraits(info, patchable)),
        equivalence_() {}
#endif
  ObjectPoolBuilderEntry(simd128_value_t value,
                         EntryType info,
                         Patchability patchable)
      : imm128_(value),
        entry_bits_(EncodeTraits(info, patchable)),
        equivalence_() {}

  EntryType type() const { return TypeBits::decode(entry_bits_); }

  Patchability patchable() const { return PatchableBit::decode(entry_bits_); }

  PairPosition pair_position() const {
    return DecodePairPosition(entry_bits_);
  }

  void set_pair_position(PairPosition pair_position) {
#if !defined(TARGET_ARCH_IS_32_BIT)
    entry_bits_ = PairBits::update(pair_position, entry_bits_);
#endif
  }

  SnapshotBehavior snapshot_behavior() const {
    return SnapshotBehaviorBits::decode(entry_bits_);
  }

  union {
    const Object* obj_;
    uword imm_;
    uint64_t imm64_;
    simd128_value_t imm128_;
  };
  uint8_t entry_bits_;
  const Object* equivalence_;
};

// Pair type parameter for DirectChainedHashMap used for the constant pool.
class ObjIndexPair {
 public:
  // Typedefs needed for the DirectChainedHashMap template.
  typedef ObjectPoolBuilderEntry Key;
  typedef intptr_t Value;
  typedef ObjIndexPair Pair;

  static constexpr intptr_t kNoIndex = -1;

  ObjIndexPair()
      : key_(reinterpret_cast<uword>(nullptr),
             ObjectPoolBuilderEntry::kTaggedObject,
             ObjectPoolBuilderEntry::kPatchable),
        value_(kNoIndex) {}

  ObjIndexPair(Key key, Value value) : value_(value) {
    key_.entry_bits_ = key.entry_bits_;
    if (key.type() == ObjectPoolBuilderEntry::kTaggedObject) {
      key_.obj_ = key.obj_;
      key_.equivalence_ = key.equivalence_;
    } else if (key.type() == ObjectPoolBuilderEntry::kImmediate128) {
      key_.imm128_ = key.imm128_;
#if defined(TARGET_ARCH_IS_32_BIT)
    } else if (key.type() == ObjectPoolBuilderEntry::kImmediate64) {
      key_.imm64_ = key.imm64_;
#endif
    } else {
      key_.imm_ = key.imm_;
    }
  }

  static Key KeyOf(Pair kv) { return kv.key_; }

  static Value ValueOf(Pair kv) { return kv.value_; }

  static uword Hash(Key key);

  static inline bool IsKeyEqual(Pair kv, Key key) {
    if (kv.key_.entry_bits_ != key.entry_bits_) return false;
    if (kv.key_.type() == ObjectPoolBuilderEntry::kTaggedObject) {
      return IsSameObject(*kv.key_.obj_, *key.obj_) &&
             IsSameObject(*kv.key_.equivalence_, *key.equivalence_);
    }
    if (kv.key_.type() == ObjectPoolBuilderEntry::kImmediate128) {
      return (kv.key_.imm128_.int_storage[0] == key.imm128_.int_storage[0]) &&
             (kv.key_.imm128_.int_storage[1] == key.imm128_.int_storage[1]) &&
             (kv.key_.imm128_.int_storage[2] == key.imm128_.int_storage[2]) &&
             (kv.key_.imm128_.int_storage[3] == key.imm128_.int_storage[3]);
    }
#if defined(TARGET_ARCH_IS_32_BIT)
    if (kv.key_.type() == ObjectPoolBuilderEntry::kImmediate64) {
      return kv.key_.imm64_ == key.imm64_;
    }
#endif
    return kv.key_.imm_ == key.imm_;
  }

 private:
  Key key_;
  Value value_;
};

class ObjectPoolBuilder : public ValueObject {
 public:
  // When generating AOT code in the bare instructions mode we might use a two
  // stage process of forming the pool - first accumulate objects in the
  // intermediary pool and then commit them into the global pool at the
  // end of a successful compilation. Here [parent] is the pool into which
  // we are going to commit objects.
  // See PrecompileParsedFunctionHelper::Compile for more information.
  explicit ObjectPoolBuilder(ObjectPoolBuilder* parent = nullptr)
      : parent_(parent),
        base_index_(parent != nullptr ? parent->CurrentLength() : 0),
        zone_(nullptr) {}

  ~ObjectPoolBuilder() {
    if (zone_ != nullptr) {
      Reset();
      zone_ = nullptr;
    }
  }

  // Clears all existing entries in this object pool builder.
  //
  // Note: Any code which has been compiled via this builder might use offsets
  // into the pool which are not correct anymore.
  void Reset();

  // Initialize this object pool builder with a [zone].
  //
  // Any objects added later on will be referenced using handles from [zone].
  void InitializeWithZone(Zone* zone) {
    ASSERT(object_pool_.length() == 0);
    ASSERT(zone_ == nullptr && zone != nullptr);
    zone_ = zone;
  }

  // flutter_hot_patcher: `pair_position` is the fourth argument because that is
  // where the information has to enter -- the mark lives in the entry's own
  // entry_bits and their EmitInstanceCallAOT writes it as part of the constant
  // it stores there (0x05/0x65 then 0x06). Their spelling of this parameter is
  // NOT observable: AddObject(const Object&, ...) is inlined into every caller
  // in their gen_snapshot, and only AddObject(ObjectPoolBuilderEntry) has a
  // symbol. Same class of declared interface deviation as LinkOracle::Install.
  intptr_t AddObject(
      const Object& obj,
      ObjectPoolBuilderEntry::Patchability patchable =
          ObjectPoolBuilderEntry::kNotPatchable,
      ObjectPoolBuilderEntry::SnapshotBehavior snapshot_behavior =
          ObjectPoolBuilderEntry::kSnapshotable,
      ObjectPoolBuilderEntry::PairPosition pair_position =
          ObjectPoolBuilderEntry::kNotInPair);
  intptr_t AddImmediate(
      uword imm,
      ObjectPoolBuilderEntry::Patchability patchable =
          ObjectPoolBuilderEntry::kNotPatchable,
      ObjectPoolBuilderEntry::SnapshotBehavior snapshotability =
          ObjectPoolBuilderEntry::kSnapshotable,
      ObjectPoolBuilderEntry::PairPosition pair_position =
          ObjectPoolBuilderEntry::kNotInPair);
  intptr_t AddImmediate64(uint64_t imm);
  intptr_t AddImmediate128(simd128_value_t imm);

  intptr_t FindObject(
      const Object& obj,
      ObjectPoolBuilderEntry::Patchability patchable =
          ObjectPoolBuilderEntry::kNotPatchable,
      ObjectPoolBuilderEntry::SnapshotBehavior snapshot_behavior =
          ObjectPoolBuilderEntry::kSnapshotable);
  intptr_t FindObject(const Object& obj, const Object& equivalence);
  intptr_t FindImmediate(uword imm);
  intptr_t FindImmediate64(uint64_t imm);
  intptr_t FindImmediate128(simd128_value_t imm);
  intptr_t FindNativeFunction(const ExternalLabel* label,
                              ObjectPoolBuilderEntry::Patchability patchable);

  intptr_t CurrentLength() const {
    return object_pool_.length() + used_from_parent_.length();
  }
  ObjectPoolBuilderEntry& EntryAt(intptr_t i) {
    if (i < used_from_parent_.length()) {
      return parent_->EntryAt(used_from_parent_[i]);
    }
    return object_pool_[i - used_from_parent_.length()];
  }
  const ObjectPoolBuilderEntry& EntryAt(intptr_t i) const {
    if (i < used_from_parent_.length()) {
      return parent_->EntryAt(used_from_parent_[i]);
    }
    return object_pool_[i - used_from_parent_.length()];
  }

  intptr_t AddObject(ObjectPoolBuilderEntry entry);

  // Try appending all entries from this pool into the parent pool.
  // This might fail if parent pool was modified invalidating indices which
  // we produced. In this case this function will return false.
  bool TryCommitToParent();

  bool HasParent() const { return parent_ != nullptr; }

 private:
  intptr_t FindObject(ObjectPoolBuilderEntry entry);

  // Parent pool into which all entries from this pool will be added at
  // the end of the successful compilation.
  ObjectPoolBuilder* const parent_;

  // Base index at which entries will be inserted into the parent pool.
  // Should be equal to parent_->CurrentLength() - but is cached here
  // to detect cases when parent pool grows due to nested code generations.
  const intptr_t base_index_;

  GrowableArray<intptr_t> used_from_parent_;

  // Objects and jump targets.
  GrowableArray<ObjectPoolBuilderEntry> object_pool_;

  // Hashmap for fast lookup in object pool.
  DirectChainedHashMap<ObjIndexPair> object_pool_index_table_;

  // The zone used for allocating the handles we keep in the map and array (or
  // nullptr, in which case allocations happen using the zone active at the
  // point of insertion).
  Zone* zone_;
};

}  // namespace compiler

}  // namespace dart

#endif  // RUNTIME_VM_COMPILER_ASSEMBLER_OBJECT_POOL_BUILDER_H_
