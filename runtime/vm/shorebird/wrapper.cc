// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>

namespace dart {
namespace shorebird {

// Their DW_AT_byte_size for WrapperAllocator. A compile-time assert needs no
// access to the private fields (which is why the offsetof version won't
// compile), costs nothing at runtime, and breaks the build the moment the
// layout drifts. Field *ordering* is covered more meaningfully by the
// round-trip arithmetic tests than an offset check would be.
static_assert(sizeof(WrapperAllocator) == 0x98,
              "WrapperAllocator must match Shorebird's 0x98 layout");

// The real implementations resolve the generated stub's address range. The
// stubs do not exist until plan #2, so these report an empty range for now.
// Task 3 tests assert that an empty range is rejected rather than remapped.
CodeRange CPUToSimConfig::GetStubCodeRange() {
  return CodeRange();
}

CodeRange SimToCPUConfig::GetStubCodeRange() {
  return CodeRange();
}

WrapperAllocator::WrapperAllocator(const Layout& layout)
    : offset_of_first_wrapper_in_page_(layout.shared_body_size),
      wrappers_left_in_current_page_(0),
      layout_(layout) {}

WrapperAllocator::~WrapperAllocator() {}

intptr_t WrapperAllocator::MetadataOffset(uword page, uword wrapper) const {
  const intptr_t index = static_cast<intptr_t>(
      (wrapper - page - offset_of_first_wrapper_in_page_) /
      layout_.landing_pad_size);
  return index * layout_.metadata_size;
}

uword WrapperAllocator::MetadataForWrapper(uword page, uword wrapper) const {
  return page + layout_.rx_mapping_size + MetadataOffset(page, wrapper);
}

uword WrapperAllocator::WrapperOfMetadata(uword page, uword metadata) const {
  const intptr_t index = static_cast<intptr_t>(
      (metadata - page - layout_.rx_mapping_size) / layout_.metadata_size);
  return page + offset_of_first_wrapper_in_page_ +
         index * layout_.landing_pad_size;
}

bool WrapperAllocator::ContainsEntryPoint(uword page, uword entry_point) const {
  const uword first = page + offset_of_first_wrapper_in_page_;
  if (entry_point < first) {
    return false;
  }
  const uword delta = entry_point - first;
  if ((delta % layout_.landing_pad_size) != 0) {
    return false;
  }
  return (delta / layout_.landing_pad_size) <
         static_cast<uword>(layout_.num_wrappers_per_page);
}

bool WrapperAllocator::AllocateWrapperPage(const CodeRange& stub_code,
                                           uword* page) {
  if (stub_code.size() <= 0) {
    return false;
  }

  const mach_vm_size_t total =
      static_cast<mach_vm_size_t>(layout_.rx_mapping_size) +
      static_cast<mach_vm_size_t>(layout_.rw_mapping_size);

  // Reserve both halves as one contiguous region so that the metadata half is
  // always exactly rx_mapping_size above the wrapper half, which is the
  // invariant MetadataForWrapper relies on.
  mach_vm_address_t base = 0;
  if (mach_vm_allocate(mach_task_self(), &base, total, VM_FLAGS_ANYWHERE) !=
      KERN_SUCCESS) {
    return false;
  }

  // Overwrite the RX half with a COW view of the stub's code. copy=TRUE is what
  // makes this copy-on-write rather than shared, so per-page divergence stays
  // local to this mapping.
  mach_vm_address_t target = base;
  vm_prot_t cur_prot = VM_PROT_NONE;
  vm_prot_t max_prot = VM_PROT_NONE;
  const kern_return_t kr = mach_vm_remap(
      mach_task_self(), &target,
      static_cast<mach_vm_size_t>(layout_.rx_mapping_size),
      /*mask=*/0, VM_FLAGS_OVERWRITE, mach_task_self(),
      static_cast<mach_vm_address_t>(stub_code.begin),
      /*copy=*/TRUE, &cur_prot, &max_prot, VM_INHERIT_NONE);
  if (kr != KERN_SUCCESS) {
    mach_vm_deallocate(mach_task_self(), base, total);
    return false;
  }

  wrapper_pages_.Add(static_cast<uword>(base));
  *page = static_cast<uword>(base);
  return true;
}

}  // namespace shorebird
}  // namespace dart
