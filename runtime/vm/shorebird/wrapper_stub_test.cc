// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

#include <cstdlib>
#include <cstring>
#include <vector>

#include "vm/app_snapshot.h"
#include "vm/compiler/assembler/assembler.h"
#include "vm/dart.h"
#include "vm/stub_code.h"
#include "vm/thread.h"
#include "vm/unit_test.h"
#include "vm/version.h"

namespace dart {
namespace shorebird {

#if defined(TARGET_ARCH_ARM64)
ISOLATE_UNIT_TEST_CASE(Shorebird_NativeEntryOffsetsGuardFullCodeSnapshots) {
  const Snapshot::Kind kinds[] = {Snapshot::kFullAOT, Snapshot::kFullJIT};
  for (const auto kind : kinds) {
    char* features = Dart::FeaturesString(thread->isolate_group(), false, kind);
    const char* marker = " shorebird-native-entry-thr-offsets=";
    const char* location = strstr(features, marker);
    EXPECT(location != nullptr);
    if (location != nullptr) {
      char expected[128];
      Utils::SNPrint(expected, sizeof(expected),
                     "%s%" Pd ",%" Pd ",%" Pd, marker,
                     Thread::call_bootstrap_native_entry_point_offset(),
                     Thread::call_no_scope_native_entry_point_offset(),
                     Thread::call_auto_scope_native_entry_point_offset());
      EXPECT(strstr(features, expected) != nullptr);

      // Exercise the actual load check with a valid header, then change only
      // one byte of the recorded Thread layout. No snapshot body is needed:
      // VerifyVersionAndFeatures stops at the end of this header.
      const char* version = Version::SnapshotString();
      const intptr_t version_len = strlen(version);
      const intptr_t features_len = strlen(features);
      std::vector<uint8_t> bytes(Snapshot::kHeaderSize + version_len +
                                 features_len + 1);
      auto* snapshot = reinterpret_cast<Snapshot*>(bytes.data());
      snapshot->set_magic();
      snapshot->set_length(bytes.size());
      snapshot->set_kind(kind);
      memcpy(bytes.data() + Snapshot::kHeaderSize, version, version_len);
      char* stored_features = reinterpret_cast<char*>(
          bytes.data() + Snapshot::kHeaderSize + version_len);
      memcpy(stored_features, features, features_len + 1);

      intptr_t offset = 0;
      SnapshotHeaderReader good(snapshot);
      char* error = good.VerifyVersionAndFeatures(thread->isolate_group(),
                                                  &offset);
      EXPECT(error == nullptr);
      EXPECT_EQ(static_cast<intptr_t>(bytes.size()), offset);
      free(error);

      char* stored_marker = strstr(stored_features, marker);
      EXPECT(stored_marker != nullptr);
      if (stored_marker != nullptr) {
        char* first_digit = stored_marker + strlen(marker);
        *first_digit = *first_digit == '0' ? '1' : '0';
        SnapshotHeaderReader wrong(snapshot);
        error = wrong.VerifyVersionAndFeatures(thread->isolate_group(),
                                               &offset);
        EXPECT(error != nullptr);
        free(error);
      }
    }
    free(features);
  }
}
#endif

// Thread::is_simulating_ exists for the two wrapper stubs and nothing else yet,
// so its constraints are tested here rather than in a Thread test.
//
// The Sim->CPU shared body reaches it with a single
//   ldr x17, [THR, #<offset>]        (kEightBytes)
// which on arm64 encodes the offset as a 12-bit immediate scaled by 8. Their
// 0x8d8 satisfies that trivially, and so does ours since F147 (same offset);
// the assembler's own predicate still decides -- not an open-coded bound that
// could drift from the encoder -- because other configurations lay Thread out
// differently.
ISOLATE_UNIT_TEST_CASE(Thread_IsSimulatingIsReachableFromGeneratedCode) {
  // `thread` is supplied by ISOLATE_UNIT_TEST_CASE.
  //
  // Reads back through the accessor pair. The field is plain storage; nothing
  // in the VM sets it yet, so restore it rather than leaving it dirty.
  const uword saved = thread->is_simulating();
  thread->set_is_simulating(1);
  EXPECT_EQ(static_cast<uword>(1), thread->is_simulating());
  thread->set_is_simulating(0);
  EXPECT_EQ(static_cast<uword>(0), thread->is_simulating());
  thread->set_is_simulating(saved);

  const intptr_t offset = Thread::is_simulating_offset();
  EXPECT(Utils::IsAligned(offset, static_cast<intptr_t>(sizeof(uword))));
  EXPECT(compiler::Address::CanHoldOffset(static_cast<int32_t>(offset),
                                          compiler::Address::Offset,
                                          compiler::kEightBytes));
}

// F147: every Shorebird Thread field at Shorebird's offset. The values are
// DW_AT_data_member_location of dart::Thread's members in their
// Flutter.framework.dSYM (ios-release, engine c15ef6379403). Our layout is the
// same in JIT/AOT and PRODUCT/non-PRODUCT builds (their offsets_extractor
// outputs agree on every Thread entry), so this holds in every arm64 build
// without compressed pointers; elsewhere Thread is laid out differently and
// there is nothing of theirs to compare with. isolate_ and isolate_group_ are
// upstream anchors on the far side of the first insertion: their published
// analyze_snapshot metadata reads 1672/1680 for them.
#if defined(TARGET_ARCH_ARM64) && !defined(DART_COMPRESSED_POINTERS)
VM_UNIT_TEST_CASE(Shorebird_ThreadFieldOffsetsEqualTheirs) {
  EXPECT_EQ(0x288, Thread::resume_on_simulator_entry_point_offset());
  EXPECT_EQ(0x290, Thread::resume_on_cpu_entry_point_offset());
  EXPECT_EQ(0x688, Thread::isolate_offset());
  EXPECT_EQ(0x690, Thread::isolate_group_offset());
  EXPECT_EQ(0x700, Thread::base_instructions_entry_point_offset());
  EXPECT_EQ(0x708, Thread::base_instructions_end_offset());
  EXPECT_EQ(0x8d8, Thread::is_simulating_offset());
  EXPECT_EQ(0x8e0, Thread::dart_state_is_on_cpu_offset());
  EXPECT_EQ(0x8e8, Thread::simulator_csp_offset());
  EXPECT_EQ(0x8f0, Thread::simulator_async_resume_pc_offset());
  EXPECT_EQ(0x8f8, Thread::simulator_execute_offset());
  EXPECT_EQ(0x900, Thread::simulator_call_from_ffi_offset());
  EXPECT_EQ(0x908, Thread::call_bootstrap_native_entry_point_offset());
  EXPECT_EQ(0x910, Thread::call_no_scope_native_entry_point_offset());
  EXPECT_EQ(0x918, Thread::call_auto_scope_native_entry_point_offset());
  EXPECT_EQ(0x920, Thread::enter_safepoint_entry_point_offset());
  EXPECT_EQ(0x928, Thread::exit_safepoint_entry_point_offset());
  // 0x930 is the placeholder; tsan_utils_ right after it is their 0x938.
  EXPECT_EQ(0x938, Thread::tsan_utils_offset());
  EXPECT_EQ(0x978, Thread::indirect_static_call_table_offset());
}
#endif  // defined(TARGET_ARCH_ARM64) && !defined(DART_COMPRESSED_POINTERS)

// Stubs are generated at VM startup, so this needs an isolate -- VM_UNIT_TEST_CASE
// runs without one and StubCode would not be initialized.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdWrappersExist) {
  EXPECT(!StubCode::TransitionDartToSimulatorIfNeeded().IsNull());
  EXPECT(!StubCode::TransitionDartToCpuIfNeeded().IsNull());
  EXPECT(StubCode::TransitionDartToSimulatorIfNeeded().Size() > 0);
  EXPECT(StubCode::TransitionDartToCpuIfNeeded().Size() > 0);
}

// Size of the placeholder shared body: one Breakpoint instruction. Only CPU->Sim
// still uses it -- its 272-byte body is Phase D. Asserting the placeholder size
// exactly means this breaks loudly the moment that body lands, which is what
// should happen: the assertion has to be updated in the same change that makes
// it wrong. Sim->CPU no longer uses it and is checked against their real 28.
// The landing pad array is the half we can reproduce exactly today: their pad count
// and pad size are both known, so pads * pad_size is a byte-level oracle.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdWrapperPadArraysAreExact) {
  using Layout = WrapperAllocator::Layout;

