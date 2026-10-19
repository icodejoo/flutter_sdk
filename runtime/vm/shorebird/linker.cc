// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/linker.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "platform/assert.h"
#include "platform/globals.h"
#include "platform/text_buffer.h"
#include "vm/datastream.h"
#include "vm/flags.h"
#include "vm/object.h"
#include "vm/object_store.h"
#include "vm/os.h"
#include "vm/shorebird/link_info.h"

namespace dart {

DECLARE_FLAG(charp, print_dd_resolution_to);
DECLARE_FLAG(bool, print_shorebird_info);

// Their binary allocates 0x88 = 136 bytes in shared() via malloc(1, 0x88).
// A size match is weak evidence (same-width substitutions pass), but it is
// still the strongest compile-time check available given the absence of DWARF.
static_assert(sizeof(ShorebirdLinker) == 0x88,
              "ShorebirdLinker layout does not match their measured 136 bytes; "
              "check field sizes and padding");

// Slots the IL pass rewrote a call site for. See the declaration in linker.h
// for why this is not a member.
static std::set<long> g_dd_rewritten_slots;

void ShorebirdLinker::NoteDDSlotRewritten(long slot) {
  if (slot < 0) return;
  g_dd_rewritten_slots.insert(slot);
}

bool ShorebirdLinker::DDSlotWasRewritten(long slot) {
  return g_dd_rewritten_slots.find(slot) != g_dd_rewritten_slots.end();
}

void ShorebirdLinker::ResetDDSlotRewrites() {
  g_dd_rewritten_slots.clear();
}

void ShorebirdLinker::ResetDDSlotsForTest(bool keep_resolution) {
  // Resets voter and mapping unique_ptrs back to null so that a subsequent
  // InitializeWithDDSlotVoters call does not hit the ASSERT.  The resolution_
  // pointer is also cleared by default; pass keep_resolution=true to preserve
  // it so the next ResolveDDSlots sees it as a previous resolution (the
  // mechanism needed to reach the verify-only and rescue paths in tests).
  //
  // Does NOT reset g_dd_rewritten_slots; that belongs to the IL pass lifecycle
  // and has its own ResetDDSlotRewrites().
  dd_slot_voters_.reset();
  dd_slot_mapping_.reset();
  if (!keep_resolution) {
    delete resolution_;
    resolution_ = nullptr;
  }
}

// The two element sizes their vector::size() divisions gave up, pinned here so
// that a change to ClassInfo shows up as a build failure rather than as a
// mapper that strides past their layout. 0x38 is the stride their stage 1 uses
// to reach the patch cid (0x10019a4f8) and 0x70 the one it uses to reach the
// next pair (0x10019a4f4).
static_assert(sizeof(ClassInfo) == 0x38,
              "ClassInfo is not the 56 bytes their stage 1 strides by");
static_assert(sizeof(LinkedValue<ClassInfo>) == 0x70,
              "LinkedValue<ClassInfo> is not the 112 bytes their class table "
              "link-results vector reports");
static_assert(sizeof(LinkedValue<uword>) == 0x10,
              "LinkedValue<uword> is not the 16 bytes their object pool "
              "link-results vector reports");

ShorebirdLinker::ShorebirdLinker()
    : gap0_{},
      base_object_pool_(nullptr),
      patch_object_pool_(nullptr),
      object_pool_mapping_(nullptr),
      dd_slot_mapping_(nullptr),
      dd_slot_voters_(nullptr),
      resolution_(nullptr),
      unordered_map_reserved_{},
      load_factor_(1.0f),
      pad_{},
      initialized_flag_(0),
      pad2_{} {}

ShorebirdLinker* ShorebirdLinker::shared() {
  // Function-local static: __cxa_guard_acquire/release pattern, matching their
  // disassembly of shared() at 0x100199878. The guard variable in their binary
  // lives at 0x1005214b8, the pointer at 0x1005214b0.
  //
  // Named shared_linker to match theirs: their symbol table spells it out as
  // "guard variable for dart::ShorebirdLinker::shared()::shared_linker".
  static ShorebirdLinker* shared_linker = new ShorebirdLinker();
  return shared_linker;
}

void ShorebirdLinker::InitializeWithClassTableLinkInfo(
    std::unique_ptr<ClassTableLinkInfo> base,
    std::unique_ptr<ClassTableLinkInfo> patch) {
  // ASSERT string from their binary: "base_class_table_ == nullptr &&
  // patch_class_table_ == nullptr"
  ASSERT(base_class_table_ == nullptr && patch_class_table_ == nullptr);
  base_class_table_ = std::move(base);
  patch_class_table_ = std::move(patch);
  // Set the flag byte (strb w8,[x0,#0x80] at 0x10019995c in their binary).
  initialized_flag_ = 1;

  // Theirs does the whole link here rather than deferring it -- the report is
  // printed from inside this function, before it returns.
  MappingCounts counts;
  LinkClassTables(&counts);
}

// The link-results producer, from the first half of
// InitializeWithClassTableLinkInfo.
//
//   0x100199a88  groupBy(base->classes(),  &ClassInfo::hash)
//   0x100199a94  groupBy(patch->classes(), &ClassInfo::hash)
//   0x10019aa70  groupBy reads the string at +0x20 -- class_hash_, not the name
//                at +0x08 -- and strides 0x38 = sizeof(ClassInfo)
//   0x100199acc  walk the patch map's nodes
//   0x100199ad4  cmp #0x38: skip unless the patch group holds exactly one
//   0x100199b40  look the same key up in the base map
//   0x100199dd4  cmp #1 after dividing by 56: skip unless the base group does too
//   0x100199de0  copy the base ClassInfo to +0x00 and the patch one to +0x38,
//                which is the LinkedValue<ClassInfo> layout the stages read
//
// A hash naming more than one class on either side is ambiguous and pairs
// nothing, which is what the two size checks are for.
std::vector<ShorebirdLinker::ClassLink>
ShorebirdLinker::ComputeClassTableLinkResults(const ClassTableLinkInfo& base,
                                              const ClassTableLinkInfo& patch) {
  const auto key = [](const ClassInfo& info) { return info.hash; };
  const auto base_groups = GroupBy<ClassInfo>(base.classes(), key);
  const auto patch_groups = GroupBy<ClassInfo>(patch.classes(), key);

  std::vector<ClassLink> link_results;
  for (const auto& entry : patch_groups) {
    if (entry.second.size() != 1) continue;
    const auto found = base_groups.find(entry.first);
    if (found == base_groups.end() || found->second.size() != 1) continue;
    // The whole records, not the two cids: their 0x70 stride says the pair is
    // two ClassInfos and stage 1 reaches the cids at +0x00 and +0x38.
    link_results.push_back(ClassLink{found->second[0], entry.second[0]});
  }
  return link_results;
}

std::vector<intptr_t> ShorebirdLinker::LinkClassTables(
    MappingCounts* counts) const {
  ASSERT(counts != nullptr);
  if (base_class_table_ == nullptr || patch_class_table_ == nullptr) {
    return std::vector<intptr_t>();
  }

  const std::vector<ClassLink> link_results =
      ComputeClassTableLinkResults(*base_class_table_, *patch_class_table_);
  std::vector<intptr_t> mapping = ComputeClassTableMapping(
      link_results, patch_class_table_->num_cids(), counts);

  if (FLAG_print_shorebird_info) {
    // Their four lines and their exact wording, printed in this order at
    // 0x10019a780..0x10019a7c0.
    OS::Print("Link Results %zu\n", static_cast<size_t>(counts->link_results));
    OS::Print("Mappings from Link Results %zu\n",
              static_cast<size_t>(counts->from_link_results));
    OS::Print("Mappings from Pair Constraints %zu\n",
              static_cast<size_t>(counts->from_pair_constraints));
    OS::Print("Mappings from Backfill %zu\n",
              static_cast<size_t>(counts->from_backfill));
  }
  return mapping;
}

// Shorebird's class table mapper, transcribed from
// InitializeWithClassTableLinkInfo. Read rather than invented -- every step
// below has an address, and the three-stage report that function ends with is
// what named the stages in the first place.
//
//   0x10019a464  mapping is operator new(n * 8) then memset(0xff), which is a
//                vector<intptr_t> filled with -1
//   0x10019a4ac  the pair-constraint and backfill counters are zeroed
//   0x10019a4f4  stage 1's loop, striding 0x70 = sizeof(LinkedValue<ClassInfo>)
//   0x10019a4f8  base cid at +0x00, patch cid at +0x38 = sizeof(ClassInfo)
//   0x10019a500  mapping[patch_cid] = base_cid
//   0x10019a4cc  the base cid's bit is set in a vector<bool>
//   0x10019a530  the stage 1 counter is stored
//   0x10019a588  stage 3's loop, over entries still holding -1
//   0x10019a594  the search resumes at cursor + 1, it does not restart at 0
//   0x10019a5e0  nothing free below the end, so it lands past it
//   0x10019a604  the backfill counter is stored
//
// NOTE the middle stage is structurally absent here. Its slot is zeroed at
// 0x10019a4ac and never written again -- no path in this function increments
// it. That is why their class table report reads "Mappings from Pair
// Constraints 0" while the object pool's reads 292: not an empty stage on this
// fixture, but a stage the class table mapper does not have. The object pool's
// mapper is a separate and larger function (0x10019bd8c, 8184 bytes).
std::vector<intptr_t> ShorebirdLinker::ComputeClassTableMapping(
    const std::vector<ClassLink>& link_results,
    intptr_t num_patch_cids,
    MappingCounts* counts) {
  ASSERT(counts != nullptr);
  ASSERT(num_patch_cids >= 0);

  // 0x10019a464: allocate, then fill with -1.
  std::vector<intptr_t> mapping(static_cast<size_t>(num_patch_cids), -1);
  // Which base cids are spoken for. Grown on demand exactly as theirs is --
  // they call vector<bool>::resize(cid + 1, false) from two separate sites
  // rather than sizing it up front.
  std::vector<bool> taken;

  counts->link_results = static_cast<intptr_t>(link_results.size());
  counts->from_pair_constraints = 0;

  // Stage 1. Every pair the linker proved becomes a mapping outright.
  for (const ClassLink& pair : link_results) {
    // Narrowed here rather than at production, which is where they narrow it:
    // 0x10019a4f8 reads these two out of the pair it is striding over.
    const intptr_t base_cid = pair.base.cid;
    const intptr_t patch_cid = pair.patch.cid;
    ASSERT(0 <= patch_cid && patch_cid < num_patch_cids);
    ASSERT(base_cid >= 0);
    mapping[static_cast<size_t>(patch_cid)] = base_cid;
    if (static_cast<intptr_t>(taken.size()) <= base_cid) {
      taken.resize(static_cast<size_t>(base_cid) + 1, false);
    }
    taken[static_cast<size_t>(base_cid)] = true;
    counts->from_link_results++;
  }

  // Stage 3. Whatever is still unmapped takes the lowest free cid.
  //
  // The cursor is theirs -- 0x10019a544 loads -1 and 0x10019a594 resumes the
  // search at cursor + 1 rather than restarting at 0 -- and it is reproduced
  // because it is what they wrote, NOT because it changes the answer. It does
  // not: nothing is ever un-taken, so the lowest free cid is always above the
  // last one handed out, and resuming and restarting agree on every input.
  // Checked rather than argued: brute force over 200000 random pair sets found
  // zero disagreements, and mutating this line to `cid = 0` leaves every test
  // green. So the cursor is an optimisation, linear instead of quadratic, and
  // no test here can distinguish it -- which is worth saying out loud, because
  // a comment claiming it matters would invite someone to trust a test that
  // cannot fail.
  intptr_t cursor = -1;
  for (size_t i = 0; i < mapping.size(); i++) {
    if (mapping[i] != -1) continue;

    intptr_t cid = cursor + 1;
    while (cid < static_cast<intptr_t>(taken.size()) &&
           taken[static_cast<size_t>(cid)]) {
      cid++;
    }
    // 0x10019a5e0: running off the end is not a failure, the space grows.
    mapping[i] = cid;
    if (cid >= static_cast<intptr_t>(taken.size())) {
      taken.resize(static_cast<size_t>(cid) + 1, false);
    }
    taken[static_cast<size_t>(cid)] = true;
    cursor = cid;
    counts->from_backfill++;
  }

  return mapping;
}

// Shorebird's object pool mapper, transcribed from
// InitializeWithObjectPoolLinkInfo. Same shape as the class table's, plus the
// middle stage that one does not have.
//
//   0x10019d728  stage 1 reads LinkedValue<uword>: base @+0x00, patch @+0x08,
//                stride 0x10
//   0x10019d72c  cmp #8 / ccmp #8 -- a pair is skipped unless BOTH sides are
//                at least 8. The pool's first eight slots are fixed.
//   0x10019d7c0  stage 2 walks ObjectPoolLinkInfo's own index list, as int32
//   0x10019d7cc  it loads mapping[i] AND mapping[i + 1] together
//   0x10019d7d0  both unmapped -> nothing to derive, skip
//   0x10019d7dc  both mapped   -> nothing to do, skip
//   0x10019d7f0  mapping[i] known    -> mapping[i + 1] = mapping[i] + 1
//   0x10019d80c  mapping[i+1] known  -> mapping[i]     = mapping[i + 1] - 1
//   0x10019d888  stage 3 over entries still holding -1
//   0x10019d894  ...but first, is this index part of a constrained pair?
//   0x10019d930  if so, find two ADJACENT free slots and take both, count 2
//   0x10019d8c0  otherwise the ordinary lowest-free search
//
// This is what the 385 trailing indices in their object pool link info are for,
// and the count settles it: 292 of them had exactly one side already mapped
// after stage 1, which is the number their report prints.
std::vector<intptr_t> ShorebirdLinker::ComputeObjectPoolMapping(
    const std::vector<PoolLink>& link_results,
    const std::vector<int32_t>& pair_constraints,
    intptr_t num_pool_entries,
    MappingCounts* counts) {
  ASSERT(counts != nullptr);
  ASSERT(num_pool_entries >= 0);

  std::vector<intptr_t> mapping(static_cast<size_t>(num_pool_entries), -1);
  std::vector<bool> taken;

  // Claims `index`, growing the bitmap on demand as both of their sites do.
  auto claim = [&taken](intptr_t index) {
    if (index >= static_cast<intptr_t>(taken.size())) {
      taken.resize(static_cast<size_t>(index) + 1, false);
    }
    taken[static_cast<size_t>(index)] = true;
  };
  auto is_taken = [&taken](intptr_t index) {
    return index < static_cast<intptr_t>(taken.size()) &&
           taken[static_cast<size_t>(index)];
  };

  counts->link_results = static_cast<intptr_t>(link_results.size());

  // Stage 1.
  for (const PoolLink& pair : link_results) {
    // Signed locals because everything downstream -- the mapping's -1, the
    // taken bitmap's bounds check -- is signed. The pair itself is uword to
    // match the instantiation their symbol table names.
    const intptr_t base_index = static_cast<intptr_t>(pair.base);
    const intptr_t patch_index = static_cast<intptr_t>(pair.patch);
    if (base_index < kFirstMappablePoolIndex ||
        patch_index < kFirstMappablePoolIndex) {
      continue;
    }
    if (patch_index >= num_pool_entries) continue;
    mapping[static_cast<size_t>(patch_index)] = base_index;
    claim(base_index);
    counts->from_link_results++;
  }

  // Stage 2. Each constraint says slots i and i + 1 stay adjacent, so one
  // known side fixes the other. Nothing is derivable when both are unknown,
  // and nothing is needed when both are known.
  for (int32_t raw : pair_constraints) {
    const intptr_t i = static_cast<intptr_t>(raw);
    if (i < 0 || i + 1 >= num_pool_entries) continue;

    const intptr_t a = mapping[static_cast<size_t>(i)];
    const intptr_t b = mapping[static_cast<size_t>(i) + 1];
    if ((a == -1) == (b == -1)) continue;

    if (a == -1) {
      mapping[static_cast<size_t>(i)] = b - 1;
      claim(b - 1);
    } else {
      mapping[static_cast<size_t>(i) + 1] = a + 1;
      claim(a + 1);
    }
    counts->from_pair_constraints++;
  }

  // Which indices participate in a constraint, so stage 3 can tell whether an
  // unmapped slot needs a neighbour reserved alongside it. Theirs rescans the
  // list linearly per entry (0x10019d8a4); this is the same predicate.
  std::vector<bool> constrained(static_cast<size_t>(num_pool_entries), false);
  for (int32_t raw : pair_constraints) {
    const intptr_t i = static_cast<intptr_t>(raw);
    if (i < 0 || i + 1 >= num_pool_entries) continue;
    constrained[static_cast<size_t>(i)] = true;
    constrained[static_cast<size_t>(i) + 1] = true;
  }

  // Stage 3.
  intptr_t cursor = -1;
  for (size_t i = 0; i < mapping.size(); i++) {
    if (mapping[i] != -1) continue;

    if (constrained[i] && i + 1 < mapping.size() && mapping[i + 1] == -1) {
      // Both halves are still unmapped, so they have to land adjacent. Search
      // for the first index at or after the cursor whose successor is free too.
      intptr_t first = cursor + 1;
      while (is_taken(first) || is_taken(first + 1)) first++;
      mapping[i] = first;
      claim(first);
      mapping[i + 1] = first + 1;
      claim(first + 1);
      cursor = first + 1;
      // Their counter advances by two here (w21 = 2 at 0x10019da68) and the
      // loop index skips the slot just filled.
      counts->from_backfill += 2;
      i++;
      continue;
    }

    intptr_t index = cursor + 1;
    while (is_taken(index)) index++;
    mapping[i] = index;
    claim(index);
    cursor = index;
    counts->from_backfill++;
  }

  return mapping;
}

void ShorebirdLinker::InitializeWithObjectPoolLinkInfo(
    std::unique_ptr<ObjectPoolLinkInfo> base,
    std::unique_ptr<ObjectPoolLinkInfo> patch) {
  // Their assertion string, matching the class table's shape:
  // "base_object_pool_ == nullptr && patch_object_pool_ == nullptr"
  ASSERT(base_object_pool_ == nullptr && patch_object_pool_ == nullptr);
  base_object_pool_ = std::move(base);
  patch_object_pool_ = std::move(patch);

  MappingCounts counts;
  object_pool_mapping_ =
      std::make_unique<std::vector<intptr_t>>(LinkObjectPools(&counts));
}

void ObjectPoolMappingsAggregator::AddVote(uintptr_t patch_index,
                                           uintptr_t base_index,
                                           double weight) {
  votes_[patch_index][base_index] += weight;
}

intptr_t ObjectPoolMappingsAggregator::GetBestMapping(uintptr_t patch_index) {
  // operator[], not find. Their 0x10019ccc8 allocates a 64-byte node and
  // 0x10019ccec sets the inner map's max_load_factor, so a key that never
  // received a vote is default-inserted rather than missed.
  // A COPY, by value, and that is load-bearing rather than tidy. Their
  // 0x10019ce88..0x10019d1fc copies the inner map and range-constructs the
  // vector from the copy, not from the original. libc++ rebuilds a copied
  // unordered_map by reserving the source's bucket count and re-inserting every
  // node, and its "empty bucket means push to the front of the list" rule then
  // gives the copy a DIFFERENT iteration order from the original.
  //
  // ⚠️ The copy is here because their disassembly has one, NOT because it
  // fixed anything. A fixture with six ties where neither candidate is the
  // identity was run through both binaries: theirs reports 14 / 8 / 0 / 120
  // and ours 14 / 13 / 0 / 115, meaning they take the >= 8 candidate once and
  // we take it all six times. Making this a copy instead of a reference left
  // our numbers exactly where they were.
  //
  // Probed rather than reasoned about: our order for those keys is (91, 1),
  // (93, 2), (95, 3) ... -- the later insertion first, every time, which is
  // libc++'s "empty bucket means push to the front" showing through. Theirs
  // varies with the key, so their order is following a bucket layout ours does
  // not reproduce. That is the same class of difference as heap traversal order
  // and the field table's intra-id order: it needs the two containers to have
  // identical bucket-count histories, which needs the two VMs to be identical.
  // Recorded as a measured divergence, not chased.
  //
  // Nothing here may call reserve() on the copy, for the same reason the dd
  // identity dump may not: the bucket-width history is the order.
  const std::unordered_map<uintptr_t, double> candidates = votes_[patch_index];

  std::vector<std::pair<uintptr_t, double>> sorted(candidates.begin(),
                                                   candidates.end());

  // 0x10019f208-0x10019f238. The `a == b` short-circuit is theirs, not a
  // compiler artefact -- it is what makes the relation irreflexive.
  std::sort(sorted.begin(), sorted.end(),
            [patch_index](const std::pair<uintptr_t, double>& a,
                          const std::pair<uintptr_t, double>& b) {
              if (a == b) return false;
              if (a.second != b.second) return a.second > b.second;
              return a.first == patch_index;
            });

  for (const auto& candidate : sorted) {
    if (std::find(used_.begin(), used_.end(), candidate.first) != used_.end()) {
      continue;
    }
    used_.push_back(candidate.first);
    return static_cast<intptr_t>(candidate.first);
  }
  return kNoMapping;
}

std::vector<ShorebirdLinker::PoolLink>
ShorebirdLinker::ComputeObjectPoolLinkResults(const ObjectPoolLinkInfo& base,
                                              const ObjectPoolLinkInfo& patch) {
  const auto subgraph_key = [](const CodeInfo& info) {
    return info.op_subgraph_hash_;
  };
  const auto self_key = [](const CodeInfo& info) { return info.self_hash_; };

  // Three of their four groupBy maps. The fourth, groupBy(patch, self_hash_)
  // at 0x10019bf1c, is built and never read in their binary; it is not built
  // here, because carrying dead work for fidelity's sake buys nothing and
  // invites a reader to hunt for the call site that does not exist.
  const auto base_subgraph_groups =
      GroupBy<CodeInfo>(base.codes(), subgraph_key);
  const auto base_self_groups = GroupBy<CodeInfo>(base.codes(), self_key);
  const auto patch_subgraph_groups =
      GroupBy<CodeInfo>(patch.codes(), subgraph_key);

  ObjectPoolMappingsAggregator aggregator;

  // Ascending, and distinct: GetBestMapping runs once per patch index in this
  // order (their std::set<uword> at 0x10019c6d8, drained at 0x10019cc30).
  // The ordering is what makes the greedy deterministic, so this must not
  // become an unordered_set.
  std::set<uintptr_t> patch_keys;

  for (const auto& entry : patch_subgraph_groups) {
    const std::vector<CodeInfo>& patch_group = entry.second;

    // operator[] semantics: a subgraph hash the base does not have yields an
    // empty buffer, not a miss. That empty buffer is precisely what arms the
    // self_hash_ fallback below.
    std::vector<CodeInfo> base_buffer;
    const auto found = base_subgraph_groups.find(entry.first);
    if (found != base_subgraph_groups.end()) {
      base_buffer = found->second;
    }

    // Sticky for the rest of the group, and that is not a guess: the only
    // write of 0 is at 0x10019c4d4, which sits above the inner loop, and the
    // inner-loop back edge 0x10019c4f8 -> 0x10019c50c bypasses it. Once the
    // fallback fires for one CodeInfo, every later CodeInfo in the same
    // subgraph group also reads self_pp_indices_, even though the buffer is no
    // longer empty.
    bool use_self_pp = false;

    for (const CodeInfo& patch_code : patch_group) {
      if (base_buffer.empty()) {
        const auto fallback = base_self_groups.find(patch_code.self_hash_);
        if (fallback != base_self_groups.end()) {
          base_buffer.insert(base_buffer.end(), fallback->second.begin(),
                             fallback->second.end());
        }
        use_self_pp = true;
      }

      const std::vector<uintptr_t>& patch_indices =
          use_self_pp ? patch_code.self_pp_indices_
                      : patch_code.subgraph_pp_indices_;
      for (uintptr_t index : patch_indices) {
        patch_keys.insert(index);
      }

      // Recomputed per patch CodeInfo, because the fallback above can grow the
      // base buffer mid-group. Both addends are CodeInfo record counts: their
      // 0x10019c840 divides by 0x60 and 0x10019c84c reloads a slot written by
      // another /0x60 division. The index-vector count six instructions away
      // lands in a different register and never reaches the fdiv.
      const double weight =
          1.0 / static_cast<double>(base_buffer.size() + patch_group.size());

      for (const CodeInfo& base_code : base_buffer) {
        const std::vector<uintptr_t>& base_indices =
            use_self_pp ? base_code.self_pp_indices_
                        : base_code.subgraph_pp_indices_;
        const size_t n = base_indices.size() < patch_indices.size()
                             ? base_indices.size()
                             : patch_indices.size();
        for (size_t i = 0; i < n; i++) {
          aggregator.AddVote(patch_indices[i], base_indices[i], weight);
        }
      }
    }
  }

  std::vector<PoolLink> link_results;
  for (uintptr_t patch_index : patch_keys) {
    const intptr_t base_index = aggregator.GetBestMapping(patch_index);
    if (base_index == ObjectPoolMappingsAggregator::kNoMapping) continue;
    link_results.push_back(
        PoolLink{static_cast<uword>(base_index), patch_index});
  }
  return link_results;
}

std::vector<intptr_t> ShorebirdLinker::LinkObjectPools(
    MappingCounts* counts) const {
  ASSERT(counts != nullptr);
  if (base_object_pool_ == nullptr || patch_object_pool_ == nullptr) {
    return std::vector<intptr_t>();
  }

  const std::vector<PoolLink> link_results =
      ComputeObjectPoolLinkResults(*base_object_pool_, *patch_object_pool_);
  std::vector<intptr_t> mapping = ComputeObjectPoolMapping(
      link_results, patch_object_pool_->pair_constraints(),
      patch_object_pool_->num_pool_entries(), counts);

  if (FLAG_print_shorebird_info) {
    OS::Print("Link Results %zu\n", static_cast<size_t>(counts->link_results));
    OS::Print("Mappings from Link Results %zu\n",
              static_cast<size_t>(counts->from_link_results));
    OS::Print("Mappings from Pair Constraints %zu\n",
              static_cast<size_t>(counts->from_pair_constraints));
    OS::Print("Mappings from Backfill %zu\n",
              static_cast<size_t>(counts->from_backfill));
  }
  return mapping;
}

void ShorebirdLinker::InitializeWithFieldTableLinkInfo(
    std::unique_ptr<FieldTableLinkInfo> base) {
  // ASSERT string from their binary: "base_field_table_ == nullptr"
  ASSERT(base_field_table_ == nullptr);
  base_field_table_ = std::move(base);
}

void ShorebirdLinker::InitializeWithDispatchTableLinkInfo(
    std::unique_ptr<DispatchTableLinkInfo> base) {
  // ASSERT string from their binary: "base_dispatch_table_ == nullptr"
  ASSERT(base_dispatch_table_ == nullptr);
  base_dispatch_table_ = std::move(base);
}

void ShorebirdLinker::InitializeWithDDSlotVoters(
    std::unique_ptr<DDSlotVoters> voters) {
  // ASSERT string from their binary: "dd_slot_voters_ == nullptr"
  // Confirmed by the ldr x8,[x0,#0x48] null check in
  // InitializeWithDDSlotVoters at 0x1001a04d8.
  ASSERT(dd_slot_voters_ == nullptr);
  dd_slot_voters_ = std::move(voters);
}

void ShorebirdLinker::InitializeWithDDSlotMapping(
    std::unique_ptr<DDSlotMapping> mapping) {
  // ASSERT string from their binary: "dd_slot_mapping_ == nullptr"
  // Confirmed by the ldr x9,[x0,#0x40] null check in
  // InitializeWithDDSlotMapping at 0x1001a0418.
  ASSERT(dd_slot_mapping_ == nullptr);
  dd_slot_mapping_ = std::move(mapping);
}

namespace {

// Slack allocated past the logical end of every file buffer, filled with
// varint TERMINATOR bytes.
//
// ReadStream's bounds checks are ASSERTs and compile out in Release and
// Product, so a truncated varint at the end of a malformed file would otherwise
// read until it happened to find a terminator -- unbounded, and measured at
// 4831 bytes past the end on a 4-byte corrupt file before this was fixed.
//
// The decoder (ReadStream::Read, datastream.h) continues while the byte is
// <= kMaxUnsignedDataPerByte (127) and stops on any byte >= 128, identically for
// the signed and unsigned forms. So the fill byte MUST be >= 128. Zero-filling
// is precisely wrong: 0x00 is a continuation byte and would invite the very
// overrun this guards against. With 0xFF here, a varint starting at the last
// logical byte terminates at most one byte into the slack, so any overread stays
// inside our own allocation and PendingBytes() bottoms out at -1.
constexpr uint8_t kVarintTerminator = 0xFF;
constexpr intptr_t kReadSlack = 16;

// The fewest bytes a single entry can occupy in any of the three formats: three
// varints at one byte each. Used to reject a count that the remaining bytes
// could not possibly hold, before it reaches reserve().
constexpr intptr_t kMinBytesPerEntry = 3;

// A (lo, hi) range pair is two varints, so at least two bytes.
constexpr intptr_t kMinBytesPerRange = 2;

// Reads a file entirely into a heap-allocated, zero-padded buffer. Returns true
// and sets *buf/*size (the LOGICAL size, excluding slack) on success, false on
// any error. Caller must free(*buf).
//
// An empty file is an error rather than a zero-length buffer: every one of these
// formats begins with a count, so zero bytes cannot be a valid encoding.
bool ReadFileIntoBuffer(const char* path, uint8_t** buf, intptr_t* size) {
  FILE* f = fopen(path, "rb");
  if (f == nullptr) {
    OS::PrintErr("ShorebirdLinker: cannot open %s\n", path);
    return false;
  }
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return false;
  }
  const long len = ftell(f);  // NOLINT(runtime/int)
  if (len <= 0) {
    if (len == 0) {
      OS::PrintErr("ShorebirdLinker: %s is empty\n", path);
    }
    fclose(f);
    return false;
  }
  rewind(f);
  uint8_t* data = reinterpret_cast<uint8_t*>(malloc(len + kReadSlack));
  if (data == nullptr) {
    fclose(f);
    return false;
  }
  if (fread(data, 1, static_cast<size_t>(len), f) != static_cast<size_t>(len)) {
    free(data);
    fclose(f);
    return false;
  }
  fclose(f);
  memset(data + len, kVarintTerminator, kReadSlack);
  *buf = data;
  *size = static_cast<intptr_t>(len);
  return true;
}

// True only if a complete varint of at most `max_bytes` lies inside the
// logical buffer: some byte in [current, end) terminates it (> 127, the stop
// condition of ReadStream::Read for both signed and unsigned forms) within
// `max_bytes`. The slack above keeps an overread inside the allocation in
// Release, but ReadStream::ReadByte ASSERTs current_ < end_ in Debug, so a
// truncated varint must be rejected before the read rather than read into the
// slack.
bool VarintFits(ReadStream* stream, intptr_t max_bytes) {
  const uint8_t* p = stream->AddressOfCurrentPosition();
  const intptr_t n = std::min(stream->PendingBytes(), max_bytes);
  for (intptr_t i = 0; i < n; i++) {
    if (p[i] > kMaxUnsignedDataPerByte) return true;
  }
  return false;
}

// Reads one unsigned varint, refusing any read that would run past the end of
// the buffer.
bool TryReadUnsigned(ReadStream* stream, intptr_t* out) {
  if (!VarintFits(stream, 10)) return false;
  *out = stream->ReadUnsigned<intptr_t>();
  return true;
}

// True only if `count` entries of at least `min_bytes_each` could fit in what
// remains. This is the guard that stops a corrupt count from driving an
// unbounded reserve() or a very long read loop.
bool PlausibleCount(ReadStream* stream, intptr_t count, intptr_t min_bytes_each) {
  if (count < 0) return false;
  return count <= stream->PendingBytes() / min_bytes_each;
}

// str := len:u, char:s * len
// Mirrors WriteString() in link_info.cc, which length-prefixes and then writes
// each character with Write<int32_t> -- the signed varint form, so this must
// read back with Read<int32_t> (kEndByteMarker), not ReadUnsigned. Each
// character occupies at least one byte, so a length exceeding the bytes
// remaining is corrupt.
bool TryReadString(ReadStream* stream, std::string* out) {
  intptr_t len = 0;
  if (!TryReadUnsigned(stream, &len)) return false;
  if (len < 0 || len > stream->PendingBytes()) return false;
  out->clear();
  out->reserve(static_cast<size_t>(len));
  for (intptr_t i = 0; i < len; i++) {
    if (!VarintFits(stream, 5)) return false;
    out->push_back(static_cast<char>(stream->Read<int32_t>()));
  }
  return true;
}

}  // namespace

