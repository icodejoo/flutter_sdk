// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/shorebird.h"

#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#include "include/dart_api.h"
#include "vm/app_snapshot.h"
#if defined(DART_PRECOMPILER) && !defined(TARGET_ARCH_IA32)
#include "vm/compiler/aot/precompiler.h"
#endif
#include "vm/dart_api_impl.h"
#include "vm/shorebird/wrapper.h"
#include "vm/stub_code.h"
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

// 对应 3.14 引擎的 SBLT 固定头和按列存储的 LEB128 段。
static std::vector<uint8_t> MakeRunHeader() {
  // patch [130,133) -> base [10,13), patch [135,136) -> base [5,6).
  const uint8_t header[] = {'S', 'B', 'L',  'T', 19, 0,  0,    0, 2, 0,
                            0,   0,   0x82, 1,   2,  10, 0x78, 2, 0};
  auto bytes = MakeHeader({});
  memcpy(bytes.data(), header, sizeof(header));
  return bytes;
}

ISOLATE_UNIT_TEST_CASE(Shorebird_LinkHeaderOffsetIsPure) {
  const auto* source = thread->isolate_group()->source();
  EXPECT(source->link_oracle == nullptr);
  auto bytes = MakeRunHeader();
  const int offset = Shorebird_LinkHeaderOffset(bytes.data(), bytes.size());
  EXPECT_EQ(static_cast<int>(kTestSnapshotAlignment), offset);
  EXPECT_EQ(0, Shorebird_LinkHeaderOffset(bytes.data() + offset, 4));
  EXPECT_EQ(0, Shorebird_LinkHeaderOffset(nullptr, 0));
  EXPECT_EQ(-1, Shorebird_LinkHeaderOffset(bytes.data(), offset));
  EXPECT_EQ(-1, Shorebird_LinkHeaderOffset(bytes.data(), 11));
  bytes[18] = 0x80;
  EXPECT_EQ(-1, Shorebird_LinkHeaderOffset(bytes.data(), bytes.size()));
  bytes[4] = 12;
  bytes[8] = 0;
  EXPECT_EQ(offset, Shorebird_LinkHeaderOffset(bytes.data(), bytes.size()));
  const auto legacy = MakeHeader({{128, 52016}});
  EXPECT_EQ(offset, Shorebird_LinkHeaderOffset(legacy.data(), legacy.size()));
  EXPECT(source->link_oracle == nullptr);
}

ISOLATE_UNIT_TEST_CASE(Shorebird_LinkRunsUseInstructionIndices) {
  auto bytes = MakeRunHeader();
  auto oracle = LinkOracle::fromBuffer(bytes.data(), kTestSnapshotAlignment);
  EXPECT(oracle != nullptr);
  if (!oracle) return;
  EXPECT(oracle->RunTargetFromPatchIndex(129).is_sim());
  EXPECT_EQ(10, oracle->RunTargetFromPatchIndex(130).offset);
  EXPECT_EQ(12, oracle->RunTargetFromPatchIndex(132).offset);
  EXPECT(oracle->RunTargetFromPatchIndex(133).is_sim());
  EXPECT_EQ(5, oracle->RunTargetFromPatchIndex(135).offset);
  EXPECT(oracle->RunTargetFromPatchIndex(136).is_sim());
  bytes[16] = 0x70;  // Negative base index.
  EXPECT(LinkOracle::fromBuffer(bytes.data(), bytes.size()) == nullptr);
}

// The first 20 bytes of a link header their aot-tools wrote for a real 3.50
// iOS patch (flutter_hot_patcher tools/tests/test_linker_sblt.py pins the same
// bytes as OFFICIAL_HEADER, with runs (0,0,5561) and (5562,5562,2958)). The
// synthetic header above checks the decoder against itself; this checks it
// against their writer.
ISOLATE_UNIT_TEST_CASE(Shorebird_LinkRunsDecodeTheirHeader) {
  std::vector<uint8_t> bytes = {0x53, 0x42, 0x4c, 0x54, 0x14, 0x00, 0x00,
                                0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01,
                                0x00, 0x01, 0xb8, 0x2b, 0x8d, 0x17};
  bytes.resize(kTestSnapshotAlignment + 1, 0);  // Room for an ELF after it.
  EXPECT_EQ(static_cast<int>(kTestSnapshotAlignment),
            Shorebird_LinkHeaderOffset(bytes.data(), bytes.size()));
  auto oracle = LinkOracle::fromBuffer(bytes.data(), kTestSnapshotAlignment);
  EXPECT(oracle != nullptr);
  if (!oracle) return;
  EXPECT_EQ(0, oracle->RunTargetFromPatchIndex(0).offset);
  EXPECT(oracle->RunTargetFromPatchIndex(0).is_cpu());
  EXPECT_EQ(5560, oracle->RunTargetFromPatchIndex(5560).offset);
  EXPECT(oracle->RunTargetFromPatchIndex(5561).is_sim());  // The gap.
  EXPECT_EQ(5562, oracle->RunTargetFromPatchIndex(5562).offset);
  EXPECT_EQ(8519, oracle->RunTargetFromPatchIndex(8519).offset);
  EXPECT(oracle->RunTargetFromPatchIndex(8520).is_sim());  // Past the end.
}