  const Layout cpu_to_sim = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  EXPECT_EQ(static_cast<intptr_t>(2014), cpu_to_sim.num_wrappers_per_page);
  EXPECT_EQ(static_cast<intptr_t>(16112),
            cpu_to_sim.num_wrappers_per_page * cpu_to_sim.landing_pad_size);
  // CPU->Sim carries their real body now too: 2014 pads plus 272 bytes.
  EXPECT_EQ(static_cast<intptr_t>(272), cpu_to_sim.shared_body_size);
  EXPECT_EQ(cpu_to_sim.num_wrappers_per_page * cpu_to_sim.landing_pad_size +
                cpu_to_sim.shared_body_size,
            static_cast<intptr_t>(StubCode::TransitionDartToSimulatorIfNeeded().Size()));

  const Layout sim_to_cpu = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();
  EXPECT_EQ(static_cast<intptr_t>(2044), sim_to_cpu.num_wrappers_per_page);
  EXPECT_EQ(static_cast<intptr_t>(16352),
            sim_to_cpu.num_wrappers_per_page * sim_to_cpu.landing_pad_size);
  // Sim->CPU carries their real body now, so the whole stub is pinned to their
  // number: 2044 pads plus the 28 bytes their kSharedBodySize reports. The seven
  // instructions have to assemble to exactly that or this fails.
  EXPECT_EQ(static_cast<intptr_t>(28), sim_to_cpu.shared_body_size);
  EXPECT_EQ(sim_to_cpu.num_wrappers_per_page * sim_to_cpu.landing_pad_size +
                sim_to_cpu.shared_body_size,
            static_cast<intptr_t>(StubCode::TransitionDartToCpuIfNeeded().Size()));
}

// The seven words of the Sim->CPU shared body, transcribed instruction by
// instruction from their stub at 0x10046c5f0 (WRAPPER_STUBS.md section 7.1).
//
// The size assertion alone cannot see a wrong register or a wrong opcode -- pad
// register R9-vs-IP0 and the stub names both slipped past size checks earlier in
// this work -- so the bytes themselves are compared. Six of the seven are
// position independent and must equal theirs exactly. The fourth encodes
// Thread::is_simulating_'s offset, 0x8d8 for them and (since F147) for us on
// arm64 without compressed pointers; it is checked by re-deriving the encoding
// from the accessor, so it stays right in configurations where it is not.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdSimToCpuBodyMatchesTheirBytes) {
  using Layout = WrapperAllocator::Layout;
  const Layout l = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();
  const uword body_start = StubCode::TransitionDartToCpuIfNeeded().EntryPoint() +
                           l.num_wrappers_per_page * l.landing_pad_size;
  const uint32_t* w = reinterpret_cast<const uint32_t*>(body_start);

  EXPECT_EQ(0xd2900011u, w[0]);  // mov  x17, #0x8000
  EXPECT_EQ(0x8b110210u, w[1]);  // add  x16, x16, x17
  EXPECT_EQ(0xf9400210u, w[2]);  // ldr  x16, [x16]

  // ldr x17, [THR, #off]: 64-bit scaled unsigned immediate, so imm12 = off / 8.
  // Theirs is 0xf9446f51, which is this expression with off = 0x8d8.
  const uint32_t expected_ldr =
      0xf9400000u |
      (static_cast<uint32_t>(Thread::is_simulating_offset() / 8) << 10) |
      (static_cast<uint32_t>(THR) << 5) | 17u;
  EXPECT_EQ(expected_ldr, w[3]);
  EXPECT_EQ(0xf9446f51u,
            0xf9400000u | (uint32_t{0x8d8} / 8 << 10) |
                (static_cast<uint32_t>(THR) << 5) | 17u);

  EXPECT_EQ(0xb4000051u, w[4]);  // cbz  x17, +8
  EXPECT_EQ(0xd43625a0u, w[5]);  // brk  #0xb12d
  EXPECT_EQ(0xd61f0200u, w[6]);  // br   x16
}

