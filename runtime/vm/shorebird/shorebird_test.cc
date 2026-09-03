// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/shorebird.h"

#include <cstring>
#include <utility>
#include <vector>

#include <unistd.h>

#include "include/dart_api.h"
#include "vm/app_snapshot.h"
#include "vm/shorebird/wrapper.h"
#include "vm/unit_test.h"

namespace dart {

// Builds a `.vmcode` header the way tools/linker.py does: a little-endian
// uint32 count followed by that many (patch, base) uint32 pairs.
// A well-formed `.vmcode` prefix: the table, the zero pad up to the snapshot
// alignment, then the first bytes of where the ELF would be. The pad is not
// decoration -- ReadHeaderSize returns the offset the loader uses for the ELF,
// so a fixture without it cannot tell a correct reader from one that stops at
// the end of the table. It could not, and did not: this helper used to emit
// exactly 4 + 8n bytes, and two tests below asserted that unpadded number.
static constexpr size_t kTestSnapshotAlignment = 16384;

static std::vector<uint8_t> MakeHeader(
    const std::vector<std::pair<int32_t, int32_t>>& pairs) {
  const size_t table_size = 4 + 8 * pairs.size();
  const size_t pages =
      (table_size + kTestSnapshotAlignment - 1) / kTestSnapshotAlignment;
  const size_t padded = (pages == 0 ? 1 : pages) * kTestSnapshotAlignment;
  // Four bytes standing in for the ELF, so the ELF offset lands inside.
  std::vector<uint8_t> bytes(padded + 4);
  const int32_t count = static_cast<int32_t>(pairs.size());
  memcpy(bytes.data(), &count, 4);
  for (size_t i = 0; i < pairs.size(); i++) {
    memcpy(bytes.data() + 4 + 8 * i, &pairs[i].first, 4);
    memcpy(bytes.data() + 8 + 8 * i, &pairs[i].second, 4);
  }
  memcpy(bytes.data() + padded, "\x7f" "ELF", 4);
  return bytes;
}

// A real instructions image, built here.
//
// 🔴 The two tests further down used to reach for
// dart::bin::vm_snapshot_instructions and call it "a real Image the reader can
// measure rather than a fabricated buffer". It is neither real nor an Image in
// this binary: gen/runtime/bin/vm_snapshot_instructions.bin is 0 bytes (JIT
// snapshots carry no instructions image), so
// `extern const uint8_t kDartVmSnapshotInstructions[]` is a zero-length array
// and its address is whatever the linker put next. Measured in
// xcodebuild/ReleaseARM64: _kDartVmSnapshotInstructions is 0x10003ec40, which
// `otool -tV` names dart::bin::DFE::~DFE() -- the tests were reading
// `stp x20, x19, [sp, #-0x20]!` as the image's ImageSize field. `end > start`
// then held for a ~2.6 GB range beginning at a random function, and
// InPatchSnapshot answered yes inside it. Both tests passed on that.
// isolate_snapshot_instructions.bin is 0 bytes too, so the patch side was the
// same accident.
//
// Image additionally requires kObjectStartAlignment (64) and
// runtime/tools/bin_to_assembly.py emits only `.balign 32`, so even a non-empty
// blob would meet the Image contract by luck. It did in ReleaseARM64
// (64-aligned) and did not in the Debug simulator build (32 mod 64), which is
// what finally made the ASSERT at image_snapshot.h:47 fire and exposed all of
// the above.
//
// Swept the tree for anything else of the same shape. runtime/ constructs an
// Image in 22 places outside the class's own definition. Three are ours:
// shorebird.cc:173 (BaseSnapshotInstructionsEnd), shorebird.cc:190 (PcInImage)
// and analyze_snapshot_api_impl.cc:1769 (InstructionsRegionSize). The other
// nineteen are upstream's, and every one of them sits either inside
// `#if defined(DART_PRECOMPILED_RUNTIME)` or behind Snapshot::IncludesCode(),
// which a core snapshot fails -- so none of them can be reached with one of
// these blobs. The two tests below were the only two, and they are fixed.
//
// The three tests that still reach into dart::bin do not repeat it: they take
// vm_snapshot_data, not the instructions blob. That one is real -- 13646 bytes
// -- and is read through Snapshot::SetupFromBuffer, which checks a magic number
// and a version string before anything is believed. A different contract, and
// not one that can silently succeed on a random function.
//
// So `.balign 32` is a constraint to remember, not a bug to fix.
// bin_to_assembly.py is upstream-pristine, every symbol it emits here comes
// from --snapshot_kind=core, and both instructions blobs of a core snapshot are
// 0 bytes in all three of our configurations. Upstream never parses them; where
// a linked-in blob really can reach a reader, it checks rather than trusts the
// assembler -- ImageReader::VerifyAlignment (image_snapshot.cc:2165) turns a
// misaligned image into an ApiError. Raising the directive to 64 would buy
// nothing and would put us off upstream for no reason.
//
// What catches this class of mistake is the ASSERT at image_snapshot.h:47, and
// it only catches it in a build that compiles ASSERT in. That is the whole
// reason sim_only_tests_check.sh runs the full set in the Debug simulator
// build: measured, _kDartVmSnapshotInstructions is 0 mod 64 in ReleaseARM64 and
// 32 mod 64 in DebugSIMARM64, so Release alone would never have said a word.
//
// So: build one. The header is two words -- total size, then 0 for "no
// InstructionsSection", which is what makes ExtraInfo() return nullptr --
// followed by payload starting at Image::kHeaderSize == kObjectStartAlignment.
// That is the whole of what BaseSnapshotInstructionsEnd() and PcInImage() read.
class FakeInstructionsImage {
 public:
  static constexpr intptr_t kSize = 4 * kObjectStartAlignment;