std::unique_ptr<ClassTableLinkInfo> ReadClassTableLinkInfo(ReadStream* stream,
                                                           bool* ok) {
  if (ok != nullptr) *ok = true;
  auto fail = [&]() -> std::unique_ptr<ClassTableLinkInfo> {
    if (ok != nullptr) *ok = false;
    return std::make_unique<ClassTableLinkInfo>(std::vector<ClassInfo>{},
                                                /*num_cids=*/0);
  };

  // count:u, { id:u, name:str, hash:str } * count, num_cids:u
  //
  // Count-driven: read the count, loop exactly that many times, and only then
  // read the trailer. Looping until the buffer is exhausted would swallow
  // num_cids as a phantom entry while still looking like a clean parse.
  intptr_t count = 0;
  if (!TryReadUnsigned(stream, &count)) return fail();
  if (!PlausibleCount(stream, count, kMinBytesPerEntry)) return fail();

  std::vector<ClassInfo> classes;
  classes.reserve(static_cast<size_t>(count));
  for (intptr_t i = 0; i < count; i++) {
    ClassInfo info;
    if (!TryReadUnsigned(stream, &info.cid)) return fail();
    if (!TryReadString(stream, &info.name)) return fail();
    if (!TryReadString(stream, &info.hash)) return fail();
    classes.push_back(std::move(info));
  }
  // Trailing scalar -- after the loop, not inside it.
  intptr_t num_cids = 0;
  if (!TryReadUnsigned(stream, &num_cids)) return fail();

  return std::make_unique<ClassTableLinkInfo>(std::move(classes), num_cids);
}