// The 68 words of the CPU->Sim shared body. Unlike the Sim->CPU body, these were
// transcribed from their *emitted* stub rather than from their generator: their
// gen_snapshot writes every stub into the snapshot it produces and the ELF keeps
// the names, so `objdump -d <snapshot>.so` prints
// `<stub TransitionDartToSimulatorIfNeeded>` in full. WRAPPER_STUBS.md sections
// 9 and 10 resolve every displacement in it to a named Thread or Simulator
// field.
//
// 60 of the 68 are position independent and are pinned as literals. The other
// eight encode a Thread offset (theirs at 0x8d8..0x900 mid-struct, ours at the
// same offsets since F147), so those are re-derived from the offset accessors
// instead. A literal there would break the moment anyone adds a Thread field,
// and would be pinning our layout rather than their instruction; the layout
// itself is pinned once, in Shorebird_ThreadFieldOffsetsEqualTheirs.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdCpuToSimBodyMatchesTheirBytes) {
  using Layout = WrapperAllocator::Layout;
  const Layout l = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();

  // Their body is 272 bytes; ASSERT_EQUAL in the generator is compiled out of a
  // product build, so the size is pinned here.
  EXPECT_EQ(static_cast<intptr_t>(272), l.shared_body_size);
  EXPECT_EQ(l.num_wrappers_per_page * l.landing_pad_size + l.shared_body_size,
            static_cast<intptr_t>(
                StubCode::TransitionDartToSimulatorIfNeeded().Size()));

  const uword body_start =
      StubCode::TransitionDartToSimulatorIfNeeded().EntryPoint() +
      l.num_wrappers_per_page * l.landing_pad_size;
  const uint32_t* w = reinterpret_cast<const uint32_t*>(body_start);

  static const uint32_t kExpected[68] = {
      0xd2900011u,  // [0]
      0x8b110210u,  // [1]
      0xf940020bu,  // [2]
      0u,  // [3] derived below
      0xb4000051u,  // [4]
      0xd61f0160u,  // [5]
      0u,  // [6] derived below
      0u,  // [7] derived below: LDR x10,[x10,#Isolate::simulator_offset()]
            //   exempt: Shorebird reorganised Isolate's private members so their
            //   simulator_ sits at Isolate+0x20; ours is at a different offset
            //   because we cannot reorganise without regenerating 16 offset tables
      0xf901894bu,  // [8]
      0xf901894bu,  // [9]
      0xf9003d4fu,  // [10]
      0xa909d153u,  // [11]
      0xa90ad955u,  // [12]
      0xa90be157u,  // [13]
      0xa90ce959u,  // [14]
      0xa90df15bu,  // [15]
      0xa90ef95du,  // [16]
      0x910003f0u,  // [17]
      0xf9007d50u,  // [18]
      0xad0c2548u,  // [19]
      0xad0d2d4au,  // [20]
      0xad0e354cu,  // [21]
      0xad0f3d4eu,  // [22]
      0u,  // [23] derived below
      0xf100061fu,  // [24]
      0x54000040u,  // [25]
      0xd4200000u,  // [26]
      0xd2400210u,  // [27]
      0u,  // [28] derived below
      0u,  // [29] derived below
      0x9100021fu,  // [30]
      0x910343fdu,  // [31]
      0xa9000540u,  // [32]
      0xa9010d42u,  // [33]
      0xa9021544u,  // [34]
      0xa9031d46u,  // [35]
      0xa9042548u,  // [36]
      0xad080540u,  // [37]
      0xad090d42u,  // [38]
      0xad0a1544u,  // [39]
      0xad0b1d46u,  // [40]
      0xaa0a03e0u,  // [41]
      0xd2800001u,  // [42]
      0u,  // [43] derived below
      0xd63f0200u,  // [44]
      0xaa0003eau,  // [45]
      0xf9403d4fu,  // [46]
      0xa949d153u,  // [47]
      0xa94ad955u,  // [48]
      0xa94be157u,  // [49]
      0xa94ce959u,  // [50]
      0xa94df15bu,  // [51]
      0xa94ef95du,  // [52]
      0xf9407d50u,  // [53]
      0x9100021fu,  // [54]
      0xad4c2548u,  // [55]
      0xad4d2d4au,  // [56]
      0xad4e354cu,  // [57]
      0xad4f3d4eu,  // [58]
      0u,  // [59] derived below
      0xf100021fu,  // [60]
      0x54000040u,  // [61]
      0xd4200000u,  // [62]
      0xd2400210u,  // [63]
      0u,  // [64] derived below
      0x3dc04140u,  // [65]
      0xa9400540u,  // [66]
      0xd65f03c0u,  // [67]
  };

  // ldr/str Xt, [THR, #off]: 64-bit scaled unsigned immediate, imm12 = off / 8.
  auto ldst_thr = [](uint32_t base, intptr_t off, uint32_t rt) {
    return base | (static_cast<uint32_t>(off / 8) << 10) |
           (static_cast<uint32_t>(THR) << 5) | rt;
  };
  constexpr uint32_t kLdr = 0xf9400000u;
  constexpr uint32_t kStr = 0xf9000000u;

  EXPECT_EQ(ldst_thr(kLdr, Thread::is_simulating_offset(), 17), w[3]);
  EXPECT_EQ(ldst_thr(kLdr, compiler::target::Thread::isolate_offset(), 10), w[6]);
  // [7] LDR x10,[x10,#Isolate::simulator_offset()] -- exempt: Shorebird's
  // Isolate has simulator_ at Isolate+0x20; ours is at a higher offset because
  // we did not reorganise Isolate's private members (doing so would require
  // regenerating offset tables for 16 build configurations).
  EXPECT_EQ(0xF9400000u | (static_cast<uint32_t>(
                               dart::Isolate::simulator_offset() / 8) << 10) |
                (10u << 5) | 10u,
            w[7]);
  // Their value for reference: LDR x10,[x10,#0x20] (Isolate+0x20 = simulator_).
  EXPECT_EQ(0xf940114au, 0xF9400000u | (uint32_t{0x20 / 8} << 10) |
                             (10u << 5) | 10u);
  EXPECT_EQ(ldst_thr(kLdr, Thread::dart_state_is_on_cpu_offset(), 16), w[23]);
  EXPECT_EQ(ldst_thr(kStr, Thread::dart_state_is_on_cpu_offset(), 16), w[28]);
  EXPECT_EQ(ldst_thr(kLdr, Thread::simulator_csp_offset(), 16), w[29]);
  EXPECT_EQ(ldst_thr(kLdr, Thread::simulator_execute_offset(), 16), w[43]);
  EXPECT_EQ(ldst_thr(kLdr, Thread::dart_state_is_on_cpu_offset(), 16), w[59]);
  EXPECT_EQ(ldst_thr(kStr, Thread::dart_state_is_on_cpu_offset(), 16), w[64]);

  // The same expression with their offsets reproduces their words, which is
  // what says the eight above differ only in the displacement field.
  EXPECT_EQ(0xf9446f51u, ldst_thr(kLdr, 0x8d8, 17));

  for (intptr_t i = 0; i < 68; i++) {
    if (kExpected[i] == 0u) continue;  // checked by derivation above
    EXPECT_EQ(kExpected[i], w[i]);
  }
}

// Shorebird ResumeOnCPU, 4 instructions. Three of the four touch Thread, so only
// `br x11` can be a literal; the rest are re-derived. The first load is dead in
// their stub too -- see the generator.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdResumeOnCPUMatchesTheirBytes) {
  const Code& stub = StubCode::ResumeOnCPU();
  EXPECT_EQ(static_cast<intptr_t>(16), static_cast<intptr_t>(stub.Size()));
  const uint32_t* w = reinterpret_cast<const uint32_t*>(stub.EntryPoint());

  auto ldst_thr = [](uint32_t base, intptr_t off, uint32_t rt) {
    return base | (static_cast<uint32_t>(off / 8) << 10) |
           (static_cast<uint32_t>(THR) << 5) | rt;
  };
  EXPECT_EQ(ldst_thr(0xf9400000u, Thread::is_simulating_offset(), 17), w[0]);
  EXPECT_EQ(ldst_thr(0xf9400000u,
                     Thread::simulator_async_resume_pc_offset(), 11), w[1]);
  EXPECT_EQ(ldst_thr(0xf9000000u,
                     Thread::simulator_async_resume_pc_offset(), 31), w[2]);
  EXPECT_EQ(0xd61f0160u, w[3]);  // br x11
}

// Shorebird CallSimulatorFromFfiTrampoline, 31 instructions. 29 are position
// independent; two encode a Thread offset and are re-derived.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdCallSimFromFfiMatchesTheirBytes) {
  const Code& stub = StubCode::CallSimulatorFromFfiTrampoline();
  EXPECT_EQ(static_cast<intptr_t>(124), static_cast<intptr_t>(stub.Size()));
  const uint32_t* w = reinterpret_cast<const uint32_t*>(stub.EntryPoint());

  static const uint32_t kExpected[31] = {
      0xa9bf7bfdu,  // [0]
      0x910003fdu,  // [1]
      0u,  // [2]  derived
      0u,  // [3]  derived: LDR x11,[x11,#Isolate::simulator_offset()]
            //   exempt: Shorebird's Isolate has simulator_ at Isolate+0x20;
            //   ours differs (see CpuToSim [7] comment for full rationale)
      0xa9000560u,  // [4]
      0xa9010d62u,  // [5]
      0xa9021564u,  // [6]
      0xa9031d66u,  // [7]
      0xa9042568u,  // [8]
      0xad080560u,  // [9]
      0xad090d62u,  // [10]
      0xad0a1564u,  // [11]
      0xad0b1d66u,  // [12]
      0xaa0b03e0u,  // [13]
      0xaa0a03e1u,  // [14]
      0xaa1d03e2u,  // [15]
      0xaa1a03e3u,  // [16]
      0u,  // [17]  derived
      0xd63f0200u,  // [18]
      0xaa0003ebu,  // [19]
      0xa9400560u,  // [20]
      0xa9410d62u,  // [21]
      0xa9421564u,  // [22]
      0xa9431d66u,  // [23]
      0xad480560u,  // [24]
      0xad490d62u,  // [25]
      0xad4a1564u,  // [26]
      0xad4b1d66u,  // [27]
      0x910003bfu,  // [28]
      0xa8c17bfdu,  // [29]
      0xd65f03c0u,  // [30]
  };

  auto ldst_thr = [](uint32_t base, intptr_t off, uint32_t rt) {
    return base | (static_cast<uint32_t>(off / 8) << 10) |
           (static_cast<uint32_t>(THR) << 5) | rt;
  };
  EXPECT_EQ(ldst_thr(0xf9400000u,
                     compiler::target::Thread::isolate_offset(), 11), w[2]);
  // [3] LDR x11,[x11,#Isolate::simulator_offset()] -- exempt: Shorebird's
  // Isolate has simulator_ at Isolate+0x20; ours is at a higher offset.
  // Their value: LDR x11,[x11,#0x20] = 0xF940116B.
  EXPECT_EQ(0xF9400000u | (static_cast<uint32_t>(
                               dart::Isolate::simulator_offset() / 8) << 10) |
                (11u << 5) | 11u,
            w[3]);
  EXPECT_EQ(ldst_thr(0xf9400000u,
                     Thread::simulator_call_from_ffi_offset(), 16), w[17]);

  for (intptr_t i = 0; i < 31; i++) {
    if (kExpected[i] == 0u) continue;  // checked by derivation above
    EXPECT_EQ(kExpected[i], w[i]);
  }
}

