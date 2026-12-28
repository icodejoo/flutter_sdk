// Copyright (c) 2026 flutter_hot_patcher. BSD-style license.

#include "vm/sim_bridge.h"

#if defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)

#include <string.h>

#include "vm/sim_transition.h"
#include "vm/simulator.h"

namespace dart {

Mutex* SimBridge::lock_ = nullptr;
VirtualMemory* SimBridge::template_region_ = nullptr;
MallocGrowableArray<VirtualMemory*>* SimBridge::regions_ = nullptr;
MallocGrowableArray<SimBridge::Trampoline>* SimBridge::free_list_ = nullptr;

// The region geometry has to be expressible as a single AND mask, otherwise the
// trampoline body cannot recover its region start from its own PC.
static_assert(Utils::IsPowerOfTwo(SimBridge::RegionAlignment()),
              "region alignment must be a power of two");
static_assert(SimBridge::RegionAlignment() >= SimBridge::RegionSize(),
              "alignment must cover the whole region");

void SimBridge::Init() {
  ASSERT(lock_ == nullptr);
  lock_ = new Mutex();
  regions_ = new MallocGrowableArray<VirtualMemory*>();
  free_list_ = new MallocGrowableArray<Trampoline>();
}

void SimBridge::Cleanup() {
  if (lock_ == nullptr) return;
  {
    MutexLocker ml(lock_);
    for (intptr_t i = 0; i < regions_->length(); i++) {
      delete (*regions_)[i];
    }
    delete regions_;
    regions_ = nullptr;
    delete free_list_;
    free_list_ = nullptr;
    // The template is a ForImagePage view over __TEXT: deleting the wrapper is
    // fine, it does not unmap anything.
    delete template_region_;
    template_region_ = nullptr;
  }
  delete lock_;
  lock_ = nullptr;
}

#if defined(HOST_ARCH_ARM64)
extern "C" {
// Address labels in sim_bridge_arm64.S, never called as C functions.
extern const uint8_t SimBridgeTemplateStart[];
extern const uint8_t SimBridgeTemplateEnd[];
}
#endif

bool SimBridge::EnsureTemplateLocked() {
  ASSERT(lock_->IsOwnedByCurrentThread());
#if !defined(HOST_ARCH_ARM64)
  // A cross-target simulator cannot execute the native ARM64 template.
  return false;
#else
  if (template_region_ != nullptr) return true;

  // C2: the template is code that already exists in __TEXT, so nothing here
  // writes or mprotects executable memory. That is what makes this work on iOS,
  // where creating executable pages is impossible and only vm_remap of an
  // existing executable mapping is allowed.
  const uword start = reinterpret_cast<uword>(SimBridgeTemplateStart);
  const uword end = reinterpret_cast<uword>(SimBridgeTemplateEnd);

  // The .S file aligns the template to 16 KB, so it begins on a page boundary
  // and the region arithmetic in the body stays valid after duplication.
  ASSERT(Utils::IsAligned(start, kPageSize));
  // The RX half must cover the whole template.
  if (end <= start || end - start > static_cast<uword>(kRXSize)) return false;
  // The offset baked into the assembly has to agree with the C++ geometry.
  ASSERT(EnterFnOffset() == 32768);

  // A view over existing image pages: not owned, never unmapped, never written.
  // Bounded tightly at the end of the code so DuplicateRX does not read past it.
  template_region_ =
      VirtualMemory::ForImagePage(reinterpret_cast<void*>(start), end - start);
  return template_region_ != nullptr;
#endif  // defined(HOST_ARCH_ARM64)
}

bool SimBridge::AddRegionLocked() {
  ASSERT(lock_->IsOwnedByCurrentThread());
  if (!EnsureTemplateLocked()) return false;

  // Start with writable storage for the template and its adjacent data.
  VirtualMemory* region = VirtualMemory::AllocateAligned(
      RegionSize(), RegionAlignment(), /*is_executable=*/false,
      "SimBridge::Region");
  if (region == nullptr) return false;

#if defined(DART_HOST_OS_MACOS)
  // The template is always signed image code, including in JIT builds.
  if (!template_region_->DuplicateRX(region)) {
    delete region;
    return false;
  }
#else
  // Follow FfiCallbackMetadata: publish code without protecting target slots.
  memcpy(region->address(), template_region_->address(),  // NOLINT
         template_region_->size());
  VirtualMemory::WriteProtectCode(region->address(), kRXSize);
#endif

  *reinterpret_cast<uword*>(region->start() + EnterFnOffset()) =
      reinterpret_cast<uword>(&SimBridge::EnterSimulatorFromNative);

  regions_->Add(region);
  for (intptr_t i = 0; i < TrampolinesPerRegion(); i++) {
    free_list_->Add(region->start() + i * kTrampolineSize);
  }
  return true;
}

SimBridge::Trampoline SimBridge::Allocate(uword sim_target) {
  ASSERT(sim_target != 0);
  MutexLocker ml(lock_);
  if (free_list_->is_empty() && !AddRegionLocked()) return 0;
  if (free_list_->is_empty()) return 0;

  const Trampoline t = free_list_->RemoveLast();
  const uword region = RegionStart(t);
  const intptr_t index = (t - region) / kTrampolineSize;
  reinterpret_cast<uword*>(region + TargetsOffset())[index] = sim_target;
  return t;
}

bool SimBridge::IsOursLocked(uword region) {
  ASSERT(lock_->IsOwnedByCurrentThread());
  for (intptr_t i = 0; i < regions_->length(); i++) {
    if ((*regions_)[i]->start() == region) return true;
  }
  return false;
}

uword SimBridge::TargetFor(Trampoline trampoline) {
  MutexLocker ml(lock_);
  if (regions_ == nullptr) return 0;
  const uword region = RegionStart(trampoline);
  if (!IsOursLocked(region)) return 0;
  const uword offset = trampoline - region;
  if (offset >= static_cast<uword>(TrampolinesPerRegion() * kTrampolineSize)) {
    return 0;  // Points into the shared body or the RW half, not a trampoline.
  }
  if ((offset % kTrampolineSize) != 0) return 0;
  return reinterpret_cast<uword*>(region + TargetsOffset())[offset /
                                                           kTrampolineSize];
}

void SimBridge::Free(Trampoline trampoline) {
  MutexLocker ml(lock_);
  const uword region = RegionStart(trampoline);
  if (!IsOursLocked(region)) return;
  const intptr_t index = (trampoline - region) / kTrampolineSize;
  reinterpret_cast<uword*>(region + TargetsOffset())[index] = 0;
  free_list_->Add(trampoline);
}

int64_t SimBridge::EnterSimulatorFromNative(int64_t arg0,
                                            int64_t arg1,
                                            int64_t arg2,
                                            int64_t arg3,
                                            uword trampoline) {
  const uword target = TargetFor(trampoline);
  if (target == 0) {
    FATAL("SimBridge: no target registered for trampoline %" Px "", trampoline);
  }
  Simulator* sim = Simulator::Current();
  ASSERT(sim != nullptr);

  // C4: record the crossing so a stack walk over the mixed stack can tell which
  // frames ran simulated. The boundary is the trampoline: frames at it are on
  // the native side, everything deeper is simulated, which is exactly the
  // polarity CPUToSimulator encodes.
  CPUToSimulator transition(trampoline);
  return sim->Call(static_cast<int64_t>(target), arg0, arg1, arg2, arg3);
}

}  // namespace dart

#endif  // defined(TARGET_ARCH_ARM64) && defined(SIMULATOR_AVAILABLE)