std::unique_ptr<ClassTableLinkInfo> ReadClassTableLinkInfo(const char* path,
                                                           bool* ok) {
  uint8_t* buf = nullptr;
  intptr_t size = 0;
  if (path == nullptr || !ReadFileIntoBuffer(path, &buf, &size)) {
    if (ok != nullptr) *ok = false;
    return std::make_unique<ClassTableLinkInfo>(std::vector<ClassInfo>{},
                                                /*num_cids=*/0);
  }
  // Frees buf however we leave this function.
  std::unique_ptr<uint8_t, decltype(&free)> guard(buf, free);

  ReadStream stream(buf, size);
  return ReadClassTableLinkInfo(&stream, ok);
}

std::unique_ptr<ObjectPoolLinkInfo> ReadObjectPoolLinkInfo(const char* path,
                                                           bool* ok) {
  uint8_t* buf = nullptr;
  intptr_t size = 0;
  if (path == nullptr || !ReadFileIntoBuffer(path, &buf, &size)) {
    if (ok != nullptr) *ok = false;
    return std::make_unique<ObjectPoolLinkInfo>(
        std::vector<CodeInfo>{}, std::vector<int32_t>{}, 0);
  }
  std::unique_ptr<uint8_t, decltype(&free)> guard(buf, free);

  ReadStream stream(buf, size);
  std::unique_ptr<ObjectPoolLinkInfo> parsed =
      ObjectPoolLinkInfo::ReadFromStream(&stream);
  if (parsed == nullptr) {
    if (ok != nullptr) *ok = false;
    return std::make_unique<ObjectPoolLinkInfo>(
        std::vector<CodeInfo>{}, std::vector<int32_t>{}, 0);
  }
  if (ok != nullptr) *ok = true;
  return parsed;
}