  FakeInstructionsImage()
      : raw_(reinterpret_cast<uint8_t*>(
            malloc(kSize + kObjectStartAlignment))) {
    base_ = reinterpret_cast<uint8_t*>(
        Utils::RoundUp(reinterpret_cast<uword>(raw_), kObjectStartAlignment));
    memset(base_, 0, kSize);
    uword* const header = reinterpret_cast<uword*>(base_);
    header[0] = static_cast<uword>(kSize);  // HeaderField::ImageSize
    header[1] = 0;  // HeaderField::InstructionsSectionOffset -- none.
  }
  ~FakeInstructionsImage() { free(raw_); }

  const uint8_t* base() const {
#if defined(HOST_ARCH_ARM64E)
    return ptrauth_sign_unauthenticated(base_, ptrauth_key_function_pointer, 0);
#else
    return base_;
#endif
  }
  uword start() const { return reinterpret_cast<uword>(base_); }
  // object_start() + object_size(), i.e. what the readers must arrive at.
  uword end() const { return start() + kSize; }

 private:
  uint8_t* const raw_;
  uint8_t* base_;

  DISALLOW_COPY_AND_ASSIGN(FakeInstructionsImage);
};

VM_UNIT_TEST_CASE(LinkOracle_RunTargetOffsetLayoutMatchesTheirs) {
  // Their DWARF: RunTargetOffset is 0x10 bytes, offset @0x00, target @0x08,
  // and RunTarget is a 4-byte enum with cpu == 0 and sim == 1.
  EXPECT_EQ(static_cast<size_t>(0x10), sizeof(LinkOracle::RunTargetOffset));
  EXPECT_EQ(static_cast<size_t>(4), sizeof(LinkOracle::RunTarget));
  EXPECT_EQ(0u, static_cast<uint32_t>(LinkOracle::RunTarget::cpu));
  EXPECT_EQ(1u, static_cast<uint32_t>(LinkOracle::RunTarget::sim));
  EXPECT_EQ(static_cast<size_t>(0x00),
            offsetof(LinkOracle::RunTargetOffset, offset));
  EXPECT_EQ(static_cast<size_t>(0x08),
            offsetof(LinkOracle::RunTargetOffset, target));
}

VM_UNIT_TEST_CASE(LinkOracle_RunTargetOffsetPredicates) {
  const LinkOracle::RunTargetOffset on_cpu{42, LinkOracle::RunTarget::cpu};
  const LinkOracle::RunTargetOffset on_sim{42, LinkOracle::RunTarget::sim};
  EXPECT(on_cpu.is_cpu());
  EXPECT(!on_cpu.is_sim());
  EXPECT(on_sim.is_sim());
  EXPECT(!on_sim.is_cpu());
}

VM_UNIT_TEST_CASE(LinkOracle_ReadHeaderSizeIsPageAlignedNotCountTimesEight) {
  // The value is the ELF's file offset, and Dart_LoadELF rejects one that is
  // not page-aligned. The old name and the old expectation (4 + 8n) were both
  // wrong, and wrong in a way no unit test could see while the fixture was
  // also unpadded -- it took a device reporting "patch 1 failed to launch".
  const std::vector<uint8_t> bytes = MakeHeader({{128, 52016}, {256, 52100}});
  EXPECT_EQ(kTestSnapshotAlignment,
            LinkOracle::ReadHeaderSize(bytes.data(), bytes.size()));

  // An empty table is well-formed: every function changed. Still one page.
  const std::vector<uint8_t> empty = MakeHeader({});
  EXPECT_EQ(kTestSnapshotAlignment,
            LinkOracle::ReadHeaderSize(empty.data(), empty.size()));
}

VM_UNIT_TEST_CASE(LinkOracle_ReadHeaderSizeSpansSeveralPages) {
  // The regression that mattered. A real app's table is far bigger than one
  // page -- the b5 test app links 8686 entries, so 4 + 8 * 8686 = 69492 and
  // the ELF sits at 81920, five pages in. Reading it back as 69492 pointed the
  // loader into the zero pad.
  const size_t count = 8686;
  std::vector<std::pair<int32_t, int32_t>> pairs;
  pairs.reserve(count);
  for (size_t i = 0; i < count; i++) {
    pairs.emplace_back(static_cast<int32_t>(128 + 8 * i),
                       static_cast<int32_t>(52016 + 8 * i));
  }
  const std::vector<uint8_t> bytes = MakeHeader(pairs);
  EXPECT_EQ(static_cast<size_t>(81920),
            LinkOracle::ReadHeaderSize(bytes.data(), bytes.size()));
}

VM_UNIT_TEST_CASE(LinkOracle_ReadHeaderSizeRejectsMalformed) {
  EXPECT_EQ(static_cast<size_t>(0), LinkOracle::ReadHeaderSize(nullptr, 100));

  // Too short to hold even the count.
  const uint8_t stub[3] = {1, 0, 0};
  EXPECT_EQ(static_cast<size_t>(0), LinkOracle::ReadHeaderSize(stub, 3));

  // Declares two entries but carries one. Reading this as a header would walk
  // eight bytes past the buffer. Cut back to the table, not off the end of the
  // pad -- with a padded fixture, dropping trailing bytes leaves the declared
  // table entirely inside the buffer and proves nothing.
  std::vector<uint8_t> truncated = MakeHeader({{128, 52016}, {256, 52100}});
  truncated.resize(4 + 8);
  EXPECT_EQ(static_cast<size_t>(0),
            LinkOracle::ReadHeaderSize(truncated.data(), truncated.size()));

  // A negative count must not become a huge size_t.
  std::vector<uint8_t> negative = MakeHeader({{1, 2}});
  const int32_t minus_one = -1;
  memcpy(negative.data(), &minus_one, 4);
  EXPECT_EQ(static_cast<size_t>(0),
            LinkOracle::ReadHeaderSize(negative.data(), negative.size()));

  // An absurd count must be refused on its own, before the size check can be
  // satisfied by a correspondingly absurd buffer.
  std::vector<uint8_t> absurd = MakeHeader({{1, 2}});
  const int32_t huge = 1 << 25;
  memcpy(absurd.data(), &huge, 4);
  EXPECT_EQ(static_cast<size_t>(0),
            LinkOracle::ReadHeaderSize(absurd.data(), absurd.size()));
}

VM_UNIT_TEST_CASE(LinkOracle_FromBufferParsesTheTable) {
  // First pair is the one their own s1 sample starts with.
  const std::vector<uint8_t> bytes =
      MakeHeader({{128, 52016}, {256, 52100}, {1024, 60000}});
  std::unique_ptr<LinkOracle> oracle =
      LinkOracle::fromBuffer(bytes.data(), bytes.size());
  EXPECT(oracle != nullptr);
  EXPECT_EQ(kTestSnapshotAlignment, oracle->header_size());
  EXPECT_EQ(static_cast<intptr_t>(3), oracle->entry_count());
  EXPECT(oracle->HasPatch());
}

VM_UNIT_TEST_CASE(LinkOracle_FromBufferSurvivesTheSourceBufferGoingAway) {
  std::unique_ptr<LinkOracle> oracle;
  {
    const std::vector<uint8_t> bytes = MakeHeader({{128, 52016}});
    oracle = LinkOracle::fromBuffer(bytes.data(), bytes.size());
  }
  EXPECT(oracle != nullptr);
  // Would read freed memory if fromBuffer had kept a pointer instead of a copy.
  EXPECT(oracle->RunTargetFromPatchOffset(128).is_cpu());
  EXPECT_EQ(static_cast<int64_t>(52016),
            oracle->RunTargetFromPatchOffset(128).offset);
}

VM_UNIT_TEST_CASE(LinkOracle_FromBufferRejectsMalformed) {
  EXPECT(LinkOracle::fromBuffer(nullptr, 8) == nullptr);
  const uint8_t stub[2] = {0, 0};
  EXPECT(LinkOracle::fromBuffer(stub, 2) == nullptr);
}

VM_UNIT_TEST_CASE(LinkOracle_EmptyTableHasNoPatch) {
  const std::vector<uint8_t> bytes = MakeHeader({});
  std::unique_ptr<LinkOracle> oracle =
      LinkOracle::fromBuffer(bytes.data(), bytes.size());
  EXPECT(oracle != nullptr);
  EXPECT_EQ(static_cast<intptr_t>(0), oracle->entry_count());
  EXPECT(!oracle->HasPatch());
  // With nothing linked, every patch offset must be simulated.
  const LinkOracle::RunTargetOffset r = oracle->RunTargetFromPatchOffset(128);
  EXPECT(r.is_sim());
  EXPECT_EQ(static_cast<int64_t>(128), r.offset);
}

VM_UNIT_TEST_CASE(LinkOracle_PatchOffsetHitRunsOnCpuAtTheBaseOffset) {
  const std::vector<uint8_t> bytes = MakeHeader({{128, 52016}, {256, 52100}});
  std::unique_ptr<LinkOracle> oracle =
      LinkOracle::fromBuffer(bytes.data(), bytes.size());
  EXPECT(oracle != nullptr);

  const LinkOracle::RunTargetOffset a = oracle->RunTargetFromPatchOffset(128);
  EXPECT(a.is_cpu());
  EXPECT_EQ(static_cast<int64_t>(52016), a.offset);

  const LinkOracle::RunTargetOffset b = oracle->RunTargetFromPatchOffset(256);
  EXPECT(b.is_cpu());
  EXPECT_EQ(static_cast<int64_t>(52100), b.offset);
}

VM_UNIT_TEST_CASE(LinkOracle_PatchOffsetMissIsSimulatedInPlace) {
  const std::vector<uint8_t> bytes = MakeHeader({{128, 52016}});
  std::unique_ptr<LinkOracle> oracle =
      LinkOracle::fromBuffer(bytes.data(), bytes.size());
  EXPECT(oracle != nullptr);

  // 999 is not in the table: the linker could not prove it unchanged.
  const LinkOracle::RunTargetOffset r = oracle->RunTargetFromPatchOffset(999);
  EXPECT(r.is_sim());
  EXPECT_EQ(static_cast<int64_t>(999), r.offset);

  // A base offset must not answer the patch-side query. 52016 is the *base*
  // half of the only pair; asking it as a patch offset has to miss, otherwise
  // the two caches are aliased.
  EXPECT(oracle->RunTargetFromPatchOffset(52016).is_sim());
}

VM_UNIT_TEST_CASE(LinkOracle_BaseOffsetQueryIsTheReverseDirection) {
  const std::vector<uint8_t> bytes = MakeHeader({{128, 52016}});
  std::unique_ptr<LinkOracle> oracle =
      LinkOracle::fromBuffer(bytes.data(), bytes.size());
  EXPECT(oracle != nullptr);

  const LinkOracle::RunTargetOffset hit = oracle->RunTargetFromBaseOffset(52016);
  EXPECT(hit.is_sim());
  EXPECT_EQ(static_cast<int64_t>(128), hit.offset);

  const LinkOracle::RunTargetOffset miss = oracle->RunTargetFromBaseOffset(7);
  EXPECT(miss.is_cpu());
  EXPECT_EQ(static_cast<int64_t>(7), miss.offset);
}

VM_UNIT_TEST_CASE(LinkOracle_DuplicateRowKeepsTheFirstPairing) {
  // Their tables have unique offsets on both sides (1052/1052). A repeat is a
  // malformed file; it must not silently redirect an already-paired function.
  const std::vector<uint8_t> bytes = MakeHeader({{128, 52016}, {128, 99999}});
  std::unique_ptr<LinkOracle> oracle =
      LinkOracle::fromBuffer(bytes.data(), bytes.size());
  EXPECT(oracle != nullptr);
  EXPECT_EQ(static_cast<int64_t>(52016),
            oracle->RunTargetFromPatchOffset(128).offset);
}

VM_UNIT_TEST_CASE(LinkOracle_SharedIsNullUntilInstalled) {
  // Install() takes ownership, so save and restore nothing -- instead assert
  // the transition and then clear, leaving the process as it was found.
  LinkOracle::Install(nullptr);
  EXPECT(LinkOracle::shared() == nullptr);

  const std::vector<uint8_t> bytes = MakeHeader({{128, 52016}});
  LinkOracle::Install(LinkOracle::fromBuffer(bytes.data(), bytes.size()));
  EXPECT(LinkOracle::shared() != nullptr);
  EXPECT(LinkOracle::shared()->HasPatch());
  EXPECT_EQ(LinkOracle::shared(), LinkOracle::shared());

  LinkOracle::Install(nullptr);
  EXPECT(LinkOracle::shared() == nullptr);
}

// The three C entry points the embedder actually calls. Their engine reaches
// the whole patch-loading path through these and nothing else:
// PatchCacheEntry::Create calls Shorebird_ReadLinkHeader and passes the result
// straight to Dart_LoadELF, and SetBaseSnapshot calls
// Shorebird_SetBaseSnapshots. Both call sites are open source, which is how the
// argument order and the use of the return value are known rather than guessed.
VM_UNIT_TEST_CASE(Shorebird_ReadLinkHeaderInstallsTheOracle) {
  LinkOracle::Install(nullptr);
  EXPECT(LinkOracle::shared() == nullptr);

  const std::vector<uint8_t> bytes = MakeHeader({{128, 52016}, {256, 52100}});
  const int elf_offset =
      Shorebird_ReadLinkHeader(bytes.data(), bytes.size());

  // The ELF starts where the header ends -- that is the contract with
  // Dart_LoadELF, whose second argument this becomes.
  EXPECT_EQ(static_cast<int>(LinkOracle::ReadHeaderSize(bytes.data(),
                                                        bytes.size())),
            elf_offset);
  EXPECT(elf_offset > 0);

  // Installed, and carrying the table that was handed in.
  EXPECT(LinkOracle::shared() != nullptr);
  EXPECT(LinkOracle::shared()->HasPatch());
  EXPECT_EQ(static_cast<intptr_t>(2), LinkOracle::shared()->entry_count());

  LinkOracle::Install(nullptr);
}

// A buffer with no usable header has to come back as zero rather than as a
// failure: their caller feeds the result to Dart_LoadELF, and zero is what
// loads the file as a plain ELF.
VM_UNIT_TEST_CASE(Shorebird_ReadLinkHeaderRejectsGarbage) {
  LinkOracle::Install(nullptr);

  const uint8_t truncated[3] = {0xff, 0xff, 0xff};
  EXPECT_EQ(0, Shorebird_ReadLinkHeader(truncated, sizeof(truncated)));
  EXPECT(LinkOracle::shared() == nullptr);
}

// UsingLinking needs both halves. Theirs ands the oracle with two of the
// base-snapshot globals, so neither one alone is enough.
VM_UNIT_TEST_CASE(Shorebird_UsingLinkingNeedsBothHalves) {
  LinkOracle::Install(nullptr);
  Shorebird_SetBaseSnapshots(nullptr, nullptr, nullptr, nullptr);
  EXPECT(!Shorebird_UsingLinking());

  // Base snapshots alone.
  const uint8_t a = 0, b = 0, c = 0, d = 0;
  Shorebird_SetBaseSnapshots(&a, &b, &c, &d);
  EXPECT(!Shorebird_UsingLinking());

  // Oracle alone.
  Shorebird_SetBaseSnapshots(nullptr, nullptr, nullptr, nullptr);
  const std::vector<uint8_t> bytes = MakeHeader({{128, 52016}});
  EXPECT(Shorebird_ReadLinkHeader(bytes.data(), bytes.size()) > 0);
  EXPECT(!Shorebird_UsingLinking());

  // Both.
  Shorebird_SetBaseSnapshots(&a, &b, &c, &d);
  EXPECT(Shorebird_UsingLinking());

  LinkOracle::Install(nullptr);
  Shorebird_SetBaseSnapshots(nullptr, nullptr, nullptr, nullptr);
}


// Dart_ShorebirdLoadVmcode is ours, not theirs -- it is the hook the Simulator
// needs and has no counterpart in their DWARF. What it must not do is parse the
// header a second time, which it used to, with a 65536-entry bound that
// disagreed with LinkOracle's. This exercises the whole path against a real
// file so that the delegation is checked rather than assumed.
//
// Both of the next two tests are per-configuration, and that is not a dodge --
// the entry point itself is. Its whole body sits behind
//   #if defined(SIMULATOR_AVAILABLE) && defined(TARGET_ARCH_ARM64)
// in dart_api_impl.cc, because the last thing it does is hand the path to
// Simulator::SetPendingVmcodeFile, which only that Simulator declares. In a
// build with no Simulator compiled in, the #else can only `return false`, and
// nothing installs an oracle. Asserting the linking behaviour there does not
// test the entry point, it tests the wrong configuration: measured 2026-08-27,
// both of these pass in xcodebuild/DebugSIMARM64 (dart_force_simulator = true)
// and both fail in xcodebuild/ReleaseARM64, which is not one.
//
// So each test asserts the contract of the build it is compiled into. The #else
// arms are deliberately positive assertions about the stub -- returns false,
// installs nothing -- rather than an #if that quietly removes the test, because
// "this configuration does not support it" is itself a claim worth checking.
//
// The dereferences are guarded. Before that, a failed EXPECT on shared() was
// followed by shared()->entry_count() on a null pointer, so the whole binary
// died of SIGSEGV and the two EXPECT lines that had already explained why
// scrolled past inside a crash dump.
VM_UNIT_TEST_CASE(Shorebird_LoadVmcodeGoesThroughReadLinkHeader) {
  LinkOracle::Install(nullptr);

  const std::vector<uint8_t> header =
      MakeHeader({{128, 52016}, {256, 52100}, {384, 52184}});

  char path[] = "/tmp/fhp_vmcode_XXXXXX";
  const int fd = mkstemp(path);
  EXPECT(fd >= 0);
  if (fd < 0) return;
  // The header, then something standing in for the ELF that follows it.
  const std::vector<uint8_t> tail(4096, 0x7f);
  EXPECT(write(fd, header.data(), header.size()) ==
         static_cast<ssize_t>(header.size()));
  EXPECT(write(fd, tail.data(), tail.size()) ==
         static_cast<ssize_t>(tail.size()));
  close(fd);

#if defined(SIMULATOR_AVAILABLE) && defined(TARGET_ARCH_ARM64)
  EXPECT(Dart_ShorebirdLoadVmcode(path));
  EXPECT(LinkOracle::shared() != nullptr);
  if (LinkOracle::shared() != nullptr) {
    EXPECT_EQ(static_cast<intptr_t>(3), LinkOracle::shared()->entry_count());
    EXPECT(LinkOracle::shared()->HasPatch());
  }
#else
  // No Simulator compiled in: the stub refuses the file without reading it.
  EXPECT(!Dart_ShorebirdLoadVmcode(path));
  EXPECT(LinkOracle::shared() == nullptr);
#endif

  unlink(path);
  LinkOracle::Install(nullptr);
}

// A header that pairs nothing is well-formed. It loads, and the return value
// says there is nothing to link rather than that the file was bad.
//
// False for two different reasons in the two configurations, which is why the
// oracle is checked and not just the return value: with a Simulator the file
// loaded and there is nothing to link, without one the file was never read.
VM_UNIT_TEST_CASE(Shorebird_LoadVmcodeEmptyTableLoadsButHasNoPatch) {
  LinkOracle::Install(nullptr);

  const std::vector<uint8_t> header = MakeHeader({});
  char path[] = "/tmp/fhp_vmcode_XXXXXX";
  const int fd = mkstemp(path);
  EXPECT(fd >= 0);
  if (fd < 0) return;
  EXPECT(write(fd, header.data(), header.size()) ==
         static_cast<ssize_t>(header.size()));
  close(fd);

  EXPECT(!Dart_ShorebirdLoadVmcode(path));
#if defined(SIMULATOR_AVAILABLE) && defined(TARGET_ARCH_ARM64)
  EXPECT(LinkOracle::shared() != nullptr);
  if (LinkOracle::shared() != nullptr) {
    EXPECT(!LinkOracle::shared()->HasPatch());
  }
#else
  EXPECT(LinkOracle::shared() == nullptr);
#endif

  unlink(path);
  LinkOracle::Install(nullptr);
}


// The base instruction range. Thread::base_instructions_entry_point_ and
// _end_ have had accessors and an offset getter since they were ported and
// nothing ever wrote to them; SetupDartMutatorStateDependingOnSnapshot does
// now, from these.
//
// Zero when no base is set is the case that matters: every unpatched app takes
// it, and a non-zero range there would tell generated code that arbitrary pcs
// belong to a base that is not there.
VM_UNIT_TEST_CASE(Shorebird_BaseInstructionRangeIsZeroWithoutABase) {
  Shorebird_SetBaseSnapshots(nullptr, nullptr, nullptr, nullptr);
  EXPECT_EQ(static_cast<uword>(0), BaseSnapshotInstructions());
  EXPECT_EQ(static_cast<uword>(0), BaseSnapshotInstructionsEnd());
}

// With a base set, the start is the image itself and the end is past it, at
// object_start() + object_size(). See FakeInstructionsImage for why this cannot
// use the process's own snapshot blobs: they are zero-length in this binary.
VM_UNIT_TEST_CASE(Shorebird_BaseInstructionRangeSpansTheImage) {
  FakeInstructionsImage image;
  const uint8_t* const instructions = image.base();
  Shorebird_SetBaseSnapshots(instructions, instructions, instructions,
                             instructions);

  const uword start = BaseSnapshotInstructions();
  const uword end = BaseSnapshotInstructionsEnd();
  EXPECT_EQ(image.start(), start);
  // Exactly one image away, not merely "greater". The old assertion was
  // `end > start`, which a garbage ImageSize satisfies just as well.
  EXPECT_EQ(image.end(), end);

  Shorebird_SetBaseSnapshots(nullptr, nullptr, nullptr, nullptr);
}


// The base snapshot header parse, against a real snapshot: the one this test
// binary was itself built from. ReadBaseInstructionsTable's other half needs a
// precompiled runtime and cannot run here, which is exactly why this half was
// split out -- the guard would otherwise hide the part most likely to be wrong,
// which is the order of the five values and where the stream starts.
ISOLATE_UNIT_TEST_CASE(Shorebird_BaseSnapshotHeaderParsesARealSnapshot) {
  const uint8_t* const data = dart::bin::core_snapshot_data;
  // Asserted, not skipped: an early return would pass without parsing anything.
  EXPECT(data != nullptr);
  if (data == nullptr) return;

  const Snapshot* snapshot = nullptr;
  intptr_t instructions_table_len = 0;
  uint32_t instruction_table_data_offset = 0;
  const bool ok =
      ReadBaseSnapshotHeader(thread, data, &snapshot, &instructions_table_len,
                             &instruction_table_data_offset);

  // This binary's own snapshot is a JIT one and declares no instructions table,
  // so the parse is expected to decline -- at the length, having got past
  // everything before it. Asserting the outcome rather than branching on it:
  // `if (ok)` would have passed whichever way it went, which is the same as not
  // checking.
  EXPECT(!ok);

  // And it declined at the length rather than earlier. Without this the test
  // cannot tell "the version verified and there is no table" from "the version
  // did not verify", which are very different failures.
  const Snapshot* const raw = Snapshot::SetupFromBuffer(data);
  EXPECT(raw != nullptr);
  if (raw == nullptr) return;
  SnapshotHeaderReader header_reader(raw);
  intptr_t offset = 0;
  char* error = header_reader.VerifyVersionAndFeatures(thread->isolate_group(),
                                                       &offset);
  EXPECT(error == nullptr);
  free(error);
  EXPECT(offset > 0);
}

// Rewrites the five clustered-stream values of a real snapshot, leaving
// everything the version check looks at byte for byte identical.
//
// The success path of the base-snapshot header parse had no test until now: the
// snapshot this binary is built from is a JIT one, declares no instructions
// table, and so only ever exercises the declining branch. The branch a patched
// app actually takes was verified once, by hand, by feeding an app its own AOT
// snapshot as a base -- an experiment, not a regression. Adding a
// dartaotruntime flag to load a base would be inventing an API they do not
// have, so instead the real header is kept and only what follows it is
// replaced. What that leaves under test is exactly the part most likely to be
// wrong and most likely to go unnoticed: the order of the five reads and the
// offset the stream starts at.
//
// Caller owns the returned buffer.
static uint8_t* SnapshotWithClusterHeader(Thread* thread,
                                          const uint8_t* data,
                                          intptr_t num_base_objects,
                                          intptr_t num_objects,
                                          intptr_t num_clusters,
                                          intptr_t instructions_table_len,
                                          intptr_t instruction_table_data_offset,
                                          intptr_t* out_length) {
  const Snapshot* const raw = Snapshot::SetupFromBuffer(data);
  if (raw == nullptr) return nullptr;
  SnapshotHeaderReader header_reader(raw);
  intptr_t offset = 0;
  char* error =
      header_reader.VerifyVersionAndFeatures(thread->isolate_group(), &offset);
  if (error != nullptr) {
    free(error);
    return nullptr;
  }

  // Encoded by the VM's own writer rather than by hand. The varint format has a
  // continuation scheme where 0x00 is a continuation byte, which is exactly the
  // sort of thing a second implementation gets subtly wrong.
  MallocWriteStream five(64);
  five.WriteUnsigned(num_base_objects);
  five.WriteUnsigned(num_objects);
  five.WriteUnsigned(num_clusters);
  five.WriteUnsigned(instructions_table_len);
  five.WriteUnsigned(instruction_table_data_offset);
  intptr_t five_length = 0;
  uint8_t* const five_bytes = five.Steal(&five_length);

  const intptr_t total = raw->length();
  ASSERT(total > offset + five_length);
  uint8_t* const buffer = static_cast<uint8_t*>(malloc(total));
  memcpy(buffer, data, total);
  memcpy(buffer + offset, five_bytes, five_length);
  free(five_bytes);

  *out_length = total;
  return buffer;
}

ISOLATE_UNIT_TEST_CASE(Shorebird_BaseSnapshotHeaderAcceptsAnInstructionsTable) {
  const uint8_t* const data = dart::bin::core_snapshot_data;
  // Asserted, not skipped: an early return would pass without parsing anything.
  EXPECT(data != nullptr);
  if (data == nullptr) return;

  // Five distinct values, so a misordered read yields one of the others rather
  // than something that still looks plausible.
  intptr_t length = 0;
  uint8_t* const buffer =
      SnapshotWithClusterHeader(thread, data, 11, 22, 33, 44, 55, &length);
  EXPECT(buffer != nullptr);
  if (buffer == nullptr) return;

  const Snapshot* snapshot = nullptr;
  intptr_t instructions_table_len = 0;
  uint32_t instruction_table_data_offset = 0;
  const bool ok = ReadBaseSnapshotHeader(thread, buffer, &snapshot,
                                         &instructions_table_len,
                                         &instruction_table_data_offset);

  EXPECT(ok);
  EXPECT(snapshot != nullptr);
  // The fourth and fifth values, and only those. Reading one varint too few or
  // too many lands on 33 or runs off the end.
  EXPECT_EQ(static_cast<intptr_t>(44), instructions_table_len);
  EXPECT_EQ(static_cast<uint32_t>(55), instruction_table_data_offset);

  free(buffer);
}

// The same snapshot with a zero-length table declines, and it does so for that
// reason rather than because anything before it failed. Without this the test
// above cannot distinguish "the fourth value was read" from "some non-zero
// number was read"; together they pin the guard on the length itself.
ISOLATE_UNIT_TEST_CASE(Shorebird_BaseSnapshotHeaderDeclinesAnEmptyTable) {
  const uint8_t* const data = dart::bin::core_snapshot_data;
  EXPECT(data != nullptr);
  if (data == nullptr) return;

  intptr_t length = 0;
  uint8_t* const buffer =
      SnapshotWithClusterHeader(thread, data, 11, 22, 33, 0, 55, &length);
  EXPECT(buffer != nullptr);
  if (buffer == nullptr) return;

  const Snapshot* snapshot = nullptr;
  intptr_t instructions_table_len = -1;
  uint32_t instruction_table_data_offset = 0;
  EXPECT(!ReadBaseSnapshotHeader(thread, buffer, &snapshot,
                                 &instructions_table_len,
                                 &instruction_table_data_offset));

  free(buffer);
}

// Garbage in, false out, and nothing dereferenced. Their reader is handed a
// mapping the embedder chose; a wrong one must not walk off it.
ISOLATE_UNIT_TEST_CASE(Shorebird_BaseSnapshotHeaderRejectsGarbage) {
  const Snapshot* snapshot = nullptr;
  intptr_t len = 0;
  uint32_t offset = 0;

  EXPECT(!ReadBaseSnapshotHeader(thread, nullptr, &snapshot, &len, &offset));

  uint8_t garbage[64];
  memset(garbage, 0xa5, sizeof(garbage));
  EXPECT(!ReadBaseSnapshotHeader(thread, garbage, &snapshot, &len, &offset));
}


// The three group-level queries. InBaseSnapshot and InPatchSnapshot answer
// which image a pc came from; UnwrapEntryPoint answers whether an address is a
// wrapper this group handed out.
ISOLATE_UNIT_TEST_CASE(Shorebird_PcQueriesAnswerForTheRightImage) {
  auto* const group = thread->isolate_group();

  // Both images are built here. The group's own snapshot_instructions is the
  // zero-length blob described at FakeInstructionsImage, so it is swapped for
  // the duration and put back -- InPatchSnapshot reads it out of the group and
  // takes no image argument, so there is no other way to give it one.
  FakeInstructionsImage patch;
  FakeInstructionsImage base;
  const uint8_t* const saved = group->source()->snapshot_text;
  group->source()->snapshot_text = patch.base();

  const uword patch_pc = patch.start();
  EXPECT(InPatchSnapshot(group, patch_pc));
  // The bound is the image's end, not somewhere past it.
  EXPECT(InPatchSnapshot(group, patch.end() - 1));
  EXPECT(!InPatchSnapshot(group, patch.end()));

  // No base set, so nothing is in the base -- including a pc that really is in
  // the patch. The two queries are about different images, not about each
  // other.
  Shorebird_SetBaseSnapshots(nullptr, nullptr, nullptr, nullptr);
  EXPECT(!InBaseSnapshot(group, patch_pc));

  // Point the base at a different image and the answers separate.
  Shorebird_SetBaseSnapshots(base.base(), base.base(), base.base(),
                             base.base());
  EXPECT(InBaseSnapshot(group, base.start()));
  EXPECT(!InBaseSnapshot(group, base.end()));
  // ... and neither query answers for the other's image.
  EXPECT(!InBaseSnapshot(group, patch_pc));
  EXPECT(!InPatchSnapshot(group, base.start()));

  // An address below either image belongs to neither.
  EXPECT(!InBaseSnapshot(group, 0x1000));
  EXPECT(!InPatchSnapshot(group, 0x1000));

  Shorebird_SetBaseSnapshots(nullptr, nullptr, nullptr, nullptr);
  group->source()->snapshot_text = saved;
}

// A real function address to stand in for a wrapped target.
static int UnwrapTestTarget(int x) {
  return x + 1;
}

// A wrapper handed out by this group is recognised and resolves to what it
// stands for; anything else is not. The allocators are reached through the
// creating accessors here on purpose -- the query itself uses the non-creating
// ones, and this checks it still finds them once they exist.
ISOLATE_UNIT_TEST_CASE(Shorebird_UnwrapEntryPointFindsBothDirections) {
  auto* const group = thread->isolate_group();

  uword ignored = 0;
  // Nothing has wrapped anything in some builds; if an allocator already
  // exists this still holds, because a plain integer is not one of its pads.
  EXPECT(!UnwrapEntryPoint(group, 0x1000, ignored));

  shorebird::WrapperAllocator* const allocators[] = {
      group->shorebird_cpu_to_sim_wrappers(),
      group->shorebird_sim_to_cpu_wrappers(),
  };
  for (shorebird::WrapperAllocator* allocator : allocators) {
    const uword target = reinterpret_cast<uword>(&UnwrapTestTarget);
    void* const metadata = allocator->AllocateMetadata();
    EXPECT(metadata != nullptr);
    if (metadata == nullptr) continue;
    static_cast<shorebird::Metadata*>(metadata)->target_entry_point = target;
    const uword wrapper = allocator->WrapperOfMetadata(metadata);

    uword recovered = 0;
    EXPECT(UnwrapEntryPoint(group, wrapper, recovered));
    EXPECT_EQ(target, recovered);
  }
}


}  // namespace dart
