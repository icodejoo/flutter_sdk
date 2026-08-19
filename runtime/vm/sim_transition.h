// Copyright (c) 2026 flutter_hot_patcher. BSD-style license.
//
// Execution-mode bookkeeping for mixed native/simulated stacks (C4).
//
// Once patch code runs under the Simulator while base code runs natively, a
// single stack interleaves both. Anything that walks that stack -- exception
// unwinding, the profiler, crash reporting -- has to know which mode each frame
// ran in, and a frame's PC alone does not say.
//
// The scheme mirrors what Shorebird's engine does, which the disassembly of
// dart::Simulator::Transition / SimulatorToCPU / CPUToSimulator showed:
//
//   * every crossing pushes a Transition recording the boundary PC
//   * the two directions are separate subclasses whose IsSimulating() differ
//     only in comparison polarity:
//
//         SimulatorToCPU::IsSimulating(pc)  ->  pc == boundary
//         CPUToSimulator::IsSimulating(pc)  ->  pc != boundary
//
//     (verbatim from their binary: ldr x8,[x0,#0x30]; cmp x1,x8; cset w0,eq/ne)
//
//   * the records form a chain, so a walker asks the innermost enclosing
//     transition about each frame
//
// The virtual IsSimulating is why these are classes rather than an enum: the
// walker does not need to know which direction it is looking at.

#ifndef RUNTIME_VM_SIM_TRANSITION_H_
#define RUNTIME_VM_SIM_TRANSITION_H_

#include "vm/globals.h"

#if defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)

#include "vm/allocation.h"

namespace dart {

class Thread;

class SimTransition : public ValueObject {
 public:
  virtual ~SimTransition();

  // Was the frame at `pc` executing under the Simulator, as far as this
  // transition is concerned?
  virtual bool IsSimulating(uword pc) const = 0;

  // For crash dumps and traces.
  virtual const char* ToCString() const = 0;

  uword boundary() const { return boundary_; }
  SimTransition* next() const { return next_; }

  // Innermost transition on the current thread, or nullptr if execution has
  // not crossed a mode boundary.
  static SimTransition* Current();

  // Walks outwards and answers using the innermost transition that covers
  // `pc`. Returns false when nothing has crossed a boundary, which is the
  // correct answer for a purely native stack.
  static bool StackFrameIsSimulating(uword pc);

  // Depth of the chain; exposed so tests can assert push/pop balance.
  static intptr_t Depth();

 protected:
  explicit SimTransition(uword boundary);

 private:
  const uword boundary_;
  SimTransition* const next_;

  DISALLOW_COPY_AND_ASSIGN(SimTransition);
};

// Simulated code called out to native code. Frames at the boundary belong to
// the simulated side.
class SimulatorToCPU : public SimTransition {
 public:
  explicit SimulatorToCPU(uword boundary) : SimTransition(boundary) {}

  bool IsSimulating(uword pc) const override { return pc == boundary(); }
  const char* ToCString() const override { return "SimulatorToCPU"; }
};

// Native code called into simulated code. Opposite polarity.
class CPUToSimulator : public SimTransition {
 public:
  explicit CPUToSimulator(uword boundary) : SimTransition(boundary) {}

  bool IsSimulating(uword pc) const override { return pc != boundary(); }
  const char* ToCString() const override { return "CPUToSimulator"; }
};

}  // namespace dart

#endif  // defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)
#endif  // RUNTIME_VM_SIM_TRANSITION_H_
