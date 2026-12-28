// Copyright (c) 2025 flutter_hot_patcher. BSD license.
// Standalone unit test for the SimulatorToCPU mechanism (A2).
// Tests that Simulator BLR to a linked address calls native code and returns the right value.

#include "vm/globals.h"
#if defined(TARGET_ARCH_ARM64) && defined(DART_INCLUDE_SIMULATOR)

#include "vm/simulator.h"
#include "vm/unit_test.h"
#include "vm/virtual_memory.h"

namespace dart {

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

// The tests guarded by HOST_ARCH_ARM64 hand control from the Simulator to a
// host C function and expect the CPU to run it. That only means anything when
// the host CPU is the simulated architecture: on an x64 host the "native"
// target is x86 code, which the Simulator would decode as arm64 (CI run
// 52248842848 caught it executing an x86 prologue, 0xe5894855). Shorebird runs
// this path on arm64 only, so these tests are compiled for arm64 hosts only.
#if defined(HOST_ARCH_ARM64)
// A trivial native function: multiply by 2.
static int64_t ShorebirdTestNativeDoubler(int64_t x,
    int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t) {
  return x * 2;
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
      VirtualMemory::PageSize(), false, "a2test"));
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
      VirtualMemory::PageSize(), false, "hypercalltest"));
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
      VirtualMemory::PageSize(), false, "a2test_interrupt"));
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
#endif  // defined(HOST_ARCH_ARM64)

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

// HOST_ARCH_ARM64 for the reason given above ShorebirdTestNativeDoubler.
#if defined(HOST_ARCH_ARM64)
// F162: the kRunDartOnCPUCode native-call escape (see constants_arm64.h,
// simulator_arm64.cc:DecodeSimulatorToNativeTransition) is independent of
// InvokeDartCode's CPU-shape reentry (dart_entry.cc) but shares the same
// hazard: it sets simulator_csp_ to the *real* OS C stack pointer right
// before the native call it makes (InvokeWithTHR), and if that native call
// itself re-enters the simulator (sim->Call again), real C stack is consumed
// on every level with no bound. These two tests build a reusable code
// buffer identical in shape to ShorebirdSimToCpu_RunDartOnCpuHypercall above
// and drive deep *reentrant* recursion through exactly this escape -- not
// through dart_entry.cc's path, which the existing f162_repro/n3.dart only
// reaches -- to confirm this site is reachable under real recursion and that
// its guard is load-bearing there. (The question of which floor,
// sim->overflow_stack_limit() vs OSThread::Current()->overflow_stack_limit(),
// is correct for this site was resolved by a one-off falsification-pass
// instrumentation that is not part of this permanent test: swapping to
// sim->overflow_stack_limit() made the guard FATAL at depth 2000, which the
// OSThread floor passes cleanly, because at this exact brk trap the escape
// is always reached while genuinely interpreting -- see the cbz in
// GenerateTransitionDartToCpuIfNeededStub, which only brk's when still
// interpreting and tail-jumps directly otherwise -- so the real OS C stack,
// not the Simulator's own heap buffer, is what is being consumed.)

namespace {

// Builds one page of code: brk #kRunDartOnCPUCode with x16 pointed at
// `native_target`, x0 left alone (the caller sets it via sim->Call's first
// parameter register). Identical shape to the code buffer in
// ShorebirdSimToCpu_RunDartOnCpuHypercall, factored out so both new tests can
// reuse the same allocation across thousands of reentrant calls instead of
// mapping a fresh page per recursion level.
std::unique_ptr<VirtualMemory> BuildRunDartOnCpuEscapeCode(uword native_target) {
  std::unique_ptr<VirtualMemory> mem(VirtualMemory::Allocate(
      VirtualMemory::PageSize(), false, "f162_deep_recursion"));
  ASSERT(mem != nullptr);
  uint32_t* code = reinterpret_cast<uint32_t*>(mem->address());
  const uint64_t addr = static_cast<uint64_t>(native_target);
  code[0] = 0xD2800010u | ((addr & 0xFFFF) << 5);            // movz x16, lo16
  code[1] = 0xF2A00010u | (((addr >> 16) & 0xFFFF) << 5);    // movk x16, [31:16]
  code[2] = 0xF2C00010u | (((addr >> 32) & 0xFFFF) << 5);    // movk x16, [47:32]
  code[3] = 0xF2E00010u | (((addr >> 48) & 0xFFFF) << 5);    // movk x16, [63:48]
  code[4] = BRK | (Instr::kRunDartOnCPUCode << kImm16Shift);
  // Unreachable (tail transfer continues from LR, as in the test above);
  // poison x0 so a fallthrough is visible rather than silently "working".
  code[5] = 0xD2800000u | (77u << 5);                        // movz x0, #77
  code[6] = 0xD65F03C0u;                                      // ret
  mem->Protect(VirtualMemory::kReadExecute);
  return mem;
}

VirtualMemory* g_f162_deep_recursion_code = nullptr;

// Native target for the hypercall: if depth > 0, re-enters the Simulator via
// sim->Call on the *same* code buffer with depth-1, i.e. a real reentrant
// Sim(brk)->CPU(this function)->Sim(brk)->... chain, exactly the shape the
// production escape hits under deep recursive Dart code calling back into
// itself through an indirect static call table entry that resolves to CPU
// code (see runtime/vm/shorebird/wrapper.cc SimToCPUConfig). If depth <= 0,
// bottoms out and returns 0 so the whole chain unwinds.
int64_t ShorebirdTestDeepRecursiveNativeCaller(int64_t depth,
    int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t) {
  if (depth <= 0) {
    return 0;
  }
  Simulator* const sim = Simulator::Current();
  ASSERT(sim != nullptr);
  return sim->Call(
      static_cast<int64_t>(
          reinterpret_cast<uword>(g_f162_deep_recursion_code->address())),
      depth - 1, 0, 0, 0);
}

}  // namespace