// The three SimulatorCall*Native stubs: 34 instructions each, identical apart
// from the hypercall immediate, so one checker serves all three. 27 words are
// position independent; seven encode a Thread offset and are re-derived, and
// the brk carries the per-stub code.
static void CheckSimulatorCallNativeStub(const Code& stub, int32_t hypercall) {
  EXPECT_EQ(static_cast<intptr_t>(136), static_cast<intptr_t>(stub.Size()));
  const uint32_t* w = reinterpret_cast<const uint32_t*>(stub.EntryPoint());

  static const uint32_t kExpected[34] = {
      0xa9bf79fdu,  // [0]
      0xaa0f03fdu,  // [1]
      0u,  // [2]  derived
      0xd2800046u,  // [3]
      0u,  // [4]  derived
      0u,  // [5]  derived
      0xd10081efu,  // [6]
      0x927cedefu,  // [7]
      0xaa1a03e0u,  // [8]
      0x910043a3u,  // [9]
      0xf90001e0u,  // [10]
      0xf90005e1u,  // [11]
      0xf90009e2u,  // [12]
      0xf9000de3u,  // [13]
      0xaa0f03e0u,  // [14]
      0x910003f9u,  // [15]
      0x910001ffu,  // [16]
      0xaa0503e1u,  // [17]
      0u,  // [18]  brk, per stub
      0x910003efu,  // [19]
      0x9100033fu,  // [20]
      0xf9402b5cu,  // [21]
      0xd3607f9cu,  // [22]
      0xf9404356u,  // [23]
      0xd2800102u,  // [24]
      0u,  // [25]  derived
      0u,  // [26]  derived
      0u,  // [27]  derived
      0u,  // [28]  derived
      0xd100077bu,  // [29]
      0xf9403755u,  // [30]
      0xaa1d03efu,  // [31]
      0xa8c179fdu,  // [32]
      0xd65f03c0u,  // [33]
  };

  auto st_thr = [](uint32_t base, intptr_t off, uint32_t rt) {
    return base | (static_cast<uint32_t>(off / 8) << 10) |
           (static_cast<uint32_t>(THR) << 5) | rt;
  };
  constexpr uint32_t kLdr = 0xf9400000u;
  constexpr uint32_t kStr = 0xf9000000u;
  using T = compiler::target::Thread;
  EXPECT_EQ(st_thr(kStr, T::top_exit_frame_info_offset(), 29), w[2]);
  EXPECT_EQ(st_thr(kStr, T::exit_through_ffi_offset(), 6), w[4]);
  EXPECT_EQ(st_thr(kStr, T::vm_tag_offset(), 5), w[5]);
  EXPECT_EQ(st_thr(kStr, T::vm_tag_offset(), 2), w[25]);
  EXPECT_EQ(st_thr(kStr, T::exit_through_ffi_offset(), 31), w[26]);
  EXPECT_EQ(st_thr(kStr, T::top_exit_frame_info_offset(), 31), w[27]);
  EXPECT_EQ(st_thr(kLdr, T::global_object_pool_offset(), 27), w[28]);

  // brk #imm: 0xd4200000 | imm16 << 5.
  EXPECT_EQ(0xd4200000u | (static_cast<uint32_t>(hypercall) << 5), w[18]);

  for (intptr_t i = 0; i < 34; i++) {
    if (kExpected[i] == 0u) continue;
    EXPECT_EQ(kExpected[i], w[i]);
  }
}

ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdSimulatorCallNativeStubsMatchTheirBytes) {
  CheckSimulatorCallNativeStub(StubCode::SimulatorCallBootstrapNative(),
                               Instr::kCallBootstrapNativeOnCPUCode);
  CheckSimulatorCallNativeStub(StubCode::SimulatorCallAutoScopeNative(),
                               Instr::kCallAutoScopeNativeOnCPUCode);
  CheckSimulatorCallNativeStub(StubCode::SimulatorCallNoScopeNative(),
                               Instr::kCallNoScopeNativeOnCPUCode);
}

// Shorebird SimulatorCallToRuntime, 39 instructions / 156 bytes. Same exit-frame
// shape as the three Native stubs, but the argument block is computed from the
// argument count in R4 and it returns 0. Eight words encode a Thread offset and
// are re-derived; the rest are pinned.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdSimulatorCallToRuntimeMatchesTheirBytes) {
  const Code& stub = StubCode::SimulatorCallToRuntime();
  EXPECT_EQ(static_cast<intptr_t>(156), static_cast<intptr_t>(stub.Size()));
  const uint32_t* w = reinterpret_cast<const uint32_t*>(stub.EntryPoint());

  static const uint32_t kExpected[39] = {
      0u,  // [0]  derived
      0xa9bf79fdu,  // [1]
      0xaa0f03fdu,  // [2]
      0u,  // [3]  derived
      0xd2800048u,  // [4]
      0u,  // [5]  derived
      0u,  // [6]  derived
      0xd10081efu,  // [7]
      0x927cedefu,  // [8]
      0xaa1a03e0u,  // [9]
      0xaa0403e1u,  // [10]
      0x8b040fe2u,  // [11]
      0x8b0203a2u,  // [12]
      0x91002042u,  // [13]
      0x91002043u,  // [14]
      0xf90001e0u,  // [15]
      0xf90005e1u,  // [16]
      0xf90009e2u,  // [17]
      0xf9000de3u,  // [18]
      0xaa0f03e0u,  // [19]
      0x910003f9u,  // [20]
      0x910001ffu,  // [21]
      0xd43625c0u,  // [22]
      0x910003efu,  // [23]
      0x9100033fu,  // [24]
      0xf9402b5cu,  // [25]
      0xd3607f9cu,  // [26]
      0xf9404356u,  // [27]
      0xd2800102u,  // [28]
      0u,  // [29]  derived
      0u,  // [30]  derived
      0u,  // [31]  derived
      0u,  // [32]  derived
      0xd100077bu,  // [33]
      0xf9403755u,  // [34]
      0xaa1d03efu,  // [35]
      0xa8c179fdu,  // [36]
      0xd2800000u,  // [37]
      0xd65f03c0u,  // [38]
  };

  auto st_thr = [](uint32_t base, intptr_t off, uint32_t rt) {
    return base | (static_cast<uint32_t>(off / 8) << 10) |
           (static_cast<uint32_t>(THR) << 5) | rt;
  };
  constexpr uint32_t kLdr = 0xf9400000u;
  constexpr uint32_t kStr = 0xf9000000u;
  using T = compiler::target::Thread;
  EXPECT_EQ(st_thr(kLdr, T::call_to_runtime_stub_offset(), 24), w[0]);
  EXPECT_EQ(st_thr(kStr, T::top_exit_frame_info_offset(), 29), w[3]);
  EXPECT_EQ(st_thr(kStr, T::exit_through_ffi_offset(), 8), w[5]);
  EXPECT_EQ(st_thr(kStr, T::vm_tag_offset(), 5), w[6]);
  EXPECT_EQ(st_thr(kStr, T::vm_tag_offset(), 2), w[29]);
  EXPECT_EQ(st_thr(kStr, T::exit_through_ffi_offset(), 31), w[30]);
  EXPECT_EQ(st_thr(kStr, T::top_exit_frame_info_offset(), 31), w[31]);
  EXPECT_EQ(st_thr(kLdr, T::global_object_pool_offset(), 27), w[32]);

  for (intptr_t i = 0; i < 39; i++) {
    if (kExpected[i] == 0u) continue;
    EXPECT_EQ(kExpected[i], w[i]);
  }
}

