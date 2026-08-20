// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/linker.h"

#include <memory>

#include "platform/assert.h"
#include "platform/globals.h"

namespace dart {
namespace shorebird {

// Their binary allocates 0x88 = 136 bytes in shared() via malloc(1, 0x88).
// A size match is weak evidence (same-width substitutions pass), but it is
// still the strongest compile-time check available given the absence of DWARF.
static_assert(sizeof(ShorebirdLinker) == 0x88,
              "ShorebirdLinker layout does not match their measured 136 bytes; "
              "check field sizes and padding");

ShorebirdLinker::ShorebirdLinker()
    : gap0_{},
      object_pool_reserved_{},
      gap1_{},
      dd_slot_reserved_{},
      resolution_reserved_{},
      unordered_map_reserved_{},
      load_factor_(1.0f),
      pad_{},
      initialized_flag_(0),
      pad2_{} {}

ShorebirdLinker* ShorebirdLinker::shared() {
  // Function-local static: __cxa_guard_acquire/release pattern, matching their
  // disassembly of shared() at 0x100199878. The guard variable in their binary
  // lives at 0x1005214b8, the pointer at 0x1005214b0.
  static ShorebirdLinker* instance = new ShorebirdLinker();
  return instance;
}

void ShorebirdLinker::InitializeWithClassTableLinkInfo(
    std::unique_ptr<ClassTableLinkInfo> base,
    std::unique_ptr<ClassTableLinkInfo> patch) {
  // ASSERT string from their binary: "base_class_table_ == nullptr &&
  // patch_class_table_ == nullptr"
  ASSERT(base_class_table_ == nullptr && patch_class_table_ == nullptr);
  base_class_table_ = std::move(base);
  patch_class_table_ = std::move(patch);
  // Set the flag byte (strb w8,[x0,#0x80] at 0x10019995c in their binary).
  initialized_flag_ = 1;
}

void ShorebirdLinker::InitializeWithFieldTableLinkInfo(
    std::unique_ptr<FieldTableLinkInfo> base) {
  // ASSERT string from their binary: "base_field_table_ == nullptr"
  ASSERT(base_field_table_ == nullptr);
  base_field_table_ = std::move(base);
}

void ShorebirdLinker::InitializeWithDispatchTableLinkInfo(
    std::unique_ptr<DispatchTableLinkInfo> base) {
  // ASSERT string from their binary: "base_dispatch_table_ == nullptr"
  ASSERT(base_dispatch_table_ == nullptr);
  base_dispatch_table_ = std::move(base);
}

}  // namespace shorebird
}  // namespace dart
