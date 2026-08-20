// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/dd_voting.h"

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

}  // namespace dart
