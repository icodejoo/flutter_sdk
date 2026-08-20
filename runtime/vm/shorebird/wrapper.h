// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_VM_SHOREBIRD_WRAPPER_H_
#define RUNTIME_VM_SHOREBIRD_WRAPPER_H_

#include <functional>

#include "platform/globals.h"
#include "vm/growable_array.h"

namespace dart {
namespace shorebird {

// Half-open [begin, end) address range of a stub's own code.
struct CodeRange {
  uword begin = 0;
  uword end = 0;

  intptr_t size() const { return static_cast<intptr_t>(end - begin); }
};

// A wrapper page is two mappings of equal size laid end to end:
//   [0, rx_mapping_size)                  COW remap of the stub's code pages
//   [rx_mapping_size, rx + rw)            plain RW metadata, one entry per
//                                         wrapper, metadata_size bytes each
//
// Field order and offsets mirror their DWARF exactly (0x60 bytes total), so
// this struct can be compared against their layout directly.
struct Layout {
  intptr_t page_size = 0;               // 0x00
  intptr_t rx_mapping_size = 0;         // 0x08
  intptr_t rw_mapping_size = 0;         // 0x10
  intptr_t num_wrappers_per_page = 0;   // 0x18
  intptr_t metadata_size = 0;           // 0x20
  intptr_t landing_pad_size = 0;        // 0x28
  intptr_t shared_body_size = 0;        // 0x30
  const char* wrapper_page_name = nullptr;               // 0x38
  std::function<CodeRange()> get_stub_code_range;        // 0x40

  // Builds a Layout from a compile-time configuration. The wrapper count is
  // derived, never spelled out: one shared body sits at the front of the page
  // and the remainder divides into fixed-size landing pads. Reproduces both of
  // their constants -- 2014 for CPUToSim and 2044 for SimToCPU, the latter a
  // truncated 2044.5.
  template <typename C>
  static Layout fromTemplate() {
    Layout l;
    l.page_size = C::kPageSize;
    l.rx_mapping_size = C::kRxMappingSize;
    l.rw_mapping_size = C::kRwMappingSize;
    l.metadata_size = C::kMetadataSize;
    l.landing_pad_size = C::kLandingPadSize;
    l.shared_body_size = C::kSharedBodySize;
    l.wrapper_page_name = C::kWrapperPageName;
    l.num_wrappers_per_page =
        (l.page_size - l.shared_body_size) / l.landing_pad_size;
    l.get_stub_code_range = C::GetStubCodeRange;
    return l;
  }
};

// Metadata is a single target address. WrapEntryPoint stores into this and
// nothing else -- no instructions are written at runtime.
struct Metadata {
  uword target_entry_point;
};

// Direction-independent numbers. Both of their configs carry identical values
// for everything except kSharedBodySize.
struct WrapperConfigBase {
  static constexpr intptr_t kPageSize = 16384;
  static constexpr intptr_t kLandingPadSize = 8;
  static constexpr intptr_t kRxMappingSize = 32768;
  static constexpr intptr_t kRwMappingSize = 32768;
  static constexpr intptr_t kMetadataSize = sizeof(Metadata);  // 8
};

// Host CPU code calling into simulated code.
struct CPUToSimConfig : public WrapperConfigBase {
  static constexpr intptr_t kSharedBodySize = 272;
  static constexpr const char* kWrapperPageName = "cpu-to-sim wrappers";
  static CodeRange GetStubCodeRange();
};

// Simulated code calling out to host CPU code.
struct SimToCPUConfig : public WrapperConfigBase {
  static constexpr intptr_t kSharedBodySize = 28;
  static constexpr const char* kWrapperPageName = "sim-to-cpu wrappers";
  static CodeRange GetStubCodeRange();
};

// Selects the per-direction configuration. Their DWARF names the two
// instantiations WrapperLayout<CPUToSimConfig> and WrapperLayout<SimToCPUConfig>
// as the template arguments to Layout::fromTemplate, so this indirection is
// theirs, not ours.
template <typename Config>
struct WrapperLayout : public Config {};

// Hands out fixed-size landing pads from COW-remapped pages. Field order,
// offsets and the 0x98 total size mirror their DWARF.
class WrapperAllocator {
 public:
  explicit WrapperAllocator(const Layout& layout);
  ~WrapperAllocator();

  // Byte offset of a wrapper's metadata within the RW half of its page.
  intptr_t MetadataOffset(uword page, uword wrapper) const;

  // Address of the metadata belonging to a wrapper, and the inverse.
  uword MetadataForWrapper(uword page, uword wrapper) const;
  uword WrapperOfMetadata(uword page, uword metadata) const;

  // Whether an address is a wrapper entry point on the given page: inside the
  // landing-pad array, and correctly aligned to a pad boundary.
  bool ContainsEntryPoint(uword page, uword entry_point) const;

  // Maps one wrapper page: the RX half is a copy-on-write remap of the stub's
  // own code pages, the RW half is fresh zeroed metadata. Returns false and
  // leaves *page untouched if the range is empty or the kernel refuses.
  bool AllocateWrapperPage(const CodeRange& stub_code, uword* page);

  // Reserves the next landing pad and stores target into its metadata.
  // Returns the wrapper entry point, or 0 if a page could not be mapped.
  uword WrapEntryPoint(const CodeRange& stub_code, uword target);

  // Reads back the target stored for a wrapper. Test and diagnostic use.
  uword TargetOfWrapper(uword wrapper) const;

  // Page that contains a wrapper, or 0 if none does.
  uword PageOfWrapper(uword wrapper) const;

  const Layout& layout() const { return layout_; }

 private:
  // Ensures a current page with at least one free landing pad, mapping a new
  // one if needed. Returns 0 on failure.
  uword EnsureNextWrapperEntry(const CodeRange& stub_code);

  // The page currently being handed out of. Deliberately *not* a field: their
  // DWARF lists exactly five members summing to 0x98, with no current-page
  // slot, and the most recently mapped page is already the last element of
  // wrapper_pages_. Adding a field would grow the class to 0xA0 and break the
  // static_assert in wrapper.cc. Member functions do not affect sizeof.
  uword CurrentPage() const {
    return wrapper_pages_.is_empty() ? 0 : wrapper_pages_.Last();
  }

  uword stub_page_ = 0;                            // 0x00
  MallocGrowableArray<uword> wrapper_pages_;       // 0x08
  intptr_t offset_of_first_wrapper_in_page_ = 0;   // 0x28
  intptr_t wrappers_left_in_current_page_ = 0;     // 0x30
  Layout layout_;                                  // 0x38

  DISALLOW_COPY_AND_ASSIGN(WrapperAllocator);
};

}  // namespace shorebird
}  // namespace dart

#endif  // RUNTIME_VM_SHOREBIRD_WRAPPER_H_
