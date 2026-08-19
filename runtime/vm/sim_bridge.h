// Copyright (c) 2026 flutter_hot_patcher. BSD-style license.
//
// CPU -> Simulator bridge (the direction A2 lacks).
//
// A2 handles Simulator -> CPU: while the isolate runs under the Simulator, a
// BLR to a function that linked back to the base snapshot escapes into real
// native code. The reverse is missing, and without it the only way to reach
// simulated code is to start the whole isolate in the Simulator -- which is why
// A1 force-enables DART_INCLUDE_SIMULATOR unconditionally, and why unpatched code pays
// interpretation cost it should not.
//
// This class supplies the missing direction. Given a target address inside a
// patch mapping (read-only, therefore not natively executable), it hands out a
// *natively callable* address; calling it enters the Simulator, runs the target,
// and returns the result.
//
// The layout deliberately mirrors FfiCallbackMetadata, which solves the same
// problem for FFI callbacks. On iOS AOT we cannot create executable memory, but
// we can duplicate an existing executable mapping via vm_remap
// (VirtualMemory::DuplicateRX). A duplicated page contains *identical* bytes,
// so a trampoline cannot carry its identity in its instructions, and it cannot
// embed the absolute address of the C++ helper it needs to call. Both problems
// are solved the same way: everything is found relative to the trampoline's own
// PC.
//
// Each allocation is one power-of-two aligned region:
//
//   [RX] template pages:  trampoline 0:  adr x9, #0   ; x9 = my own address
//                                        b   body
//                         trampoline 1:  adr x9, #0
//                                        b   body
//                         ...
//                         body:          x10 = x9 & ~(RegionAlignment()-1)
//                                        x11 = [x10 + kEnterFnOffset]
//                                        x4  = x9
//                                        br  x11
//   [RW] data pages:      [0]  uword  EnterSimulatorFromNative
//                         [1..] uword targets[TrampolinesPerRegion()]
//
// Because the helper pointer lives in RW at a fixed offset from the region
// start, and the region start is derivable from any trampoline address by
// masking, the RX bytes are position independent and duplicate cleanly.

#ifndef RUNTIME_VM_SIM_BRIDGE_H_
#define RUNTIME_VM_SIM_BRIDGE_H_

#include "vm/globals.h"

#if defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)

#include "platform/growable_array.h"
#include "platform/utils.h"
#include "vm/allocation.h"
#include "vm/lockers.h"
#include "vm/virtual_memory.h"

namespace dart {

class SimBridge : public AllStatic {
 public:
  // A natively callable address that enters the Simulator.
  using Trampoline = uword;

  // adr + b.
  static constexpr intptr_t kTrampolineSize = 8;

  // macOS/iOS arm64. Kept as a constant rather than VirtualMemory::PageSize()
  // because the region geometry has to be a compile-time constant: the mask the
  // trampoline body applies to its own PC is baked into the RX bytes.
  static constexpr intptr_t kPageSize = 16 * KB;

  // One page of trampolines plus one page for the shared body, so the body is
  // always reachable by the `b` in every trampoline.
  static constexpr intptr_t kRXSize = 2 * kPageSize;

  static constexpr intptr_t TrampolinesPerRegion() {
    return kPageSize / kTrampolineSize;
  }

  // [0] = helper function pointer, then one target slot per trampoline.
  static constexpr intptr_t kEnterFnSlots = 1;

  // These have to be constexpr *functions* rather than constexpr variables:
  // inside the class body the class is still incomplete, so a constant
  // expression may not call its own member functions. FfiCallbackMetadata does
  // the same thing for the same reason.
  static constexpr intptr_t RWSize() {
    return Utils::RoundUp((kEnterFnSlots + TrampolinesPerRegion()) * kWordSize,
                          kPageSize);
  }
  static constexpr intptr_t RegionSize() { return kRXSize + RWSize(); }
  static constexpr intptr_t RegionAlignment() {
    return Utils::RoundUpToPowerOfTwo(RegionSize());
  }

  // Offsets within a region, used by both the generator and the C++ side.
  static constexpr intptr_t EnterFnOffset() { return kRXSize; }
  static constexpr intptr_t TargetsOffset() {
    return kRXSize + kEnterFnSlots * kWordSize;
  }

  static uword RegionStart(uword address) {
    return address & ~static_cast<uword>(RegionAlignment() - 1);
  }

  static void Init();
  static void Cleanup();

  // Returns a natively callable address which, when called, runs `sim_target`
  // under the Simulator and returns its result. Up to four integer arguments
  // are forwarded in x0-x3. Returns 0 if no trampoline could be allocated.
  //
  // `sim_target` only has to be fetchable by the Simulator; it does not have to
  // be natively executable, which is the entire point.
  static Trampoline Allocate(uword sim_target);

  // The target `trampoline` stands for, or 0 if it is not one of ours.
  static uword TargetFor(Trampoline trampoline);

  // Releases a trampoline so it can be handed out again.
  static void Free(Trampoline trampoline);

  // Entered from the trampoline body with the trampoline's own address in x4.
  // Declared here so the test can reference it; not part of any public API.
  static int64_t EnterSimulatorFromNative(int64_t arg0,
                                          int64_t arg1,
                                          int64_t arg2,
                                          int64_t arg3,
                                          uword trampoline);

 private:
  // Builds the template region once.
  static bool EnsureTemplateLocked();

  // Adds a region: allocate aligned, DuplicateRX the template into it, fill in
  // the RW helper pointer, and push its trampolines onto the free list.
  static bool AddRegionLocked();

  static bool IsOursLocked(uword region);

  static Mutex* lock_;
  static VirtualMemory* template_region_;
  static MallocGrowableArray<VirtualMemory*>* regions_;
  static MallocGrowableArray<Trampoline>* free_list_;
};

}  // namespace dart

#endif  // defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)
#endif  // RUNTIME_VM_SIM_BRIDGE_H_
