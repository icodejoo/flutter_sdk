// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

namespace dart {
namespace shorebird {

// The real implementations resolve the generated stub's address range. The
// stubs do not exist until plan #2, so these report an empty range for now.
// Task 3 tests assert that an empty range is rejected rather than remapped.
CodeRange CPUToSimConfig::GetStubCodeRange() {
  return CodeRange();
}

CodeRange SimToCPUConfig::GetStubCodeRange() {
  return CodeRange();
}

}  // namespace shorebird
}  // namespace dart