std::unique_ptr<FieldTableLinkInfo> ReadFieldTableLinkInfo(ReadStream* stream,
                                                           bool* ok) {
  if (ok != nullptr) *ok = true;
  auto fail = [&]() -> std::unique_ptr<FieldTableLinkInfo> {
    if (ok != nullptr) *ok = false;
    return std::make_unique<FieldTableLinkInfo>(std::vector<FieldInfo>{},
                                                /*max_field_id=*/0);
  };

  // count:u, { id:u, name:str, hash:str } * count, max_field_id:u
  intptr_t count = 0;
  if (!TryReadUnsigned(stream, &count)) return fail();
  if (!PlausibleCount(stream, count, kMinBytesPerEntry)) return fail();

  std::vector<FieldInfo> fields;
  fields.reserve(static_cast<size_t>(count));
  for (intptr_t i = 0; i < count; i++) {
    FieldInfo info;
    if (!TryReadUnsigned(stream, &info.id)) return fail();
    if (!TryReadString(stream, &info.name)) return fail();
    if (!TryReadString(stream, &info.hash)) return fail();
    fields.push_back(std::move(info));
  }
  // Trailing scalar.
  intptr_t max_field_id = 0;
  if (!TryReadUnsigned(stream, &max_field_id)) return fail();

  return std::make_unique<FieldTableLinkInfo>(std::move(fields), max_field_id);
}