ISOLATE_UNIT_TEST_CASE(Shorebird_GroupOwnsLinkHeader) {
  const auto* original = thread->isolate_group()->source();
  EXPECT(original->link_oracle == nullptr);
  TransitionVMToNative transition(thread);
  std::thread([] {
    Dart_IsolateFlags flags;
    memset(&flags, 0xff, sizeof(flags));
    Dart_IsolateFlagsInitialize(&flags);
    EXPECT_EQ(DART_FLAGS_CURRENT_VERSION, flags.version);
    EXPECT(flags.base_snapshot_data == nullptr);
    EXPECT(flags.base_snapshot_instructions == nullptr);
    EXPECT(flags.link_header == nullptr);
    EXPECT_EQ(0, flags.link_header_size);
    auto bytes = MakeRunHeader();
    FakeInstructionsImage base;
    flags.base_snapshot_data = bin::core_snapshot_data;
    flags.base_snapshot_instructions = base.base();
    flags.link_header = bytes.data();
    flags.link_header_size =
        Shorebird_LinkHeaderOffset(bytes.data(), bytes.size());
    char* error = nullptr;
    auto parent = Dart_CreateIsolateGroup(
        nullptr, "linked", bin::core_snapshot_data, bin::core_snapshot_text,
        &flags, nullptr, nullptr, &error);
    EXPECT(parent != nullptr);
    if (parent == nullptr) {
      free(error);
      return;
    }
    memset(bytes.data(), 0, bytes.size());
    auto* source = Isolate::Current()->group()->source();
    EXPECT(source->flags.link_header != flags.link_header);
    EXPECT_EQ('S', source->flags.link_header[0]);
    EXPECT_EQ(5, source->link_oracle->RunTargetFromPatchIndex(135).offset);
    source->link_oracle->RecordEntry(130, 10);
    EXPECT_EQ(10u, source->link_oracle->LinkedEntry(130));
    EXPECT_EQ(0u, source->link_oracle->LinkedEntry(131));
    Dart_ExitIsolate();
    auto child = Dart_CreateIsolateInGroup(parent, "child", nullptr, nullptr,
                                           nullptr, &error);
    EXPECT(child != nullptr);
    if (child != nullptr) {
      EXPECT(Isolate::Current()->group()->source() == source);
      Dart_IsolateFlags copy;
      Isolate::Current()->FlagsCopyTo(&copy);
      EXPECT(copy.base_snapshot_data == flags.base_snapshot_data);
      EXPECT(copy.base_snapshot_instructions ==
             flags.base_snapshot_instructions);
      EXPECT(copy.link_header == source->flags.link_header);
      EXPECT_EQ(flags.link_header_size, copy.link_header_size);
      Dart_ShutdownIsolate();
    } else {
      free(error);
    }
    Dart_EnterIsolate(parent);
    Dart_ShutdownIsolate();
  }).join();
  EXPECT(original->link_oracle == nullptr);
}

ISOLATE_UNIT_TEST_CASE(Shorebird_BaseInstructionRange) {
  auto* group = thread->isolate_group();
  EXPECT_EQ(static_cast<uword>(0), BaseSnapshotInstructions(group));
  EXPECT_EQ(static_cast<uword>(0), BaseSnapshotInstructionsEnd(group));
  FakeInstructionsImage image;
  group->source()->flags.base_snapshot_instructions = image.base();
  EXPECT_EQ(image.start(), BaseSnapshotInstructions(group));
  EXPECT_EQ(image.end(), BaseSnapshotInstructionsEnd(group));
  group->source()->flags.base_snapshot_instructions = nullptr;
}

ISOLATE_UNIT_TEST_CASE(Shorebird_SnapshotSizes) {
  alignas(kObjectStartAlignment) uint8_t data[2 * kObjectStartAlignment] = {};
  auto* snapshot = reinterpret_cast<Snapshot*>(data);
  snapshot->set_magic();
  snapshot->set_kind(Snapshot::kFullAOT);
  snapshot->set_length(kObjectStartAlignment - 1);
  const uword size = kObjectStartAlignment;
  memcpy(data + kObjectStartAlignment, &size, sizeof(size));
  EXPECT_EQ(2 * kObjectStartAlignment - 1, Dart_SnapshotDataSize(data));
  snapshot->set_kind(Snapshot::kFull);
  EXPECT_EQ(kObjectStartAlignment - 1, Dart_SnapshotDataSize(data));
  FakeInstructionsImage image;
  EXPECT_EQ(FakeInstructionsImage::kSize, Dart_SnapshotInstrSize(image.base()));
}

