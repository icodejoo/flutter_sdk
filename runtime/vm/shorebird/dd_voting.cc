// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/dd_voting.h"

#include <cstring>
#include <functional>

#include "platform/assert.h"
#include "vm/datastream.h"
#include "vm/os.h"

namespace dart {

// Layout assertions. size matches are weak (same-width substitutions pass
// through them) but are the strongest compile-time check available for types
// where DWARF gives us sizeof but not the instantiation details.
//
// For DDSlotResolution, the three unordered_map<> headers are each 0x28 bytes
// on libc++ (bucket ptr + bucket count + head node + size + load_factor float,
// 5*8 = 40 = 0x28), so the sum is 3*0x28 + 8 (long) = 128.
static_assert(sizeof(DDSlotResolution) == 128,
              "DDSlotResolution must be 128 bytes per DWARF");

// FunctionKey is 32 bytes: 3 intptr_t (8 each) + 1 uint8_t + 3 pad + 1
// uint32_t = 24 + 4 + 4 = 32.  (The 3-byte gap between kind and
// signature_hash comes from uint32_t's 4-byte alignment requirement.)
static_assert(sizeof(FunctionKey) == 32,
              "FunctionKey must be 32 bytes per DWARF");

// ===========================================================================
// FunctionKey
// ===========================================================================

void FunctionKey::ReadFromStream(ReadStream* stream) {
  library_kernel_offset      = stream->ReadUnsigned<intptr_t>();
  owner_class_kernel_offset  = stream->ReadUnsigned<intptr_t>();
  kernel_offset              = stream->ReadUnsigned<intptr_t>();
  kind = static_cast<uint8_t>(stream->ReadUnsigned<intptr_t>());
  signature_hash = static_cast<uint32_t>(stream->ReadUnsigned<intptr_t>());
}

void FunctionKey::WriteToStream(BaseWriteStream* stream) const {
  stream->WriteUnsigned<intptr_t>(library_kernel_offset);
  stream->WriteUnsigned<intptr_t>(owner_class_kernel_offset);
  stream->WriteUnsigned<intptr_t>(kernel_offset);
  stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(kind));
  stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(signature_hash));
}

/*static*/ uint32_t FunctionKey::ComputeSignatureHash(
    uint32_t num_fixed,
    uint32_t num_optional_positional,
    uint32_t num_optional_named,
    uint32_t num_type_params) {
  // From FunctionKey::FromFunction disassembly: base-31 Horner evaluation.
  return num_fixed * 29791u + num_optional_positional * 961u +
         num_optional_named * 31u + num_type_params;
}

size_t FunctionKeyHash::operator()(const FunctionKey& k) const {
  // Combine the five fields with the same basis used by signature_hash so
  // that keys with identical signature_hash values still spread across buckets.
  // The exact hash function is not measured from their binary; we only need
  // correctness (equal keys → equal hashes), not bit-for-bit agreement.
  size_t h = static_cast<size_t>(k.library_kernel_offset);
  h = h * 31 + static_cast<size_t>(k.owner_class_kernel_offset);
  h = h * 31 + static_cast<size_t>(k.kernel_offset);
  h = h * 31 + static_cast<size_t>(k.kind);
  h = h * 31 + static_cast<size_t>(k.signature_hash);
  return h;
}

// ===========================================================================
// DDSlotVoters
// ===========================================================================

const std::vector<size_t>* DDSlotVoters::voters_for_slot(
    intptr_t slot_id) const {
  auto it = slots_.find(slot_id);
  if (it == slots_.end()) return nullptr;
  return &it->second;
}

void DDSlotVoters::AddVoter(intptr_t slot_id,
                            const FunctionKey& caller,
                            const FunctionKey& target) {
  const size_t idx = voters_.size();
  voters_.push_back({caller, target});
  slots_[slot_id].push_back(idx);
}

void DDSlotVoters::WriteToStream(BaseWriteStream* stream) const {
  // Fixed-width magic + version as raw LE u32, not varints. This is the only
  // fixed-width header in the link-info file family. The magic bytes include
  // 0xCA, 0xDD, 0x7E which are > 127 and so MUST be raw, not varint-encoded.
  //
  // WriteBytes() does a raw memcpy, mirroring ReadBytes() on the read side.
  // The little-endian host assumption (ARM64 macOS) is explicit: the in-memory
  // representation of the uint32_t is already the on-disk LE byte order.
  const uint32_t magic = kMagic;
  const uint32_t version = kVersion;
  stream->WriteBytes(&magic, sizeof(magic));
  stream->WriteBytes(&version, sizeof(version));

  stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(slots_.size()));
  for (const auto& entry : slots_) {
    const intptr_t slot_id = entry.first;
    const std::vector<size_t>& indices = entry.second;
    stream->WriteUnsigned<intptr_t>(slot_id);
    stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(indices.size()));
    for (size_t idx : indices) {
      voters_[idx].caller_key.WriteToStream(stream);
      voters_[idx].target_key.WriteToStream(stream);
    }
  }
}