// Shorebird ResumeOnSimulator, 66 instructions / 264 bytes. All but six are the
// shared GenerateEnterSimulator sequence, so this also guards the refactor that
// TransitionDartToSimulatorIfNeeded now shares: if the helper drifts, both
// tests fail. Ten words encode a Thread offset and are re-derived.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdResumeOnSimulatorMatchesTheirBytes) {
  const Code& stub = StubCode::ResumeOnSimulator();
  EXPECT_EQ(static_cast<intptr_t>(264), static_cast<intptr_t>(stub.Size()));
  const uint32_t* w = reinterpret_cast<const uint32_t*>(stub.EntryPoint());

  static const uint32_t kExpected[66] = {
      0u,  // [0]  derived
      0u,  // [1]  derived
      0u,  // [2]  derived
      0xb4000051u,  // [3]
      0xd61f0160u,  // [4]
      0u,  // [5]  derived
      0u,  // [6]  derived: LDR x10,[x10,#Isolate::simulator_offset()]
            //   exempt: Shorebird's Isolate has simulator_ at Isolate+0x20;
            //   ours differs (see CpuToSim [7] comment for full rationale)
      0xf901894bu,  // [7]
      0xf9003d4fu,  // [8]
      0xa909d153u,  // [9]
      0xa90ad955u,  // [10]
      0xa90be157u,  // [11]
      0xa90ce959u,  // [12]
      0xa90df15bu,  // [13]
      0xa90ef95du,  // [14]
      0x910003f0u,  // [15]
      0xf9007d50u,  // [16]
      0xad0c2548u,  // [17]
      0xad0d2d4au,  // [18]
      0xad0e354cu,  // [19]
      0xad0f3d4eu,  // [20]
      0u,  // [21]  derived
      0xf100061fu,  // [22]
      0x54000040u,  // [23]
      0xd4200000u,  // [24]
      0xd2400210u,  // [25]
      0u,  // [26]  derived
      0u,  // [27]  derived
      0x9100021fu,  // [28]
      0x910343fdu,  // [29]
      0xa9000540u,  // [30]
      0xa9010d42u,  // [31]
      0xa9021544u,  // [32]
      0xa9031d46u,  // [33]
      0xa9042548u,  // [34]
      0xad080540u,  // [35]
      0xad090d42u,  // [36]
      0xad0a1544u,  // [37]
      0xad0b1d46u,  // [38]
      0xaa0a03e0u,  // [39]
      0xd2800021u,  // [40]
      0u,  // [41]  derived
      0xd63f0200u,  // [42]
      0xaa0003eau,  // [43]
      0xf9403d4fu,  // [44]
      0xa949d153u,  // [45]
      0xa94ad955u,  // [46]
      0xa94be157u,  // [47]
      0xa94ce959u,  // [48]
      0xa94df15bu,  // [49]
      0xa94ef95du,  // [50]
      0xf9407d50u,  // [51]
      0x9100021fu,  // [52]
      0xad4c2548u,  // [53]
      0xad4d2d4au,  // [54]
      0xad4e354cu,  // [55]
      0xad4f3d4eu,  // [56]
      0u,  // [57]  derived
      0xf100021fu,  // [58]
      0x54000040u,  // [59]
      0xd4200000u,  // [60]
      0xd2400210u,  // [61]
      0u,  // [62]  derived
      0x3dc04140u,  // [63]
      0xa9400540u,  // [64]
      0xd65f03c0u,  // [65]
  };

  auto ldst_thr = [](uint32_t base, intptr_t off, uint32_t rt) {
    return base | (static_cast<uint32_t>(off / 8) << 10) |
           (static_cast<uint32_t>(THR) << 5) | rt;
  };
  constexpr uint32_t kLdr = 0xf9400000u;
  constexpr uint32_t kStr = 0xf9000000u;
  EXPECT_EQ(ldst_thr(kLdr, Thread::is_simulating_offset(), 17), w[0]);
  EXPECT_EQ(ldst_thr(kLdr, Thread::simulator_async_resume_pc_offset(), 11),
            w[1]);
  EXPECT_EQ(ldst_thr(kStr, Thread::simulator_async_resume_pc_offset(), 31),
            w[2]);
  EXPECT_EQ(ldst_thr(kLdr, compiler::target::Thread::isolate_offset(), 10),
            w[5]);
  // [6] LDR x10,[x10,#Isolate::simulator_offset()] -- exempt: Shorebird's
  // Isolate has simulator_ at Isolate+0x20; ours is at a higher offset.
  // Their value: LDR x10,[x10,#0x20] = 0xF940114A.
  EXPECT_EQ(0xF9400000u | (static_cast<uint32_t>(
                               dart::Isolate::simulator_offset() / 8) << 10) |
                (10u << 5) | 10u,
            w[6]);
  EXPECT_EQ(ldst_thr(kLdr, Thread::dart_state_is_on_cpu_offset(), 16), w[21]);
  EXPECT_EQ(ldst_thr(kStr, Thread::dart_state_is_on_cpu_offset(), 16), w[26]);
  EXPECT_EQ(ldst_thr(kLdr, Thread::simulator_csp_offset(), 16), w[27]);
  EXPECT_EQ(ldst_thr(kLdr, Thread::simulator_execute_offset(), 16), w[41]);
  EXPECT_EQ(ldst_thr(kLdr, Thread::dart_state_is_on_cpu_offset(), 16), w[57]);
  EXPECT_EQ(ldst_thr(kStr, Thread::dart_state_is_on_cpu_offset(), 16), w[62]);

  for (intptr_t i = 0; i < 66; i++) {
    if (kExpected[i] == 0u) continue;
    EXPECT_EQ(kExpected[i], w[i]);
  }
}

