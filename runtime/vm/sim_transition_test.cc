// Copyright (c) 2026 flutter_hot_patcher. BSD-style license.
//
// Tests for the mixed-stack execution-mode bookkeeping (C4).

#include "vm/globals.h"
#if defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)

#include "vm/sim_bridge.h"
#include "vm/sim_transition.h"
#include "vm/unit_test.h"
#include "vm/virtual_memory.h"

namespace dart {

VM_UNIT_TEST_CASE(SimTransition_PolarityDiffersByDirection) {
  const uword boundary = 0x4000;

  // The two directions must disagree about the boundary frame itself: that is
  // the whole content of the distinction, and it is how the polarity was
  // recovered from Shorebird's binary.
  {
    SimulatorToCPU to_cpu(boundary);
    EXPECT(to_cpu.IsSimulating(boundary));
    EXPECT(!to_cpu.IsSimulating(boundary + 4));
  }
  {
    CPUToSimulator to_sim(boundary);
    EXPECT(!to_sim.IsSimulating(boundary));
    EXPECT(to_sim.IsSimulating(boundary + 4));
  }
}

VM_UNIT_TEST_CASE(SimTransition_ChainIsScoped) {
  const intptr_t base = SimTransition::Depth();
  EXPECT_EQ(nullptr, SimTransition::Current());

  {
    CPUToSimulator outer(0x1000);
    EXPECT_EQ(base + 1, SimTransition::Depth());
    EXPECT_EQ(static_cast<uword>(0x1000), SimTransition::Current()->boundary());

    {
      SimulatorToCPU inner(0x2000);
      EXPECT_EQ(base + 2, SimTransition::Depth());
      // Innermost wins.
      EXPECT_EQ(static_cast<uword>(0x2000),
                SimTransition::Current()->boundary());
      EXPECT_STREQ("SimulatorToCPU", SimTransition::Current()->ToCString());
      // And the chain still reaches the outer one.
      EXPECT_EQ(static_cast<uword>(0x1000),
                SimTransition::Current()->next()->boundary());
    }

    EXPECT_EQ(base + 1, SimTransition::Depth());
    EXPECT_STREQ("CPUToSimulator", SimTransition::Current()->ToCString());
  }

  EXPECT_EQ(base, SimTransition::Depth());
  EXPECT_EQ(nullptr, SimTransition::Current());
}

VM_UNIT_TEST_CASE(SimTransition_PurelyNativeStackIsNotSimulating) {
  // With nothing on the chain every frame is native. Answering "true" here
  // would make a normal unpatched app look simulated to the profiler.
  EXPECT_EQ(nullptr, SimTransition::Current());
  EXPECT(!SimTransition::StackFrameIsSimulating(0xDEAD));
  EXPECT(!SimTransition::StackFrameIsSimulating(0));
}

VM_UNIT_TEST_CASE(SimTransition_QueryUsesInnermost) {
  const uword outer_b = 0x1000;
  const uword inner_b = 0x2000;

  CPUToSimulator outer(outer_b);
  // Before entering the inner transition, a PC past the boundary is simulated.
  EXPECT(SimTransition::StackFrameIsSimulating(inner_b));

  {
    SimulatorToCPU inner(inner_b);
    // Now the innermost transition answers, and it says the boundary frame is
    // on the simulated side while anything else is not.
    EXPECT(SimTransition::StackFrameIsSimulating(inner_b));
    EXPECT(!SimTransition::StackFrameIsSimulating(inner_b + 4));
  }

  // Back to the outer polarity.
  EXPECT(SimTransition::StackFrameIsSimulating(inner_b));
  EXPECT(!SimTransition::StackFrameIsSimulating(outer_b));
}

#if defined(HOST_ARCH_ARM64)
// The bridge must leave the chain exactly as it found it, including when the
// simulated target returns normally.
ISOLATE_UNIT_TEST_CASE(SimTransition_BridgeBalancesTheChain) {
  SimBridge::Init();

  std::unique_ptr<VirtualMemory> mem(VirtualMemory::Allocate(
      SimBridge::kPageSize, /*is_executable=*/false, "sim_transition_target"));
  EXPECT(mem != nullptr);
  uint32_t* code = reinterpret_cast<uint32_t*>(mem->address());
  code[0] = 0xD2800000u | ((7u & 0xFFFFu) << 5);  // movz x0, #7
  code[1] = 0xD65F03C0u;                          // ret

  const intptr_t before = SimTransition::Depth();
  const SimBridge::Trampoline t =
      SimBridge::Allocate(reinterpret_cast<uword>(code));
  EXPECT(t != 0);

  using Fn = int64_t (*)(int64_t, int64_t, int64_t, int64_t);
  EXPECT_EQ(7, reinterpret_cast<Fn>(t)(0, 0, 0, 0));

  EXPECT_EQ(before, SimTransition::Depth());
  EXPECT_EQ(nullptr, SimTransition::Current());

  SimBridge::Free(t);
  SimBridge::Cleanup();
}
#endif  // defined(HOST_ARCH_ARM64)

}  // namespace dart

#endif  // defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)
