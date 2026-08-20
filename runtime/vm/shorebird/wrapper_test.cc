// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>

#include "vm/unit_test.h"

namespace dart {
namespace shorebird {

// The constants below are Shorebird's own, read out of the DW_AT_const_value
// entries in their shipped dSYM. See
// spikes/shorebird_linkinfo_oracle/dwarf_types/{CPUToSimConfig,SimToCPUConfig}.txt
VM_UNIT_TEST_CASE(WrapperLayout_DerivedCountsMatchTheirDwarf) {
  const Layout cpu_to_sim = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  EXPECT_EQ(static_cast<intptr_t>(16384), cpu_to_sim.page_size);
  EXPECT_EQ(static_cast<intptr_t>(8), cpu_to_sim.landing_pad_size);
  EXPECT_EQ(static_cast<intptr_t>(272), cpu_to_sim.shared_body_size);
  EXPECT_EQ(static_cast<intptr_t>(32768), cpu_to_sim.rx_mapping_size);
  EXPECT_EQ(static_cast<intptr_t>(32768), cpu_to_sim.rw_mapping_size);
  EXPECT_EQ(static_cast<intptr_t>(8), cpu_to_sim.metadata_size);
  // (16384 - 272) / 8 == 2014 exactly.
  EXPECT_EQ(static_cast<intptr_t>(2014), cpu_to_sim.num_wrappers_per_page);

  const Layout sim_to_cpu = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();
  EXPECT_EQ(static_cast<intptr_t>(16384), sim_to_cpu.page_size);
  EXPECT_EQ(static_cast<intptr_t>(8), sim_to_cpu.landing_pad_size);
  // The only substantive difference between the two directions.
  EXPECT_EQ(static_cast<intptr_t>(28), sim_to_cpu.shared_body_size);
  // (16384 - 28) / 8 == 2044.5, truncated to 2044.
  EXPECT_EQ(static_cast<intptr_t>(2044), sim_to_cpu.num_wrappers_per_page);
}

// Guards that num_wrappers_per_page agrees with the three page fields it is
// computed from, so a future config change cannot silently desync them. This
// does NOT prove the count is derived rather than hardcoded: a config that
// spelled out kNumWrappersPerPage = 2014 and had fromTemplate() copy it would
// still satisfy this, because the division yields the same number. What pins
// the values themselves is WrapperLayout_DerivedCountsMatchTheirDwarf, which
// ties both the inputs and the output to their DWARF literals.
VM_UNIT_TEST_CASE(WrapperLayout_CountIsConsistentWithPageFields) {
  const Layout a = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  EXPECT_EQ((a.page_size - a.shared_body_size) / a.landing_pad_size,
            a.num_wrappers_per_page);
  const Layout b = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();
  EXPECT_EQ((b.page_size - b.shared_body_size) / b.landing_pad_size,
            b.num_wrappers_per_page);
}

VM_UNIT_TEST_CASE(WrapperLayout_StructMatchesTheirDwarfSize) {
  // Their DW_AT_byte_size for Layout is 0x60.
  EXPECT_EQ(static_cast<size_t>(0x60), sizeof(Layout));
  EXPECT_EQ(static_cast<size_t>(0x00), offsetof(Layout, page_size));
  EXPECT_EQ(static_cast<size_t>(0x08), offsetof(Layout, rx_mapping_size));
  EXPECT_EQ(static_cast<size_t>(0x10), offsetof(Layout, rw_mapping_size));
  EXPECT_EQ(static_cast<size_t>(0x18), offsetof(Layout, num_wrappers_per_page));
  EXPECT_EQ(static_cast<size_t>(0x20), offsetof(Layout, metadata_size));
  EXPECT_EQ(static_cast<size_t>(0x28), offsetof(Layout, landing_pad_size));
  EXPECT_EQ(static_cast<size_t>(0x30), offsetof(Layout, shared_body_size));
  EXPECT_EQ(static_cast<size_t>(0x38), offsetof(Layout, wrapper_page_name));
  EXPECT_EQ(static_cast<size_t>(0x40), offsetof(Layout, get_stub_code_range));
}

// The metadata half sits exactly one rx_mapping_size above the wrapper half,
// so a wrapper and its metadata are the same index in two parallel arrays.
VM_UNIT_TEST_CASE(WrapperAllocator_MetadataIsOneMappingAbove) {
  const Layout l = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  WrapperAllocator allocator(l);

  const uword page = static_cast<uword>(0x100000000);
  const uword first = page + l.shared_body_size;

  EXPECT_EQ(page + l.rx_mapping_size, allocator.MetadataForWrapper(page, first));
  EXPECT_EQ(first, allocator.WrapperOfMetadata(page, page + l.rx_mapping_size));
}

VM_UNIT_TEST_CASE(WrapperAllocator_MetadataOffsetTracksWrapperIndex) {
  const Layout l = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  WrapperAllocator allocator(l);

  const uword page = static_cast<uword>(0x100000000);
  // Wrapper i lives at shared_body_size + i * landing_pad_size.
  for (intptr_t i : {static_cast<intptr_t>(0), static_cast<intptr_t>(1),
                     static_cast<intptr_t>(2013)}) {
    const uword wrapper = page + l.shared_body_size + i * l.landing_pad_size;
    EXPECT_EQ(i * l.metadata_size, allocator.MetadataOffset(page, wrapper));
    EXPECT_EQ(page + l.rx_mapping_size + i * l.metadata_size,
              allocator.MetadataForWrapper(page, wrapper));
  }
}

// Round-tripping every wrapper index is what proves the two directions of the
// mapping are actually inverse, not merely consistent at index 0.
VM_UNIT_TEST_CASE(WrapperAllocator_WrapperMetadataRoundTrips) {
  for (const Layout& l : {Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>(),
                          Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>()}) {
    WrapperAllocator allocator(l);
    const uword page = static_cast<uword>(0x200000000);
    for (intptr_t i = 0; i < l.num_wrappers_per_page; i++) {
      const uword wrapper = page + l.shared_body_size + i * l.landing_pad_size;
      const uword metadata = allocator.MetadataForWrapper(page, wrapper);
      EXPECT_EQ(wrapper, allocator.WrapperOfMetadata(page, metadata));
    }
  }
}

VM_UNIT_TEST_CASE(WrapperAllocator_ContainsEntryPointBoundaries) {
  const Layout l = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  WrapperAllocator allocator(l);
  const uword page = static_cast<uword>(0x300000000);

  const uword first = page + l.shared_body_size;
  const uword last = first + (l.num_wrappers_per_page - 1) * l.landing_pad_size;

  EXPECT(allocator.ContainsEntryPoint(page, first));
  EXPECT(allocator.ContainsEntryPoint(page, last));
  // The shared body is not a wrapper entry point.
  EXPECT(!allocator.ContainsEntryPoint(page, page));
  // One landing pad past the last is off the end.
  EXPECT(!allocator.ContainsEntryPoint(page, last + l.landing_pad_size));
  // A misaligned address inside the range is not an entry point either.
  EXPECT(!allocator.ContainsEntryPoint(page, first + 1));
}

// AllocateWrapperPage must refuse an empty stub range rather than remap zero
// bytes -- the configs report an empty range until plan #2 generates stubs.
VM_UNIT_TEST_CASE(WrapperAllocator_RejectsEmptyStubRange) {
  const Layout l = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  WrapperAllocator allocator(l);
  uword page = 0;
  EXPECT(!allocator.AllocateWrapperPage(CodeRange(), &page));
  EXPECT_EQ(static_cast<uword>(0), page);
}

// The RX half is a copy-on-write remap of the source, so it must start out
// reading identical to the source and writes must not propagate back.
VM_UNIT_TEST_CASE(WrapperAllocator_RxHalfIsCopyOnWrite) {
  const Layout l = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  WrapperAllocator allocator(l);

  // Stand in for generated stub code with an ordinary RW allocation.
  const intptr_t source_size = l.rx_mapping_size;
  void* source = nullptr;
  EXPECT_EQ(KERN_SUCCESS,
            vm_allocate(mach_task_self(),
                        reinterpret_cast<vm_address_t*>(&source),
                        source_size, VM_FLAGS_ANYWHERE));
  uint8_t* src = reinterpret_cast<uint8_t*>(source);
  for (intptr_t i = 0; i < source_size; i++) {
    src[i] = static_cast<uint8_t>(i & 0xff);
  }

  CodeRange range;
  range.begin = reinterpret_cast<uword>(source);
  range.end = range.begin + source_size;

  uword page = 0;
  EXPECT(allocator.AllocateWrapperPage(range, &page));
  EXPECT(page != 0);

  uint8_t* mapped = reinterpret_cast<uint8_t*>(page);
  // Reads through the remap see the source bytes.
  EXPECT_EQ(src[0], mapped[0]);
  EXPECT_EQ(src[1234], mapped[1234]);
  EXPECT_EQ(src[source_size - 1], mapped[source_size - 1]);

  // The RW metadata half is writable and starts zeroed.
  uword* metadata = reinterpret_cast<uword*>(page + l.rx_mapping_size);
  EXPECT_EQ(static_cast<uword>(0), metadata[0]);
  metadata[0] = static_cast<uword>(0xdeadbeef);
  EXPECT_EQ(static_cast<uword>(0xdeadbeef), metadata[0]);

  // THIS is the assertion that distinguishes copy-on-write from a shared
  // mapping, and it is the only one here that does. Write *through the remap*,
  // at an offset inside [0, rx_mapping_size), then prove the source did not
  // change. Casting to int keeps a byte mismatch readable -- EXPECT_EQ on
  // uint8_t renders values as characters.
  const uint8_t before = src[1234];
  mapped[1234] = static_cast<uint8_t>(before ^ 0xff);
  EXPECT_EQ(static_cast<int>(before ^ 0xff), static_cast<int>(mapped[1234]));
  EXPECT_EQ(static_cast<int>(before), static_cast<int>(src[1234]));

  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(source),
                source_size);
}

// Allocates a stand-in stub range for tests that need a real mapped page.
static CodeRange AllocateFakeStub(intptr_t size, void** out) {
  void* p = nullptr;
  EXPECT_EQ(KERN_SUCCESS,
            vm_allocate(mach_task_self(), reinterpret_cast<vm_address_t*>(&p),
                        size, VM_FLAGS_ANYWHERE));
  *out = p;
  CodeRange r;
  r.begin = reinterpret_cast<uword>(p);
  r.end = r.begin + size;
  return r;
}

VM_UNIT_TEST_CASE(WrapperAllocator_WrapEntryPointStoresTargetOnly) {
  const Layout l = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();
  WrapperAllocator allocator(l);

  void* stub = nullptr;
  const CodeRange range = AllocateFakeStub(l.rx_mapping_size, &stub);

  const uword target = static_cast<uword>(0xcafef00d);
  const uword wrapper = allocator.WrapEntryPoint(range, target);
  EXPECT(wrapper != 0);

  // The only effect is an 8-byte store into metadata.
  EXPECT_EQ(target, allocator.TargetOfWrapper(wrapper));

  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(stub),
                l.rx_mapping_size);
}