// Shorebird SimulatorCallNativeThroughSafepoint, 42 instructions / 168 bytes.
// Twelve words encode a Thread offset and are re-derived; the other thirty are
// pinned, and they include every constant the transcription had to get right --
// the acquired/unacquired safepoint states, native and generated execution
// states, kExitThroughFfi and VMTag::kDartTagId.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdCallNativeThroughSafepointMatchesTheirBytes) {
  const Code& stub = StubCode::SimulatorCallNativeThroughSafepoint();
  EXPECT_EQ(static_cast<intptr_t>(168), static_cast<intptr_t>(stub.Size()));
  const uint32_t* w = reinterpret_cast<const uint32_t*>(stub.EntryPoint());

  static const uint32_t kExpected[42] = {
      0xaa1e03f3u,  // [0]
      0xd280002au,  // [1]
      0u,  // [2]  derived
      0u,  // [3]  derived
      0u,  // [4]  derived
      0xd280004au,  // [5]
      0u,  // [6]  derived
      0u,  // [7]  derived
      0x8b110351u,  // [8]
      0xc85f7e2au,  // [9]
      0xf100015fu,  // [10]
      0x540000a1u,  // [11]
      0u,  // [12]  derived
      0xc8107e2au,  // [13]
      0xb4000090u,  // [14]
      0x17fffffau,  // [15]
      0u,  // [16]  derived
      0xd63f0220u,  // [17]
      0x910003f9u,  // [18]
      0x910001ffu,  // [19]
      0xd4362500u,  // [20]
      0x910003efu,  // [21]
      0x9100033fu,  // [22]
      0u,  // [23]  derived
      0x8b110351u,  // [24]
      0xc85f7e2au,  // [25]
      0u,  // [26]  derived
      0x540000a1u,  // [27]
      0xd280000au,  // [28]
      0xc8107e2au,  // [29]
      0xb4000090u,  // [30]
      0x17fffffau,  // [31]
      0u,  // [32]  derived
      0xd63f0220u,  // [33]
      0xd280010au,  // [34]
      0u,  // [35]  derived
      0xd280002au,  // [36]
      0u,  // [37]  derived
      0u,  // [38]  derived
      0xd280000au,  // [39]
      0u,  // [40]  derived
      0xd65f0260u,  // [41]
  };

  auto ldst_thr = [](uint32_t base, intptr_t off, uint32_t rt) {
    return base | (static_cast<uint32_t>(off / 8) << 10) |
           (static_cast<uint32_t>(THR) << 5) | rt;
  };
  // movz Xd, #imm16: 0xd2800000 | imm16 << 5 | rd.
  auto movz = [](intptr_t imm, uint32_t rd) {
    return 0xd2800000u | (static_cast<uint32_t>(imm) << 5) | rd;
  };
  constexpr uint32_t kLdr = 0xf9400000u;
  constexpr uint32_t kStr = 0xf9000000u;
  using T = compiler::target::Thread;
  EXPECT_EQ(ldst_thr(kStr, T::top_exit_frame_info_offset(), 29), w[2]);
  EXPECT_EQ(ldst_thr(kStr, T::exit_through_ffi_offset(), 10), w[3]);
  EXPECT_EQ(ldst_thr(kStr, T::vm_tag_offset(), 9), w[4]);
  EXPECT_EQ(ldst_thr(kStr, T::execution_state_offset(), 10), w[6]);
  EXPECT_EQ(movz(T::safepoint_state_offset(), 17), w[7]);
  EXPECT_EQ(ldst_thr(kLdr, Thread::enter_safepoint_entry_point_offset(), 17),
            w[16]);
  EXPECT_EQ(movz(T::safepoint_state_offset(), 17), w[23]);
  EXPECT_EQ(ldst_thr(kLdr, Thread::exit_safepoint_entry_point_offset(), 17),
            w[32]);
  EXPECT_EQ(ldst_thr(kStr, T::vm_tag_offset(), 10), w[35]);
  EXPECT_EQ(ldst_thr(kStr, T::execution_state_offset(), 10), w[37]);
  EXPECT_EQ(ldst_thr(kStr, T::top_exit_frame_info_offset(), 31), w[38]);
  EXPECT_EQ(ldst_thr(kStr, T::exit_through_ffi_offset(), 10), w[40]);

  // The safepoint state values are build-dependent -- product and release
  // disagree -- so they are derived too. Found by diffing the same stub out of
  // both builds: the words that move between configurations are exactly the
  // ones that must not be literals.
  const uword acq = compiler::target::Thread::native_safepoint_state_acquired();
  EXPECT_EQ(0xd2800000u | (static_cast<uint32_t>(acq) << 5) | 10u, w[12]);
  EXPECT_EQ(0xf1000000u | (static_cast<uint32_t>(acq) << 10) | (10u << 5) | 31u,
            w[26]);

  for (intptr_t i = 0; i < 42; i++) {
    if (kExpected[i] == 0u) continue;
    EXPECT_EQ(kExpected[i], w[i]);
  }
}

// Shorebird CallClangCodeWithSimulatorArgs, 38 instructions / 152 bytes, and the
// first of their stubs we reproduce with **every** word identical. It touches no
// Thread field -- only the Simulator register file and the C stack -- so the
// Thread-layout divergence that costs the other stubs their last few words does
// not apply, and nothing here needs deriving. Product and release emit the same
// bytes, checked by diffing the stub out of both builds.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdCallClangCodeMatchesTheirBytesExactly) {
  const Code& stub = StubCode::CallClangCodeWithSimulatorArgs();
  EXPECT_EQ(static_cast<intptr_t>(152), static_cast<intptr_t>(stub.Size()));
  const uint32_t* w = reinterpret_cast<const uint32_t*>(stub.EntryPoint());

  static const uint32_t kExpected[38] = {
      0xa9bf7bfdu,  // [0]
      0x910003fdu,  // [1]
      0xf81f0fe1u,  // [2]
      0xf9403c23u,  // [3]
      0xf9407424u,  // [4]
      0xcb030090u,  // [5]
      0xf2400e1fu,  // [6]
      0x540000a0u,  // [7]
      0x91002084u,  // [8]
      0x14000003u,  // [9]
      0xa9ff4490u,  // [10]
      0xa9bf47f0u,  // [11]
      0xeb03009fu,  // [12]
      0x54ffffacu,  // [13]
      0xad480420u,  // [14]
      0xad490c22u,  // [15]
      0xad4a1424u,  // [16]
      0xad4b1c26u,  // [17]
      0xaa0003eau,  // [18]
      0xa9442428u,  // [19]
      0xa9431c26u,  // [20]
      0xa9421424u,  // [21]
      0xa9410c22u,  // [22]
      0xa9400420u,  // [23]
      0xd63f0140u,  // [24]
      0xf85f03a8u,  // [25]
      0xad080500u,  // [26]
      0xad090d02u,  // [27]
      0xad0a1504u,  // [28]
      0xad0b1d06u,  // [29]
      0xa9000500u,  // [30]
      0xa9010d02u,  // [31]
      0xa9021504u,  // [32]
      0xa9031d06u,  // [33]
      0xa9042508u,  // [34]
      0x910003bfu,  // [35]
      0xa8c17bfdu,  // [36]
      0xd65f03c0u,  // [37]
  };
  for (intptr_t i = 0; i < 38; i++) {
    EXPECT_EQ(kExpected[i], w[i]);
  }
}

