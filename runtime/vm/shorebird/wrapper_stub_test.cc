// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

#include "vm/stub_code.h"
#include "vm/unit_test.h"

namespace dart {
namespace shorebird {

// Stubs are generated at VM startup, so this needs an isolate -- VM_UNIT_TEST_CASE
// runs without one and StubCode would not be initialized.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdWrappersExist) {
  EXPECT(!StubCode::ShorebirdCpuToSimWrapper().IsNull());
  EXPECT(!StubCode::ShorebirdSimToCpuWrapper().IsNull());
  EXPECT(StubCode::ShorebirdCpuToSimWrapper().Size() > 0);
  EXPECT(StubCode::ShorebirdSimToCpuWrapper().Size() > 0);
}

}  // namespace shorebird
}  // namespace dart
