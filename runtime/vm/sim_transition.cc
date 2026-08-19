// Copyright (c) 2026 flutter_hot_patcher. BSD-style license.

#include "vm/sim_transition.h"

#if defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)

namespace dart {

// The chain head is per-thread. Shorebird anchors the equivalent on both the
// Simulator and the Thread; a thread-local head is the same thing without
// requiring a Simulator to exist yet, which matters because the first crossing
// can happen before any Simulator has been created on this thread.
static thread_local SimTransition* tls_head = nullptr;
static thread_local intptr_t tls_depth = 0;

SimTransition::SimTransition(uword boundary)
    : boundary_(boundary), next_(tls_head) {
  tls_head = this;
  tls_depth++;
}

SimTransition::~SimTransition() {
  // Stack discipline: transitions are scoped objects, so the one being
  // destroyed must be the head.
  ASSERT(tls_head == this);
  tls_head = next_;
  tls_depth--;
}

SimTransition* SimTransition::Current() {
  return tls_head;
}

intptr_t SimTransition::Depth() {
  return tls_depth;
}

bool SimTransition::StackFrameIsSimulating(uword pc) {
  SimTransition* t = tls_head;
  if (t == nullptr) {
    // Nothing has crossed a boundary on this thread, so every frame is native.
    return false;
  }
  return t->IsSimulating(pc);
}

}  // namespace dart

#endif  // defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)
