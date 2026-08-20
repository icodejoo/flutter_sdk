// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_VM_SHOREBIRD_WRAPPER_H_
#define RUNTIME_VM_SHOREBIRD_WRAPPER_H_

#include <functional>

#include "platform/globals.h"
#include "platform/growable_array.h"
#include "platform/utils.h"
#include "vm/virtual_memory.h"

namespace dart {
namespace shorebird {

// This class is a generalization of the upstream trampoline-page machinery in
// runtime/vm/ffi_callback_metadata.{h,cc}, and is written against it rather
// than from scratch. The correspondence is field for field:
//
//   stub_page_                        stub_page_                    (same name)
//   wrapper_pages_                    trampoline_pages_
//   offset_of_first_wrapper_in_page_  offset_of_first_trampoline_in_page_
//   layout_                           a set of static constexpr functions
//
// Upstream serves one direction, so its sizes are compile-time constants.
// Shorebird needs two (CPU->Sim and Sim->CPU), so the constants are lifted into
// a runtime Layout, and upstream's metadata free list becomes a bump cursor.
// Everything else -- the [RX][RW] page pair, the COW duplication of the stub's
// own code page, recovering a page base by masking an address, and the page
// ownership that makes the destructor able to unmap -- is upstream's.
//
// Consequently the numbers below are not magic constants recovered from their
// binary; they are upstream values, and upstream shows the derivations:
//   kPageSize 16384    = upstream's DART_TARGET_OS_MACOS && TARGET_ARCH_ARM64
//                        branch, 16 * KB
//   kLandingPadSize 8  = upstream's arm64 kNativeCallbackTrampolineSize
//   kRxMappingSize     = upstream's RXMappingSize(), 2 * kPageSize -- two pages
//                        so that a stub landing near a page boundary still fits
//
// Signatures come from DW_TAG_subprogram entries in their shipped dSYM, see
// spikes/shorebird_linkinfo_oracle/dwarf_types/WrapperAllocator.txt. Their
// wrapper.h line numbers are quoted so each declaration can be checked back
// against that dump.

// Metadata is a single target address. Allocating a wrapper writes here and
// nowhere else -- no instructions are emitted at runtime.
struct Metadata {
  uword target_entry_point;
};

// Direction-independent numbers. Both of their configs carry identical values
// for everything except kSharedBodySize.
struct WrapperConfigBase {
  static constexpr intptr_t kPageSize = 16384;
  static constexpr intptr_t kLandingPadSize = 8;
  static constexpr intptr_t kRxMappingSize = 2 * kPageSize;
  static constexpr intptr_t kRwMappingSize = 32768;
  static constexpr intptr_t kMetadataSize = sizeof(Metadata);  // 8
};

// Host CPU code calling into simulated code.
struct CPUToSimConfig : public WrapperConfigBase {
  static constexpr intptr_t kSharedBodySize = 272;
  static constexpr const char* kWrapperPageName = "cpu-to-sim wrappers";
  static void GetStubCodeRange(uword& code_start, uword& code_end);
};

// Simulated code calling out to host CPU code.
struct SimToCPUConfig : public WrapperConfigBase {
  static constexpr intptr_t kSharedBodySize = 28;
  static constexpr const char* kWrapperPageName = "sim-to-cpu wrappers";
  static void GetStubCodeRange(uword& code_start, uword& code_end);
};

// Selects the per-direction configuration. Their DWARF names the two
// instantiations as the template arguments to Layout::fromTemplate, so this
// indirection is theirs, not ours.
template <typename Config>
struct WrapperLayout : public Config {};

// Hands out fixed-size landing pads from COW-remapped pages.
// Their wrapper.h:72; DW_AT_byte_size 0x98.
class WrapperAllocator {
 public:
  // Their wrapper.h:77; DW_AT_byte_size 0x60. Members are const in their DWARF,
  // so a Layout is built once and never edited. Keeping it an aggregate (no
  // user-declared constructor) is what allows const members to be initialized.
  struct Layout {
    const intptr_t page_size = 0;              // 0x00
    const intptr_t rx_mapping_size = 0;        // 0x08
    const intptr_t rw_mapping_size = 0;        // 0x10
    const intptr_t num_wrappers_per_page = 0;  // 0x18
    const intptr_t metadata_size = 0;          // 0x20
    const intptr_t landing_pad_size = 0;       // 0x28
    const intptr_t shared_body_size = 0;       // 0x30
    const char* wrapper_page_name = nullptr;   // 0x38
    // Their wrapper.h:90, DWARF type void(unsigned long&, unsigned long&).
    // The two out-parameters are the (code_start, code_end) pair that upstream
    // EnsureStubPageLocked computes locally; hoisting it into a callback is
    // what lets one class serve both directions.
    std::function<void(uword&, uword&)> get_stub_code_range;  // 0x40