// Distinct targets must get distinct landing pads, advancing by exactly one
// pad each time, and all within the first page until it is full.
VM_UNIT_TEST_CASE(WrapperAllocator_HandsOutDistinctSequentialPads) {
  const Layout l = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();
  WrapperAllocator allocator(l);

  void* stub = nullptr;
  const CodeRange range = AllocateFakeStub(l.rx_mapping_size, &stub);

  const uword a = allocator.WrapEntryPoint(range, static_cast<uword>(0x1111));
  const uword b = allocator.WrapEntryPoint(range, static_cast<uword>(0x2222));
  const uword c = allocator.WrapEntryPoint(range, static_cast<uword>(0x3333));

  EXPECT_EQ(a + l.landing_pad_size, b);
  EXPECT_EQ(b + l.landing_pad_size, c);
  EXPECT_EQ(static_cast<uword>(0x1111), allocator.TargetOfWrapper(a));
  EXPECT_EQ(static_cast<uword>(0x2222), allocator.TargetOfWrapper(b));
  EXPECT_EQ(static_cast<uword>(0x3333), allocator.TargetOfWrapper(c));

  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(stub),
                l.rx_mapping_size);
}

// Exhausting a page must roll onto a fresh one instead of running off the end.
VM_UNIT_TEST_CASE(WrapperAllocator_RollsOntoANewPageWhenFull) {
  const Layout l = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();
  WrapperAllocator allocator(l);

  void* stub = nullptr;
  const CodeRange range = AllocateFakeStub(l.rx_mapping_size, &stub);

  uword first = 0;
  uword last_on_first_page = 0;
  for (intptr_t i = 0; i < l.num_wrappers_per_page; i++) {
    const uword w = allocator.WrapEntryPoint(range, static_cast<uword>(i + 1));
    EXPECT(w != 0);
    if (i == 0) first = w;
    last_on_first_page = w;
  }
  // The whole page was consumed, contiguously.
  EXPECT_EQ(first + (l.num_wrappers_per_page - 1) * l.landing_pad_size,
            last_on_first_page);

  // One more must land on a different page. Comparing addresses would be
  // flaky -- a fresh mapping can legitimately land adjacent to the old one --
  // so compare the owning pages instead.
  const uword overflow = allocator.WrapEntryPoint(range, static_cast<uword>(0x9999));
  EXPECT(overflow != 0);
  EXPECT(allocator.PageOfWrapper(overflow) != allocator.PageOfWrapper(first));
  EXPECT_EQ(static_cast<uword>(0x9999), allocator.TargetOfWrapper(overflow));

  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(stub),
                l.rx_mapping_size);
}

}  // namespace shorebird
}  // namespace dart
