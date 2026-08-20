// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/linker.h"

#include "vm/unit_test.h"

namespace dart {
namespace shorebird {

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

}  // namespace shorebird
}  // namespace dart