// Shorebird SimulatorEnterSafepoint / SimulatorExitSafepoint: 73 instructions /
// 292 bytes each, and the two differ in exactly one word -- which cached leaf
// entry point they load -- so one checker serves both. 72 of 73 are identical to
// theirs; the odd one out is that load, and only its displacement differs.
//
// Product and release emit the same bytes, checked by diffing the stubs out of
// both builds before pinning anything.
static void CheckSimulatorSafepointStub(const Code& stub,
                                        intptr_t entry_point_offset) {
  EXPECT_EQ(static_cast<intptr_t>(292), static_cast<intptr_t>(stub.Size()));
  const uint32_t* w = reinterpret_cast<const uint32_t*>(stub.EntryPoint());

  static const uint32_t kExpected[73] = {
      0xa9bf79fdu,  // [0]
      0xaa0f03fdu,  // [1]
      0xadbf7dfeu,  // [2]
      0xadbf75fcu,  // [3]
      0xadbf6dfau,  // [4]
      0xadbf65f8u,  // [5]
      0xadbf5df6u,  // [6]
      0xadbf55f4u,  // [7]
      0xadbf4df2u,  // [8]
      0xadbf45f0u,  // [9]
      0xadbf3deeu,  // [10]
      0xadbf35ecu,  // [11]
      0xadbf2deau,  // [12]
      0xadbf25e8u,  // [13]
      0xadbf1de6u,  // [14]
      0xadbf15e4u,  // [15]
      0xadbf0de2u,  // [16]
      0xadbf05e0u,  // [17]
      0xa9bf79fcu,  // [18]
      0xa9bf6dfau,  // [19]
      0xa9bf65f8u,  // [20]
      0xa9bf5df6u,  // [21]
      0xa9bf55f4u,  // [22]
      0xa9bf4df1u,  // [23]
      0xa9bf41eeu,  // [24]
      0xa9bf35ecu,  // [25]
      0xa9bf2deau,  // [26]
      0xa9bf25e8u,  // [27]
      0xa9bf1de6u,  // [28]
      0xa9bf15e4u,  // [29]
      0xa9bf0de2u,  // [30]
      0xa9bf05e0u,  // [31]
      0x910003f3u,  // [32]
      0xaa0f03f4u,  // [33]
      0x927cedefu,  // [34]
      0x910001ffu,  // [35]
      0u,  // [36]  derived
      0xd43625c0u,  // [37]
      0xaa1403efu,  // [38]
      0x9100027fu,  // [39]
      0xa8c105e0u,  // [40]
      0xa8c10de2u,  // [41]
      0xa8c115e4u,  // [42]
      0xa8c11de6u,  // [43]
      0xa8c125e8u,  // [44]
      0xa8c12deau,  // [45]
      0xa8c135ecu,  // [46]
      0xa8c141eeu,  // [47]
      0xa8c14df1u,  // [48]
      0xa8c155f4u,  // [49]
      0xa8c15df6u,  // [50]
      0xa8c165f8u,  // [51]
      0xa8c16dfau,  // [52]
      0xa8c179fcu,  // [53]
      0xacc105e0u,  // [54]
      0xacc10de2u,  // [55]
      0xacc115e4u,  // [56]
      0xacc11de6u,  // [57]
      0xacc125e8u,  // [58]
      0xacc12deau,  // [59]
      0xacc135ecu,  // [60]
      0xacc13deeu,  // [61]
      0xacc145f0u,  // [62]
      0xacc14df2u,  // [63]
      0xacc155f4u,  // [64]
      0xacc15df6u,  // [65]
      0xacc165f8u,  // [66]
      0xacc16dfau,  // [67]
      0xacc175fcu,  // [68]
      0xacc17dfeu,  // [69]
      0xaa1d03efu,  // [70]
      0xa8c179fdu,  // [71]
      0xd65f03c0u,  // [72]
  };

  EXPECT_EQ(0xf9400000u |
                (static_cast<uint32_t>(entry_point_offset / 8) << 10) |
                (static_cast<uint32_t>(THR) << 5) | 5u,
            w[36]);

  for (intptr_t i = 0; i < 73; i++) {
    if (kExpected[i] == 0u) continue;
    EXPECT_EQ(kExpected[i], w[i]);
  }
}

ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdSafepointStubsMatchTheirBytes) {
  CheckSimulatorSafepointStub(StubCode::SimulatorEnterSafepoint(),
                              Thread::EnterSafepoint_entry_point_offset());
  CheckSimulatorSafepointStub(StubCode::SimulatorExitSafepoint(),
                              Thread::ExitSafepoint_entry_point_offset());
}

// Shorebird RunDartOnCPU, 87 instructions / 348 bytes -- the mirror of the
// CPU->Sim body, leaving the simulator to run real Dart. 80 of 87 words are
// identical to theirs; the seven that are not all encode a Thread offset.
//
// The product-vs-release differing set is {25,30,31,66,71,72}, a subset of the
// seven, so the derived set is that plus index 43, which is isolate_ -- stable
// across our own builds but still shifted against theirs.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdRunDartOnCPUMatchesTheirBytes) {
  const Code& stub = StubCode::RunDartOnCPU();
  EXPECT_EQ(static_cast<intptr_t>(348), static_cast<intptr_t>(stub.Size()));
  const uint32_t* w = reinterpret_cast<const uint32_t*>(stub.EntryPoint());

  static const uint32_t kExpected[87] = {
      0xa9bf7bfdu,  // [0]
      0x910003fdu,  // [1]
      0xadbf3feeu,  // [2]
      0xadbf37ecu,  // [3]
      0xadbf2feau,  // [4]
      0xadbf27e8u,  // [5]
      0xa9bf73fbu,  // [6]
      0xa9bf6bf9u,  // [7]
      0xa9bf63f7u,  // [8]
      0xa9bf5bf5u,  // [9]
      0xa9bf53f3u,  // [10]
      0x910003ebu,  // [11]
      0xf9403c2fu,  // [12]
      0xa949d033u,  // [13]
      0xa94ad835u,  // [14]
      0xa94be037u,  // [15]
      0xa94ce839u,  // [16]
      0xa94df03bu,  // [17]
      0xa94ef83du,  // [18]
      0xf9407c30u,  // [19]
      0x9100021fu,  // [20]
      0xad4c2428u,  // [21]
      0xad4d2c2au,  // [22]
      0xad4e342cu,  // [23]
      0xad4f3c2eu,  // [24]
      0u,  // [25]  derived
      0xf100021fu,  // [26]
      0x54000040u,  // [27]
      0xd4200000u,  // [28]
      0xd2400210u,  // [29]
      0u,  // [30]  derived
      0u,  // [31]  derived
      0xad480420u,  // [32]
      0xad490c22u,  // [33]
      0xad4a1424u,  // [34]
      0xad4b1c26u,  // [35]
      0xa9442428u,  // [36]
      0xa9431c26u,  // [37]
      0xa9421424u,  // [38]
      0xa9410c22u,  // [39]
      0xaa0003f0u,  // [40]
      0xa9400420u,  // [41]
      0xd63f0200u,  // [42]
      0u,  // [43]  derived
      0u,  // [44]  derived: LDR x10,[x10,#Isolate::simulator_offset()]
            //   exempt: Shorebird's Isolate has simulator_ at Isolate+0x20;
            //   ours differs (see CpuToSim [7] comment for full rationale)
      0xa9000540u,  // [45]
      0xa9010d42u,  // [46]
      0xa9021544u,  // [47]
      0xa9031d46u,  // [48]
      0xad080540u,  // [49]
      0xad090d42u,  // [50]
      0xad0a1544u,  // [51]
      0xad0b1d46u,  // [52]
      0xf9003d4fu,  // [53]
      0xa909d153u,  // [54]
      0xa90ad955u,  // [55]
      0xa90be157u,  // [56]
      0xa90ce959u,  // [57]
      0xa90df15bu,  // [58]
      0xa90ef95du,  // [59]
      0x910003f0u,  // [60]
      0xf9007d50u,  // [61]
      0xad0c2548u,  // [62]
      0xad0d2d4au,  // [63]
      0xad0e354cu,  // [64]
      0xad0f3d4eu,  // [65]
      0u,  // [66]  derived
      0xf100061fu,  // [67]
      0x54000040u,  // [68]
      0xd4200000u,  // [69]
      0xd2400210u,  // [70]
      0u,  // [71]  derived
      0u,  // [72]  derived
      0x9100021fu,  // [73]
      0x910343fdu,  // [74]
      0xa8c153f3u,  // [75]
      0xa8c15bf5u,  // [76]
      0xa8c163f7u,  // [77]
      0xa8c16bf9u,  // [78]
      0xa8c173fbu,  // [79]
      0xacc127e8u,  // [80]
      0xacc12feau,  // [81]
      0xacc137ecu,  // [82]
      0xacc13feeu,  // [83]
      0x910003bfu,  // [84]
      0xa8c17bfdu,  // [85]
      0xd65f03c0u,  // [86]
  };

  auto ldst_thr = [](uint32_t base, intptr_t off, uint32_t rt) {
    return base | (static_cast<uint32_t>(off / 8) << 10) |
           (static_cast<uint32_t>(THR) << 5) | rt;
  };
  constexpr uint32_t kLdr = 0xf9400000u;
  constexpr uint32_t kStr = 0xf9000000u;
  const intptr_t on_cpu = Thread::dart_state_is_on_cpu_offset();
  const intptr_t csp = Thread::simulator_csp_offset();
  EXPECT_EQ(ldst_thr(kLdr, on_cpu, 16), w[25]);
  EXPECT_EQ(ldst_thr(kStr, on_cpu, 16), w[30]);
  EXPECT_EQ(ldst_thr(kStr, csp, 11), w[31]);
  EXPECT_EQ(ldst_thr(kLdr, compiler::target::Thread::isolate_offset(), 10),
            w[43]);
  // [44] LDR x10,[x10,#Isolate::simulator_offset()] -- exempt: Shorebird's
  // Isolate has simulator_ at Isolate+0x20; ours is at a higher offset.
  // Their value: LDR x10,[x10,#0x20] = 0xF940114A.
  EXPECT_EQ(0xF9400000u | (static_cast<uint32_t>(
                               dart::Isolate::simulator_offset() / 8) << 10) |
                (10u << 5) | 10u,
            w[44]);
  EXPECT_EQ(ldst_thr(kLdr, on_cpu, 16), w[66]);
  EXPECT_EQ(ldst_thr(kStr, on_cpu, 16), w[71]);
  EXPECT_EQ(ldst_thr(kLdr, csp, 16), w[72]);

  for (intptr_t i = 0; i < 87; i++) {
    if (kExpected[i] == 0u) continue;
    EXPECT_EQ(kExpected[i], w[i]);
  }
}