ISOLATE_UNIT_TEST_CASE(Shorebird_ExceptionClassId) {
  TransitionVMToNative transition(thread);
  Dart_Handle value = Dart_NewInteger(42);
  EXPECT_EQ(kSmiCid, Dart_GetExceptionClassId(value));
  EXPECT_EQ(kSmiCid,
            Dart_GetExceptionClassId(Dart_NewUnhandledExceptionError(value)));
  EXPECT_EQ(0, Dart_GetExceptionClassId(nullptr));
  EXPECT_EQ(0, Dart_GetExceptionClassId(Dart_Null()));
  EXPECT_EQ(0, Dart_GetExceptionClassId(Dart_NewApiError("bad")));
}

ISOLATE_UNIT_TEST_CASE(Shorebird_StackTracePcOffsets) {
  const auto& codes = Array::Handle(Array::New(4));
  const auto& offsets = TypedData::Handle(TypedData::New(kUintPtrCid, 4));
  codes.SetAt(0, StubCode::InvokeDartCode());
  codes.SetAt(1, StubCode::AsynchronousGapMarker());
  codes.SetAt(3, StubCode::InvokeDartCode());
  const auto& parent = StackTrace::Handle(StackTrace::New(codes, offsets));
  const auto& child =
      StackTrace::Handle(StackTrace::New(codes, offsets, parent, true));
  const auto& exception = String::Handle(String::New("crash"));
  Dart_Handle trace = Api::NewHandle(thread, child.ptr());
  Dart_Handle error =
      Api::NewHandle(thread, UnhandledException::New(exception, child));
  TransitionVMToNative transition(thread);
  uint64_t pcs[] = {42, 42, 42, 42};
  uint8_t images[] = {42, 42, 42, 42};
  EXPECT_EQ(3, Dart_GetStackTracePcOffsets(trace, pcs, images, 4));
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(Dart_StackFrameImage_None, images[i]);
    EXPECT_EQ(0u, pcs[i]);
  }
  EXPECT_EQ(42, images[3]);
  EXPECT_EQ(42u, pcs[3]);
  EXPECT_EQ(1, Dart_GetStackTracePcOffsets(error, pcs, images, 1));
  EXPECT_EQ(0, Dart_GetStackTracePcOffsets(trace, nullptr, images, 4));
  EXPECT_EQ(0, Dart_GetStackTracePcOffsets(trace, pcs, nullptr, 4));
  EXPECT_EQ(0, Dart_GetStackTracePcOffsets(trace, pcs, images, 0));
  EXPECT_EQ(0, Dart_GetStackTracePcOffsets(Dart_Null(), pcs, images, 4));
  EXPECT_EQ(0, Dart_GetStackTracePcOffsets(Dart_True(), pcs, images, 4));
}

ISOLATE_UNIT_TEST_CASE(Shorebird_StackTraceImageOffsets) {
  FakeInstructionsImage patch;
  FakeInstructionsImage base;
  auto* group = thread->isolate_group();
  auto* source = group->source();
  const auto* saved_text = source->snapshot_text;
  const auto* saved_base = source->flags.base_snapshot_instructions;
  source->snapshot_text = patch.base();
  source->flags.base_snapshot_instructions = base.base();
  constexpr uword kPc = kObjectStartAlignment + 8;
  uint64_t offset = 0;
  EXPECT_EQ(Dart_StackFrameImage_Isolate,
            SnapshotFrameOffset(group, patch.start() + kPc, &offset));
  EXPECT_EQ(kPc, offset);
  EXPECT_EQ(Dart_StackFrameImage_Base,
            SnapshotFrameOffset(group, base.start() + kPc + 4, &offset));
  EXPECT_EQ(kPc + 4, offset);
  EXPECT_EQ(Dart_StackFrameImage_None,
            SnapshotFrameOffset(group, base.end(), &offset));
  EXPECT_EQ(0u, offset);
  source->snapshot_text = saved_text;
  source->flags.base_snapshot_instructions = saved_base;
}