std::unique_ptr<FieldTableLinkInfo> ReadFieldTableLinkInfo(const char* path,
                                                           bool* ok) {
  uint8_t* buf = nullptr;
  intptr_t size = 0;
  if (path == nullptr || !ReadFileIntoBuffer(path, &buf, &size)) {
    if (ok != nullptr) *ok = false;
    return std::make_unique<FieldTableLinkInfo>(std::vector<FieldInfo>{},
                                                /*max_field_id=*/0);
  }
  std::unique_ptr<uint8_t, decltype(&free)> guard(buf, free);

  ReadStream stream(buf, size);
  return ReadFieldTableLinkInfo(&stream, ok);
}

std::unique_ptr<DispatchTableLinkInfo> ReadDispatchTableLinkInfo(
    ReadStream* stream,
    bool* ok) {
  if (ok != nullptr) *ok = true;
  auto fail = [&]() -> std::unique_ptr<DispatchTableLinkInfo> {
    if (ok != nullptr) *ok = false;
    return std::make_unique<DispatchTableLinkInfo>(
        std::vector<SelectorRowInfo>{});
  };

  // count:u, { offset:u, hash:str, nranges:u, (lo:u, hi:u)*nranges } * count
  // No trailing scalar; the end of the entry loop is the end of the data.
  intptr_t count = 0;
  if (!TryReadUnsigned(stream, &count)) return fail();
  if (!PlausibleCount(stream, count, kMinBytesPerEntry)) return fail();

  std::vector<SelectorRowInfo> selectors;
  selectors.reserve(static_cast<size_t>(count));
  for (intptr_t i = 0; i < count; i++) {
    SelectorRowInfo row;
    if (!TryReadUnsigned(stream, &row.offset)) return fail();
    if (!TryReadString(stream, &row.hash)) return fail();
    intptr_t nranges = 0;
    if (!TryReadUnsigned(stream, &nranges)) return fail();
    if (!PlausibleCount(stream, nranges, kMinBytesPerRange)) return fail();
    row.ranges.reserve(static_cast<size_t>(nranges));
    for (intptr_t j = 0; j < nranges; j++) {
      intptr_t lo = 0;
      intptr_t hi = 0;
      if (!TryReadUnsigned(stream, &lo)) return fail();
      if (!TryReadUnsigned(stream, &hi)) return fail();
      row.ranges.push_back({lo, hi});
    }
    selectors.push_back(std::move(row));
  }

  return std::make_unique<DispatchTableLinkInfo>(std::move(selectors));
}

