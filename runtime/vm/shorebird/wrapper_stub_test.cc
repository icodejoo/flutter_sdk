// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

#include "vm/compiler/assembler/assembler.h"
#include "vm/stub_code.h"
#include "vm/thread.h"
#include "vm/unit_test.h"

namespace dart {
namespace shorebird {

// Thread::is_simulating_ exists for the two wrapper stubs and nothing else yet,
// so its constraints are tested here rather than in a Thread test.
//
// The Sim->CPU shared body reaches it with a single
//   ldr x17, [THR, #<offset>]        (kEightBytes)
// which on arm64 encodes the offset as a 12-bit immediate scaled by 8. Their
// 0x8d8 satisfies that trivially; ours is at the end of Thread and does not
// trivially, so the assembler's own predicate decides -- not an open-coded
// bound that could drift from the encoder.
ISOLATE_UNIT_TEST_CASE(Thread_IsSimulatingIsReachableFromGeneratedCode) {
  // `thread` is supplied by ISOLATE_UNIT_TEST_CASE.
  //
  // Reads back through the accessor pair. The field is plain storage; nothing
  // in the VM sets it yet, so restore it rather than leaving it dirty.
  const uword saved = thread->is_simulating();
  thread->set_is_simulating(1);
  EXPECT_EQ(static_cast<uword>(1), thread->is_simulating());
  thread->set_is_simulating(0);
  EXPECT_EQ(static_cast<uword>(0), thread->is_simulating());
  thread->set_is_simulating(saved);

  const intptr_t offset = Thread::is_simulating_offset();
  EXPECT(Utils::IsAligned(offset, static_cast<intptr_t>(sizeof(uword))));
  EXPECT(compiler::Address::CanHoldOffset(static_cast<int32_t>(offset),
                                          compiler::Address::Offset,
                                          compiler::kEightBytes));
}

// Stubs are generated at VM startup, so this needs an isolate -- VM_UNIT_TEST_CASE
// runs without one and StubCode would not be initialized.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdWrappersExist) {
  EXPECT(!StubCode::TransitionDartToSimulatorIfNeeded().IsNull());
  EXPECT(!StubCode::TransitionDartToCpuIfNeeded().IsNull());
  EXPECT(StubCode::TransitionDartToSimulatorIfNeeded().Size() > 0);
  EXPECT(StubCode::TransitionDartToCpuIfNeeded().Size() > 0);
}

// Size of the placeholder shared body: one Breakpoint instruction. The real bodies
// are 272 and 28 bytes and get reverse-engineered from Shorebird's binary later;
// asserting the placeholder size exactly means this test breaks loudly the moment a
// real body lands, which is what should happen -- the assertion has to be updated in
// the same change that makes it wrong.
static constexpr intptr_t kPlaceholderBodySize = Instr::kInstrSize;

// The landing pad array is the half we can reproduce exactly today: their pad count
// and pad size are both known, so pads * pad_size is a byte-level oracle.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdWrapperPadArraysAreExact) {
  using Layout = WrapperAllocator::Layout;

  const Layout cpu_to_sim = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  EXPECT_EQ(static_cast<intptr_t>(2014), cpu_to_sim.num_wrappers_per_page);
  EXPECT_EQ(static_cast<intptr_t>(16112),
            cpu_to_sim.num_wrappers_per_page * cpu_to_sim.landing_pad_size);
  EXPECT_EQ(cpu_to_sim.num_wrappers_per_page * cpu_to_sim.landing_pad_size +
                kPlaceholderBodySize,
            static_cast<intptr_t>(StubCode::TransitionDartToSimulatorIfNeeded().Size()));

  const Layout sim_to_cpu = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();
  EXPECT_EQ(static_cast<intptr_t>(2044), sim_to_cpu.num_wrappers_per_page);
  EXPECT_EQ(static_cast<intptr_t>(16352),
            sim_to_cpu.num_wrappers_per_page * sim_to_cpu.landing_pad_size);
  EXPECT_EQ(sim_to_cpu.num_wrappers_per_page * sim_to_cpu.landing_pad_size +
                kPlaceholderBodySize,
            static_cast<intptr_t>(StubCode::TransitionDartToCpuIfNeeded().Size()));
}

// The Sim->CPU config must report the real stub, not the empty range that stood in while
// no stub existed. With a real range, EnsureStubPage maps a page and AllocateMetadata can
// hand out a pad. This is also what puts a live reference from wrapper.cc into StubCode,
// which is what stops the linker discarding wrapper.cc entirely.
ISOLATE_UNIT_TEST_CASE(WrapperAllocator_UsesTheRealSimToCpuStub) {
  using Layout = WrapperAllocator::Layout;
  const Layout l = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();

  uword code_start = 0;
  uword code_end = 0;
  l.get_stub_code_range(code_start, code_end);
  EXPECT(code_start != 0);
  EXPECT_EQ(StubCode::TransitionDartToCpuIfNeeded().EntryPoint(), code_start);
  EXPECT_EQ(static_cast<uword>(StubCode::TransitionDartToCpuIfNeeded().Size()),
            l.CodeSize());

  WrapperAllocator allocator(l);
  void* metadata = allocator.AllocateMetadata();
  EXPECT(metadata != nullptr);
  const uword wrapper = allocator.WrapperOfMetadata(metadata);
  uword target = 0;
  EXPECT(allocator.ContainsEntryPoint(wrapper, &target));
}

}  // namespace shorebird
}  // namespace dart
