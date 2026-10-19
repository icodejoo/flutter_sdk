// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/dd_voting.h"

#include "vm/object_store.h"
#include "vm/shorebird/link_info.h"
#include "vm/shorebird/linker.h"
#include "vm/unit_test.h"

namespace dart {

// FunctionKey: 32 bytes (DWARF-confirmed).
// A size match is weak but the only compile-time guard we have for a struct
// with no DWARF on our side yet.
VM_UNIT_TEST_CASE(FunctionKey_Size) {
  static_assert(sizeof(FunctionKey) == 32,
                "FunctionKey must be 32 bytes (DWARF-confirmed)");
  EXPECT_EQ(sizeof(FunctionKey), static_cast<size_t>(32));
}

// DDSlotResolution: 128 bytes (DWARF-confirmed: three unordered_map<> plus long).
// Same caveat as ShorebirdLinker's size assert: same-width substitutions pass
// through this check. The field types are enforced by static_assert in
// dd_voting.cc (see that file).
VM_UNIT_TEST_CASE(DDSlotResolution_Size) {
  static_assert(sizeof(DDSlotResolution) == 128,
                "DDSlotResolution must be 128 bytes (DWARF-confirmed)");
  EXPECT_EQ(sizeof(DDSlotResolution), static_cast<size_t>(128));
}

// A fresh DDSlotResolution has max_slot_ == -1 and no mappings.
VM_UNIT_TEST_CASE(DDSlotResolution_FreshState) {
  DDSlotResolution res;
  EXPECT_EQ(-1L, res.max_slot());
  EXPECT_EQ(static_cast<size_t>(0), res.slot_count());
}

// A fresh FunctionKey constructed with zero fields compares equal to another.
VM_UNIT_TEST_CASE(FunctionKey_ZeroEquality) {
  FunctionKey a{0, 0, 0, 0, 0};
  FunctionKey b{0, 0, 0, 0, 0};
  EXPECT(a == b);
  EXPECT(!(a != b));
}

// Two keys differing in one field compare unequal.
// Negative control target: if operator== returns true for any input, both
// this test and the equality test above will pass — but the allocstub test
// below will fail because IsZero/kAllocStubKind won't compose correctly.
VM_UNIT_TEST_CASE(FunctionKey_InequalityOnKind) {
  FunctionKey a{0, 0, 0, 0, 0};
  // kind = kAllocStubKind (255) differs from 0.
  FunctionKey b{0, 0, 0, FunctionKey::kAllocStubKind, 0};
  EXPECT(a != b);
  EXPECT(!(a == b));
}

// kAllocStubKind must equal 255 per the DWARF const value.
VM_UNIT_TEST_CASE(FunctionKey_AllocStubKindIs255) {
  EXPECT_EQ(255, static_cast<int>(FunctionKey::kAllocStubKind));
}

// IsZero is true only when all five fields are zero.
VM_UNIT_TEST_CASE(FunctionKey_IsZero) {
  FunctionKey zero{0, 0, 0, 0, 0};
  EXPECT(zero.IsZero());
  FunctionKey nonzero{1, 0, 0, 0, 0};
  EXPECT(!nonzero.IsZero());
  FunctionKey kind_nonzero{0, 0, 0, 1, 0};
  EXPECT(!kind_nonzero.IsZero());
}

// ===========================================================================
// Task 2: DDSlotVoters round-trip
// ===========================================================================

// Writes one DDSlotVoters structure via the REAL encoder (WriteToStream) into a
// MallocWriteStream, then reads it back. The bytes are never hand-assembled
// here: a test carrying its own copy of the wire format tests the test against
// the reader and still passes when the real writer disagrees with both.
//
// Asserts every field of every key — all five of caller_key and all five of
// target_key. A voter-count assertion alone passes on a reader that returns the
// right NUMBER of WRONG voters, which is the bug shape that ships.
VM_UNIT_TEST_CASE(DDSlotVoters_RoundTrip_SingleSlot_TwoVoters) {
  // Distinct values in every field of every key, so that any cross-wiring
  // (caller/target swap, field transposition) changes at least one assertion.
  FunctionKey caller0{100, 200, 300, 0, 29791u};  // kind=RegularFunction
  FunctionKey target0{400, 500, 600, 3, 961u};    // kind=GetterFunction
  FunctionKey caller1{700, 800, 900, 5, 0u};      // kind=Constructor
  FunctionKey target1{0, 0, 0, FunctionKey::kAllocStubKind, 0u};

  DDSlotVoters voters_out;
  voters_out.AddVoter(3, caller0, target0);
  voters_out.AddVoter(3, caller1, target1);

  MallocWriteStream ws(512);
  voters_out.WriteToStream(&ws);

  ReadStream rs(ws.buffer(), ws.bytes_written());
  DDSlotVoters voters_in;
  EXPECT(voters_in.ReadFromStream(&rs));

  // The only assertion that constrains stream CONSUMPTION rather than decoded
  // values. Catches a reader that stops early or ignores trailing bytes.
  EXPECT_EQ(0, rs.PendingBytes());

  EXPECT_EQ(static_cast<size_t>(1), voters_in.slot_count());
  const std::vector<size_t>* idxs = voters_in.voters_for_slot(3);
  EXPECT(idxs != nullptr);
  EXPECT_EQ(static_cast<size_t>(2), idxs->size());

  // Voter 0 — all ten fields.
  const SlotVoter& v0 = voters_in.voters()[(*idxs)[0]];
  EXPECT_EQ(100L, v0.caller_key.library_kernel_offset);
  EXPECT_EQ(200L, v0.caller_key.owner_class_kernel_offset);
  EXPECT_EQ(300L, v0.caller_key.kernel_offset);
  EXPECT_EQ(0, static_cast<int>(v0.caller_key.kind));
  EXPECT_EQ(29791u, v0.caller_key.signature_hash);
  EXPECT_EQ(400L, v0.target_key.library_kernel_offset);
  EXPECT_EQ(500L, v0.target_key.owner_class_kernel_offset);
  EXPECT_EQ(600L, v0.target_key.kernel_offset);
  EXPECT_EQ(3, static_cast<int>(v0.target_key.kind));
  EXPECT_EQ(961u, v0.target_key.signature_hash);

  // Voter 1 — all ten fields.
  const SlotVoter& v1 = voters_in.voters()[(*idxs)[1]];
  EXPECT_EQ(700L, v1.caller_key.library_kernel_offset);
  EXPECT_EQ(800L, v1.caller_key.owner_class_kernel_offset);
  EXPECT_EQ(900L, v1.caller_key.kernel_offset);
  EXPECT_EQ(5, static_cast<int>(v1.caller_key.kind));
  EXPECT_EQ(0u, v1.caller_key.signature_hash);
  EXPECT_EQ(0L, v1.target_key.library_kernel_offset);
  EXPECT_EQ(0L, v1.target_key.owner_class_kernel_offset);
  EXPECT_EQ(0L, v1.target_key.kernel_offset);
  EXPECT_EQ(255, static_cast<int>(v1.target_key.kind));  // kAllocStubKind
  EXPECT_EQ(0u, v1.target_key.signature_hash);
  // kind=255 is the alloc-stub sentinel, so this key is NOT zero. A reader
  // that dropped `kind` would make this key compare zero and let alloc stubs
  // collide with real functions.
  EXPECT(!v1.target_key.IsZero());
}

// Multiple slots, verifies the slot_id keys are correct and that an unwritten
// slot is genuinely absent (not defaulted into existence by operator[]).
VM_UNIT_TEST_CASE(DDSlotVoters_RoundTrip_MultipleSlots) {
  FunctionKey k0{10, 11, 12, 1, 31u};
  FunctionKey k1{20, 21, 22, 2, 62u};
  FunctionKey k2{30, 31, 32, 3, 93u};

  DDSlotVoters voters_out;
  voters_out.AddVoter(0, k0, k0);
  voters_out.AddVoter(7, k1, k2);

  MallocWriteStream ws(512);
  voters_out.WriteToStream(&ws);

  ReadStream rs(ws.buffer(), ws.bytes_written());
  DDSlotVoters voters_in;
  EXPECT(voters_in.ReadFromStream(&rs));
  EXPECT_EQ(0, rs.PendingBytes());

  EXPECT_EQ(static_cast<size_t>(2), voters_in.slot_count());
  EXPECT(voters_in.voters_for_slot(0) != nullptr);
  EXPECT(voters_in.voters_for_slot(7) != nullptr);
  EXPECT(voters_in.voters_for_slot(5) == nullptr);  // never added

  const std::vector<size_t>* idxs = voters_in.voters_for_slot(7);
  EXPECT(idxs != nullptr);
  EXPECT_EQ(static_cast<size_t>(1), idxs->size());
  const SlotVoter& v = voters_in.voters()[(*idxs)[0]];
  // caller is k1, target is k2 — asserted separately so a caller/target swap
  // in the decoder cannot pass.
  EXPECT_EQ(20L, v.caller_key.library_kernel_offset);
  EXPECT_EQ(21L, v.caller_key.owner_class_kernel_offset);
  EXPECT_EQ(22L, v.caller_key.kernel_offset);
  EXPECT_EQ(2, static_cast<int>(v.caller_key.kind));
  EXPECT_EQ(62u, v.caller_key.signature_hash);
  EXPECT_EQ(30L, v.target_key.library_kernel_offset);
  EXPECT_EQ(31L, v.target_key.owner_class_kernel_offset);
  EXPECT_EQ(32L, v.target_key.kernel_offset);
  EXPECT_EQ(3, static_cast<int>(v.target_key.kind));
  EXPECT_EQ(93u, v.target_key.signature_hash);
}

// Slots with ZERO voters must parse as present-but-empty, not be rejected.
// This is the shape `write_dd_slot_voters.py --empty --slots 3` produces, which
// their gen_snapshot accepts as a header probe. AddVoter cannot express a
// zero-voter slot, so this uses the oracle's own bytes rather than the encoder.
//
// It also pins the num_slots plausibility guard at its exact boundary: after
// the header and num_slots there are 6 bytes left for 3 slots, and the minimum
// encoding is 2 bytes per slot, so `num_slots > PendingBytes()/2` must NOT
// reject 3 > 6/2. A tighter guard would break a file their binary accepts.
VM_UNIT_TEST_CASE(DDSlotVoters_OracleEmptySlots) {
  static const uint8_t kEmpty3[] = {0x55, 0x7E, 0xCA, 0xDD, 0x02, 0x00, 0x00,
                                    0x00, 0x83, 0x80, 0x80, 0x81, 0x80, 0x82,
                                    0x80};
  ReadStream rs(kEmpty3, static_cast<intptr_t>(sizeof(kEmpty3)));
  DDSlotVoters voters;
  EXPECT(voters.ReadFromStream(&rs));
  EXPECT_EQ(0, rs.PendingBytes());

  // Three slots present, each with no voters.
  EXPECT_EQ(static_cast<size_t>(3), voters.slot_count());
  EXPECT_EQ(static_cast<size_t>(0), voters.voters().size());
  for (intptr_t slot = 0; slot < 3; slot++) {
    const std::vector<size_t>* idxs = voters.voters_for_slot(slot);
    EXPECT(idxs != nullptr);
    if (idxs != nullptr) {
      EXPECT_EQ(static_cast<size_t>(0), idxs->size());
    }
  }
  // A slot that was never present must still be absent.
  EXPECT(voters.voters_for_slot(3) == nullptr);
}

// Verifies the fixed-width magic is checked: a bad magic must return false.
VM_UNIT_TEST_CASE(DDSlotVoters_BadMagicReturnsFailure) {
  FunctionKey k{1, 1, 1, 0, 0};
  DDSlotVoters voters_out;
  voters_out.AddVoter(0, k, k);

  MallocWriteStream ws(256);
  voters_out.WriteToStream(&ws);

  // Flip the first byte of the magic.
  ws.buffer()[0] ^= 0xFF;

  ReadStream rs(ws.buffer(), ws.bytes_written());
  DDSlotVoters voters_in;
  EXPECT(!voters_in.ReadFromStream(&rs));
  // Reject loudly: nothing must have been recorded. A reader that returned
  // false but had already populated state would corrupt a later retry.
  EXPECT_EQ(static_cast<size_t>(0), voters_in.slot_count());
  EXPECT_EQ(static_cast<size_t>(0), voters_in.voters().size());
}

// Verifies the version field is checked: version != 2 must return false.
VM_UNIT_TEST_CASE(DDSlotVoters_BadVersionReturnsFailure) {
  FunctionKey k{1, 1, 1, 0, 0};
  DDSlotVoters voters_out;
  voters_out.AddVoter(0, k, k);

  MallocWriteStream ws(256);
  voters_out.WriteToStream(&ws);

  // Corrupt the version field (bytes 4-7 LE). Version 3 != kVersion 2.
  ws.buffer()[4] = 0x03;

  ReadStream rs(ws.buffer(), ws.bytes_written());
  DDSlotVoters voters_in;
  EXPECT(!voters_in.ReadFromStream(&rs));
  EXPECT_EQ(static_cast<size_t>(0), voters_in.slot_count());
  EXPECT_EQ(static_cast<size_t>(0), voters_in.voters().size());
}

// A truncated header (< 8 bytes) must be rejected, not read out of bounds.
VM_UNIT_TEST_CASE(DDSlotVoters_TruncatedHeaderReturnsFailure) {
  // Only 4 bytes: the magic, no version. Sentinel is 0xFF, never 0x00 —
  // datastream.h continues a varint `while (b <= 127)`, so 0x00 is a
  // CONTINUATION byte and zero-padding invites the very overrun it looks
  // like it prevents (measured: 4831 bytes OOB with 0x00, 1 with 0xFF).
  const uint8_t buf[4] = {0x55, 0x7E, 0xCA, 0xDD};
  ReadStream rs(buf, sizeof(buf));
  DDSlotVoters voters_in;
  EXPECT(!voters_in.ReadFromStream(&rs));
}

// ---------------------------------------------------------------------------
// Golden vector from the oracle.
//
// These are the exact 185 bytes of
// spikes/shorebird_linkinfo_oracle/out_dd/voters.bin — the file their
// gen_snapshot actually consumed to log
// "DD resolution: 7 resolved ..." / "DD table: 8 slots, 7 retained".
// Produced by write_dd_slot_voters.py (an independent producer), accepted by
// their binary (an independent consumer). Our reader must agree with both.
//
// Embedded rather than read via an env var on purpose: an env-var fixture test
// that early-returns when the variable is unset is indistinguishable from a
// passing test, which is the exact false-signal mode this project has been
// bitten by. Embedding removes the skip path entirely.
// ---------------------------------------------------------------------------
static const uint8_t kOracleVotersBin[] = {
    0x55, 0x7E, 0xCA, 0xDD, 0x02, 0x00, 0x00, 0x00, 0x88, 0x80, 0x81, 0x94,
    0x62, 0x5D, 0x82, 0x42, 0x61, 0x82, 0x85, 0x1D, 0x3A, 0x85, 0x94, 0x80,
    0x17, 0x15, 0x90, 0x80, 0x3E, 0x51, 0x83, 0x81, 0x81, 0x94, 0x80, 0x02,
    0x16, 0x90, 0x80, 0x5F, 0x68, 0x81, 0x94, 0x80, 0x56, 0x16, 0x90, 0x80,
    0x5F, 0x68, 0x81, 0x82, 0x81, 0x87, 0x3A, 0x85, 0x44, 0x86, 0x85, 0x3A,
    0x74, 0x8A, 0x87, 0x7A, 0x87, 0x4C, 0x8B, 0x82, 0x7C, 0x22, 0x87, 0x83,
    0x81, 0x87, 0x7A, 0x87, 0x4C, 0x8B, 0x80, 0x1D, 0x3A, 0x85, 0x94, 0x7C,
    0x13, 0x8A, 0x6B, 0x14, 0x8A, 0x80, 0x5F, 0x68, 0x81, 0x84, 0x81, 0x94,
    0x7C, 0x13, 0x8A, 0x12, 0x19, 0x8A, 0x80, 0x5F, 0x68, 0x81, 0x94, 0x71,
    0x27, 0x89, 0x6C, 0x29, 0x89, 0x80, 0x3E, 0x51, 0x83, 0x85, 0x81, 0x87,
    0x7D, 0x9F, 0x23, 0xA0, 0x80, 0x5F, 0x68, 0x81, 0x87, 0x7D, 0x9F, 0x2A,
    0xA3, 0x80, 0x5F, 0x68, 0x81, 0x86, 0x81, 0x94, 0x72, 0x78, 0x82, 0x1D,
    0x7D, 0x82, 0x80, 0x3E, 0x51, 0x83, 0x94, 0x72, 0x78, 0x82, 0x7A, 0x7D,
    0x82, 0x80, 0x7C, 0x22, 0x87, 0x87, 0x81, 0x94, 0x72, 0x78, 0x82, 0x4E,
    0x7E, 0x82, 0x80, 0x3E, 0x51, 0x83, 0x94, 0x72, 0x78, 0x82, 0x10, 0x7F,
    0x82, 0x80, 0x3E, 0x51, 0x83,
};

// Parses the oracle's own bytes and checks every field of every key against
// the values an independent Python parser extracted from the same file.
VM_UNIT_TEST_CASE(DDSlotVoters_OracleGoldenVector) {
  EXPECT_EQ(static_cast<size_t>(185), sizeof(kOracleVotersBin));

  ReadStream rs(kOracleVotersBin,
                static_cast<intptr_t>(sizeof(kOracleVotersBin)));
  DDSlotVoters voters;
  EXPECT(voters.ReadFromStream(&rs));

  // The file is exactly the voters section with no DDSlotMapping following:
  // 185 = 8 header + 177 body, all consumed.
  EXPECT_EQ(0, rs.PendingBytes());

  // "DD table: 8 slots" from their own log.
  EXPECT_EQ(static_cast<size_t>(8), voters.slot_count());
  EXPECT_EQ(static_cast<size_t>(8), voters.voters().size());

  // Expected keys, field-for-field, as extracted by parse_link_info.py.
  // {library, owner_class, kernel_offset, kind, signature_hash}
  struct Expected {
    intptr_t slot;
    FunctionKey caller;
    FunctionKey target;
  };
  const Expected expected[] = {
      {0, {20, 44770, 45250, 5, 89373u}, {20, 0, 264855, 0, 59582u}},
      {1, {20, 0, 264962, 0, 29791u}, {20, 0, 265046, 0, 29791u}},
      {2, {7, 698, 836, 5, 178746u}, {7, 1018, 1484, 2, 119164u}},
      {3, {7, 1018, 1484, 0, 89373u}, {20, 166396, 166507, 0, 29791u}},
      {4, {20, 166396, 167058, 0, 29791u}, {20, 152561, 152812, 0, 59582u}},
      {5, {7, 4093, 4131, 0, 29791u}, {7, 4093, 4522, 0, 29791u}},
      {6, {20, 48242, 48797, 0, 59582u}, {20, 48242, 48890, 0, 119164u}},
      {7, {20, 48242, 48974, 0, 59582u}, {20, 48242, 49040, 0, 59582u}},
  };

  for (const Expected& e : expected) {
    const std::vector<size_t>* idxs = voters.voters_for_slot(e.slot);
    EXPECT(idxs != nullptr);
    if (idxs == nullptr) continue;
    EXPECT_EQ(static_cast<size_t>(1), idxs->size());
    const SlotVoter& v = voters.voters()[(*idxs)[0]];

    // Field-by-field on both keys. Whole-struct operator== would report a
    // single boolean and hide WHICH field diverged.
    EXPECT_EQ(e.caller.library_kernel_offset, v.caller_key.library_kernel_offset);
    EXPECT_EQ(e.caller.owner_class_kernel_offset,
              v.caller_key.owner_class_kernel_offset);
    EXPECT_EQ(e.caller.kernel_offset, v.caller_key.kernel_offset);
    EXPECT_EQ(static_cast<int>(e.caller.kind),
              static_cast<int>(v.caller_key.kind));
    EXPECT_EQ(e.caller.signature_hash, v.caller_key.signature_hash);

    EXPECT_EQ(e.target.library_kernel_offset, v.target_key.library_kernel_offset);
    EXPECT_EQ(e.target.owner_class_kernel_offset,
              v.target_key.owner_class_kernel_offset);
    EXPECT_EQ(e.target.kernel_offset, v.target_key.kernel_offset);
    EXPECT_EQ(static_cast<int>(e.target.kind),
              static_cast<int>(v.target_key.kind));
    EXPECT_EQ(e.target.signature_hash, v.target_key.signature_hash);
  }
}

// Our encoder must reproduce the oracle's bytes exactly for the same input.
// This is the strongest available check that WriteToStream agrees with the
// format their gen_snapshot accepts — not merely self-consistent with our
// own reader.
VM_UNIT_TEST_CASE(DDSlotVoters_EncoderMatchesOracleBytes) {
  // Read the oracle bytes in, write them back out, compare byte-for-byte.
  // Slot iteration order over an unordered_map is unspecified, so a direct
  // re-encode of all 8 slots need not match the oracle's slot ordering.
  // Instead encode a single slot and compare against that slot's exact
  // oracle byte range, which is order-independent.
  ReadStream rs(kOracleVotersBin,
                static_cast<intptr_t>(sizeof(kOracleVotersBin)));
  DDSlotVoters in;
  EXPECT(in.ReadFromStream(&rs));
  EXPECT_EQ(0, rs.PendingBytes());

  // Re-encode slot 1 alone and check the header plus body bytes.
  const std::vector<size_t>* idxs = in.voters_for_slot(1);
  EXPECT(idxs != nullptr);
  if (idxs == nullptr) return;
  const SlotVoter& v = in.voters()[(*idxs)[0]];

  DDSlotVoters one;
  one.AddVoter(1, v.caller_key, v.target_key);
  MallocWriteStream ws(128);
  one.WriteToStream(&ws);

  // Expected: 8-byte header, uvar(1) num_slots, uvar(1) slot_id,
  // uvar(1) num_voters, then the two keys' varints. The oracle's slot-1
  // record starts at offset 31 (0x1F) in kOracleVotersBin: byte 0x81 = slot 1.
  EXPECT_EQ(0x55, static_cast<int>(ws.buffer()[0]));
  EXPECT_EQ(0x7E, static_cast<int>(ws.buffer()[1]));
  EXPECT_EQ(0xCA, static_cast<int>(ws.buffer()[2]));
  EXPECT_EQ(0xDD, static_cast<int>(ws.buffer()[3]));
  EXPECT_EQ(0x02, static_cast<int>(ws.buffer()[4]));
  EXPECT_EQ(0x00, static_cast<int>(ws.buffer()[5]));
  EXPECT_EQ(0x00, static_cast<int>(ws.buffer()[6]));
  EXPECT_EQ(0x00, static_cast<int>(ws.buffer()[7]));
  EXPECT_EQ(0x81, static_cast<int>(ws.buffer()[8]));   // uvar(1) num_slots
  EXPECT_EQ(0x81, static_cast<int>(ws.buffer()[9]));   // uvar(1) slot_id = 1
  EXPECT_EQ(0x81, static_cast<int>(ws.buffer()[10]));  // uvar(1) num_voters

  // The 20 varint bytes of the two keys must match the oracle's slot-1 body,
  // which begins at oracle offset 33 (after 0x81 slot_id, 0x81 num_voters at
  // offsets 31 and 32).
  const intptr_t kOracleSlot1Body = 33;
  const intptr_t body_len = ws.bytes_written() - 11;
  // Pin the exact body length so the comparison loop below can never go
  // vacuous. 18 bytes = two keys: caller {20,0,264962,0,29791} encodes as
  // 94 80 02 16 90 80 5F 68 81 (9 bytes) and target {20,0,265046,0,29791} as
  // 94 80 56 16 90 80 5F 68 81 (9 bytes). Hand-computed from the uvar rule
  // (7 bits/byte LSB-first, terminator |= 0x80) and confirmed against the
  // oracle file's slot-1 record at offset 33.
  EXPECT_EQ(18, body_len);
  EXPECT(body_len > 0);
  for (intptr_t i = 0; i < body_len; i++) {
    EXPECT_EQ(static_cast<int>(kOracleVotersBin[kOracleSlot1Body + i]),
              static_cast<int>(ws.buffer()[11 + i]));
  }
}

// ===========================================================================
// Task 3: DDSlotResolution::SetSlotOwner
// ===========================================================================
//
// SetSlotOwner writes THREE maps. The vacuity trap for a three-map write is
// asserting only that the primary map (slot_to_owner_) took the value: an
// implementation that silently skipped owner_to_slot_ or slot_to_key_ would
// pass such a test. Every test below therefore probes all three, and the
// stored FunctionKey is checked field-by-field (all five), never by presence.
//
// NOTE ON THE `owner` TYPE ASYMMETRY: `owner` is a raw FunctionPtr for real
// functions but a raw CodePtr for allocation stubs. Both are uword here, so
// NOTHING IN THE TYPE SYSTEM OR IN THESE TESTS CAN CATCH A CALLER PASSING THE
// WRONG ONE. These tests treat `owner` as an opaque integer token; they
// establish that the value round-trips, and nothing more. Distinguishing
// FunctionPtr from CodePtr requires a live heap and belongs to Slice 2b.

VM_UNIT_TEST_CASE(DDSlotResolution_SetSlotOwner_Basic) {
  DDSlotResolution res;
  FunctionKey key{1, 2, 3, 4, 29791u};
  const uword owner = 0xDEADBEEF00000000UL;

  res.SetSlotOwner(4L, owner, key);

  EXPECT_EQ(4L, res.max_slot());
  EXPECT_EQ(static_cast<size_t>(1), res.slot_count());

  // Map 1 of 3: slot_to_owner_.
  EXPECT(res.HasSlot(4L));
  EXPECT_EQ(owner, res.OwnerForSlot(4L));

  // Map 2 of 3: owner_to_slot_ (the reverse direction).
  EXPECT_EQ(4L, res.SlotForOwner(owner));

  // Map 3 of 3: slot_to_key_ — field-by-field, all five. Presence alone would
  // pass on a default-constructed key.
  FunctionKey got = res.KeyForSlot(4L);
  EXPECT_EQ(1L, got.library_kernel_offset);
  EXPECT_EQ(2L, got.owner_class_kernel_offset);
  EXPECT_EQ(3L, got.kernel_offset);
  EXPECT_EQ(4, static_cast<int>(got.kind));
  EXPECT_EQ(29791u, got.signature_hash);
  // And the key must not be the zero key, which is what a skipped write yields.
  EXPECT(!got.IsZero());
}

// An alloc-stub owner: kind == 255 and `owner` is conceptually a CodePtr rather
// than a FunctionPtr. Only the key's kind field records the distinction; the
// owner word itself is indistinguishable. See the note above.
VM_UNIT_TEST_CASE(DDSlotResolution_SetSlotOwner_AllocStubKey) {
  DDSlotResolution res;
  FunctionKey stub_key{11, 22, 33, FunctionKey::kAllocStubKind, 0u};
  const uword code_ptr = 0x4000;

  res.SetSlotOwner(1L, code_ptr, stub_key);

  FunctionKey got = res.KeyForSlot(1L);
  EXPECT_EQ(11L, got.library_kernel_offset);
  EXPECT_EQ(22L, got.owner_class_kernel_offset);
  EXPECT_EQ(33L, got.kernel_offset);
  EXPECT_EQ(255, static_cast<int>(got.kind));
  EXPECT_EQ(0u, got.signature_hash);
  EXPECT(!got.IsZero());  // kind=255 makes it non-zero
  EXPECT_EQ(code_ptr, res.OwnerForSlot(1L));
  EXPECT_EQ(1L, res.SlotForOwner(code_ptr));
}

// SetSlotOwner overwrites: calling twice for the same slot records the LATER
// call in all three maps. ResolveDDSlots' verify-only path decides whether to
// call SetSlotOwner at all; when it does call, the new value wins.
//
// This test also PINS THE STALE owner_to_slot_ ENTRY. After slot 0's owner
// changes from owner_a to owner_b, owner_to_slot_[owner_a] still says 0.
// Their SetSlotOwner performs three stores and no erase, and no read of
// owner_to_slot_'s contents is observed anywhere in their binary (see the
// analysis comment in dd_voting.cc). We reproduce the behaviour faithfully
// and assert it, so that any future change to it is a deliberate, visible act
// rather than an accident.
VM_UNIT_TEST_CASE(DDSlotResolution_SetSlotOwner_Overwrite) {
  DDSlotResolution res;
  FunctionKey key_a{10, 11, 12, 1, 31u};
  FunctionKey key_b{20, 21, 22, 2, 62u};
  const uword owner_a = 0x1000;
  const uword owner_b = 0x2000;

  res.SetSlotOwner(0L, owner_a, key_a);
  EXPECT_EQ(owner_a, res.OwnerForSlot(0L));
  EXPECT_EQ(0L, res.SlotForOwner(owner_a));
  EXPECT_EQ(10L, res.KeyForSlot(0L).library_kernel_offset);

  // Overwrite with a different owner and key.
  res.SetSlotOwner(0L, owner_b, key_b);

  // slot_to_owner_ and slot_to_key_ now hold the LATER values.
  EXPECT_EQ(owner_b, res.OwnerForSlot(0L));
  FunctionKey got = res.KeyForSlot(0L);
  EXPECT_EQ(20L, got.library_kernel_offset);
  EXPECT_EQ(21L, got.owner_class_kernel_offset);
  EXPECT_EQ(22L, got.kernel_offset);
  EXPECT_EQ(2, static_cast<int>(got.kind));
  EXPECT_EQ(62u, got.signature_hash);

  // Still exactly one slot; the overwrite must not have added one.
  EXPECT_EQ(static_cast<size_t>(1), res.slot_count());

  // owner_to_slot_ gained owner_b → 0 ...
  EXPECT_EQ(0L, res.SlotForOwner(owner_b));
  // ... and RETAINS the now-stale owner_a → 0. Three stores, no erase.
  // owner_a no longer owns slot 0, but the reverse map still claims it does.
  EXPECT_EQ(0L, res.SlotForOwner(owner_a));
}

// max_slot_ tracks the largest slot id ever seen and never decreases.
VM_UNIT_TEST_CASE(DDSlotResolution_MaxSlot_TracksLargest) {
  DDSlotResolution res;
  FunctionKey k{0, 0, 0, 0, 0};
  EXPECT_EQ(-1L, res.max_slot());

  res.SetSlotOwner(5L, 0x1, k);
  EXPECT_EQ(5L, res.max_slot());

  res.SetSlotOwner(2L, 0x2, k);   // smaller slot
  EXPECT_EQ(5L, res.max_slot());  // max unchanged

  res.SetSlotOwner(10L, 0x3, k);
  EXPECT_EQ(10L, res.max_slot());

  res.SetSlotOwner(0L, 0x4, k);   // smallest
  EXPECT_EQ(10L, res.max_slot());
  EXPECT_EQ(static_cast<size_t>(4), res.slot_count());
}

// Slot 0 is a legal slot id and must bump max_slot_ from -1 to 0. The -1
// sentinel exists precisely so that slot 0 is distinguishable from "none".
VM_UNIT_TEST_CASE(DDSlotResolution_MaxSlot_ZeroIsALegalSlot) {
  DDSlotResolution res;
  FunctionKey k{1, 0, 0, 0, 0};
  EXPECT_EQ(-1L, res.max_slot());
  EXPECT(!res.HasSlot(0L));

  res.SetSlotOwner(0L, 0x1234, k);

  EXPECT_EQ(0L, res.max_slot());  // not still -1
  EXPECT(res.HasSlot(0L));
  EXPECT_EQ(static_cast<uword>(0x1234), res.OwnerForSlot(0L));
  EXPECT_EQ(0L, res.SlotForOwner(0x1234));
}

// A missing slot must return zero/-1/zero-key, not crash and not fabricate.
VM_UNIT_TEST_CASE(DDSlotResolution_MissingSlotReturnsZero) {
  DDSlotResolution res;
  EXPECT(!res.HasSlot(99L));
  EXPECT_EQ(static_cast<uword>(0), res.OwnerForSlot(99L));
  EXPECT_EQ(-1L, res.SlotForOwner(0xDEAD));
  EXPECT(res.KeyForSlot(99L).IsZero());

  // Lookups must not have inserted anything (operator[] on a const path would).
  EXPECT_EQ(static_cast<size_t>(0), res.slot_count());
  EXPECT_EQ(-1L, res.max_slot());

  // A populated resolution still reports absent for a different slot.
  FunctionKey k{7, 8, 9, 1, 31u};
  res.SetSlotOwner(3L, 0x500, k);
  EXPECT(!res.HasSlot(99L));
  EXPECT_EQ(static_cast<uword>(0), res.OwnerForSlot(99L));
  EXPECT(res.KeyForSlot(99L).IsZero());
  EXPECT_EQ(static_cast<size_t>(1), res.slot_count());
}

// Two distinct slots must not alias: each keeps its own owner and its own key.
// A single-slot test cannot catch a SetSlotOwner that clobbers on every call.
VM_UNIT_TEST_CASE(DDSlotResolution_MultipleSlotsDoNotAlias) {
  DDSlotResolution res;
  FunctionKey k1{100, 101, 102, 1, 29791u};
  FunctionKey k2{200, 201, 202, 2, 59582u};

  res.SetSlotOwner(1L, 0xAAA, k1);
  res.SetSlotOwner(2L, 0xBBB, k2);

  EXPECT_EQ(static_cast<size_t>(2), res.slot_count());
  EXPECT_EQ(static_cast<uword>(0xAAA), res.OwnerForSlot(1L));
  EXPECT_EQ(static_cast<uword>(0xBBB), res.OwnerForSlot(2L));
  EXPECT_EQ(1L, res.SlotForOwner(0xAAA));
  EXPECT_EQ(2L, res.SlotForOwner(0xBBB));

  FunctionKey g1 = res.KeyForSlot(1L);
  EXPECT_EQ(100L, g1.library_kernel_offset);
  EXPECT_EQ(101L, g1.owner_class_kernel_offset);
  EXPECT_EQ(102L, g1.kernel_offset);
  EXPECT_EQ(1, static_cast<int>(g1.kind));
  EXPECT_EQ(29791u, g1.signature_hash);

  FunctionKey g2 = res.KeyForSlot(2L);
  EXPECT_EQ(200L, g2.library_kernel_offset);
  EXPECT_EQ(201L, g2.owner_class_kernel_offset);
  EXPECT_EQ(202L, g2.kernel_offset);
  EXPECT_EQ(2, static_cast<int>(g2.kind));
  EXPECT_EQ(59582u, g2.signature_hash);
}

// ===========================================================================
// Task 4: ShorebirdLinker DD-slot wiring
// ===========================================================================
//
// Each run_vm_tests invocation is a fresh process, so the function-local static
// singleton starts null in every test and the Initialize* null-ASSERTs hold.

// A fresh singleton has all three DD slots null. Without this, a test that
// found voters already present could not tell a successful store from a
// leftover from another test.
VM_UNIT_TEST_CASE(ShorebirdLinker_FreshHasNullDDSlots) {
  ShorebirdLinker* linker = ShorebirdLinker::shared();
  EXPECT(linker->dd_slot_voters() == nullptr);
  EXPECT(linker->dd_slot_mapping() == nullptr);
  EXPECT(linker->resolution() == nullptr);
}

// The singleton holds exactly what was parsed — checked field-by-field through
// the accessor, not merely "non-null".
//
// This is the both-halves assertion Slice 1's equivalent block was missing: the
// reader returns an EMPTY object rather than null on failure, so "non-null" is
// satisfied by a total parse failure. Only reading the data back distinguishes
// a real parse from an empty one.
VM_UNIT_TEST_CASE(ShorebirdLinker_HoldsDDSlotVoters) {
  ReadStream rs(kOracleVotersBin,
                static_cast<intptr_t>(sizeof(kOracleVotersBin)));
  auto voters = std::make_unique<DDSlotVoters>();
  EXPECT(voters->ReadFromStream(&rs));
  EXPECT_EQ(0, rs.PendingBytes());

  ShorebirdLinker* linker = ShorebirdLinker::shared();
  EXPECT(linker->dd_slot_voters() == nullptr);  // before
  linker->InitializeWithDDSlotVoters(std::move(voters));

  const DDSlotVoters* held = linker->dd_slot_voters();
  EXPECT(held != nullptr);
  if (held == nullptr) return;

  // Half one: the real data landed, not an empty object.
  EXPECT_EQ(static_cast<size_t>(8), held->slot_count());
  EXPECT_EQ(static_cast<size_t>(8), held->voters().size());

  // Field-exact spot check through the accessor: slot 2's caller/target.
  const std::vector<size_t>* idxs = held->voters_for_slot(2);
  EXPECT(idxs != nullptr);
  if (idxs != nullptr) {
    EXPECT_EQ(static_cast<size_t>(1), idxs->size());
    const SlotVoter& v = held->voters()[(*idxs)[0]];
    EXPECT_EQ(7L, v.caller_key.library_kernel_offset);
    EXPECT_EQ(698L, v.caller_key.owner_class_kernel_offset);
    EXPECT_EQ(836L, v.caller_key.kernel_offset);
    EXPECT_EQ(5, static_cast<int>(v.caller_key.kind));
    EXPECT_EQ(178746u, v.caller_key.signature_hash);
    EXPECT_EQ(7L, v.target_key.library_kernel_offset);
    EXPECT_EQ(1018L, v.target_key.owner_class_kernel_offset);
    EXPECT_EQ(1484L, v.target_key.kernel_offset);
    EXPECT_EQ(2, static_cast<int>(v.target_key.kind));
    EXPECT_EQ(119164u, v.target_key.signature_hash);
  }

  // The mapping slot must still be null — storing voters must not populate it.
  EXPECT(linker->dd_slot_mapping() == nullptr);
  EXPECT(linker->resolution() == nullptr);
}

// Half two of the both-halves assertion: a deliberately bogus input must NOT
// produce the same singleton state as a good one. A corrupted magic makes
// ReadFromStream fail, so nothing is stored and the slot stays null.
VM_UNIT_TEST_CASE(ShorebirdLinker_BogusVotersDoesNotPopulate) {
  uint8_t corrupted[sizeof(kOracleVotersBin)];
  memcpy(corrupted, kOracleVotersBin, sizeof(kOracleVotersBin));
  corrupted[0] ^= 0xFF;  // break the magic

  ReadStream rs(corrupted, static_cast<intptr_t>(sizeof(corrupted)));
  auto voters = std::make_unique<DDSlotVoters>();
  EXPECT(!voters->ReadFromStream(&rs));

  // The failed parse yields an EMPTY object, not null — which is exactly why
  // a pointer check alone is not a verification.
  EXPECT_EQ(static_cast<size_t>(0), voters->slot_count());
  EXPECT_EQ(static_cast<size_t>(0), voters->voters().size());

  // gen_snapshot exits before storing on this path, so the singleton stays null.
  ShorebirdLinker* linker = ShorebirdLinker::shared();
  EXPECT(linker->dd_slot_voters() == nullptr);
}

// --- DDSlotMapping (--dd_slot_mapping, second section of the file) ----------
//
// HONEST LIMIT, read this before trusting the three tests below. Unlike
// DDSlotVoters, there is NO independent oracle for this format: they ship no
// .dd_slot_mapping fixture, and the writer is inside the closed aot-tools.dill.
// The row layout asserted here is my reading of their reader at 0x100198fb0,
// so these tests prove the reader matches the DOCUMENTED format — they cannot
// prove the documented format matches THEIR writer. The varint codec itself is
// not hand-rolled: WriteUnsigned<intptr_t> is the exact counterpart of the
// ReadUnsigned<intptr_t> under test, so only the row layout is authored here.
// The load-bearing check remains feeding a real mapping file through it.

// Three rows, one of which has c == 0 and must therefore land in map_a only.
// Every key and every value is asserted by name: a size-only test passes on a
// reader that builds the right NUMBER of wrong pairs, and the specific bug this
// guards against — transposing b and c — keeps all three sizes correct.
VM_UNIT_TEST_CASE(DDSlotMapping_RoundTrip_ThreeRows_OneWithoutSecondKey) {
  MallocWriteStream ws(256);
  ws.WriteUnsigned<intptr_t>(3);  // num_rows
  ws.WriteUnsigned<intptr_t>(10); ws.WriteUnsigned<intptr_t>(100);
  ws.WriteUnsigned<intptr_t>(55);
  ws.WriteUnsigned<intptr_t>(20); ws.WriteUnsigned<intptr_t>(200);
  ws.WriteUnsigned<intptr_t>(0);   // c == 0 → no map_b entry
  ws.WriteUnsigned<intptr_t>(30); ws.WriteUnsigned<intptr_t>(300);
  ws.WriteUnsigned<intptr_t>(77);

  ReadStream rs(ws.buffer(), ws.bytes_written());
  DDSlotMapping mapping;
  EXPECT(mapping.ReadFromStream(&rs));

  // Constrains consumption, not values: catches a reader that stops early or
  // leaves trailing bytes unread.
  EXPECT_EQ(0, rs.PendingBytes());

  // find() rather than at(): a missing key must surface as a readable EXPECT
  // failure. at() throws, which aborts the process (exit 134) and reports
  // neither which key was absent nor which assertion was under test. Verified
  // by negative control — with map_b keyed by b instead of c, the at() form
  // aborted while this form fails the named assertion below.
  auto lookup = [](const std::unordered_map<long, long>& m, long k) -> long {
    auto it = m.find(k);
    return it == m.end() ? -1L : it->second;
  };

  EXPECT_EQ(static_cast<size_t>(3), mapping.map_a().size());
  EXPECT_EQ(100L, lookup(mapping.map_a(), 10));
  EXPECT_EQ(200L, lookup(mapping.map_a(), 20));
  EXPECT_EQ(300L, lookup(mapping.map_a(), 30));

  // Two entries, not three: the c == 0 row is skipped. Keyed by c, valued by
  // the SAME b as map_a — the two maps are not inverses of each other.
  EXPECT_EQ(static_cast<size_t>(2), mapping.map_b().size());
  EXPECT_EQ(100L, lookup(mapping.map_b(), 55));
  EXPECT_EQ(300L, lookup(mapping.map_b(), 77));
  EXPECT(mapping.map_b().find(0) == mapping.map_b().end());
  // If b and c were transposed, map_b would be keyed 100/300 instead of 55/77.
  EXPECT(mapping.map_b().find(200) == mapping.map_b().end());
}

// A count far larger than the buffer can hold must be rejected before any
// allocation. The bound is a runtime check rather than an ASSERT precisely so
// that it survives Release, where a bogus count would otherwise reach the map.
VM_UNIT_TEST_CASE(DDSlotMapping_RejectsImplausibleRowCount) {
  MallocWriteStream ws(64);
  ws.WriteUnsigned<intptr_t>(100000);  // claims 100k rows
  ws.WriteUnsigned<intptr_t>(1);       // ...with 3 bytes of payload
  ws.WriteUnsigned<intptr_t>(2);
  ws.WriteUnsigned<intptr_t>(3);

  ReadStream rs(ws.buffer(), ws.bytes_written());
  DDSlotMapping mapping;
  EXPECT(!mapping.ReadFromStream(&rs));
  EXPECT_EQ(static_cast<size_t>(0), mapping.map_a().size());
}

// SlotForKernelOffset is the traced meaning of map_b_: kernel_offset -> dd_slot.
// The -1 for an absent key is not a convenience — it is what VisitCode itself
// does, returning early when the looked-up value has its sign bit set. A test
// that only checked present keys would pass on a version that returned 0, which
// is a legal slot (DDSlotResolution_MaxSlot_ZeroIsALegalSlot pins that), so the
// absent case is the one that carries weight here.
VM_UNIT_TEST_CASE(DDSlotMapping_SlotForKernelOffset) {
  MallocWriteStream ws(256);
  ws.WriteUnsigned<intptr_t>(2);
  ws.WriteUnsigned<intptr_t>(10); ws.WriteUnsigned<intptr_t>(100);
  ws.WriteUnsigned<intptr_t>(55);
  ws.WriteUnsigned<intptr_t>(20); ws.WriteUnsigned<intptr_t>(0);
  ws.WriteUnsigned<intptr_t>(77);  // slot 0 — legal, and must not read as absent

  ReadStream rs(ws.buffer(), ws.bytes_written());
  DDSlotMapping mapping;
  EXPECT(mapping.ReadFromStream(&rs));

  EXPECT_EQ(100L, mapping.SlotForKernelOffset(55));
  // Slot 0 is a real slot. Returning -1 here would mean the accessor confused
  // "maps to zero" with "not present".
  EXPECT_EQ(0L, mapping.SlotForKernelOffset(77));
  // Absent.
  EXPECT_EQ(-1L, mapping.SlotForKernelOffset(999));
  // Keyed by c, not by a: 10 and 20 are column-a keys and must not resolve.
  EXPECT_EQ(-1L, mapping.SlotForKernelOffset(10));
}

// A count that passes the plausibility bound but runs off the end mid-way. This
// is the case the count check alone cannot catch, so the per-row guard has to.
VM_UNIT_TEST_CASE(DDSlotMapping_RejectsTruncatedRow) {
  MallocWriteStream ws(64);
  ws.WriteUnsigned<intptr_t>(2);  // two rows promised
  ws.WriteUnsigned<intptr_t>(10); ws.WriteUnsigned<intptr_t>(100);
  ws.WriteUnsigned<intptr_t>(55);
  ws.WriteUnsigned<intptr_t>(20);  // second row starts and stops

  ReadStream rs(ws.buffer(), ws.bytes_written());
  DDSlotMapping mapping;
  EXPECT(!mapping.ReadFromStream(&rs));
}

// --- DD function identity (--print_dd_function_identity_to) ------------------
//
// The load-bearing check for this dump is the six-fixture row-set comparison
// against their own .ddid files, which cannot live in this binary because it
// needs their gen_snapshot. These two tests pin what can regress silently
// in-tree: the wire format, and the alloc-stub key shape.

// index followed by FunctionKey's five varints, count header, no trailer.
// Decoded by hand rather than through a reader, so writer and reader cannot
// drift together and still pass.
VM_UNIT_TEST_CASE(DDFunctionIdentity_RoundTrip) {
  FunctionKey fn;
  fn.library_kernel_offset = 20;
  fn.owner_class_kernel_offset = 44770;
  fn.kernel_offset = 45250;
  fn.kind = 5;
  fn.signature_hash = 89373;

  FunctionKey stub;
  stub.library_kernel_offset = 1;
  stub.owner_class_kernel_offset = 59393;
  stub.kernel_offset = 0;
  stub.kind = FunctionKey::kAllocStubKind;
  stub.signature_hash = 0;

  DDFunctionIdentity info({{1379, fn}, {1253, stub}});

  MallocWriteStream ws(/*initial_size=*/256);
  info.WriteToStream(&ws);

  ReadStream rs(ws.buffer(), ws.bytes_written());
  EXPECT_EQ(static_cast<intptr_t>(2), rs.ReadUnsigned<intptr_t>());

  EXPECT_EQ(static_cast<intptr_t>(1379), rs.ReadUnsigned<intptr_t>());
  EXPECT_EQ(static_cast<intptr_t>(20), rs.ReadUnsigned<intptr_t>());
  EXPECT_EQ(static_cast<intptr_t>(44770), rs.ReadUnsigned<intptr_t>());
  EXPECT_EQ(static_cast<intptr_t>(45250), rs.ReadUnsigned<intptr_t>());
  EXPECT_EQ(static_cast<intptr_t>(5), rs.ReadUnsigned<intptr_t>());
  EXPECT_EQ(static_cast<intptr_t>(89373), rs.ReadUnsigned<intptr_t>());

  EXPECT_EQ(static_cast<intptr_t>(1253), rs.ReadUnsigned<intptr_t>());
  EXPECT_EQ(static_cast<intptr_t>(1), rs.ReadUnsigned<intptr_t>());
  EXPECT_EQ(static_cast<intptr_t>(59393), rs.ReadUnsigned<intptr_t>());
  EXPECT_EQ(static_cast<intptr_t>(0), rs.ReadUnsigned<intptr_t>());
  EXPECT_EQ(static_cast<intptr_t>(255), rs.ReadUnsigned<intptr_t>());
  EXPECT_EQ(static_cast<intptr_t>(0), rs.ReadUnsigned<intptr_t>());

  // No trailing scalar: the stream must be exactly consumed.
  EXPECT_EQ(static_cast<intptr_t>(0), rs.PendingBytes());
}

// The slot's winner is the voter's TARGET, not its caller. Established from
// their own dd_resolution.tsv: the synthesised voters pair
// (caller=real[2i], target=real[2i+1]) and slot i resolves to real[2i+1].
//
// This is worth a test of its own because swapping the two keeps every
// structural property intact -- the stream still parses, the slot still
// resolves, the counters still read "7 resolved" -- and only the identity of
// the winning function changes. The end-to-end oracle that catches it needs
// their gen_snapshot, so it cannot run here.
ISOLATE_UNIT_TEST_CASE(ResolveDDSlots_WinnerIsTheTargetNotTheCaller) {
  const Class& cls =
      Class::Handle(thread->isolate_group()->object_store()->object_class());
  const Array& functions = Array::Handle(cls.current_functions());
  EXPECT(functions.Length() >= 2);

  Function& caller = Function::Handle();
  Function& target = Function::Handle();
  caller ^= functions.At(0);
  target ^= functions.At(1);
  EXPECT(caller.ptr() != target.ptr());

  auto voters = std::make_unique<DDSlotVoters>();
  voters->AddVoter(0, FunctionKey::FromFunction(caller),
                   FunctionKey::FromFunction(target));

  ShorebirdLinker* linker = ShorebirdLinker::shared();
  linker->InitializeWithDDSlotVoters(std::move(voters));
  linker->ResolveDDSlots(thread, thread->zone());

  const DDSlotResolution* resolution = linker->resolution();
  EXPECT(resolution != nullptr);
  EXPECT(resolution->HasSlot(0));
  EXPECT_EQ(static_cast<uword>(target.ptr()), resolution->OwnerForSlot(0));
  EXPECT(resolution->OwnerForSlot(0) != static_cast<uword>(caller.ptr()));
}

// All 87 alloc-stub rows in their base.ddid carry kernel_offset == 0 and
// signature_hash == 0. A class with a real kernel_offset must not leak it into
// either field.
ISOLATE_UNIT_TEST_CASE(FunctionKey_ForAllocStub_ZeroesOffsetAndSignature) {
  const Class& cls =
      Class::Handle(thread->isolate_group()->object_store()->object_class());
  const FunctionKey key = FunctionKey::ForAllocStub(cls);

  EXPECT_EQ(static_cast<intptr_t>(0), key.kernel_offset);
  EXPECT_EQ(static_cast<uint32_t>(0), key.signature_hash);
  EXPECT_EQ(FunctionKey::kAllocStubKind, key.kind);
  EXPECT_EQ(cls.kernel_offset(), key.owner_class_kernel_offset);
}

// ===========================================================================
// Branch coverage: three paths in ResolveDDSlots not exercised by the
// existing WinnerIsTheTargetNotTheCaller test.
//
//   (1) Plurality vote with count > 1: multiple voters for one slot point at
//       the same target.  The `if (count > best)` branch in the plurality loop
//       must fire.
//
//   (2) Verify-only path: had_previous && winner != 0.  The first pass
//       resolves the slot; the second pass agrees on the same target and takes
//       the "carry the old decision" branch.
//
//   (3) Rescue path: had_previous && winner == 0.  The first pass resolves the
//       slot; the second pass has voters whose keys are absent from the key map,
//       so winner stays 0, and the slot is rescued from the previous resolution.
//
// Each test calls ResetDDSlotsForTest() before touching the singleton so that
// InitializeWithDDSlotVoters does not hit the "dd_slot_voters_ == nullptr"
// ASSERT from a previous test's leftover state.
// ResetDDSlotRewrites() is called for symmetry with IL-pass bookkeeping.
// ===========================================================================

// (1) Plurality vote: two voters for slot 0, both pointing at the same target.
//
// Design: two distinct callers, one shared target.  BuildKeyMap finds real
// functions from the object class; all three are in the loaded libraries.
// After both voters score, votes[target] == 2 > best == 1, so `count > best`
// fires and winner is set to target.
//
// Negative control: change the assertion from target.ptr() to caller0.ptr()
// and the test fails (the caller is not the winner).
ISOLATE_UNIT_TEST_CASE(ResolveDDSlots_PluralityVote_TwoVotersSameTarget) {
  ShorebirdLinker* linker = ShorebirdLinker::shared();
  linker->ResetDDSlotsForTest();
  ShorebirdLinker::ResetDDSlotRewrites();

  // Grab three distinct functions from the object class's method array.
  const Class& cls =
      Class::Handle(thread->isolate_group()->object_store()->object_class());
  const Array& functions = Array::Handle(cls.current_functions());
  EXPECT(functions.Length() >= 3);
  if (functions.Length() < 3) return;

  Function& caller0 = Function::Handle();
  Function& caller1 = Function::Handle();
  Function& target  = Function::Handle();
  caller0 ^= functions.At(0);
  caller1 ^= functions.At(1);
  target  ^= functions.At(2);
  EXPECT(caller0.ptr() != caller1.ptr());
  EXPECT(caller0.ptr() != target.ptr());
  EXPECT(caller1.ptr() != target.ptr());

  auto voters = std::make_unique<DDSlotVoters>();
  // Both callers vote for the same target on slot 0.
  voters->AddVoter(0, FunctionKey::FromFunction(caller0),
                   FunctionKey::FromFunction(target));
  voters->AddVoter(0, FunctionKey::FromFunction(caller1),
                   FunctionKey::FromFunction(target));

  linker->InitializeWithDDSlotVoters(std::move(voters));
  linker->ResolveDDSlots(thread, thread->zone());

  const DDSlotResolution* resolution = linker->resolution();
  EXPECT(resolution != nullptr);
  EXPECT(resolution->HasSlot(0));

  // Winner is target, not either caller.  Negative control: swap to caller0
  // and the test turns red.
  EXPECT_EQ(static_cast<uword>(target.ptr()), resolution->OwnerForSlot(0));
  EXPECT(resolution->OwnerForSlot(0) != static_cast<uword>(caller0.ptr()));
  EXPECT(resolution->OwnerForSlot(0) != static_cast<uword>(caller1.ptr()));
}

// A tied slot is decided after every vote has been counted, in the hash
// table's iteration order. The reference chooses B for AB and ABBA, and A
// for BA and BAAB. ABBA/BAAB also rule out a simple "last vote wins" fix.
ISOLATE_UNIT_TEST_CASE(ResolveDDSlots_TiedTargetsFollowHashTableOrder) {
  ShorebirdLinker* linker = ShorebirdLinker::shared();
  const Class& cls =
      Class::Handle(thread->isolate_group()->object_store()->object_class());
  const Array& functions = Array::Handle(cls.current_functions());
  EXPECT(functions.Length() >= 3);
  if (functions.Length() < 3) return;

  Function& caller = Function::Handle();
  Function& target_a = Function::Handle();
  Function& target_b = Function::Handle();
  caller ^= functions.At(0);
  target_a ^= functions.At(1);
  target_b ^= functions.At(2);
  EXPECT(caller.ptr() != target_a.ptr());
  EXPECT(caller.ptr() != target_b.ptr());
  EXPECT(target_a.ptr() != target_b.ptr());

  const FunctionKey caller_key = FunctionKey::FromFunction(caller);
  const FunctionKey target_keys[] = {FunctionKey::FromFunction(target_a),
                                     FunctionKey::FromFunction(target_b)};
  const std::vector<int> orders[] = {
      {0, 1}, {1, 0}, {0, 1, 1, 0}, {1, 0, 0, 1}};
  const int expected[] = {1, 0, 1, 0};
  for (intptr_t i = 0; i < 4; i++) {
    linker->ResetDDSlotsForTest();
    ShorebirdLinker::ResetDDSlotRewrites();
    auto voters = std::make_unique<DDSlotVoters>();
    for (int index : orders[i]) {
      voters->AddVoter(0, caller_key, target_keys[index]);
    }
    linker->InitializeWithDDSlotVoters(std::move(voters));
    linker->ResolveDDSlots(thread, thread->zone());

    const DDSlotResolution* resolution = linker->resolution();
    EXPECT(resolution != nullptr);
    EXPECT(resolution->HasSlot(0));
    const uword winner = expected[i] == 0 ? static_cast<uword>(target_a.ptr())
                                          : static_cast<uword>(target_b.ptr());
    EXPECT_EQ(winner, resolution->OwnerForSlot(0));
  }
}

// (2) Verify-only path: had_previous && winner != 0.
//
// First ResolveDDSlots resolves slot 0 to `target`.  Then the voters slot is
// reset while preserving the resolution.  A second pass with the same voter
// (same caller→target key pair) finds a winner and has a previous decision,
// taking the "carry the old owner" branch (preserved++, carried++).
//
// Negative control: if the verify-only branch were absent and fresh->SetSlot-
// Owner always stored the NEW winner, the result would still be `target` — the
// test checks the preserved branch via the preserved counter path indirectly.
// The more discriminating check is that the old_owner is carried: after the
// second pass the owner must still equal the target set by the first pass even
// if we swap caller/target on the second pass's voters.  That is the design
// used here: second-pass voters have caller=target, target=caller (swapped),
// so if the verify-only branch does not carry the old decision the owner would
// flip to what was formerly the caller.
ISOLATE_UNIT_TEST_CASE(ResolveDDSlots_VerifyOnlyPath_OwnerPreservedOnSecondPass) {
  ShorebirdLinker* linker = ShorebirdLinker::shared();
  linker->ResetDDSlotsForTest();
  ShorebirdLinker::ResetDDSlotRewrites();

  const Class& cls =
      Class::Handle(thread->isolate_group()->object_store()->object_class());
  const Array& functions = Array::Handle(cls.current_functions());
  EXPECT(functions.Length() >= 2);
  if (functions.Length() < 2) return;

  Function& caller = Function::Handle();
  Function& target  = Function::Handle();
  caller ^= functions.At(0);
  target  ^= functions.At(1);
  EXPECT(caller.ptr() != target.ptr());

  // --- Pass 1: resolve slot 0 to target ---------------------------------
  {
    auto voters = std::make_unique<DDSlotVoters>();
    voters->AddVoter(0, FunctionKey::FromFunction(caller),
                     FunctionKey::FromFunction(target));
    linker->InitializeWithDDSlotVoters(std::move(voters));
    linker->ResolveDDSlots(thread, thread->zone());

    const DDSlotResolution* res = linker->resolution();
    EXPECT(res != nullptr);
    EXPECT(res->HasSlot(0));
    EXPECT_EQ(static_cast<uword>(target.ptr()), res->OwnerForSlot(0));
  }

  // Keep resolution_ alive so the second pass sees had_previous == true.
  linker->ResetDDSlotsForTest(/*keep_resolution=*/true);

  // --- Pass 2: swap caller and target in the voter -----------------------
  // The second pass finds a winner (the former caller, now in target position),
  // but had_previous == true, so the verify-only branch carries the OLD owner.
  {
    auto voters = std::make_unique<DDSlotVoters>();
    // Deliberately swapped: what used to be caller is now the "target" key.
    voters->AddVoter(0, FunctionKey::FromFunction(target),
                     FunctionKey::FromFunction(caller));
    linker->InitializeWithDDSlotVoters(std::move(voters));
    linker->ResolveDDSlots(thread, thread->zone());
  }

  const DDSlotResolution* res2 = linker->resolution();
  EXPECT(res2 != nullptr);
  EXPECT(res2->HasSlot(0));

  // Verify-only path carries the FIRST pass's decision (original target),
  // not the second pass's new winner (the original caller).
  // Negative control: remove the verify-only branch so fresh->SetSlotOwner
  // always stores the new winner → owner becomes caller.ptr() → test red.
  EXPECT_EQ(static_cast<uword>(target.ptr()), res2->OwnerForSlot(0));
  EXPECT(res2->OwnerForSlot(0) != static_cast<uword>(caller.ptr()));
}

// (3) Rescue path: had_previous && winner == 0.
//
// First pass resolves slot 0 to `target`.  Second pass has voters with bogus
// keys (not in the key map) so every ScoreVoter call returns 0 and winner
// stays 0.  The rescue branch fires: slot 0 is carried from the previous
// resolution, so owner is still `target`.
//
// Negative control: remove the rescue branch so dropped++ runs instead →
// slot 0 is absent from fresh → HasSlot(0) is false → test red.
ISOLATE_UNIT_TEST_CASE(ResolveDDSlots_RescuePath_PreviousOwnerSurvivesEmptyVote) {
  ShorebirdLinker* linker = ShorebirdLinker::shared();
  linker->ResetDDSlotsForTest();
  ShorebirdLinker::ResetDDSlotRewrites();

  const Class& cls =
      Class::Handle(thread->isolate_group()->object_store()->object_class());
  const Array& functions = Array::Handle(cls.current_functions());
  EXPECT(functions.Length() >= 2);
  if (functions.Length() < 2) return;

  Function& caller = Function::Handle();
  Function& target  = Function::Handle();
  caller ^= functions.At(0);
  target  ^= functions.At(1);
  EXPECT(caller.ptr() != target.ptr());

  // --- Pass 1: resolve slot 0 to target ---------------------------------
  {
    auto voters = std::make_unique<DDSlotVoters>();
    voters->AddVoter(0, FunctionKey::FromFunction(caller),
                     FunctionKey::FromFunction(target));
    linker->InitializeWithDDSlotVoters(std::move(voters));
    linker->ResolveDDSlots(thread, thread->zone());

    const DDSlotResolution* res = linker->resolution();
    EXPECT(res != nullptr);
    EXPECT(res->HasSlot(0));
    EXPECT_EQ(static_cast<uword>(target.ptr()), res->OwnerForSlot(0));
  }

  // Keep the first resolution alive.
  linker->ResetDDSlotsForTest(/*keep_resolution=*/true);

  // --- Pass 2: voters with fabricated keys absent from the key map -------
  // library_kernel_offset = 0xDEADBEEF is never a real library offset, so
  // BuildKeyMap will not find it.  ScoreVoter returns 0 for both the caller
  // and target miss, leaving winner == 0 throughout the loop.
  {
    const FunctionKey bogus_caller{0xDEADBEEFL, 1, 1, 0, 1u};
    const FunctionKey bogus_target{0xDEADBEEFL, 2, 2, 0, 2u};

    auto voters = std::make_unique<DDSlotVoters>();
    voters->AddVoter(0, bogus_caller, bogus_target);
    linker->InitializeWithDDSlotVoters(std::move(voters));
    linker->ResolveDDSlots(thread, thread->zone());
  }

  const DDSlotResolution* res2 = linker->resolution();
  EXPECT(res2 != nullptr);

  // Rescue branch: slot 0 must still be present with the original target.
  // Negative control: remove the rescue branch (only drop++) → HasSlot(0)
  // returns false → test red.
  EXPECT(res2->HasSlot(0));
  EXPECT_EQ(static_cast<uword>(target.ptr()), res2->OwnerForSlot(0));
}

}  // namespace dart
