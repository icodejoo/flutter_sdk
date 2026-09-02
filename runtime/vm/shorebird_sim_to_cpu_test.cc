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
  // One page, asked for by name. VirtualMemory::Allocate asserts the size is
  // a multiple of VirtualMemory::PageSize(), and on macOS/arm64 that is 16384,
  // not 4096 -- a literal 4096 here aborted the test on the assert before it
  // could execute a single instruction. It went unnoticed because this file is
  // only compiled into a simulator build, and no automated run ever built one.
  std::unique_ptr<VirtualMemory> mem(VirtualMemory::Allocate(
      VirtualMemory::PageSize(), false, false, "a2test"));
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

// Test: brk #kRunDartOnCPUCode leaves the Simulator and runs the target in R16,
// which is how Shorebird's Sim->CPU wrapper body reaches the CPU. Unlike the
// BLR intercept above this needs no link table -- the target is whatever the
// wrapper's metadata put in x16.
ISOLATE_UNIT_TEST_CASE(ShorebirdSimToCpu_RunDartOnCpuHypercall) {
  Simulator* sim = Simulator::Current();
  const uword target = reinterpret_cast<uword>(&ShorebirdTestNativeDoubler);

  // See the note in ShorebirdSimToCpu_BasicCall: the size must be a multiple of
  // VirtualMemory::PageSize(), which is 16384 here.
  std::unique_ptr<VirtualMemory> mem(VirtualMemory::Allocate(
      VirtualMemory::PageSize(), false, false, "hypercalltest"));
  ASSERT(mem != nullptr);
  uint32_t* code = reinterpret_cast<uint32_t*>(mem->address());
  const uint64_t addr = static_cast<uint64_t>(target);
  // movz x0, #21; then x16 = target, exactly as the wrapper body leaves it.
  code[0] = 0xD2800000u | (21u << 5);                       // movz x0, #21
  code[1] = 0xD2800010u | ((addr & 0xFFFF) << 5);           // movz x16, lo16
  code[2] = 0xF2A00010u | (((addr >> 16) & 0xFFFF) << 5);   // movk x16, [31:16]
  code[3] = 0xF2C00010u | (((addr >> 32) & 0xFFFF) << 5);   // movk x16, [47:32]
  code[4] = 0xF2E00010u | (((addr >> 48) & 0xFFFF) << 5);   // movk x16, [63:48]
  code[5] = BRK | (Instr::kRunDartOnCPUCode << kImm16Shift);
  // Unreachable, and the test depends on that: the hypercall continues from LR,
  // which is the tail transfer `br x16` would have made, so it never falls
  // through to the next instruction. Poisoning x0 here rather than putting a
  // bare ret means a fallthrough shows up as 99 instead of silently returning
  // the right answer for the wrong reason.
  code[6] = 0xD2800000u | (99u << 5);                       // movz x0, #99
  code[7] = 0xD65F03C0u;                                    // ret
  mem->Protect(VirtualMemory::kReadExecute);

  const int64_t result = sim->Call(
      static_cast<int64_t>(reinterpret_cast<uword>(code)), 0, 0, 0, 0);
  EXPECT_EQ(42, result);  // ShorebirdTestNativeDoubler(21) = 42, not 99
}

// Test: BLR to a linked address succeeds even when HasScheduledInterrupts() is true.
// C6 removed a guard that used `break` inside a switch-case when interrupts were pending;
// that break exited the switch rather than falling through, so the callee never ran.
// Since interrupts are almost always pending in practice, this effectively blocked all
// BLR dispatches. This test pins the fix by explicitly scheduling an interrupt, then
// asserting the dispatch still delivers the right return value.
ISOLATE_UNIT_TEST_CASE(ShorebirdSimToCpu_InterruptPending) {
  Thread* thr = Thread::Current();
  ASSERT(thr != nullptr);

  Simulator* sim = Simulator::Current();
  const uword target = reinterpret_cast<uword>(&ShorebirdTestNativeDoubler);

  sim->SetLinkedFunction(target, target);
  sim->SetBaseInstructionsBase(0);
  sim->SetSimToCpuEnabled(true);

  // Force HasScheduledInterrupts() == true for the duration of this test.
  thr->ScheduleInterrupts(Thread::kVMInterrupt);
  EXPECT(thr->HasScheduledInterrupts());  // validate the test's own assumption

  std::unique_ptr<VirtualMemory> mem(VirtualMemory::Allocate(
      VirtualMemory::PageSize(), false, false, "a2test_interrupt"));
  ASSERT(mem != nullptr);
  uint32_t* code = reinterpret_cast<uint32_t*>(mem->address());
  const uint64_t addr = static_cast<uint64_t>(target);
  code[0] = 0xD2800000u | (21u << 5);
  code[1] = 0xD2800003u | ((addr & 0xFFFF) << 5);
  code[2] = 0xF2A00003u | (((addr >> 16) & 0xFFFF) << 5);
  code[3] = 0xF2C00003u | (((addr >> 32) & 0xFFFF) << 5);
  code[4] = 0xF2E00003u | (((addr >> 48) & 0xFFFF) << 5);
  code[5] = 0xD63F0060u;   // blr x3
  code[6] = 0xD65F03C0u;   // ret
  mem->Protect(VirtualMemory::kReadExecute);

  const int64_t result = sim->Call(
      static_cast<int64_t>(reinterpret_cast<uword>(code)), 0, 0, 0, 0);

  // BLR dispatch must not be skipped even with interrupts pending.
  EXPECT_EQ(42, result);

  // Clean up: clear the interrupt we scheduled so the isolate is not left dirty.
  thr->GetAndClearInterrupts();
  sim->SetLinkedFunction(target, 0);
}

// The nine imm16 values and their names are read out of their binary, so a
// typo in the block is worth catching -- the range has to stay contiguous and
// every value in it has to name itself.
ISOLATE_UNIT_TEST_CASE(ShorebirdSimToCpu_HypercallBlockIsContiguous) {
  EXPECT_EQ(0xb128, Instr::kFirstSimToCpuHypercallCode);
  EXPECT_EQ(0xb130, Instr::kLastSimToCpuHypercallCode);
  EXPECT_EQ(0xb12d, Instr::kRunDartOnCPUCode);
  for (int32_t imm = Instr::kFirstSimToCpuHypercallCode;
       imm <= Instr::kLastSimToCpuHypercallCode; imm++) {
    EXPECT(Simulator::NameOfSimToCpuHypercall(imm) != nullptr);
  }
  // Just outside the block on either side, and Dart's own brk code, must not be
  // mistaken for hypercalls.
  EXPECT(Simulator::NameOfSimToCpuHypercall(
             Instr::kFirstSimToCpuHypercallCode - 1) == nullptr);
  EXPECT(Simulator::NameOfSimToCpuHypercall(
             Instr::kLastSimToCpuHypercallCode + 1) == nullptr);
  EXPECT(Simulator::NameOfSimToCpuHypercall(Instr::kBreakPointCode) == nullptr);
}

}  // namespace dart
#endif  // TARGET_ARCH_ARM64 && DART_INCLUDE_SIMULATOR
