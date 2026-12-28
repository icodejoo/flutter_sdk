// Copyright (c) 2026 flutter_hot_patcher. BSD-style license.
//
// Unit tests for the CPU -> Simulator direction (SimBridge).
//
// The point of these tests is that the *caller* is real native code. A
// trampoline handed out by SimBridge is called through a plain C function
// pointer; if the mechanism works, control ends up in the Simulator, the
// registered target executes there, and the result comes back.

#include "vm/globals.h"
#if defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)

#include "vm/sim_bridge.h"
#include "vm/simulator.h"
#include "vm/unit_test.h"
#include "vm/virtual_memory.h"

namespace dart {

#if defined(HOST_ARCH_ARM64)
// Writes `movz x0,#imm; ret` and returns the (non-executable) code address.
// Non-executable on purpose: it stands in for a patch mapping, which the CPU
// must not be able to run directly.
static uword EmitSimOnlyConstant(VirtualMemory* mem, int64_t imm) {
  uint32_t* code = reinterpret_cast<uint32_t*>(mem->address());
  code[0] = 0xD2800000u | ((static_cast<uint32_t>(imm) & 0xFFFFu) << 5);
  code[1] = 0xD65F03C0u;  // ret
  return reinterpret_cast<uword>(code);
}

// movz x0,#0; add x0,x0,x1 style: returns arg0 + arg1.
static uword EmitSimOnlyAdd(VirtualMemory* mem) {
  uint32_t* code = reinterpret_cast<uint32_t*>(mem->address());
  code[0] = 0x8B010000u;  // add x0, x0, x1
  code[1] = 0xD65F03C0u;  // ret
  return reinterpret_cast<uword>(code);
}
#endif  // defined(HOST_ARCH_ARM64)

VM_UNIT_TEST_CASE(ShorebirdCpuToSim_RegionGeometry) {
  // The trampoline body recovers its region start by masking its own PC, so the
  // geometry must be a single power-of-two mask covering the whole region.
  EXPECT(Utils::IsPowerOfTwo(SimBridge::RegionAlignment()));
  EXPECT(SimBridge::RegionAlignment() >= SimBridge::RegionSize());
  EXPECT(SimBridge::TrampolinesPerRegion() > 0);

  // Masking any address inside a region must yield the same region start.
  const uword base = SimBridge::RegionAlignment() * 4;
  EXPECT_EQ(base, SimBridge::RegionStart(base));
  EXPECT_EQ(base, SimBridge::RegionStart(base + SimBridge::kTrampolineSize));
  EXPECT_EQ(base, SimBridge::RegionStart(base + SimBridge::RegionSize() - 1));
}

#if defined(HOST_ARCH_ARM64)
VM_UNIT_TEST_CASE(ShorebirdCpuToSim_AllocateAndLookup) {
  SimBridge::Init();

  const uword fake_target = 0xDEADBEE0;
  const SimBridge::Trampoline t = SimBridge::Allocate(fake_target);
  EXPECT(t != 0);
  EXPECT_EQ(fake_target, SimBridge::TargetFor(t));

  // Distinct allocations must not collide.
  const uword other_target = 0xCAFEBAB0;
  const SimBridge::Trampoline t2 = SimBridge::Allocate(other_target);
  EXPECT(t2 != 0);
  EXPECT(t2 != t);
  EXPECT_EQ(other_target, SimBridge::TargetFor(t2));
  EXPECT_EQ(fake_target, SimBridge::TargetFor(t));

  // An address that is not a trampoline must not resolve.
  EXPECT_EQ(static_cast<uword>(0), SimBridge::TargetFor(t + 1));

  SimBridge::Free(t);
  EXPECT_EQ(static_cast<uword>(0), SimBridge::TargetFor(t));

  SimBridge::Cleanup();
}

// The load-bearing test: call the trampoline as native code and land in the
// Simulator.
ISOLATE_UNIT_TEST_CASE(ShorebirdCpuToSim_NativeCallEntersSimulator) {
  SimBridge::Init();

  std::unique_ptr<VirtualMemory> mem(VirtualMemory::Allocate(
      SimBridge::kPageSize, /*is_executable=*/false, "cpu_to_sim_target"));
  EXPECT(mem != nullptr);
  const uword target = EmitSimOnlyConstant(mem.get(), 4242);

  const SimBridge::Trampoline t = SimBridge::Allocate(target);
  EXPECT(t != 0);

  using Fn = int64_t (*)(int64_t, int64_t, int64_t, int64_t);
  Fn fn = reinterpret_cast<Fn>(t);
  const int64_t result = fn(0, 0, 0, 0);
  EXPECT_EQ(4242, result);

  SimBridge::Free(t);
  SimBridge::Cleanup();
}

// Arguments must survive the transition in x0-x3.
ISOLATE_UNIT_TEST_CASE(ShorebirdCpuToSim_ForwardsArguments) {
  SimBridge::Init();

  std::unique_ptr<VirtualMemory> mem(VirtualMemory::Allocate(
      SimBridge::kPageSize, /*is_executable=*/false, "cpu_to_sim_add"));
  EXPECT(mem != nullptr);
  const uword target = EmitSimOnlyAdd(mem.get());

  const SimBridge::Trampoline t = SimBridge::Allocate(target);
  EXPECT(t != 0);

  using Fn = int64_t (*)(int64_t, int64_t, int64_t, int64_t);
  Fn fn = reinterpret_cast<Fn>(t);
  EXPECT_EQ(30, fn(10, 20, 0, 0));
  EXPECT_EQ(-1, fn(4, -5, 0, 0));

  SimBridge::Free(t);
  SimBridge::Cleanup();
}

// Every trampoline in a duplicated region must resolve to its own target, which
// is what proves the identical-machine-code / key-by-PC design actually holds.
ISOLATE_UNIT_TEST_CASE(ShorebirdCpuToSim_ManyTrampolinesDistinct) {
  SimBridge::Init();

  std::unique_ptr<VirtualMemory> mem(VirtualMemory::Allocate(
      SimBridge::kPageSize, /*is_executable=*/false, "cpu_to_sim_many"));
  EXPECT(mem != nullptr);

  // Four distinct targets, each returning a different constant.
  const intptr_t kCount = 4;
  uword targets[kCount];
  SimBridge::Trampoline tramps[kCount];
  uint32_t* code = reinterpret_cast<uint32_t*>(mem->address());
  for (intptr_t i = 0; i < kCount; i++) {
    uint32_t* p = code + i * 4;
    p[0] = 0xD2800000u | ((static_cast<uint32_t>(100 + i) & 0xFFFFu) << 5);
    p[1] = 0xD65F03C0u;  // ret
    targets[i] = reinterpret_cast<uword>(p);
    tramps[i] = SimBridge::Allocate(targets[i]);
    EXPECT(tramps[i] != 0);
  }

  using Fn = int64_t (*)(int64_t, int64_t, int64_t, int64_t);
  for (intptr_t i = 0; i < kCount; i++) {
    EXPECT_EQ(targets[i], SimBridge::TargetFor(tramps[i]));
    EXPECT_EQ(100 + i, reinterpret_cast<Fn>(tramps[i])(0, 0, 0, 0));
  }

  for (intptr_t i = 0; i < kCount; i++) {
    SimBridge::Free(tramps[i]);
  }
  SimBridge::Cleanup();
}

#else
/// 跨架构宿主不能返回可被误当作本机函数调用的 ARM64 地址。
VM_UNIT_TEST_CASE(ShorebirdCpuToSim_NoNativeTemplateOnCrossHost) {
  SimBridge::Init();
  EXPECT_EQ(static_cast<uword>(0), SimBridge::Allocate(0x1000));
  SimBridge::Cleanup();
}
#endif  // defined(HOST_ARCH_ARM64)

}  // namespace dart

#endif  // defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)
