// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

#if defined(DART_HOST_OS_MACOS)
#include <mach/mach.h>
#include <mach/vm_map.h>
#if defined(HOST_ARCH_ARM64E)
#include <ptrauth.h>
#endif

#include "platform/utils.h"
#include "vm/isolate.h"
#include "vm/unit_test.h"
#include "vm/virtual_memory.h"

namespace dart {
namespace shorebird {

using Layout = WrapperAllocator::Layout;

// Stands in for a generated stub. Using a real function means the stub page is
// genuinely RX and codesigned, which is what DuplicateRX requires -- an RW
// stand-in would only pass in builds where its ASSERT is compiled out. This is
// the same technique as upstream's DuplicateRXVirtualMemory test.
static int testFunction(int x) {
  return x * 2;
}

static constexpr intptr_t kTestStubSize = 64;

static uword TestStubStart() {
  auto* function = &testFunction;
#if defined(HOST_ARCH_ARM64E)
  function = ptrauth_strip(function, ptrauth_key_function_pointer);
#endif
  return reinterpret_cast<uword>(function);
}

static void TestStubCodeRange(uword& code_start, uword& code_end) {
  code_start = TestStubStart();
  code_end = code_start + kTestStubSize;
}

// SimToCPUConfig's numbers with a stub range that actually exists. Built by
// aggregate initialization because Layout's members are const in their DWARF,
// so there is nothing to assign after the fact.
static Layout TestLayout() {
  using C = WrapperLayout<SimToCPUConfig>;
  return Layout{C::kPageSize,
                C::kRxMappingSize,
                C::kRwMappingSize,
                (C::kPageSize - C::kSharedBodySize) / C::kLandingPadSize,
                C::kMetadataSize,
                C::kLandingPadSize,
                C::kSharedBodySize,
                "test wrappers",
                TestStubCodeRange};
}

// A layout whose stub range is empty by construction. The two tests below used
// CPUToSimConfig for this, back when that config reported an empty range
// because its 272-byte body had not been transcribed. It has been for a while,
// and the range is real now -- so what those tests meant has to be said
// directly rather than borrowed from a production config's unfinished state.
static void EmptyStubCodeRange(uword& code_start, uword& code_end) {
  code_start = 0;
  code_end = 0;
}

static Layout EmptyStubLayout() {
  Layout l = TestLayout();
  return Layout{l.page_size,
                l.rx_mapping_size,
                l.rw_mapping_size,
                l.num_wrappers_per_page,
                l.metadata_size,
                l.landing_pad_size,
                l.shared_body_size,
                "empty-stub wrappers",
                EmptyStubCodeRange};
}

// Offset of the stub within its own OS page. This is what
// offset_of_first_wrapper_in_page_ holds -- upstream's
// offset_of_first_trampoline_in_page_, computed as code_start - page_start.
static uword ExpectedFirstWrapperOffset() {
  const uword start = TestStubStart();
  return start - Utils::RoundDown(start, VirtualMemory::PageSize());
}

static uword PageOf(const Layout& l, const void* address) {
  return reinterpret_cast<uword>(address) &
         ~static_cast<uword>(l.MappingAlignment() - 1);
}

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

// rx_mapping_size is upstream's RXMappingSize(), which is 2 * kPageSize so that
// a stub landing near a page boundary is still fully covered. That derivation,
// not coincidence, is why both directions report 32768 despite having different
// shared body sizes.
VM_UNIT_TEST_CASE(WrapperLayout_RxMappingIsTwoPages) {
  const Layout l = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  EXPECT_EQ(2 * l.page_size, l.rx_mapping_size);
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

// MappingAlignment() is a power of two at least as large as one mapping, which
// is the property MappingStart() relies on to recover a page base by masking.
VM_UNIT_TEST_CASE(WrapperLayout_MappingSizeAndAlignment) {
  const Layout l = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  EXPECT_EQ(l.rx_mapping_size + l.rw_mapping_size, l.MappingSize());
  EXPECT_EQ(static_cast<intptr_t>(65536), l.MappingSize());
  EXPECT_EQ(static_cast<intptr_t>(65536), l.MappingAlignment());
  EXPECT(Utils::IsPowerOfTwo(l.MappingAlignment()));
  EXPECT(l.MappingAlignment() >= l.MappingSize());
}

VM_UNIT_TEST_CASE(WrapperLayout_CodeSizeComesFromTheCallback) {
  EXPECT_EQ(static_cast<uword>(kTestStubSize), TestLayout().CodeSize());
  EXPECT_EQ(static_cast<uword>(0), EmptyStubLayout().CodeSize());
}

// Both production configs report a real stub. This used to assert the
// opposite for CPU->Sim, which is how a stale GetStubCodeRange survived: the
// test agreed with it. Asserting non-zero means the next config to lose its
// stub is a failure rather than an expectation.
//
// An isolate test, not a VM one: since Dart 3.14 the stubs live in the
// isolate group's Roots, reached through a thread-local Roots::current_. A VM
// unit test has no isolate entered, so whether a stub is visible there depended
// on what the test thread happened to have left in that slot -- set on the
// Linux CI host, empty on macOS (CI run 52260712444).
ISOLATE_UNIT_TEST_CASE(WrapperLayout_ProductionConfigsReportARealStub) {
  EXPECT(Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>().CodeSize() > 0);
  EXPECT(Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>().CodeSize() > 0);
}

// With no stub to duplicate there is nothing to hand out. Failing loudly here
// rather than returning a pointer into an unmapped page is the whole reason
// EnsureStubPage tolerates an empty range.
VM_UNIT_TEST_CASE(WrapperAllocator_RejectsEmptyStubRange) {
  WrapperAllocator allocator(EmptyStubLayout());
  EXPECT(allocator.AllocateMetadata() == nullptr);
}

// The strongest check available for the duplication: run the copy. It proves
// DuplicateRX succeeded, that the RX half is executable, that
// offset_of_first_wrapper_in_page_ lands on the duplicated code rather than
// somewhere else in the page, and that AllocateMetadata and WrapperOfMetadata
// are inverse -- all from one observation.
//
// Note there is deliberately no write-through copy-on-write check anymore. The
// duplicated half is RX, so nothing can write to it at all, which subsumes what
// such a check asserted.
NO_SANITIZE_UNDEFINED_FUNCTION  // See https://dartbug.com/52440
VM_UNIT_TEST_CASE(WrapperAllocator_DuplicatedStubIsExecutable) {
  const Layout l = TestLayout();
  WrapperAllocator allocator(l);

  void* metadata = allocator.AllocateMetadata();
  EXPECT(metadata != nullptr);

  const uword wrapper = allocator.WrapperOfMetadata(metadata);
  const uword page = PageOf(l, metadata);
  EXPECT_EQ(page + ExpectedFirstWrapperOffset(), wrapper);

  auto duplicate = reinterpret_cast<int (*)(int)>(wrapper);
  EXPECT(wrapper != TestStubStart());
#if defined(HOST_ARCH_ARM64E)
  duplicate = ptrauth_sign_unauthenticated(duplicate,
                                          ptrauth_key_function_pointer, 0);
#endif
  EXPECT_EQ(246, duplicate(123));
}

// Round-tripping every wrapper index is what proves the two directions of the
// mapping are actually inverse, not merely consistent at index 0.
VM_UNIT_TEST_CASE(WrapperAllocator_WrapperMetadataRoundTrips) {
  const Layout l = TestLayout();
  WrapperAllocator allocator(l);

  void* first = allocator.AllocateMetadata();
  EXPECT(first != nullptr);
  const uword page = PageOf(l, first);
  const uword offset = ExpectedFirstWrapperOffset();

  for (intptr_t i = 0; i < l.num_wrappers_per_page; i++) {
    const uword wrapper = page + offset + i * l.landing_pad_size;
    void* metadata = allocator.MetadataForWrapper(wrapper);
    // A pad and its metadata are a constant distance apart -- rx_mapping_size,
    // which is the 0x8000 their shared body materializes. Note this is measured
    // from the pad, so the metadata array is shifted by `offset` too; it does
    // not begin at the mapping's RW boundary.
    EXPECT_EQ(wrapper + static_cast<uword>(l.rx_mapping_size),
              reinterpret_cast<uword>(metadata));
    EXPECT_EQ(wrapper, allocator.WrapperOfMetadata(metadata));
  }
}

// The constant-displacement scheme only works if the last pad's metadata is
// still inside the mapping, and it only just is: with the pads shifted by
// `offset`, the final metadata word ends at offset + 49112 + 8 against a 65536
// mapping. That leaves room only while `offset` stays under a page, which is
// guaranteed because it is a byte offset within one OS page. Worth pinning,
// because a larger rx_mapping_size or a smaller mapping would silently push the
// tail of the metadata array out of the allocation.
VM_UNIT_TEST_CASE(WrapperAllocator_LastMetadataFitsInsideTheMapping) {
  const Layout l = TestLayout();
  const uword offset = ExpectedFirstWrapperOffset();
  EXPECT(offset < static_cast<uword>(l.page_size));

  const uword last_pad = offset + (l.num_wrappers_per_page - 1) * l.landing_pad_size;
  const uword last_metadata_end =
      last_pad + l.rx_mapping_size + l.metadata_size;
  EXPECT(last_metadata_end <= static_cast<uword>(l.MappingSize()));
  // And it does not collide with the RX half it is measured from.
  EXPECT(last_pad + l.rx_mapping_size >= static_cast<uword>(l.rx_mapping_size));
}

// Distinct allocations must get distinct landing pads, advancing by exactly one
// pad each time.
VM_UNIT_TEST_CASE(WrapperAllocator_HandsOutDistinctSequentialPads) {
  const Layout l = TestLayout();
  WrapperAllocator allocator(l);

  const uword a = allocator.WrapperOfMetadata(allocator.AllocateMetadata());
  const uword b = allocator.WrapperOfMetadata(allocator.AllocateMetadata());
  const uword c = allocator.WrapperOfMetadata(allocator.AllocateMetadata());

  EXPECT_EQ(a + l.landing_pad_size, b);
  EXPECT_EQ(b + l.landing_pad_size, c);
}

// The target is read back through ContainsEntryPoint, which is the only reader
// of the metadata we have. Storing into the slot is the caller's job -- theirs
// has no WrapEntryPoint that does both.
VM_UNIT_TEST_CASE(WrapperAllocator_ContainsEntryPointReportsStoredTarget) {
  const Layout l = TestLayout();
  WrapperAllocator allocator(l);

  void* metadata = allocator.AllocateMetadata();
  EXPECT(metadata != nullptr);
  reinterpret_cast<Metadata*>(metadata)->target_entry_point =
      static_cast<uword>(0xcafef00d);
  const uword wrapper = allocator.WrapperOfMetadata(metadata);

  uword target = 0;
  EXPECT(allocator.ContainsEntryPoint(wrapper, &target));
  EXPECT_EQ(static_cast<uword>(0xcafef00d), target);
  // The out-parameter is optional.
  EXPECT(allocator.ContainsEntryPoint(wrapper, nullptr));
}

VM_UNIT_TEST_CASE(WrapperAllocator_ContainsEntryPointBoundaries) {
  const Layout l = TestLayout();
  WrapperAllocator allocator(l);

  void* metadata = allocator.AllocateMetadata();
  EXPECT(metadata != nullptr);
  const uword page = PageOf(l, metadata);
  const uword first = page + ExpectedFirstWrapperOffset();
  const uword last = first + (l.num_wrappers_per_page - 1) * l.landing_pad_size;

  EXPECT(allocator.ContainsEntryPoint(first, nullptr));
  EXPECT(allocator.ContainsEntryPoint(last, nullptr));
  // One landing pad past the last is off the end, even though it still masks
  // back to a page we own.
  EXPECT(!allocator.ContainsEntryPoint(last + l.landing_pad_size, nullptr));
  // A misaligned address inside the range is not an entry point.
  EXPECT(!allocator.ContainsEntryPoint(first + 1, nullptr));
  // Neither is an address on a page we did not allocate. Without the ownership
  // check, masking alone would accept any address in the address space.
  EXPECT(!allocator.ContainsEntryPoint(TestStubStart(), nullptr));
}

// Exhausting a page must roll onto a fresh one instead of running off the end.
VM_UNIT_TEST_CASE(WrapperAllocator_RollsOntoANewPageWhenFull) {
  const Layout l = TestLayout();
  WrapperAllocator allocator(l);

  uword first = 0;
  uword last_on_first_page = 0;
  for (intptr_t i = 0; i < l.num_wrappers_per_page; i++) {
    void* metadata = allocator.AllocateMetadata();
    EXPECT(metadata != nullptr);
    const uword wrapper = allocator.WrapperOfMetadata(metadata);
    if (i == 0) first = wrapper;
    last_on_first_page = wrapper;
  }
  // The whole page was consumed, contiguously.
  EXPECT_EQ(first + (l.num_wrappers_per_page - 1) * l.landing_pad_size,
            last_on_first_page);

  void* overflow_metadata = allocator.AllocateMetadata();
  EXPECT(overflow_metadata != nullptr);
  const uword overflow = allocator.WrapperOfMetadata(overflow_metadata);
  // Comparing addresses would be flaky -- a fresh mapping can legitimately land
  // adjacent to the old one -- so compare the owning pages.
  EXPECT(PageOf(l, reinterpret_cast<void*>(overflow)) !=
         PageOf(l, reinterpret_cast<void*>(first)));
  EXPECT(allocator.ContainsEntryPoint(overflow, nullptr));
}

// True if a mapped region begins at exactly this address. vm_region_64
// reports the first region at or above the address it is given, so a freed
// page makes it report the next one up instead, at a higher address.
static bool RegionStartsAt(uword address) {
  vm_address_t addr = address;
  vm_size_t size = 0;
  vm_region_basic_info_data_64_t info;
  mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t object_name = MACH_PORT_NULL;
  const kern_return_t kr =
      vm_region_64(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64,
                   reinterpret_cast<vm_region_info_t>(&info), &count,
                   &object_name);
  if (object_name != MACH_PORT_NULL) {
    mach_port_deallocate(mach_task_self(), object_name);
  }
  return kr == KERN_SUCCESS && addr == address;
}

// Wrapper pages must be unmapped when the allocator dies. The two checks made
// while the allocator is alive are a positive control: without them a query
// that could never see any region would report "freed" for a leaked page and
// this test would pass while the leak persisted.
VM_UNIT_TEST_CASE(WrapperAllocator_FreesItsPagesOnDestruction) {
  const Layout l = TestLayout();

  uword page_a = 0;
  uword page_b = 0;
  {
    WrapperAllocator allocator(l);

    void* first = allocator.AllocateMetadata();
    EXPECT(first != nullptr);
    page_a = PageOf(l, first);

    // Consume the rest of the first page so the next allocation maps a second.
    for (intptr_t i = 1; i < l.num_wrappers_per_page; i++) {
      EXPECT(allocator.AllocateMetadata() != nullptr);
    }
    void* second = allocator.AllocateMetadata();
    EXPECT(second != nullptr);
    page_b = PageOf(l, second);

    EXPECT(page_a != page_b);
    EXPECT(RegionStartsAt(page_a));
    EXPECT(RegionStartsAt(page_b));
  }

  EXPECT(!RegionStartsAt(page_a));
  EXPECT(!RegionStartsAt(page_b));
}

// The two allocators IsolateGroup hands out. Theirs are two separate pointers
// at IsolateGroup+0x8d0 and +0x8d8 (engine dSYM, by name), and
// Deserializer::WrapperForRunTarget picks between them by run target -- so the
// thing that can go wrong here is not "does an allocator work", which the tests
// above cover, but "did each accessor get the config it was supposed to".
//
// shared_body_size is the only field the two directions disagree on, which
// makes it the whole discriminator: 272 for CPU->Sim, 28 for Sim->CPU.
ISOLATE_UNIT_TEST_CASE(WrapperAllocator_IsolateGroupHandsOutBothDirections) {
  auto* const group = thread->isolate_group();

  WrapperAllocator* const cpu_to_sim = group->shorebird_cpu_to_sim_wrappers();
  WrapperAllocator* const sim_to_cpu = group->shorebird_sim_to_cpu_wrappers();

  EXPECT(cpu_to_sim != nullptr);
  EXPECT(sim_to_cpu != nullptr);
  EXPECT(cpu_to_sim != sim_to_cpu);

  EXPECT_EQ(static_cast<intptr_t>(272), cpu_to_sim->layout().shared_body_size);
  EXPECT_EQ(static_cast<intptr_t>(28), sim_to_cpu->layout().shared_body_size);

  // Built once and kept, not rebuilt per call.
  EXPECT(cpu_to_sim == group->shorebird_cpu_to_sim_wrappers());
  EXPECT(sim_to_cpu == group->shorebird_sim_to_cpu_wrappers());
}

// What Deserializer::WrapperForRunTarget's lambdas do, in both directions:
// allocate a metadata slot, store the target in it, and convert to the wrapper
// entry point. ContainsEntryPoint is the inverse and is what makes this a
// round trip rather than an assertion that a pointer is non-null.
//
// CPU->Sim is the direction that matters here. Its GetStubCodeRange used to
// report an empty range -- a comment left over from before the 272-byte body
// was transcribed -- which meant AllocateMetadata returned nullptr forever and
// this direction could not hand out a single wrapper.
ISOLATE_UNIT_TEST_CASE(WrapperAllocator_RoundTripsThroughBothDirections) {
  auto* const group = thread->isolate_group();

  WrapperAllocator* const allocators[] = {
      group->shorebird_cpu_to_sim_wrappers(),
      group->shorebird_sim_to_cpu_wrappers(),
  };

  for (WrapperAllocator* allocator : allocators) {
    const uword target = reinterpret_cast<uword>(&testFunction);

    void* const metadata = allocator->AllocateMetadata();
    EXPECT(metadata != nullptr);
    if (metadata == nullptr) continue;

    static_cast<Metadata*>(metadata)->target_entry_point = target;
    const uword wrapper = allocator->WrapperOfMetadata(metadata);

    uword recovered = 0;
    EXPECT(allocator->ContainsEntryPoint(wrapper, &recovered));
    EXPECT_EQ(target, recovered);

    // A distinct call gets a distinct pad, so two wrapped targets cannot
    // collide.
    void* const second = allocator->AllocateMetadata();
    EXPECT(second != nullptr);
    EXPECT(second != metadata);
  }
}


}  // namespace shorebird
}  // namespace dart
#endif  // defined(DART_HOST_OS_MACOS)