std::unique_ptr<DispatchTableLinkInfo> ReadDispatchTableLinkInfo(
    const char* path,
    bool* ok) {
  uint8_t* buf = nullptr;
  intptr_t size = 0;
  if (path == nullptr || !ReadFileIntoBuffer(path, &buf, &size)) {
    if (ok != nullptr) *ok = false;
    return std::make_unique<DispatchTableLinkInfo>(
        std::vector<SelectorRowInfo>{});
  }
  std::unique_ptr<uint8_t, decltype(&free)> guard(buf, free);

  ReadStream stream(buf, size);
  return ReadDispatchTableLinkInfo(&stream, ok);
}

// --- DD slot resolution ------------------------------------------------------
//
// Called twice from Precompiler::DoCompileAll(). The first call resolves; the
// second recomputes but keeps the first call's decisions, which is what makes
// slot ownership stable across the two passes.
//
// This does NOT depend on the DD IL subsystem: the slots come from the
// DDSlotVoters file, not from IndirectStaticCallInstr or a DD table, so the
// algorithm is drivable and checkable today. Recorded explicitly because this
// was previously written off as blocked on nothing more than the "DD" in its
// name -- the same mistake that was made about dd_function_identity.

namespace {

using KeyMap = std::unordered_map<FunctionKey,
                                  std::vector<uword>,
                                  FunctionKeyHash,
                                  FunctionKeyEqual>;

// Walks libraries -> classes -> functions, plus one synthetic ForAllocStub key
// per class that still has an allocation stub. The owner recorded for a
// function is a raw FunctionPtr; for an allocation stub it is a raw CodePtr.
// That asymmetry is theirs (from the disassembly) -- do not unify it.
void BuildKeyMap(Thread* thread, Zone* zone, KeyMap* out) {
  const GrowableObjectArray& libraries = GrowableObjectArray::Handle(
      zone, thread->isolate_group()->object_store()->libraries());

  Library& library = Library::Handle(zone);
  Class& cls = Class::Handle(zone);
  Array& functions = Array::Handle(zone);
  Function& function = Function::Handle(zone);
#if !defined(DART_PRECOMPILED_RUNTIME)
  Code& code = Code::Handle(zone);
#endif

  for (intptr_t i = 0; i < libraries.Length(); i++) {
    library ^= libraries.At(i);
    ClassDictionaryIterator it(library,
                               ClassDictionaryIterator::kIteratePrivate);
    while (it.HasNext()) {
      cls = it.GetNextClass();
      if (cls.IsNull()) continue;

      functions = cls.current_functions();
      if (!functions.IsNull()) {
        for (intptr_t j = 0; j < functions.Length(); j++) {
          function ^= functions.At(j);
          if (function.IsNull()) continue;
          (*out)[FunctionKey::FromFunction(function)].push_back(
              static_cast<uword>(function.ptr()));
        }
      }

#if !defined(DART_PRECOMPILED_RUNTIME)
      // Class::allocation_stub() only exists while compiling: the AOT runtime
      // has no per-class allocation stubs to hand out. This file is in the
      // runtime's source list as well as gen_snapshot's, so without the guard
      // the AOT runtime does not build at all -- which is how this was found,
      // the first time anything tried to link dartaotruntime here.
      //
      // Guarding rather than stubbing is safe because BuildKeyMap is reached
      // only from ResolveDDSlots, and that runs inside Precompiler::DoCompile-
      // All. In an AOT runtime build the whole function is unreachable.
      code = cls.allocation_stub();
      if (!code.IsNull()) {
        (*out)[FunctionKey::ForAllocStub(cls)].push_back(
            static_cast<uword>(code.ptr()));
      }
#endif  // !defined(DART_PRECOMPILED_RUNTIME)
    }
  }
}

// Why votes were discarded. Their report breaks the drop count down by these,
// so each has to be tracked separately rather than lumped into one counter.
struct Tally {
  intptr_t tgt_miss = 0;
  intptr_t tgt_ambig = 0;
  intptr_t caller_miss = 0;
  intptr_t caller_ambig = 0;
};

// A vote counts only when BOTH keys resolve to exactly one owner. Returns the
// target's owner on success and 0 otherwise, recording why on failure.
uword ScoreVoter(const KeyMap& key_map, const SlotVoter& voter, Tally* tally) {
  // A voter with two missing keys is reported as tgt_miss by the reference.
  // Check target first so each rejected voter lands in the same category.
  const auto target = key_map.find(voter.target_key);
  if (target == key_map.end()) {
    tally->tgt_miss++;
    return 0;
  }
  if (target->second.size() != 1) {
    tally->tgt_ambig++;
    return 0;
  }
  const auto caller = key_map.find(voter.caller_key);
  if (caller == key_map.end()) {
    tally->caller_miss++;
    return 0;
  }
  if (caller->second.size() != 1) {
    tally->caller_ambig++;
    return 0;
  }
  // The winner is the TARGET, not the caller. Established from the oracle: the
  // synthesised voters pair (caller=real[2i], target=real[2i+1]) and slot i
  // resolves to real[2i+1] in their own dd_resolution.tsv.
  return target->second[0];
}

}  // namespace

