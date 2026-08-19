// Copyright (c) 2025 flutter_hot_patcher. BSD license.
// Standalone unit test for the SimulatorToCPU mechanism (A2).
// Tests that Simulator BLR to a linked address calls native code and returns the right value.

#include "vm/globals.h"
#if defined(TARGET_ARCH_ARM64) && defined(DART_INCLUDE_SIMULATOR)

#include "vm/simulator.h"
#include "vm/unit_test.h"
#include "vm/virtual_memory.h"

namespace dart {

// A trivial native function: multiply by 2.
static int64_t ShorebirdTestNativeDoubler(int64_t x,
    int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t) {
  return x * 2;
}

// Test: Link table API set/remove.
ISOLATE_UNIT_TEST_CASE(ShorebirdSimToCpu_LinkTableAPI) {
  Simulator* sim = Simulator::Current();
  ASSERT(sim != nullptr);
  const uword fake_sim = 0x10000000;
  const uword fake_cpu = 0x20000000;
  sim->SetLinkedFunction(fake_sim, fake_cpu);
  EXPECT(sim->IsLinkedFunction(fake_sim));
  sim->SetLinkedFunction(fake_sim, 0);
  EXPECT(!sim->IsLinkedFunction(fake_sim));
}

// Test: BLR to a linked address calls native code and returns 21*2 = 42.
ISOLATE_UNIT_TEST_CASE(ShorebirdSimToCpu_BasicCall) {
  Simulator* sim = Simulator::Current();
  const uword target = reinterpret_cast<uword>(&ShorebirdTestNativeDoubler);

  sim->SetLinkedFunction(target, target);
  sim->SetBaseInstructionsBase(0);  // absolute addresses
  sim->SetSimToCpuEnabled(true);   // threshold=0: fire immediately (no startup window)

  // Build arm64 code: movz x0,#21; [load target into x3]; blr x3; ret
  std::unique_ptr<VirtualMemory> mem(
      VirtualMemory::Allocate(4096, false, false, "a2test"));
  ASSERT(mem != nullptr);
  uint32_t* code = reinterpret_cast<uint32_t*>(mem->address());
  const uint64_t addr = static_cast<uint64_t>(target);
  code[0] = 0xD2800000u | (21u << 5);                          // movz x0, #21
  code[1] = 0xD2800003u | ((addr & 0xFFFF) << 5);             // movz x3, lo16
  code[2] = 0xF2A00003u | (((addr >> 16) & 0xFFFF) << 5);    // movk x3, [31:16]
  code[3] = 0xF2C00003u | (((addr >> 32) & 0xFFFF) << 5);    // movk x3, [47:32]
  code[4] = 0xF2E00003u | (((addr >> 48) & 0xFFFF) << 5);    // movk x3, [63:48]
  code[5] = 0xD63F0060u;                                       // blr x3
  code[6] = 0xD65F03C0u;                                       // ret
  mem->Protect(VirtualMemory::kReadExecute);

  const int64_t result = sim->Call(
      static_cast<int64_t>(reinterpret_cast<uword>(code)), 0, 0, 0, 0);
  EXPECT_EQ(42, result);  // ShorebirdTestNativeDoubler(21) = 42

  sim->SetLinkedFunction(target, 0);
}

}  // namespace dart
#endif  // TARGET_ARCH_ARM64 && DART_INCLUDE_SIMULATOR
