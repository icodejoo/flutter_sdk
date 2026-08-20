// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/linker.h"

#include <cstdio>
#include <utility>
#include <vector>

#include "platform/utils.h"
#include "vm/datastream.h"
#include "vm/os.h"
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

// ---------------------------------------------------------------------------
// File-path reader tests, and the singleton actually holding what was read.
//
// WriteToFile needs Dart's file open/write/close callbacks, which no
// VM_UNIT_TEST_CASE registers, so these write bytes with plain stdio. The
// ENCODER is still the real one (WriteToStream) -- only the file write is done
// directly, so the wire format is never re-implemented here.
// ---------------------------------------------------------------------------

namespace {

// Per-process temp path, so concurrent runs cannot collide.
void MakeTempPath(char* out, intptr_t out_len, const char* tag) {
  Utils::SNPrint(out, out_len, "/tmp/fhp_linker_%s_%" Pd ".bin", tag,
                 OS::ProcessId());
}

bool WriteBytesToPath(const char* path, const void* data, intptr_t len) {
  FILE* f = fopen(path, "wb");
  if (f == nullptr) return false;
  const bool wrote =
      (len == 0) ||
      (fwrite(data, 1, static_cast<size_t>(len), f) ==
       static_cast<size_t>(len));
  fclose(f);
  return wrote;
}

}  // namespace

// POSITIVE half of the observable assertion: after reading a real file, the
// singleton holds exactly what that file contained. The null->populated
// transition is checked in one test so it carries its own baseline.
//
// NOTE: this mutates the process-wide singleton, so it must run in its own
// process -- which is how this harness is driven (one named test per
// invocation). It would otherwise perturb ShorebirdLinker_FreshHasNullSlots.
// No test-only Reset() is added: their class has no such method, and inventing
// one to make tests convenient is the divergence this reproduction avoids.
VM_UNIT_TEST_CASE(ShorebirdLinker_SingletonHoldsWhatTheFileContained) {
  std::vector<ClassInfo> classes = {
      ClassInfo{1, "String", "12345671"},
      ClassInfo{7, "Function", "9096549271"},
      ClassInfo{42, "Function", "9096549272"},
  };
  const intptr_t num_cids = 500;
  ClassTableLinkInfo original(classes, num_cids);

  MallocWriteStream ws(1 * MB);
  original.WriteToStream(&ws);  // the real encoder

  char path[256];
  MakeTempPath(path, sizeof(path), "ct");
  EXPECT(WriteBytesToPath(path, ws.buffer(), ws.bytes_written()));

  // The file-path reader, through a real file.
  bool ok = false;
  std::unique_ptr<ClassTableLinkInfo> parsed =
      ReadClassTableLinkInfo(path, &ok);
  EXPECT(ok);
  EXPECT_EQ(classes.size(), parsed->classes().size());
  for (intptr_t i = 0; i < static_cast<intptr_t>(classes.size()); i++) {
    EXPECT_EQ(classes[i].cid, parsed->classes()[i].cid);
    EXPECT_STREQ(classes[i].name.c_str(), parsed->classes()[i].name.c_str());
    EXPECT_STREQ(classes[i].hash.c_str(), parsed->classes()[i].hash.c_str());
  }
  EXPECT_EQ(num_cids, parsed->num_cids());

  // The singleton: null before, holding the file's contents after.
  ShorebirdLinker* linker = ShorebirdLinker::shared();
  EXPECT(linker->base_class_table() == nullptr);
  EXPECT(linker->patch_class_table() == nullptr);

  bool base_ok = false;
  bool patch_ok = false;
  linker->InitializeWithClassTableLinkInfo(
      ReadClassTableLinkInfo(path, &base_ok),
      ReadClassTableLinkInfo(path, &patch_ok));
  EXPECT(base_ok);
  EXPECT(patch_ok);

  EXPECT(linker->base_class_table() != nullptr);
  EXPECT(linker->patch_class_table() != nullptr);
  EXPECT_EQ(classes.size(), linker->base_class_table()->classes().size());
  EXPECT_EQ(num_cids, linker->base_class_table()->num_cids());
  EXPECT_STREQ("String", linker->base_class_table()->classes()[0].name.c_str());
  EXPECT_STREQ("9096549272",
               linker->base_class_table()->classes()[2].hash.c_str());
  EXPECT_EQ(classes.size(), linker->patch_class_table()->classes().size());

  remove(path);
}

// NEGATIVE half: a bogus path must not look like a successful parse. Without the
// `ok` signal this is indistinguishable from correctly reading an empty table --
// the hole that made the original Task 4 verification vacuous.
VM_UNIT_TEST_CASE(ReadClassTableLinkInfo_BogusPathIsNotSilentSuccess) {
  bool ok = true;
  std::unique_ptr<ClassTableLinkInfo> parsed =
      ReadClassTableLinkInfo("/nonexistent/fhp/definitely_not_here.bin", &ok);
  EXPECT(!ok);
  EXPECT(parsed != nullptr);
  EXPECT_EQ(static_cast<size_t>(0), parsed->classes().size());
}

// A zero-length file is rejected: no valid encoding is zero bytes, and decoding
// one would read past the allocation with ReadStream's ASSERTs compiled out.
VM_UNIT_TEST_CASE(ReadClassTableLinkInfo_EmptyFileIsRejected) {
  char path[256];
  MakeTempPath(path, sizeof(path), "empty");
  EXPECT(WriteBytesToPath(path, "", 0));

  bool ok = true;
  std::unique_ptr<ClassTableLinkInfo> parsed =
      ReadClassTableLinkInfo(path, &ok);
  EXPECT(!ok);
  EXPECT_EQ(static_cast<size_t>(0), parsed->classes().size());
  remove(path);
}

// A truncated file must be rejected, not silently yield a short table: the
// header count still says 3, but the entry bytes are not all present.
VM_UNIT_TEST_CASE(ReadClassTableLinkInfo_TruncatedFileIsRejected) {
  std::vector<ClassInfo> classes = {
      ClassInfo{1, "String", "12345671"},
      ClassInfo{7, "Function", "9096549271"},
      ClassInfo{42, "Function", "9096549272"},
  };
  ClassTableLinkInfo original(classes, 500);

  MallocWriteStream ws(1 * MB);
  original.WriteToStream(&ws);

  char path[256];
  MakeTempPath(path, sizeof(path), "trunc");
  EXPECT(WriteBytesToPath(path, ws.buffer(), ws.bytes_written() / 2));

  bool ok = true;
  std::unique_ptr<ClassTableLinkInfo> parsed =
      ReadClassTableLinkInfo(path, &ok);
  EXPECT(!ok);
  remove(path);
}

// A corrupt count must not reach reserve(). These bytes decode to a varint far
// larger than any 4-byte file could hold.
VM_UNIT_TEST_CASE(ReadClassTableLinkInfo_AbsurdCountIsRejected) {
  const uint8_t corrupt[] = {0x7F, 0x7F, 0x7F, 0x7F};
  char path[256];
  MakeTempPath(path, sizeof(path), "absurd");
  EXPECT(WriteBytesToPath(path, corrupt, sizeof(corrupt)));

  bool ok = true;
  std::unique_ptr<ClassTableLinkInfo> parsed =
      ReadClassTableLinkInfo(path, &ok);
  EXPECT(!ok);
  EXPECT_EQ(static_cast<size_t>(0), parsed->classes().size());
  remove(path);
}

}  // namespace dart
