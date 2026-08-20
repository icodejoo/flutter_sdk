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

// Size of the placeholder shared body: one Breakpoint instruction. Only CPU->Sim
// still uses it -- its 272-byte body is Phase D. Asserting the placeholder size
// exactly means this breaks loudly the moment that body lands, which is what
// should happen: the assertion has to be updated in the same change that makes
// it wrong. Sim->CPU no longer uses it and is checked against their real 28.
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
  // Sim->CPU carries their real body now, so the whole stub is pinned to their
  // number: 2044 pads plus the 28 bytes their kSharedBodySize reports. The seven
  // instructions have to assemble to exactly that or this fails.
  EXPECT_EQ(static_cast<intptr_t>(28), sim_to_cpu.shared_body_size);
  EXPECT_EQ(sim_to_cpu.num_wrappers_per_page * sim_to_cpu.landing_pad_size +
                sim_to_cpu.shared_body_size,
            static_cast<intptr_t>(StubCode::TransitionDartToCpuIfNeeded().Size()));
}

// The seven words of the Sim->CPU shared body, transcribed instruction by
// instruction from their stub at 0x10046c5f0 (WRAPPER_STUBS.md section 7.1).
//
// The size assertion alone cannot see a wrong register or a wrong opcode -- pad
// register R9-vs-IP0 and the stub names both slipped past size checks earlier in
// this work -- so the bytes themselves are compared. Six of the seven are
// position independent and must equal theirs exactly. The fourth encodes
// Thread::is_simulating_'s offset, which is 0x8d8 for them and larger here
// because our field is appended, so it is checked by re-deriving the encoding
// rather than by equality.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdSimToCpuBodyMatchesTheirBytes) {
  using Layout = WrapperAllocator::Layout;
  const Layout l = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();
  const uword body_start = StubCode::TransitionDartToCpuIfNeeded().EntryPoint() +
                           l.num_wrappers_per_page * l.landing_pad_size;
  const uint32_t* w = reinterpret_cast<const uint32_t*>(body_start);

  EXPECT_EQ(0xd2900011u, w[0]);  // mov  x17, #0x8000
  EXPECT_EQ(0x8b110210u, w[1]);  // add  x16, x16, x17
  EXPECT_EQ(0xf9400210u, w[2]);  // ldr  x16, [x16]

  // ldr x17, [THR, #off]: 64-bit scaled unsigned immediate, so imm12 = off / 8.
  // Theirs is 0xf9446f51, which is this expression with off = 0x8d8.
  const uint32_t expected_ldr =
      0xf9400000u |
      (static_cast<uint32_t>(Thread::is_simulating_offset() / 8) << 10) |
      (static_cast<uint32_t>(THR) << 5) | 17u;
  EXPECT_EQ(expected_ldr, w[3]);
  EXPECT_EQ(0xf9446f51u,
            0xf9400000u | (uint32_t{0x8d8} / 8 << 10) |
                (static_cast<uint32_t>(THR) << 5) | 17u);

  EXPECT_EQ(0xb4000051u, w[4]);  // cbz  x17, +8
  EXPECT_EQ(0xd43625a0u, w[5]);  // brk  #0xb12d
  EXPECT_EQ(0xd61f0200u, w[6]);  // br   x16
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
