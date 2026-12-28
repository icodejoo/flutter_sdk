// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

#include <string.h>

#if defined(DART_HOST_OS_MACOS)
#include <mach/mach.h>
#include <mach/vm_map.h>
#include "vm/native_symbol.h"
#endif

#include "vm/stub_code.h"

namespace dart {
namespace shorebird {

// Their DW_AT_byte_size for WrapperAllocator. A compile-time assert needs no
// access to the private fields (which is why the offsetof version won't
// compile) and breaks the build the moment the layout drifts. Note that it
// constrains only widths: it passed just as happily when stub_page_ was a bare
// uword and wrapper_pages_ held uwords, which is precisely the bug that made
// the destructor unable to free anything.
//
// Apple only: 0x98 is read from their iOS binary's DWARF, and Layout holds a
// std::function whose width belongs to the target's C++ library. The Android
// engine build (engine-android CI run 52272072441) is a different library
// configuration with no DWARF of theirs to compare against, so asserting 0x98
// there would assert a guess. The macOS CI job keeps the check alive.
#if defined(DART_HOST_OS_MACOS)
static_assert(sizeof(WrapperAllocator) == 0x98,
              "WrapperAllocator must match Shorebird's 0x98 layout");
#endif

// CPU->Sim. This reported an empty range, with a comment saying the 272-byte
// body had not been transcribed yet. It has -- Generate\
// TransitionDartToSimulatorIfNeededStub emits it, and compare_stubs.py checks
// it against theirs. The comment outlived the work.
//
// An empty range is not inert: EnsureStubPage maps nothing, so AllocateMetadata
// returns nullptr forever and this direction can never hand out a wrapper.
// Nothing noticed because nothing asked it to; found by wiring
// Deserializer::WrapperForRunTarget to it.
void CPUToSimConfig::GetStubCodeRange(uword& code_start, uword& code_end) {
  if (Roots::Current() == nullptr ||
      StubCode::TransitionDartToSimulatorIfNeeded().ptr() == nullptr) {
    // Consulted before StubCode::Init() -- politely report "no stub yet"
    // rather than crashing on an uninitialized Code handle.
    code_start = 0;
    code_end = 0;
    return;
  }
  const Code& stub = StubCode::TransitionDartToSimulatorIfNeeded();
  if (stub.IsNull()) {
    code_start = 0;
    code_end = 0;
    return;
  }
  code_start = stub.EntryPoint();
  code_end = code_start + static_cast<uword>(stub.Size());
}

// Sim->CPU. This said the shared body was still a breakpoint placeholder. It is
// not: GenerateTransitionDartToCpuIfNeededStub emits all seven instructions,
// pinned to 28 bytes by an ASSERT_EQUAL against shared_body_size. The `brk` in
// it is part of the transcription -- kRunDartOnCPUCode, the code the simulator
// traps on to hand control back to the CPU -- not a stand-in for missing work.
//
// Second stale comment of its kind found in this file; the other one had
// CPUToSimConfig reporting an empty stub range long after the body landed.
void SimToCPUConfig::GetStubCodeRange(uword& code_start, uword& code_end) {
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

// A landing pad and its metadata are a fixed distance apart -- no page recovery,
// no index arithmetic. This works because landing_pad_size == metadata_size == 8,
// so pad i and Metadata[i] advance in lockstep and one constant displacement maps
// between them.
//
// This is not a simplification we chose; it is what their Sim->CPU shared body
// does, in three instructions:
//
//     mov  x17, #0x8000        ; == rx_mapping_size
//     add  x16, x16, x17       ; x16 held &pad[i] from the pad's own adr x16, #0
//     ldr  x16, [x16]          ; Metadata::target_entry_point
//
// See spikes/shorebird_linkinfo_oracle/WRAPPER_STUBS.md. Note the corollary that
// their metadata array is shifted by offset_of_first_wrapper_in_page_ along with
// the pads, rather than starting at the mapping's RW boundary. The earlier
// version here recovered the page by masking and indexed from that boundary,
// which differs from this by exactly that offset -- self-consistent, and wrong.
void* WrapperAllocator::MetadataForWrapper(uword wrapper) const {
  return reinterpret_cast<void*>(wrapper + MetadataOffset());
}

uword WrapperAllocator::WrapperOfMetadata(void* metadata) const {
  return reinterpret_cast<uword>(metadata) - MetadataOffset();
}

/// 返回包装入口所在的可执行映射基址，单映射时偏移为零。
static uword RXAreaStart(const VirtualMemory* page) {
  return page->start() + page->OffsetToExecutableAlias();
}

bool WrapperAllocator::ContainsEntryPoint(uword entry_point, uword* target) {
  const uword page = MappingStart(entry_point);
  bool is_ours = false;
  for (intptr_t i = 0; i < wrapper_pages_.length(); i++) {
    if (RXAreaStart(wrapper_pages_[i]) == page) {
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

#if defined(DART_HOST_OS_MACOS)
/// 只重映射可执行的映像页，避免把模拟器数据页或无签名的 JIT 页当作签名代码。
static bool CanRemapStub(uword address) {
#if !defined(DART_PRECOMPILED_RUNTIME)
  // In JIT builds only a stub in the host image (e.g. TestStubCodeRange)
  // can be remapped. Generated code must use the JIT allocation path.
  if (!NativeSymbolResolver::LookupSharedObject(address)) return false;
#endif
  vm_address_t region = address;
  vm_size_t size = 0;
  vm_region_basic_info_data_64_t info;
  mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t object_name = MACH_PORT_NULL;
  const kern_return_t status = vm_region_64(
      mach_task_self(), &region, &size, VM_REGION_BASIC_INFO_64,
      reinterpret_cast<vm_region_info_t>(&info), &count, &object_name);
  if (object_name != MACH_PORT_NULL) {
    mach_port_deallocate(mach_task_self(), object_name);
  }
  // vm_region_64 can return the next region after an unmapped hole.
  constexpr vm_prot_t kRX = VM_PROT_READ | VM_PROT_EXECUTE;
  return status == KERN_SUCCESS && region <= address &&
         (info.protection & kRX) == kRX;
}
#endif  // defined(DART_HOST_OS_MACOS)

VirtualMemory* WrapperAllocator::AllocateWrapperPage() {
  EnsureStubPage();
  if (stub_page_ == nullptr || stub_page_->size() > layout_.rx_mapping_size) {
    return nullptr;
  }

  // As in FfiCallbackMetadata::AllocateTrampolinePage, only an Apple JIT
  // copy needs MAP_JIT or a writable alias of executable memory.
#if defined(DART_HOST_OS_MACOS)
  const bool remap = CanRemapStub(stub_page_->start());
#endif
#if defined(DART_HOST_OS_MACOS) && !defined(DART_PRECOMPILED_RUNTIME)
  const bool is_executable = !remap;
#else
  const bool is_executable = false;
#endif
  VirtualMemory* page = VirtualMemory::AllocateAligned(
      layout_.MappingSize(), layout_.MappingAlignment(), is_executable,
      layout_.wrapper_page_name);
  if (page == nullptr) return nullptr;

#if defined(DART_HOST_OS_MACOS)
  if (remap) {
    if (!stub_page_->DuplicateRX(page)) {
      delete page;
      return nullptr;
    }
    return page;
  }
#endif

  memcpy(page->address(), stub_page_->address(), stub_page_->size());  // NOLINT
#if defined(DART_HOST_OS_MACOS) && defined(DART_PRECOMPILED_RUNTIME)
  // An unsigned, non-executable patch in Apple AOT is simulator input only.
  VirtualMemory::Protect(page->address(), layout_.rx_mapping_size,
                         VirtualMemory::kReadOnly);
#else
  VirtualMemory::WriteProtectCode(page->address(), layout_.rx_mapping_size);
  if (page->OffsetToExecutableAlias() != 0) {
    VirtualMemory::Protect(
        reinterpret_cast<void*>(RXAreaStart(page) + layout_.rx_mapping_size),
        layout_.rw_mapping_size, VirtualMemory::kReadWrite);
  }
#endif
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

  // Reserve the pad, then derive its metadata slot the same way the shared body
  // will at run time. Deriving it rather than computing a second, parallel
  // formula is what keeps the two from drifting apart.
  const uword wrapper = RXAreaStart(CurrentPage()) +
                        offset_of_first_wrapper_in_page_ +
                        index * layout_.landing_pad_size;
  return MetadataForWrapper(wrapper);
}


}  // namespace shorebird
}  // namespace dart