void ShorebirdLinker::ResolveDDSlots(Thread* thread, Zone* zone) {
  if (dd_slot_voters_ == nullptr) return;

  KeyMap key_map;
  BuildKeyMap(thread, zone, &key_map);

  DDSlotResolution* previous = resolution_;
  auto* fresh = new DDSlotResolution();

  intptr_t resolved = 0, preserved = 0, would_have_flipped = 0;
  intptr_t carried = 0, refreshed = 0, dropped_stale = 0;
  intptr_t dropped = 0, empty_tally = 0;
  Tally tally;

  for (const intptr_t slot : dd_slot_voters_->sorted_slot_ids()) {
    const std::vector<size_t>* indices =
        dd_slot_voters_->voters_for_slot(slot);
    if (indices == nullptr) continue;

    // Count every voter before choosing the winner. A tied slot follows the
    // hash table's iteration order, as observed with multi-voter inputs.
    // Choosing while votes arrive would instead favor the first voter that
    // reaches the final count.
    std::unordered_map<uword, std::pair<intptr_t, const SlotVoter*>> votes;
    uword winner = 0;
    intptr_t best = 0;
    const SlotVoter* winning_voter = nullptr;
    for (const size_t index : *indices) {
      const SlotVoter& voter = dd_slot_voters_->voters()[index];
      const uword owner = ScoreVoter(key_map, voter, &tally);
      if (owner == 0) continue;
      auto& entry = votes[owner];
      if (entry.first == 0) entry.second = &voter;
      entry.first++;
    }
    for (const auto& entry : votes) {
      if (entry.second.first > best) {
        best = entry.second.first;
        winner = entry.first;
        winning_voter = entry.second.second;
      }
    }

    const bool had_previous = previous != nullptr && previous->HasSlot(slot);

    if (winner != 0) {
      if (had_previous) {
        // Verify-only path: recompute, but the earlier decision stands. This is
        // the mechanism that keeps slot ownership stable across the two
        // DoCompileAll calls.
        const uword old_owner = previous->OwnerForSlot(slot);
        preserved++;
        carried++;
        if (old_owner != winner) {
          would_have_flipped++;
          OS::PrintErr("DD slot %" Pd
                       " WOULD HAVE FLIPPED to a different owner "
                       "(preserved by fix)\n",
                       slot);
        }
        fresh->SetSlotOwner(slot, old_owner, previous->KeyForSlot(slot));
      } else {
        resolved++;
        fresh->SetSlotOwner(slot, winner, winning_voter->target_key);
      }
      continue;
    }

    // No usable vote: rescue from the previous resolution if it had one.
    if (had_previous) {
      preserved++;
      carried++;
      fresh->SetSlotOwner(slot, previous->OwnerForSlot(slot),
                          previous->KeyForSlot(slot));
      continue;
    }
    dropped++;
    empty_tally++;
  }

  OS::PrintErr(
      "DD resolution: %" Pd " resolved, %" Pd " preserved (%" Pd
      " would-have-flipped), %" Pd " carried (%" Pd " refreshed, %" Pd
      " dropped-stale), %" Pd " dropped (empty_tally=%" Pd " [tgt_miss=%" Pd
      " tgt_ambig=%" Pd " caller_miss=%" Pd " caller_ambig=%" Pd
      "]) from %" Pd " functions in key map\n",
      resolved, preserved, would_have_flipped, carried, refreshed,
      dropped_stale, dropped, empty_tally, tally.tgt_miss, tally.tgt_ambig,
      tally.caller_miss, tally.caller_ambig,
      static_cast<intptr_t>(key_map.size()));

  // Their ResolveDDSlots frees the old resolution and stores a new one, which
  // is why resolution_ is a raw pointer rather than a unique_ptr.
  delete previous;
  resolution_ = fresh;

  PrintDDResolutionIfRequested(thread, zone);
}