    // Their wrapper.h:93. The wrapper count is derived, never spelled out: a
    // run of fixed-size landing pads followed by one shared body fills a page.
    // The order is upstream's GenerateFfiCallbackTrampolineStub, which emits
    // NumCallbackTrampolinesPerPage() two-instruction pads, asserts the code
    // size is exactly pads * pad size, and only then binds the shared body.
    // That is also why offset_of_first_wrapper_in_page_ is measured from the
    // stub's entry point: the entry point is the first pad.
    // Reproduces both of their counts -- 2014 for CPUToSim, and 2044 for
    // SimToCPU, the latter a truncated 2044.5.
    template <typename C>
    static Layout fromTemplate() {
      return Layout{C::kPageSize,
                    C::kRxMappingSize,
                    C::kRwMappingSize,
                    (C::kPageSize - C::kSharedBodySize) / C::kLandingPadSize,
                    C::kMetadataSize,
                    C::kLandingPadSize,
                    C::kSharedBodySize,
                    C::kWrapperPageName,
                    C::GetStubCodeRange};
    }

    // Their wrapper.h:113, returns uword. Size of the stub's own code, which
    // only the callback knows. INFERRED: the DWARF gives the name, return type
    // and constness, not the body; this definition is the one consistent with
    // upstream's use of trampoline_code.Size().
    uword CodeSize() const;

    // Their wrapper.h:116 and :117. Upstream's MappingSize() and
    // MappingAlignment(). The alignment is what makes a page base recoverable
    // from any address inside it by masking, which is how their one-argument
    // MetadataForWrapper can work without being told the page.
    intptr_t MappingSize() const { return rx_mapping_size + rw_mapping_size; }
    intptr_t MappingAlignment() const {
      return Utils::RoundUpToPowerOfTwo(MappingSize());
    }
  };

  explicit WrapperAllocator(const Layout& layout);
  ~WrapperAllocator();

  // Their wrapper.h:127. Whether an address is one of our wrapper entry points;
  // on success the out-parameter receives the target stored for it.
  // INFERRED: the DWARF gives `bool(uword, uword*)` but not what the out
  // parameter means. Target is the reading that makes this usable as the
  // "is this PC a wrapper, and what does it stand for" query at a boundary.
  bool ContainsEntryPoint(uword entry_point, uword* target);

  // Their wrapper.h:130. Reserves the next landing pad and returns its
  // metadata slot; the caller stores the target there and converts to an entry
  // point with WrapperOfMetadata. Returns nullptr if no page could be mapped.
  // They have no WrapEntryPoint -- this pair is the whole allocation API.
  void* AllocateMetadata();

  // Their wrapper.h:131 and :132. Inverses of each other. Neither is told the
  // page: it is recovered by masking with MappingAlignment().
  uword WrapperOfMetadata(void* metadata) const;
  void* MetadataForWrapper(uword wrapper) const;

  const Layout& layout() const { return layout_; }

 private:
  // Their wrapper.h:135. Wraps the stub's own code page, without owning it, so
  // that AllocateWrapperPage can duplicate it. No-op once done, and a no-op
  // while the configs still report an empty range.
  void EnsureStubPage();

  // Their wrapper.h:136, returns VirtualMemory*. One [RX][RW] mapping: the RX
  // half is a copy-on-write duplicate of the stub's code, the RW half is fresh
  // zeroed metadata.
  VirtualMemory* AllocateWrapperPage();

  // Their wrapper.h:137, returns void -- the cursor fields carry the result.
  void EnsureNextWrapperEntry();

  // Their wrapper.h:139, const, no arguments: the offset of the metadata array
  // within a page, which is a constant, not a per-wrapper value.
  intptr_t MetadataOffset() const;

  // Page base for any address inside a page. Upstream MappingStart().
  uword MappingStart(uword address) const;

  // The page being handed out of. Deliberately not a field: their DWARF lists
  // exactly five members summing to 0x98, with no current-page slot, and the
  // most recently mapped page is already the last element of wrapper_pages_.
  VirtualMemory* CurrentPage() const {
    return wrapper_pages_.is_empty() ? nullptr : wrapper_pages_.Last();
  }

  VirtualMemory* stub_page_ = nullptr;                // 0x00
  MallocGrowableArray<VirtualMemory*> wrapper_pages_;  // 0x08
  uword offset_of_first_wrapper_in_page_ = 0;         // 0x28
  size_t wrappers_left_in_current_page_ = 0;          // 0x30
  Layout layout_;                                     // 0x38

  DISALLOW_COPY_AND_ASSIGN(WrapperAllocator);
};

// Called once from StubCode::Init() after InitializationDone(). Queries the
// Sim→CPU stub's code range to verify it is reachable and to create a live
// reference from stub_code.cc into wrapper.cc. Without this call the linker's
// -dead_strip pass removes wrapper.cc from gen_snapshot because nothing else
// in the product call graph touches it. The body is a no-op while the real
// Sim→CPU shared body is still a breakpoint placeholder; the call becomes
// meaningful once the real body lands.
void InitSimToCpuWrapperPage();

}  // namespace shorebird
}  // namespace dart

#endif  // RUNTIME_VM_SHOREBIRD_WRAPPER_H_