// Resume and ResumeInterpreter are the two stubs on their list that are
// *upstream* stubs -- Resume one Shorebird extended, ResumeInterpreter one it
// left alone. That makes them the only two whose size depends on build
// configuration: upstream's generator emits debug and non-product checks, so a
// release run_vm_tests sees 312 and 60 bytes where their product gen_snapshot
// emits 192 and 52. An earlier version of this test asserted the product sizes
// and failed for that reason, not because anything was wrong with the code.
//
// So these tests pin the Shorebird-specific instructions and nothing else. The
// word-for-word comparison against theirs -- 40 of 48 and 12 of 13, every
// difference a Thread displacement -- is only meaningful between two product
// builds, and belongs to the product-build oracle rather than here.
static intptr_t CountWord(const Code& stub, uint32_t word) {
  const uint32_t* w = reinterpret_cast<const uint32_t*>(stub.EntryPoint());
  const intptr_t n = stub.Size() / 4;
  intptr_t count = 0;
  for (intptr_t i = 0; i < n; i++) {
    if (w[i] == word) count++;
  }
  return count;
}

static uint32_t LdStThr(uint32_t base, intptr_t off, uint32_t rt) {
  return base | (static_cast<uint32_t>(off / 8) << 10) |
         (static_cast<uint32_t>(THR) << 5) | rt;
}

ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdResumeCarriesTheSimulatorDispatch) {
  const Code& stub = StubCode::Resume();
  constexpr uint32_t kLdr = 0xf9400000u;
  constexpr uint32_t kStr = 0xf9000000u;
  const intptr_t pc = Thread::simulator_async_resume_pc_offset();

  // Insertion one: park the resume PC, having checked nothing was parked.
  EXPECT_EQ(static_cast<intptr_t>(1), CountWord(stub, LdStThr(kLdr, pc, 16)));
  EXPECT_EQ(static_cast<intptr_t>(1), CountWord(stub, LdStThr(kStr, pc, 1)));
  // Clear the parked PC on both exits that do not use a resume wrapper:
  // the no-range direct jump and the runtime path for exceptions/deopt.
  // The latter is required so a later resume does not find an occupied slot.
  EXPECT_EQ(static_cast<intptr_t>(2), CountWord(stub, LdStThr(kStr, pc, 31)));
  EXPECT_EQ(
      static_cast<intptr_t>(1),
      CountWord(stub, LdStThr(kLdr,
                              Thread::base_instructions_entry_point_offset(),
                              16)));
  EXPECT_EQ(static_cast<intptr_t>(1),
            CountWord(stub, LdStThr(kLdr, Thread::base_instructions_end_offset(),
                                    16)));
  EXPECT_EQ(static_cast<intptr_t>(1),
            CountWord(stub, LdStThr(kLdr,
                                    Thread::resume_on_cpu_entry_point_offset(),
                                    16)));
  EXPECT_EQ(
      static_cast<intptr_t>(1),
      CountWord(stub, LdStThr(kLdr,
                              Thread::resume_on_simulator_entry_point_offset(),
                              16)));
}

// ResumeInterpreter needed no work at all, which is worth pinning because it was
// twice recorded as "cannot be transcribed, needs a new runtime entry" and it is
// neither: an upstream stub calling an upstream runtime entry, already matching
// theirs 12 of 13 words.
ISOLATE_UNIT_TEST_CASE(StubCode_ShorebirdResumeInterpreterAlreadyMatches) {
  const Code& stub = StubCode::ResumeInterpreter();
  EXPECT_EQ(static_cast<intptr_t>(1),
            CountWord(stub,
                      LdStThr(0xf9400000u,
                              Thread::ResumeInterpreter_entry_point_offset(),
                              5)));
  EXPECT_EQ(static_cast<intptr_t>(1),
            CountWord(stub, 0xd2800064u));  // mov x4, #0x3 -- three arguments
}

// The Sim->CPU config must report the real stub, not the empty range that stood in while
// no stub existed. With a real range, EnsureStubPage maps a page and AllocateMetadata can
// hand out a pad. This is also what puts a live reference from wrapper.cc into StubCode,
// which is what stops the linker discarding wrapper.cc entirely.
ISOLATE_UNIT_TEST_CASE(WrapperAllocator_UsesTheRealSimToCpuStub) {
  using Layout = WrapperAllocator::Layout;
  const Layout l = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();

  uword code_start = 0;
  uword code_end = 0;
  l.get_stub_code_range(code_start, code_end);
  EXPECT(code_start != 0);
  EXPECT_EQ(StubCode::TransitionDartToCpuIfNeeded().EntryPoint(), code_start);
  EXPECT_EQ(static_cast<uword>(StubCode::TransitionDartToCpuIfNeeded().Size()),
            l.CodeSize());

  WrapperAllocator allocator(l);
  void* metadata = allocator.AllocateMetadata();
  EXPECT(metadata != nullptr);
  const uword wrapper = allocator.WrapperOfMetadata(metadata);
  uword target = 0;
  EXPECT(allocator.ContainsEntryPoint(wrapper, &target));
}

}  // namespace shorebird
}  // namespace dart