ISOLATE_UNIT_TEST_CASE(Shorebird_LoadObfuscationMap) {
  const uint8_t valid[] = R"( ["f\u006fo", "a"] )";
  const uint8_t odd[] = R"(["bad"])";
  const uint8_t trailing[] = "[]x";
  {
    TransitionVMToNative transition(thread);
    auto result = Dart_LoadObfuscationMap(valid, sizeof(valid) - 1);
#if defined(DART_PRECOMPILER) && !defined(TARGET_ARCH_IA32)
    EXPECT_VALID(result);
#else
    EXPECT(Dart_IsError(result));
#endif
    EXPECT(Dart_IsError(Dart_LoadObfuscationMap(odd, sizeof(odd) - 1)));
    EXPECT(
        Dart_IsError(Dart_LoadObfuscationMap(trailing, sizeof(trailing) - 1)));
    EXPECT(Dart_IsError(Dart_LoadObfuscationMap(nullptr, 0)));
  }
#if defined(DART_PRECOMPILER) && !defined(TARGET_ARCH_IA32)
  auto** pairs = Obfuscator::SerializeMap(thread);
  EXPECT(pairs != nullptr);
  if (pairs == nullptr) return;
  EXPECT_STREQ("foo", pairs[0]);
  EXPECT_STREQ("a", pairs[1]);
  EXPECT(pairs[2] == nullptr);
  for (intptr_t i = 0; pairs[i] != nullptr; ++i)
    delete[] pairs[i];
  delete[] pairs;
#endif
}

// 通过真实消息处理循环抛出异常，同时核对回调上下文和 sticky error。
static void CheckUnhandledCallback(Thread* thread,
                                   bool listen,
                                   bool fatal = true,
                                   bool system = false) {
  if (listen) {
    const auto& port =
        SendPort::Handle(SendPort::New(thread->isolate()->main_port()));
    thread->isolate()->AddErrorListener(port);
  }
  thread->isolate()->SetErrorsFatal(fatal);
  TransitionVMToNative transition(thread);
  const char* script = R"(
    import 'dart:isolate';
    @pragma('vm:entry-point', 'call')
    void enqueue() {
      final port = RawReceivePort();
      port.handler = (_) { port.close(); throw 42; };
      port.sendPort.send(null);
    }
  )";
  auto lib = TestCase::LoadTestScript(script, nullptr);
  EXPECT_VALID(lib);
  EXPECT_VALID(Dart_Invoke(lib, NewString("enqueue"), 0, nullptr));
  static thread_local int calls;
  static thread_local bool notified;
  calls = 0;
  notified = !listen;
  Dart_SetUnhandledExceptionCallback([](Dart_Handle error, bool listener) {
    ++calls;
    notified = listener;
    EXPECT(Dart_CurrentIsolate() != nullptr);
    EXPECT(Dart_IsUnhandledExceptionError(error));
    EXPECT_EQ(kSmiCid, Dart_GetExceptionClassId(error));
    EXPECT(Dart_IsInteger(Dart_ErrorGetException(error)));
  });
  auto& flags = thread->isolate_group()->source()->flags;
  const bool saved_system = flags.is_system_isolate;
  flags.is_system_isolate = system;
  auto result = Dart_HandleMessage();
  flags.is_system_isolate = saved_system;
  Dart_SetUnhandledExceptionCallback(nullptr);
  EXPECT_EQ(system ? 0 : 1, calls);
  if (!system) EXPECT_EQ(listen, notified);
  EXPECT_EQ(fatal && !listen, Dart_IsUnhandledExceptionError(result));
  if (listen || !fatal) EXPECT_VALID(result);
}

ISOLATE_UNIT_TEST_CASE(Shorebird_UnhandledCallbackReturnsFatalError) {
  CheckUnhandledCallback(thread, false);
}

ISOLATE_UNIT_TEST_CASE(Shorebird_UnhandledCallbackWithListener) {
  CheckUnhandledCallback(thread, true);
}

ISOLATE_UNIT_TEST_CASE(Shorebird_UnhandledCallbackNonFatal) {
  CheckUnhandledCallback(thread, false, /*fatal=*/false);
}

ISOLATE_UNIT_TEST_CASE(Shorebird_UnhandledCallbackSkipsSystemIsolate) {
  CheckUnhandledCallback(thread, false, /*fatal=*/true, /*system=*/true);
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
  group->source()->flags.base_snapshot_instructions = nullptr;
  EXPECT(!InBaseSnapshot(group, patch_pc));

  // Point the base at a different image and the answers separate.
  group->source()->flags.base_snapshot_instructions = base.base();
  EXPECT(InBaseSnapshot(group, base.start()));
  EXPECT(!InBaseSnapshot(group, base.end()));
  // ... and neither query answers for the other's image.
  EXPECT(!InBaseSnapshot(group, patch_pc));
  EXPECT(!InPatchSnapshot(group, base.start()));

  // An address below either image belongs to neither.
  EXPECT(!InBaseSnapshot(group, 0x1000));
  EXPECT(!InPatchSnapshot(group, 0x1000));

  group->source()->flags.base_snapshot_instructions = nullptr;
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