// --- --print_dd_resolution_to ------------------------------------------------

namespace {

// Their name format, read off their own TSV:
//   <library url> '_' <class name> '_' <function name>
// e.g. dart:core_::__objectEquals@0150898  (library dart:core, class "::",
// function "_objectEquals@0150898") and
// dart:core__FinalizerImpl@0150898__runFinalizers@0150898. Private names keep
// their @<library key> mangling, so these are the raw names, not scrubbed ones.
std::string OwnerName(Zone* zone, uword owner) {
  if (owner == 0) return "-";

  const Object& object = Object::Handle(zone, static_cast<ObjectPtr>(owner));
  Class& cls = Class::Handle(zone);
  String& name = String::Handle(zone);
  std::string function_name;

  if (object.IsFunction()) {
    const Function& function = Function::Cast(object);
    name = function.name();
    if (!name.IsNull()) function_name = name.ToCString();
    if (function_name.rfind("set:", 0) == 0) {
      function_name[3] = '_';
    }
    cls = function.Owner();
  } else if (object.IsCode()) {
    // Allocation stub: the owner is the Class itself.
    const Object& stub_owner = Object::Handle(zone, Code::Cast(object).owner());
    if (stub_owner.IsClass()) cls = Class::Cast(stub_owner).ptr();
  }

  std::string class_name;
  std::string library_url;
  if (!cls.IsNull()) {
    name = cls.Name();
    if (!name.IsNull()) class_name = name.ToCString();
    const Library& library = Library::Handle(zone, cls.library());
    if (!library.IsNull()) {
      name = library.url();
      if (!name.IsNull()) library_url = name.ToCString();
    }
  }

  return library_url + "_" + class_name + "_" + function_name;
}

}  // namespace

void ShorebirdLinker::PrintDDResolutionIfRequested(Thread* thread, Zone* zone) {
  if (FLAG_print_dd_resolution_to == nullptr) return;
  if (dd_slot_voters_ == nullptr || resolution_ == nullptr) return;

  std::vector<intptr_t> slots = dd_slot_voters_->sorted_slot_ids();
  // The table ends at the highest retained slot. Trailing unresolved voter
  // slots are omitted, unless generated code actually dispatches through one.
  const intptr_t max_slot = resolution_->max_slot();
  slots.erase(std::remove_if(slots.begin(), slots.end(), [max_slot](intptr_t s) {
                return s > max_slot && !ShorebirdLinker::DDSlotWasRewritten(s);
              }), slots.end());
  if (slots.empty()) return;

  // The four counters their header carries, and what each one counts. `null`
  // below means "this slot has no resolved owner", which is the same condition
  // the outcome column prints as "sentinel".
  //
  //   retained         resolved
  //   rewritten        the IL pass sent at least one call site through it
  //   sentinel_filled  not rewritten AND null -- their "unrewritten-null
  //                    filled with sentinel"
  //   rewritten_null   rewritten AND null -- their "rewritten-null missing",
  //                    the error case: code dispatches through a slot that
  //                    resolution left empty
  //
  // sentinel_filled used to be spelled `slots.size() - retained`, which is
  // count(null). That agrees with the real count only while no rewritten slot
  // is null, i.e. only while rewritten_null is 0 -- it was a proxy that
  // happened to be right on the one fixture, not a count.
  intptr_t retained = 0, rewritten = 0, sentinel_filled = 0, rewritten_null = 0;
  for (const intptr_t slot : slots) {
    const bool resolved = resolution_->HasSlot(slot);
    const bool was_rewritten = DDSlotWasRewritten(slot);
    if (resolved) retained++;
    if (was_rewritten) rewritten++;
    if (!resolved) {
      if (was_rewritten) {
        rewritten_null++;
      } else {
        sentinel_filled++;
      }
    }
  }

  TextBuffer buffer(4 * KB);
  buffer.Printf("# DD slot resolution outcome\n");
  buffer.Printf("# table_size=%" Pd " retained=%" Pd " rewritten=%" Pd
                " sentinel_filled=%" Pd " rewritten_null=%" Pd "\n",
                static_cast<intptr_t>(slots.size()), retained, rewritten,
                sentinel_filled, rewritten_null);
  buffer.Printf("slot\toutcome\trewritten\tname\n");

  for (const intptr_t slot : slots) {
    const bool resolved = resolution_->HasSlot(slot);
    const intptr_t rewritten_flag = DDSlotWasRewritten(slot) ? 1 : 0;
    const std::string name =
        resolved ? OwnerName(zone, resolution_->OwnerForSlot(slot)) : "-";
    buffer.Printf("%" Pd "\t%s\t%" Pd "\t%s\n", slot,
                  resolved ? "resolved" : "sentinel", rewritten_flag,
                  name.c_str());
  }

  WriteThroughFileCallbacks(FLAG_print_dd_resolution_to, buffer.buffer(),
                            static_cast<intptr_t>(strlen(buffer.buffer())));
}

}  // namespace dart
