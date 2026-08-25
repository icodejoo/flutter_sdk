// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/link_info.h"

#include <string>
#include <vector>

#include "vm/datastream.h"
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

}  // namespace dart