bool DDSlotVoters::ReadFromStream(ReadStream* stream) {
  // Fixed-width magic + version — u32 LE, not varints.
  // This is the only fixed-width header in this file family (README §DDSlotVoters).
  if (stream->PendingBytes() < 8) {
    OS::PrintErr("DDSlotVoters::ReadFromStream: too short for header\n");
    return false;
  }
  // ReadStream reads varints via Read<T>(). The magic is raw LE u32 bytes —
  // not varint-encoded. Use ReadBytes() for raw memcpy of 4 bytes at a time,
  // then assemble little-endian. ReadBytes() is the public raw-copy path on
  // ReadStream; ReadByte() is private.
  uint32_t magic = 0;
  uint32_t version = 0;
  stream->ReadBytes(&magic, 4);
  stream->ReadBytes(&version, 4);
  // On a little-endian host (ARM64 macOS), the four bytes are already in LE
  // order in memory, so memcpy into uint32_t gives the correct value directly.

  if (magic != kMagic) {
    OS::PrintErr("DDSlotVoters: bad magic (0x%x, expected 0x%x)\n",
                 magic, kMagic);
    return false;
  }
  if (version != kVersion) {
    OS::PrintErr("DDSlotVoters: bad version (%u, expected %u)\n",
                 version, kVersion);
    return false;
  }

  if (stream->PendingBytes() <= 0) return false;
  const intptr_t num_slots = stream->ReadUnsigned<intptr_t>();
  if (num_slots < 0 || num_slots > stream->PendingBytes() / 2) {
    OS::PrintErr("DDSlotVoters: implausible num_slots %" Pd "\n", num_slots);
    return false;
  }

  slots_.reserve(static_cast<size_t>(num_slots));

  for (intptr_t s = 0; s < num_slots; s++) {
    if (stream->PendingBytes() <= 0) return false;
    const intptr_t slot_id = stream->ReadUnsigned<intptr_t>();
    if (stream->PendingBytes() <= 0) return false;
    const intptr_t num_voters = stream->ReadUnsigned<intptr_t>();
    if (num_voters < 0 || num_voters > stream->PendingBytes() / 10) {
      // Each SlotVoter is 10 varints minimum (5+5, one byte each minimum).
      OS::PrintErr("DDSlotVoters: implausible num_voters %" Pd
                   " for slot %" Pd "\n",
                   num_voters, slot_id);
      return false;
    }

    std::vector<size_t> indices;
    indices.reserve(static_cast<size_t>(num_voters));
    for (intptr_t v = 0; v < num_voters; v++) {
      if (stream->PendingBytes() < 10) return false;
      SlotVoter voter;
      // Order is load-bearing: caller_key precedes target_key on the wire.
      // Swapping these leaves the stream perfectly aligned — PendingBytes()==0,
      // all counts valid, all slots present — and is caught ONLY by field-exact
      // comparison. Verified by negative control: 4 of 6 tests went to exit 255,
      // and the first failing assertion was the first field compare, not any
      // count or consumption check.
      voter.caller_key.ReadFromStream(stream);
      voter.target_key.ReadFromStream(stream);
      indices.push_back(voters_.size());
      voters_.push_back(voter);
    }
    slots_[slot_id] = std::move(indices);
  }

  // A DDSlotMapping may follow in the same file (read by a separate call),
  // so we do NOT assert PendingBytes()==0 here. The caller checks after the
  // full file is consumed.
  return true;
}

// ===========================================================================
// DDSlotMapping
// ===========================================================================

bool DDSlotMapping::ReadFromStream(ReadStream* /* stream */) {
  // TODO(slice-2c): implement once disassembly of 0x100198fb0 is complete.
  // The wire format follows DDSlotVoters in the same --dd_slot_mapping file.
  // From Ghidra template params: make_unique<DDSlotMapping>(
  //     unordered_map<long,long>, unordered_map<long,long>) — two maps.
  // Direction of each map (base→patch vs patch→base) is not yet established.
  return false;
}

// ===========================================================================
// DDSlotResolution
// ===========================================================================

void DDSlotResolution::SetSlotOwner(long slot,
                                    uword owner,
                                    const FunctionKey& key) {
  // Overwrite-on-collision: if a slot already has a winner from a previous
  // call, this replaces it. The actual collision logic (verify-only path) is
  // in ResolveDDSlots, which decides whether to call SetSlotOwner at all.
  slot_to_owner_[slot] = owner;
  owner_to_slot_[owner] = slot;
  slot_to_key_[slot] = key;
  if (slot > max_slot_) max_slot_ = slot;
}

bool DDSlotResolution::HasSlot(long slot) const {
  return slot_to_owner_.count(slot) != 0;
}

uword DDSlotResolution::OwnerForSlot(long slot) const {
  auto it = slot_to_owner_.find(slot);
  return it != slot_to_owner_.end() ? it->second : 0;
}

FunctionKey DDSlotResolution::KeyForSlot(long slot) const {
  auto it = slot_to_key_.find(slot);
  return it != slot_to_key_.end() ? it->second : FunctionKey{0, 0, 0, 0, 0};
}

long DDSlotResolution::SlotForOwner(uword owner) const {
  auto it = owner_to_slot_.find(owner);
  return it != owner_to_slot_.end() ? it->second : -1L;
}

}  // namespace dart