// Sanity check (shallow, depth=3): the reentrant code buffer above must
// actually drive execution through DecodeSimulatorToNativeTransition's
// kRunDartOnCPUCode arm `depth + 1` times (once per level, including the
// depth==0 base-case call that still brk's before the native target decides
// not to recurse further) before any deep-recursion result from it is
// trustworthy. This was verified with a one-off counter instrumented
// directly at the guard site (since reverted, per F162's falsification-pass
// instructions); what is pinned here is the observable behavior that
// instrumentation confirmed: the chain completes with the right result at a
// shallow depth with no crash and no spurious FATAL.
ISOLATE_UNIT_TEST_CASE(ShorebirdSimToCpu_DeepRecursion_SiteReachable) {
  Simulator* sim = Simulator::Current();
  const uword target =
      reinterpret_cast<uword>(&ShorebirdTestDeepRecursiveNativeCaller);
  std::unique_ptr<VirtualMemory> mem = BuildRunDartOnCpuEscapeCode(target);
  g_f162_deep_recursion_code = mem.get();

  const int64_t result = sim->Call(
      static_cast<int64_t>(reinterpret_cast<uword>(mem->address())), 3, 0, 0,
      0);
  EXPECT_EQ(0, result);

  g_f162_deep_recursion_code = nullptr;
}

// Deep-recursion trial: drives the SAME reentrant chain as the sanity check
// above to a depth read from F162_DEPTH (env var, default 20000), high
// enough to either (a) hit the guard's FATAL() before any real crash, or
// (b) actually SIGSEGV/SIGBUS if the guard's floor is wrong for this site.
// This test is meant to be invoked as its own process
// (`run_vm_tests ShorebirdSimToCpu_DeepRecursion_ToFloor`) and its outcome
// read from the process exit status, not from in-process EXPECT -- a crash
// takes the whole process down, which is the point: we want to see whether
// that crash is a controlled FATAL (SIGABRT, Dart's FATAL calls abort()) or
// an uncontrolled SIGSEGV/SIGBUS at an unrelated address.
ISOLATE_UNIT_TEST_CASE_WITH_EXPECTATION(ShorebirdSimToCpu_DeepRecursion_ToFloor,
                                        "Crash") {
  Simulator* sim = Simulator::Current();
  const uword target =
      reinterpret_cast<uword>(&ShorebirdTestDeepRecursiveNativeCaller);
  std::unique_ptr<VirtualMemory> mem = BuildRunDartOnCpuEscapeCode(target);
  g_f162_deep_recursion_code = mem.get();

  intptr_t depth = 20000;
  if (const char* env = getenv("F162_DEPTH")) {
    depth = atoll(env);
  }
  OS::PrintErr("F162_DEEP_RECURSION_START depth=%" Pd "\n", depth);
  const int64_t result = sim->Call(
      static_cast<int64_t>(reinterpret_cast<uword>(mem->address())),
      static_cast<int64_t>(depth), 0, 0, 0);
  // If we get here, the whole chain unwound without crashing or FATALing.
  OS::PrintErr("F162_DEEP_RECURSION_COMPLETED result=%" Pd64 "\n", result);
  EXPECT_EQ(0, result);

  g_f162_deep_recursion_code = nullptr;
}
#endif  // defined(HOST_ARCH_ARM64)

}  // namespace dart
#endif  // TARGET_ARCH_ARM64 && DART_INCLUDE_SIMULATOR
