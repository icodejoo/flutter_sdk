// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/linker.h"

#include <utility>
#include <vector>

#include "vm/datastream.h"
#include "vm/unit_test.h"

namespace dart {

// shared() must return the same address on repeated calls.
VM_UNIT_TEST_CASE(ShorebirdLinker_SharedReturnsSingleton) {
  ShorebirdLinker* a = ShorebirdLinker::shared();
  ShorebirdLinker* b = ShorebirdLinker::shared();
  EXPECT(a != nullptr);
  EXPECT_EQ(a, b);
}

// A fresh singleton has no link info stored yet.
VM_UNIT_TEST_CASE(ShorebirdLinker_FreshHasNullSlots) {
  ShorebirdLinker* linker = ShorebirdLinker::shared();
  EXPECT(linker->base_class_table() == nullptr);
  EXPECT(linker->patch_class_table() == nullptr);
  EXPECT(linker->base_field_table() == nullptr);
  EXPECT(linker->base_dispatch_table() == nullptr);
}

// Reader smoke tests.
//
// These exercise ONLY the null-path guard. They deliberately do not go through
// the singleton (see the plan's "Singleton state leaks across tests" rule): a
// reader test that called Initialize* would mutate process-wide state that
// every later test in the same process observes.
//
// Scope honesty: the null path returns before any decoding happens, so these
// tests say nothing about whether the decoder is correct. A reader that returned
// the right number of wrong entries, or one that stopped early, would pass all
// three. The decoder's real oracle is the round-trip test in Task 3.
//
// The explicit static_cast<const char*> is required, not stylistic:
// ReadClassTableLinkInfo is overloaded on (const char*) and (ReadStream*), so a
// bare nullptr is ambiguous and does not compile.
VM_UNIT_TEST_CASE(ReadClassTableLinkInfo_NullPathReturnsEmpty) {
  std::unique_ptr<ClassTableLinkInfo> result =
      ReadClassTableLinkInfo(static_cast<const char*>(nullptr));
  EXPECT(result != nullptr);
  EXPECT_EQ(static_cast<size_t>(0), result->classes().size());
  EXPECT_EQ(static_cast<intptr_t>(0), result->num_cids());
}

VM_UNIT_TEST_CASE(ReadFieldTableLinkInfo_NullPathReturnsEmpty) {
  std::unique_ptr<FieldTableLinkInfo> result =
      ReadFieldTableLinkInfo(static_cast<const char*>(nullptr));
  EXPECT(result != nullptr);
  EXPECT_EQ(static_cast<size_t>(0), result->fields().size());
  EXPECT_EQ(static_cast<intptr_t>(0), result->max_field_id());
}

VM_UNIT_TEST_CASE(ReadDispatchTableLinkInfo_NullPathReturnsEmpty) {
  std::unique_ptr<DispatchTableLinkInfo> result =
      ReadDispatchTableLinkInfo(static_cast<const char*>(nullptr));
  EXPECT(result != nullptr);
  EXPECT_EQ(static_cast<size_t>(0), result->selectors().size());
}

// ---------------------------------------------------------------------------
// Round-trip tests: real encoder -> bytes -> real decoder.
//
// These are the first tests in this file that actually exercise the decoder.
// Three deliberate properties:
//
//   1. The bytes come from the REAL encoder (WriteToStream), never hand-rolled
//      here. Hand-encoding would compare the reader against this file's copy of
//      the format and would still pass if the production writer disagreed --
//      which is the one bug a round-trip exists to catch.
//   2. Nothing goes through ShorebirdLinker::shared(). The singleton is
//      process-wide, so a test that stored into it would leak state into every
//      later test in the same process and make results order-dependent.
//   3. Assertions are field-by-field, including the trailing scalars. A
//      count-only assertion passes on a decoder that returns the right number
//      of wrong entries.
//
// No file callbacks are involved, so these run correctly with no isolate.
// ---------------------------------------------------------------------------

VM_UNIT_TEST_CASE(RoundTrip_ClassTableLinkInfo) {
  std::vector<ClassInfo> classes = {
      ClassInfo{1, "String", "12345671"},
      ClassInfo{7, "Function", "9096549271"},
      // Duplicate scrubbed name: the hashes differ only by occurrence index,
      // so a decoder that mixed up entries would still produce plausible data.
      ClassInfo{42, "Function", "9096549272"},
  };
  const intptr_t num_cids = 500;
  ClassTableLinkInfo original(classes, num_cids);

  MallocWriteStream ws(1 * MB);
  original.WriteToStream(&ws);  // the real encoder

  ReadStream rs(ws.buffer(), ws.bytes_written());
  std::unique_ptr<ClassTableLinkInfo> parsed = ReadClassTableLinkInfo(&rs);
  EXPECT(parsed != nullptr);

  EXPECT_EQ(classes.size(), parsed->classes().size());
  for (intptr_t i = 0; i < static_cast<intptr_t>(classes.size()); i++) {
    EXPECT_EQ(classes[i].cid, parsed->classes()[i].cid);
    EXPECT_STREQ(classes[i].name.c_str(), parsed->classes()[i].name.c_str());
    EXPECT_STREQ(classes[i].hash.c_str(), parsed->classes()[i].hash.c_str());
  }
  // The assertion a read-until-EOF parser fails.
  EXPECT_EQ(num_cids, parsed->num_cids());
  // The decoder must have consumed the whole buffer and nothing more.
  EXPECT_EQ(static_cast<intptr_t>(0), rs.PendingBytes());
}

// num_cids is deliberately far from the entry count, so a decoder that confused
// the trailer for an entry (or dropped it) cannot coincidentally look right.
VM_UNIT_TEST_CASE(RoundTrip_ClassTableLinkInfo_TrailingNumCidsIsPreserved) {
  std::vector<ClassInfo> one_class = {ClassInfo{3, "int", "11111111"}};
  const intptr_t num_cids = 999;
  ClassTableLinkInfo original(one_class, num_cids);

  MallocWriteStream ws(1 * MB);
  original.WriteToStream(&ws);

  ReadStream rs(ws.buffer(), ws.bytes_written());
  std::unique_ptr<ClassTableLinkInfo> parsed = ReadClassTableLinkInfo(&rs);

  EXPECT_EQ(static_cast<size_t>(1), parsed->classes().size());
  EXPECT_EQ(static_cast<intptr_t>(999), parsed->num_cids());
  EXPECT_EQ(static_cast<intptr_t>(0), rs.PendingBytes());
}

VM_UNIT_TEST_CASE(RoundTrip_FieldTableLinkInfo) {
  std::vector<FieldInfo> fields = {
      FieldInfo{0, "_identityHashCode", "Object._identityHashCode 3 1"},
      FieldInfo{1, "_uri", "Library._uri 3 1"},
      // Duplicate: their encoding repeats " 1" rather than incrementing.
      FieldInfo{2, "_uri", "Library._uri 3 1 1"},
  };
  const intptr_t max_field_id = 1023;
  FieldTableLinkInfo original(fields, max_field_id);

  MallocWriteStream ws(1 * MB);
  original.WriteToStream(&ws);

  ReadStream rs(ws.buffer(), ws.bytes_written());
  std::unique_ptr<FieldTableLinkInfo> parsed = ReadFieldTableLinkInfo(&rs);
  EXPECT(parsed != nullptr);

  EXPECT_EQ(fields.size(), parsed->fields().size());
  for (intptr_t i = 0; i < static_cast<intptr_t>(fields.size()); i++) {
    EXPECT_EQ(fields[i].id, parsed->fields()[i].id);
    EXPECT_STREQ(fields[i].name.c_str(), parsed->fields()[i].name.c_str());
    EXPECT_STREQ(fields[i].hash.c_str(), parsed->fields()[i].hash.c_str());
  }
  EXPECT_EQ(max_field_id, parsed->max_field_id());
  EXPECT_EQ(static_cast<intptr_t>(0), rs.PendingBytes());
}

VM_UNIT_TEST_CASE(RoundTrip_FieldTableLinkInfo_TrailingMaxFieldIdIsPreserved) {
  std::vector<FieldInfo> one_field = {FieldInfo{5, "x", "Foo.x 1 1"}};
  const intptr_t max_field_id = 888;
  FieldTableLinkInfo original(one_field, max_field_id);

  MallocWriteStream ws(1 * MB);
  original.WriteToStream(&ws);

  ReadStream rs(ws.buffer(), ws.bytes_written());
  std::unique_ptr<FieldTableLinkInfo> parsed = ReadFieldTableLinkInfo(&rs);

  EXPECT_EQ(static_cast<size_t>(1), parsed->fields().size());
  EXPECT_EQ(static_cast<intptr_t>(888), parsed->max_field_id());
  EXPECT_EQ(static_cast<intptr_t>(0), rs.PendingBytes());
}

// DispatchTableLinkInfo has no trailing scalar; the nested per-row ranges array
// is the complexity worth testing. Rows with zero, one and several ranges all
// appear, so an off-by-one in the inner loop cannot pass.
VM_UNIT_TEST_CASE(RoundTrip_DispatchTableLinkInfo) {
  std::vector<SelectorRowInfo> selectors = {
      SelectorRowInfo{0, "", {}},
      SelectorRowInfo{256, "abc", {{10, 20}}},
      SelectorRowInfo{512, "", {{1, 5}, {100, 200}, {999, 1000}}},
  };
  DispatchTableLinkInfo original(selectors);

  MallocWriteStream ws(1 * MB);
  original.WriteToStream(&ws);

  ReadStream rs(ws.buffer(), ws.bytes_written());
  std::unique_ptr<DispatchTableLinkInfo> parsed =
      ReadDispatchTableLinkInfo(&rs);
  EXPECT(parsed != nullptr);

  EXPECT_EQ(selectors.size(), parsed->selectors().size());
  for (intptr_t i = 0; i < static_cast<intptr_t>(selectors.size()); i++) {
    const SelectorRowInfo& want = selectors[i];
    const SelectorRowInfo& got = parsed->selectors()[i];
    EXPECT_EQ(want.offset, got.offset);
    EXPECT_STREQ(want.hash.c_str(), got.hash.c_str());
    EXPECT_EQ(want.ranges.size(), got.ranges.size());
    for (intptr_t j = 0; j < static_cast<intptr_t>(want.ranges.size()); j++) {
      EXPECT_EQ(want.ranges[j].first, got.ranges[j].first);
      EXPECT_EQ(want.ranges[j].second, got.ranges[j].second);
    }
  }
  EXPECT_EQ(static_cast<intptr_t>(0), rs.PendingBytes());
}

}  // namespace dart
