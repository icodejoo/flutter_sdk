// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

#include "vm/stub_code.h"
#include "vm/unit_test.h"

namespace dart {
namespace shorebird {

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

}  // namespace shorebird
}  // namespace dart
