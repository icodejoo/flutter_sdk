// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/link_info.h"

#include <string>
#include <vector>

#include "vm/compiler/assembler/object_pool_builder.h"
#include "vm/datastream.h"
#include "vm/dart_api_impl.h"
#include "vm/shorebird/field_hasher.h"
#include "vm/symbols.h"
#include "vm/unit_test.h"

namespace dart {

// The object pool link info format, recovered once CodeInfo's field list came
// out of the engine dSYM.
//
// The judge that matters is not in this file: it is their own two artifacts,
// which parse to the byte with nothing left over, checked by
// op_link_info_check.sh in the spike. Their artifacts cannot live in this
// repository -- origin is public and they are Shorebird's build output -- so
// what is here is the half that can: that our reader and writer are inverses,
// and that malformed input is declined rather than trusted.

static std::unique_ptr<ObjectPoolLinkInfo> RoundTrip(
    const ObjectPoolLinkInfo& in,
    intptr_t* out_bytes) {
  MallocWriteStream out(/*initial_size=*/256);
  in.WriteToStream(&out);
  *out_bytes = out.bytes_written();
  ReadStream rs(out.buffer(), out.bytes_written());
  return ObjectPoolLinkInfo::ReadFromStream(&rs);
}

VM_UNIT_TEST_CASE(ObjectPoolLinkInfo_RoundTrip) {
  // Shaped like theirs: 40-character hex hashes, some records with no indices
  // and some with several. Both cases occur in their own file (691 of 1380
  // records carry self indices, 874 carry subgraph indices), and a reader that
  // mishandles the empty case desynchronises on the very next record.
  const std::string a(40, 'a');
  const std::string b(40, 'b');
  std::vector<CodeInfo> codes;
  codes.emplace_back(a, b, std::vector<uintptr_t>{},
                     std::vector<uintptr_t>{});
  codes.emplace_back(b, a, std::vector<uintptr_t>{25, 27, 1405},
                     std::vector<uintptr_t>{0});
  codes.emplace_back(a, a, std::vector<uintptr_t>{1420},
                     std::vector<uintptr_t>{7, 9});

  const ObjectPoolLinkInfo in(codes, std::vector<int32_t>{25, 27, 1405},
                              /*num_pool_entries=*/1421);

  intptr_t bytes = 0;
  std::unique_ptr<ObjectPoolLinkInfo> out = RoundTrip(in, &bytes);
  EXPECT(out != nullptr);
  if (out == nullptr) return;

  EXPECT_EQ(static_cast<size_t>(3), out->codes().size());
  EXPECT(out->codes()[0] == codes[0]);
  EXPECT(out->codes()[1] == codes[1]);
  EXPECT(out->codes()[2] == codes[2]);
  EXPECT_EQ(static_cast<size_t>(3), out->pair_constraints().size());
  EXPECT_EQ(static_cast<int32_t>(1405), out->pair_constraints()[2]);
  EXPECT_EQ(static_cast<intptr_t>(1421), out->num_pool_entries());
}

// The trailing pool size is last, not first. A reader that stopped after the
// records would still satisfy every assertion above, so this pins the position
// by making the value the only thing that distinguishes two otherwise
// identical files.
VM_UNIT_TEST_CASE(ObjectPoolLinkInfo_PoolSizeIsATrailer) {
  const std::string h(40, 'c');
  std::vector<CodeInfo> codes;
  codes.emplace_back(h, h, std::vector<uintptr_t>{1},
                     std::vector<uintptr_t>{2});

  intptr_t bytes_small = 0;
  intptr_t bytes_large = 0;
  std::unique_ptr<ObjectPoolLinkInfo> small =
      RoundTrip(ObjectPoolLinkInfo(codes, {}, 1), &bytes_small);
  std::unique_ptr<ObjectPoolLinkInfo> large =
      RoundTrip(ObjectPoolLinkInfo(codes, {}, 1421), &bytes_large);
  EXPECT(small != nullptr);
  EXPECT(large != nullptr);
  if (small == nullptr || large == nullptr) return;

  EXPECT_EQ(static_cast<intptr_t>(1), small->num_pool_entries());
  EXPECT_EQ(static_cast<intptr_t>(1421), large->num_pool_entries());
  // 1421 needs two varint bytes where 1 needs one, and the difference has to
  // show up in the encoding rather than being silently dropped.
  EXPECT_EQ(bytes_small + 1, bytes_large);
}

// Every string in their file is 40 hex characters. The reader must not depend
// on that -- the width is not in the format -- so an empty hash and a long one
// both have to survive the trip.
VM_UNIT_TEST_CASE(ObjectPoolLinkInfo_HashWidthIsNotAssumed) {
  std::vector<CodeInfo> codes;
  codes.emplace_back("", std::string(64, 'f'), std::vector<uintptr_t>{},
                     std::vector<uintptr_t>{});

  intptr_t bytes = 0;
  std::unique_ptr<ObjectPoolLinkInfo> out =
      RoundTrip(ObjectPoolLinkInfo(codes, {}, 0), &bytes);
  EXPECT(out != nullptr);
  if (out == nullptr) return;
  EXPECT(out->codes()[0].self_hash_.empty());
  EXPECT_EQ(static_cast<size_t>(64), out->codes()[0].op_subgraph_hash_.size());
}

// Truncation at every length must decline, not crash and not half-succeed.
// The bounds inside ReadStream are ASSERTs and compile out of release, so an
// unchecked count reaches reserve() with whatever the file said -- that is how
// a four-byte file once asked for 1.92 TB.
VM_UNIT_TEST_CASE(ObjectPoolLinkInfo_DeclinesTruncatedInput) {
  const std::string h(40, 'd');
  std::vector<CodeInfo> codes;
  codes.emplace_back(h, h, std::vector<uintptr_t>{1, 2},
                     std::vector<uintptr_t>{3});
  const ObjectPoolLinkInfo in(codes, std::vector<int32_t>{4}, 99);

  MallocWriteStream out(/*initial_size=*/256);
  in.WriteToStream(&out);
  const intptr_t full = out.bytes_written();
  EXPECT(full > 0);

  intptr_t declined = 0;
  for (intptr_t n = 0; n < full; n++) {
    ReadStream rs(out.buffer(), n);
    if (ObjectPoolLinkInfo::ReadFromStream(&rs) == nullptr) declined++;
  }
  // Every proper prefix. Not "most": a prefix that parses is a prefix that
  // invented a record.
  EXPECT_EQ(full, declined);

  // And the untruncated one still parses, so the loop above is not passing
  // because the reader rejects everything.
  ReadStream rs(out.buffer(), full);
  EXPECT(ObjectPoolLinkInfo::ReadFromStream(&rs) != nullptr);
}

VM_UNIT_TEST_CASE(ObjectPoolLinkInfo_DeclinesGarbage) {
  uint8_t garbage[64];
  memset(garbage, 0xa5, sizeof(garbage));
  ReadStream rs(garbage, sizeof(garbage));
  EXPECT(ObjectPoolLinkInfo::ReadFromStream(&rs) == nullptr);

  ReadStream empty(garbage, 0);
  EXPECT(ObjectPoolLinkInfo::ReadFromStream(&empty) == nullptr);
}

// Sha256Hash is their name for it, and their own values are 40 hex characters
// -- SHA-1's width, not SHA-256's. Reproduced as they have it: the class does
// not police the width, so this records that it does not.
VM_UNIT_TEST_CASE(Sha256Hash_RoundTripDoesNotPoliceWidth) {
  const Sha256Hash forty(std::string(40, 'e'));
  MallocWriteStream out(/*initial_size=*/64);
  forty.WriteToStream(&out);

  ReadStream rs(out.buffer(), out.bytes_written());
  Sha256Hash back;
  EXPECT(back.ReadFromStream(&rs));
  EXPECT(back == forty);
  EXPECT_EQ(static_cast<size_t>(40), back.value().size());
}

// Their link_info.h:141 -- two intptr_t, in this order.
VM_UNIT_TEST_CASE(IntervalInfo_LayoutMatchesTheirs) {
  static_assert(sizeof(IntervalInfo) == 2 * sizeof(intptr_t),
                "IntervalInfo is 0x10 bytes in their DWARF");
  EXPECT_EQ(static_cast<size_t>(0x10), sizeof(IntervalInfo));
  EXPECT_EQ(static_cast<size_t>(0x00), offsetof(IntervalInfo, start_));
  EXPECT_EQ(static_cast<size_t>(0x08), offsetof(IntervalInfo, end_));

  const IntervalInfo interval(3, 9);
  EXPECT_EQ(static_cast<intptr_t>(3), interval.start_);
  EXPECT_EQ(static_cast<intptr_t>(9), interval.end_);
}


// Copied from profiler_test.cc, where these are file-local statics. The three
// tests below need one real Field, and this is the shortest way to get one.
//
// ⚠️ It carries a precondition with it: TransitionVMToNative requires the
// thread to be in kThreadInVM, so every caller must be an
// ISOLATE_UNIT_TEST_CASE, which is what profiler_test.cc's callers are. Under
// TEST_CASE the body runs in kThreadNative (unit_test.h:70 says so outright,
// and its expansion ends in a TransitionVMToNative of its own), so the
// transition here is from a state the thread is not in. safepoint.h:395 asserts
// exactly that and it is compiled out of release -- which is why these three
// read as passing everywhere the tests are actually run.
static LibraryPtr LoadFieldTestScript(const char* script) {
  Dart_Handle api_lib;
  {
    TransitionVMToNative transition(Thread::Current());
    api_lib = TestCase::LoadTestScript(script, nullptr);
    EXPECT_VALID(api_lib);
  }
  Library& lib = Library::Handle();
  lib ^= Api::UnwrapHandle(api_lib);
  return lib.ptr();
}

static FieldPtr LookupTestField(const Library& lib,
                                const char* class_name,
                                const char* field_name) {
  Thread* thread = Thread::Current();
  const Class& cls = Class::Handle(lib.LookupClassAllowPrivate(
      String::Handle(Symbols::New(thread, class_name))));
  EXPECT(!cls.IsNull());
  const Field& field = Field::Handle(
      cls.LookupField(String::Handle(String::New(field_name))));
  EXPECT(!field.IsNull());
  return field.ptr();
}

// One class, one field -- everything these tests need.
static const char* kFieldHasherScript =
    "class Holder {\n"
    "  var alpha;\n"
    "}\n"
    "main() => Holder();\n";

// ---------------------------------------------------------------------------
// FieldHasher
//
// The producer's output is already checked against theirs entry by entry, so
// what these pin is the one thing that check cannot see going wrong quietly:
// the duplicate suffix. Their field table has 93 names that each appear twice,
// and if the suffix incremented instead of repeating, or if the state were
// per-call, the dump would still have the right number of entries.
// ---------------------------------------------------------------------------

// The suffix repeats " 1"; it does not count. Asking twice is the whole test,
// because their DuplicateAwareHash takes a Field and nothing else -- the
// occurrence count has to come from the hasher's own state, so the same field
// asked twice must answer differently.
ISOLATE_UNIT_TEST_CASE(FieldHasher_DuplicateSuffixRepeatsRatherThanCounts) {
  const Library& lib = Library::Handle(LoadFieldTestScript(kFieldHasherScript));
  const Field& alpha =
      Field::Handle(LookupTestField(lib, "Holder", "alpha"));

  FieldHasher hasher;
  const std::string first = hasher.DuplicateAwareHash(alpha);
  const std::string second = hasher.DuplicateAwareHash(alpha);
  const std::string third = hasher.DuplicateAwareHash(alpha);

  // "Holder.alpha <kind_bits>" then one " 1" per occurrence.
  const std::string prefix = "Holder.alpha ";
  EXPECT(first.compare(0, prefix.size(), prefix) == 0);
  EXPECT_STREQ((first + " 1").c_str(), second.c_str());
  EXPECT_STREQ((second + " 1").c_str(), third.c_str());
  // Repeating, not counting: no occurrence index ever appears.
  EXPECT(second.find(" 2") == std::string::npos);
}

// Two hashers do not share state. Their signature gives no way to reset, so if
// the count lived in a function-local static instead of the object, a second
// dump in the same process would inherit the first one's suffixes.
ISOLATE_UNIT_TEST_CASE(FieldHasher_StateIsPerInstance) {
  const Library& lib = Library::Handle(LoadFieldTestScript(kFieldHasherScript));
  const Field& alpha =
      Field::Handle(LookupTestField(lib, "Holder", "alpha"));

  FieldHasher one;
  FieldHasher two;
  EXPECT_STREQ(one.DuplicateAwareHash(alpha).c_str(),
               two.DuplicateAwareHash(alpha).c_str());
}

// The qualified name is the duplicate key and the hash's prefix, and the
// producer also needs the bare field name for its FieldInfo entry. Deriving
// both from one place is the point of exposing them.
ISOLATE_UNIT_TEST_CASE(FieldHasher_QualifiedNameIsOwnerDotField) {
  const Library& lib = Library::Handle(LoadFieldTestScript(kFieldHasherScript));
  const Field& alpha =
      Field::Handle(LookupTestField(lib, "Holder", "alpha"));

  EXPECT_STREQ("Holder.alpha", FieldHasher::QualifiedName(alpha).c_str());
  EXPECT_STREQ("alpha", FieldHasher::ScrubbedFieldName(alpha).c_str());
}

#if !defined(TARGET_ARCH_IS_32_BIT)
// The pair marks that ObjectPoolLinkInfo's `pair_constraints` are made of.
//
// 🔑 These assert BYTES, not a round trip. Every constant below was read out of
// a Shorebird binary, so a layout that merely round-trips with itself would
// still be wrong -- which is exactly how this field could have gone into the two
// spare HIGH bits of upstream's four-bit TypeBits instead of the two low ones
// with nothing in this tree noticing.
//
//   0x09  Assembler::LoadNativeEntry's entry     gen_snapshot 0x10024e68c
//   0x05  EmitInstanceCallAOT's stub, JIT arm    gen_snapshot 0x10027e22c
//   0x65  ... and its precompiled arm            gen_snapshot 0x10027e230
//   0x06  EmitInstanceCallAOT's data             gen_snapshot 0x10027e204
//   0x11  AddObject's kImmediate128 low half     gen_snapshot 0x100255684
//   0x12  ... and its high half                  gen_snapshot 0x1002556a4
VM_UNIT_TEST_CASE(ObjectPoolPairPosition_EntryBitsMatchTheirConstants) {
  using Entry = compiler::ObjectPoolBuilderEntry;

  EXPECT_EQ(0x09, Entry::EncodeTraits(Entry::kNativeFunction, Entry::kPatchable,
                                      Entry::kSnapshotable, Entry::kPairFirst));
  EXPECT_EQ(0x05, Entry::EncodeTraits(Entry::kTaggedObject, Entry::kPatchable,
                                      Entry::kSnapshotable, Entry::kPairFirst));
  EXPECT_EQ(0x65, Entry::EncodeTraits(
                      Entry::kTaggedObject, Entry::kPatchable,
                      Entry::kResetToSwitchableCallMissEntryPoint,
                      Entry::kPairFirst));
  EXPECT_EQ(0x06, Entry::EncodeTraits(Entry::kTaggedObject, Entry::kPatchable,
                                      Entry::kSnapshotable,
                                      Entry::kPairSecond));
  EXPECT_EQ(0x11, Entry::EncodeTraits(Entry::kImmediate, Entry::kNotPatchable,
                                      Entry::kSnapshotable,
                                      Entry::kPairFirst));
  EXPECT_EQ(0x12, Entry::EncodeTraits(Entry::kImmediate, Entry::kNotPatchable,
                                      Entry::kSnapshotable,
                                      Entry::kPairSecond));

  // Their two readers of the same byte: NewFromBuilder's `and #0xc; cmp #4`
  // for the type, GetObjectPoolLinkInfo's `and #3; cmp #1` for the mark.
  EXPECT_EQ(0x04, 0x05 & 0x0c);
  EXPECT_EQ(0x01, 0x05 & 0x03);
  EXPECT_EQ(Entry::kPairFirst, Entry::DecodePairPosition(0x09));
  EXPECT_EQ(Entry::kPairSecond, Entry::DecodePairPosition(0x12));
  EXPECT_EQ(Entry::kNotInPair, Entry::DecodePairPosition(0x14));
}

// The mark must not disturb what was already in the byte.
VM_UNIT_TEST_CASE(ObjectPoolPairPosition_LeavesTheOtherFieldsAlone) {
  using Entry = compiler::ObjectPoolBuilderEntry;
  for (int type = 0; type <= 2; type++) {
    for (int patch = 0; patch <= 1; patch++) {
      for (int behavior = 0;
           behavior <= Entry::kResetToBootstrapNativeThreadOffset;
           behavior++) {
        for (int pair = 0; pair <= 2; pair++) {
          const uint8_t bits =
              Entry::EncodeTraits(static_cast<Entry::EntryType>(type),
                                  static_cast<Entry::Patchability>(patch),
                                  static_cast<Entry::SnapshotBehavior>(behavior),
                                  static_cast<Entry::PairPosition>(pair));
          EXPECT_EQ(type, static_cast<int>(Entry::TypeBits::decode(bits)));
          EXPECT_EQ(patch, static_cast<int>(Entry::PatchableBit::decode(bits)));
          EXPECT_EQ(behavior, static_cast<int>(
                                  Entry::SnapshotBehaviorBits::decode(bits)));
          EXPECT_EQ(pair, static_cast<int>(Entry::DecodePairPosition(bits)));
        }
      }
    }
  }
}

// set_pair_position rewrites only its own two bits, which is what AddObject's
// `and w8,#0xfc; orr w8,#0x2` does at gen_snapshot 0x100255618.
VM_UNIT_TEST_CASE(ObjectPoolPairPosition_SetIsInPlace) {
  using Entry = compiler::ObjectPoolBuilderEntry;
  Entry entry(static_cast<uword>(7), Entry::kImmediate, Entry::kNotPatchable,
              Entry::kResetToBootstrapNative);
  const uint8_t before = entry.entry_bits_;
  EXPECT_EQ(Entry::kNotInPair, entry.pair_position());
  entry.set_pair_position(Entry::kPairSecond);
  EXPECT_EQ(Entry::kPairSecond, entry.pair_position());
  EXPECT_EQ(before & 0xfc, entry.entry_bits_ & 0xfc);
  EXPECT_EQ(Entry::kImmediate, entry.type());
  EXPECT_EQ(Entry::kResetToBootstrapNative, entry.snapshot_behavior());
}
#endif  // !defined(TARGET_ARCH_IS_32_BIT)

}  // namespace dart
