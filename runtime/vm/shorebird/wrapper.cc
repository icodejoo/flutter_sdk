// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

#include <string.h>

#if defined(DART_TARGET_OS_MACOS) && !defined(DART_TARGET_OS_MACOS_IOS)
#include <mach/mach.h>
#include <mach/mach_vm.h>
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
static_assert(sizeof(WrapperAllocator) == 0x98,
              "WrapperAllocator must match Shorebird's 0x98 layout");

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

// Whether the mapping containing `address` is one the CPU may execute.
//
// This asks DuplicateRX's own documented precondition -- virtual_memory.h:122,
// "Assumes `this` has RX protection and is codesigned" -- instead of assuming
// it. vm_remap can only hand back the protection the source already has; it
// reports it in current_protection, and upstream then asserts that it includes
// VM_PROT_EXECUTE (virtual_memory_posix.cc:893). So "may we remap?" is exactly
// "is the source executable?", which is a fact about the mapping and worth
// reading rather than deriving from a flag: FLAG_use_simulator is the reason
// the *generated* stub's page is not executable, but it says nothing about a
// stub range that points into the host binary's own __TEXT, which is what
// wrapper_test.cc's TestStubCodeRange does.
#if defined(DART_TARGET_OS_MACOS) && !defined(DART_TARGET_OS_MACOS_IOS)
static bool IsExecutableMapping(uword address) {
  mach_vm_address_t region = static_cast<mach_vm_address_t>(address);
  mach_vm_size_t region_size = 0;
  vm_region_basic_info_data_64_t info;
  mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t object_name = MACH_PORT_NULL;
  const kern_return_t status = mach_vm_region(
      mach_task_self(), &region, &region_size, VM_REGION_BASIC_INFO_64,
      reinterpret_cast<vm_region_info_t>(&info), &count, &object_name);
  if (status != KERN_SUCCESS) return false;
  // mach_vm_region answers with the first region at or *after* the address, so
  // a hole below a mapping would otherwise read as that mapping.
  if (region > static_cast<mach_vm_address_t>(address)) return false;
  return (info.protection & VM_PROT_EXECUTE) != 0;
}
#endif  // defined(DART_TARGET_OS_MACOS) && !defined(DART_TARGET_OS_MACOS_IOS)

VirtualMemory* WrapperAllocator::AllocateWrapperPage() {
  EnsureStubPage();
  if (stub_page_ == nullptr) {
    return nullptr;
  }

  // Aligning to MappingAlignment() lets MappingStart() recover a page base by
  // masking, which is how ContainsEntryPoint tests page ownership. It is not
  // needed to find a wrapper's metadata -- that is a constant displacement.
  VirtualMemory* page = VirtualMemory::AllocateAligned(
      layout_.MappingSize(), layout_.MappingAlignment(),
      /*is_executable=*/false, /*is_compressed=*/false,
      layout_.wrapper_page_name);
  if (page == nullptr) {
    return nullptr;
  }

  // Copy-on-write duplicate of the stub's code over the RX half. Divergence
  // stays local to this mapping; nothing writes instructions at runtime.
  //
  // ...but only when the source really is executable. When the stub range is a
  // *generated* stub and the simulator is in charge, it is not: Page::Allocate
  // (heap/page.cc:76) drops kExecutable whenever FLAG_use_simulator is on,
  // because generated code is interpreted and never branched to. vm_remap then
  // hands back current_protection == VM_PROT_READ and DuplicateRX's
  // postcondition (ASSERT_EQUAL(current_protection & read_execute,
  // read_execute), virtual_memory_posix.cc:893) is false. That ASSERT is
  // compiled out of release, which is the only reason this went unseen -- the
  // mapping it produced was never RX in any simulator build, silently.
  //
  // Nor is it a corner case: wrappers exist only to cross between host CPU code
  // and simulated code, so the production caller
  // (Deserializer::WrapperForRunTarget) runs in a simulating configuration
  // every time, and the remap could never deliver there what it promised.
  //
  // Upstream meets the same wall and answers it by not remapping:
  // FfiCallbackMetadata::AllocateTrampolinePage's should_remap_stub_page is
  // false unless DART_HOST_OS_MACOS && DART_PRECOMPILED_RUNTIME, and its other
  // branch copies the bytes. Copying is what is wanted here too -- the
  // simulator *reads* the shared body's instructions out of this page, so the
  // bytes must be present, but nothing executes them natively, so the page need
  // not be executable, and it is already allocated non-executable just above.
  //
  // ⚠️ What this does NOT reproduce: upstream's simulator path avoids the whole
  // problem by pointing its stub range at a host-native assembly trampoline
  // (SimulatorFfiCallbackTrampoline, ffi_callback_metadata.cc:35) rather than at
  // a generated stub, which keeps the source page RX. Shorebird presumably does
  // something equivalent for the CPU->Sim direction, where host code must be
  // able to branch to the wrapper. We have no evidence of what, so this does not
  // invent one; it makes the page hold the right bytes and leaves that open.
#if defined(DART_TARGET_OS_MACOS) && !defined(DART_TARGET_OS_MACOS_IOS)
  const bool can_remap = IsExecutableMapping(stub_page_->start());
#else
  const bool can_remap = false;
#endif

  if (!can_remap) {
    if (stub_page_->size() > page->size()) {
      delete page;
      return nullptr;
    }
    memcpy(page->address(), stub_page_->address(),  // NOLINT
           stub_page_->size());
    return page;
  }

#if defined(DART_TARGET_OS_MACOS) && !defined(DART_TARGET_OS_MACOS_IOS)
  if (!stub_page_->DuplicateRX(page)) {
    delete page;
    return nullptr;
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
  const uword wrapper = CurrentPage()->start() +
                        offset_of_first_wrapper_in_page_ +
                        index * layout_.landing_pad_size;
  return MetadataForWrapper(wrapper);
}


}  // namespace shorebird
}  // namespace dart
