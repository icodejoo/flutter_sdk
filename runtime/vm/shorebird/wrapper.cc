// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

#include "vm/stub_code.h"

namespace dart {
namespace shorebird {

// Their DW_AT_byte_size for WrapperAllocator. A compile-time assert needs no
// access to the private fields (which is why the offsetof version won't
// compile) and breaks the build the moment the layout drifts. Note that it
// constrains only widths: it passed just as happily when stub_page_ was a bare
// uword and wrapper_pages_ held uwords, which is precisely the bug that made
// the destructor unable to free anything.
static_assert(sizeof(WrapperAllocator) == 0x98,
              "WrapperAllocator must match Shorebird's 0x98 layout");

// CPU->Sim stub body (272 B) is not yet transcribed from Shorebird's binary.
// Stays empty until that work lands; the stub generator emits a breakpoint
// placeholder, and nothing should call into it before it is real.
void CPUToSimConfig::GetStubCodeRange(uword& code_start, uword& code_end) {
  code_start = 0;
  code_end = 0;
}

// Sim->CPU stub body (28 B) is a breakpoint placeholder for now -- the real
// body lands in a later commit. Reporting the real range here is still correct:
// it makes EnsureStubPage map the page and lets AllocateMetadata hand out pads,
// and it is the live reference that prevents the linker from dead-stripping
// wrapper.cc out of gen_snapshot. Callers must not actually *enter* a pad until
// the real body replaces the breakpoint.
//
// Sim->CPU stub body (28 B) is a breakpoint placeholder for now -- the real
// body lands in a later commit. Reporting the real range here is still correct:
// it makes EnsureStubPage map the page and lets AllocateMetadata hand out pads,
// and it is the live reference that prevents the linker from dead-stripping
// wrapper.cc out of gen_snapshot. Callers must not actually *enter* a pad until
// the real body replaces the breakpoint.
//
// DART_NOINLINE is deliberate: without it the compiler inlines this into
// InitSimToCpuWrapperPage (same TU), erasing the inter-section call that the
// linker needs to keep every symbol in wrapper.cc alive under -dead_strip.
DART_NOINLINE void SimToCPUConfig::GetStubCodeRange(uword& code_start,
                                                    uword& code_end) {
  if (Roots::Current() == nullptr ||
      StubCode::TransitionDartToCpuIfNeeded().ptr() == nullptr) {
    // Consulted before StubCode::Init() -- politely report "no stub yet"
    // rather than crashing on an uninitialized Code handle.
    code_start = 0;
    code_end = 0;
    return;
  }
  const Code& stub = StubCode::TransitionDartToCpuIfNeeded();
  if (stub.IsNull()) {
    code_start = 0;
    code_end = 0;
    return;
  }
  code_start = stub.EntryPoint();
  code_end = code_start + static_cast<uword>(stub.Size());
}

uword WrapperAllocator::Layout::CodeSize() const {
  if (get_stub_code_range == nullptr) {
    return 0;
  }
  uword code_start = 0;
  uword code_end = 0;
  get_stub_code_range(code_start, code_end);
  return code_end - code_start;
}

WrapperAllocator::WrapperAllocator(const Layout& layout) : layout_(layout) {}

WrapperAllocator::~WrapperAllocator() {
  // Upstream's ~FfiCallbackMetadata, verbatim: the VirtualMemory objects are
  // new-allocated and own their mappings, so deleting them unmaps the pages.
  delete stub_page_;
  for (intptr_t i = 0; i < wrapper_pages_.length(); i++) {
    delete wrapper_pages_[i];
  }
}

uword WrapperAllocator::MappingStart(uword address) const {
  return address & ~static_cast<uword>(layout_.MappingAlignment() - 1);
}

intptr_t WrapperAllocator::MetadataOffset() const {
  return layout_.rx_mapping_size;
}

void* WrapperAllocator::MetadataForWrapper(uword wrapper) const {
  const uword page = MappingStart(wrapper);
  const intptr_t index = static_cast<intptr_t>(
      (wrapper - page - offset_of_first_wrapper_in_page_) /
      layout_.landing_pad_size);
  return reinterpret_cast<void*>(page + MetadataOffset() +
                                 index * layout_.metadata_size);
}

uword WrapperAllocator::WrapperOfMetadata(void* metadata) const {
  const uword address = reinterpret_cast<uword>(metadata);
  const uword page = MappingStart(address);
  const intptr_t index = static_cast<intptr_t>(
      (address - page - MetadataOffset()) / layout_.metadata_size);
  return page + offset_of_first_wrapper_in_page_ +
         index * layout_.landing_pad_size;
}

bool WrapperAllocator::ContainsEntryPoint(uword entry_point, uword* target) {
  const uword page = MappingStart(entry_point);
  bool is_ours = false;
  for (intptr_t i = 0; i < wrapper_pages_.length(); i++) {
    if (wrapper_pages_[i]->start() == page) {
      is_ours = true;
      break;
    }
  }
  if (!is_ours) {
    return false;
  }

  const uword first = page + offset_of_first_wrapper_in_page_;
  if (entry_point < first) {
    return false;
  }
  const uword delta = entry_point - first;
  if ((delta % layout_.landing_pad_size) != 0) {
    return false;
  }
  if ((delta / layout_.landing_pad_size) >=
      static_cast<uword>(layout_.num_wrappers_per_page)) {
    return false;
  }

  if (target != nullptr) {
    *target = reinterpret_cast<Metadata*>(MetadataForWrapper(entry_point))
                  ->target_entry_point;
  }
  return true;
}

void WrapperAllocator::EnsureStubPage() {
  if (stub_page_ != nullptr) {
    return;
  }

  uword code_start = 0;
  uword code_end = 0;
  layout_.get_stub_code_range(code_start, code_end);
  if (code_start == 0 || code_end <= code_start) {
    return;
  }

  const uword page_start =
      Utils::RoundDown(code_start, VirtualMemory::PageSize());
  ASSERT((code_start - page_start) + (code_end - code_start) <=
         static_cast<uword>(layout_.rx_mapping_size));

  // The end bound is tight and deliberately unaligned. Rounding it up to a page
  // would make DuplicateRX read past the end of the code area -- upstream's
  // EnsureStubPageLocked carries the same comment for the same reason. Our
  // previous version remapped a fixed rx_mapping_size from the stub address
  // regardless of how long the stub actually was.
  stub_page_ = VirtualMemory::ForImagePage(
      reinterpret_cast<void*>(page_start), code_end - page_start);
  offset_of_first_wrapper_in_page_ = code_start - page_start;
}

VirtualMemory* WrapperAllocator::AllocateWrapperPage() {
  EnsureStubPage();
  if (stub_page_ == nullptr) {
    return nullptr;
  }

  // Aligning to MappingAlignment() is what lets MappingStart() recover a page
  // base by masking, so a wrapper address alone is enough to find its metadata.
  VirtualMemory* page = VirtualMemory::AllocateAligned(
      layout_.MappingSize(), layout_.MappingAlignment(),
      /*is_executable=*/false, /*is_compressed=*/false,
      layout_.wrapper_page_name);
  if (page == nullptr) {
    return nullptr;
  }

  // Copy-on-write duplicate of the stub's code over the RX half. Divergence
  // stays local to this mapping; nothing writes instructions at runtime.
  if (!stub_page_->DuplicateRX(page)) {
    delete page;
    return nullptr;
  }
  return page;
}

void WrapperAllocator::EnsureNextWrapperEntry() {
  if (wrappers_left_in_current_page_ > 0) {
    return;
  }
  VirtualMemory* page = AllocateWrapperPage();
  if (page == nullptr) {
    return;
  }
  wrapper_pages_.Add(page);
  wrappers_left_in_current_page_ =
      static_cast<size_t>(layout_.num_wrappers_per_page);
}

void* WrapperAllocator::AllocateMetadata() {
  EnsureNextWrapperEntry();
  if (wrappers_left_in_current_page_ == 0) {
    return nullptr;
  }

  const intptr_t index = layout_.num_wrappers_per_page -
                         static_cast<intptr_t>(wrappers_left_in_current_page_);
  wrappers_left_in_current_page_--;
  return reinterpret_cast<void*>(CurrentPage()->start() + MetadataOffset() +
                                 index * layout_.metadata_size);
}

void InitSimToCpuWrapperPage() {
  // Confirm the stub is visible and record its range for later use. This is a
  // no-op while the shared body is a breakpoint placeholder -- the real work
  // happens once the body is transcribed and a WrapperAllocator hands out pads.
  // The call itself is what matters architecturally: it is the only live
  // reference from stub_code.cc into wrapper.cc, and without it -dead_strip
  // removes the entire allocator from gen_snapshot.
  uword start = 0;
  uword end = 0;
  SimToCPUConfig::GetStubCodeRange(start, end);
  USE(start);
  USE(end);
}

}  // namespace shorebird
}  // namespace dart
