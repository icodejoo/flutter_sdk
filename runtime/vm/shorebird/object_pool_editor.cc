// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/object_pool_editor.h"

#if defined(TARGET_ARCH_ARM64) && !defined(DART_PRECOMPILED_RUNTIME)

#include <string.h>

#include "platform/utils.h"
#include "vm/compiler/assembler/assembler.h"
#include "vm/compiler/assembler/disassembler.h"
#include "vm/compiler/runtime_api.h"
#include "vm/constants.h"
#include "vm/os.h"

namespace dart {

using compiler::Assembler;
using compiler::kDWord;
using compiler::kEightBytes;
using compiler::kQWord;
using compiler::kSWord;

// The pool pointer register, 27 on arm64. Their code compares against the bare
// number throughout (`cmp w23, #0x1b`).
static constexpr uint32_t kPP = static_cast<uint32_t>(PP);
// The assembler's scratch register, 16. LoadDoubleWordFromPoolIndex and
// StoreWordToPoolIndex use it to hold a computed base.
static constexpr uint32_t kTMP = static_cast<uint32_t>(TMP);

// The instruction fields, as unsigned so that masking a uint32_t instruction
// word does not go through int. Named for the architectural bit they are, which
// is how the recon reads them.
static constexpr uint32_t kV = static_cast<uint32_t>(B26);   // FP/SIMD
static constexpr uint32_t kL = static_cast<uint32_t>(B22);   // load, not store
static constexpr uint32_t kOpc1 = static_cast<uint32_t>(B23);  // FP size high
static constexpr uint32_t kScaled = static_cast<uint32_t>(B24);

// `add Xd, Xn, #imm12{, lsl 12}`, 64-bit. B31 | AddSubImmFixed is 0x91000000.
static constexpr uint32_t kAddImm64Fixed = 0x91000000;
// Rd == TMP, everything else about the register fields unconstrained.
static constexpr uint32_t kAddImm64RdTmpMask = 0x9f00001f;
// Rn == PP.
static constexpr uint32_t kAddImm64RnPPMask = 0x9f0003e0;

static int32_t ElementOffset(int64_t index) {
  return static_cast<int32_t>(compiler::target::ObjectPool::element_offset(
      static_cast<intptr_t>(index)));
}

// The inverse of element_offset. Their binary encodes this twice, once as
// `(0xFFFFFFFE20000000 + ((off - 1) << 29)) >> 32` and once as a
// subtract-and-shift ladder; both work out to the division below with C's
// truncation towards zero, including for offsets under the header size, which
// come out negative. The recon's instruction is to write the division rather
// than either piece of bit magic.
static int64_t IndexFromElementOffset(uint32_t offset) {
  return (static_cast<int64_t>(offset) -
          compiler::target::ObjectPool::element_offset(0)) /
         static_cast<int64_t>(compiler::target::kWordSize);
}

// Classify a single-instruction load or store whose byte offset has already
// been reconstructed from the instructions before it, and convert that offset
// to a pool index. Their LoadStoreFromSingle at 0x1001a2a94; the two calls to
// it are followed by `mov x8, x1`, which is what proves it returns the pair.
static ObjectPoolOp LoadStoreFromSingle(const Instr& instr, uint32_t offset) {
  const uint32_t bits = static_cast<uint32_t>(instr.InstructionBits());
  const int64_t index = IndexFromElementOffset(offset);
  if ((bits & kV) == 0) {
    // Integer: the L bit says load or store.
    return {index, (bits & kL) != 0 ? kObjectPoolOpLoadWord
                                     : kObjectPoolOpStoreWord};
  }
  switch (bits >> 30) {
    case 0:
      return {index, kObjectPoolOpLoadQuad};
    case 2:
      return {index, kObjectPoolOpLoadFloat};
    case 3:
      return {index, kObjectPoolOpLoadDouble};
    default:
      // size == 1, a 16-bit FP access. Their line 51.
      UNREACHABLE();
  }
}

// `add Xd, Xn, #imm12{, lsl 12}`: fold the immediate into [offset].
//
// The two-bit shift field above 1 is not a valid 64-bit add, and both of their
// pair paths decline it (0x1001a2890 and 0x1001a2994) rather than masking it
// off. The single path does not check it at all -- see the call site.
static bool AccumulateAddImmediate(uint32_t add_instr, uint32_t* offset) {
  const uint32_t sh = (add_instr >> kImm12ShiftShift) & 3;
  if (sh > 1) return false;
  const uint32_t imm12 = (add_instr >> kImm12Shift) & 0xfff;
  *offset += (sh != 0) ? (imm12 << 12) : imm12;
  return true;
}

// The three shapes LoadDoubleWordFromPoolIndex can emit:
//
//   ldp Xt1, Xt2, [PP, #imm7]
//   add TMP, PP, #imm{, lsl 12}               ; ldp Xt1, Xt2, [TMP, #imm7]
//   add TMP, PP, #imm{, lsl 12} ; add TMP, TMP, #imm{, lsl 12} ; ldp [TMP,#imm7]
//
// Its two remaining branches -- the movz/movk/add/ldp form, four instructions
// wide -- are not recognised, in their decoder either.
static bool DetectPair(uword pc,
                       ObjectPoolOp& op,
                       uword limit,
                       uint32_t instr) {
  // 64-bit LDP, signed-offset form. Written as the literal mask and value their
  // code uses: the LDP constant in constants_arm64.h does not carry bit 24,
  // which is what selects the signed-offset addressing mode.
  if ((instr & 0xfb400000) != 0xa9400000) return false;
  const uint32_t rn = (instr >> kRnShift) & 0x1f;
  // imm7 read unsigned, as theirs does, although the field is architecturally
  // signed. A negative displacement off PP is not a pool access.
  uint32_t offset = ((instr >> kImm7Shift) & 0x7f) * 8;

  if (rn == kTMP) {
    if (pc - Instr::kInstrSize < limit) return false;
    const uint32_t prev =
        *reinterpret_cast<const uint32_t*>(pc - Instr::kInstrSize);
    if ((prev & kAddImm64RdTmpMask) != (kAddImm64Fixed | kTMP)) return false;
    if (!AccumulateAddImmediate(prev, &offset)) return false;
    const uint32_t prev_rn = (prev >> kRnShift) & 0x1f;
    if (prev_rn == kTMP) {
      // The three-instruction form. Note the Rd field is not checked on this
      // one, only Rn == PP.
      if (pc - 2 * Instr::kInstrSize < limit) return false;
      const uint32_t prev2 =
          *reinterpret_cast<const uint32_t*>(pc - 2 * Instr::kInstrSize);
      if ((prev2 & kAddImm64RnPPMask) !=
          (kAddImm64Fixed | (kPP << kRnShift))) {
        return false;
      }
      if (!AccumulateAddImmediate(prev2, &offset)) return false;
    } else if (prev_rn != kPP) {
      return false;
    }
  } else if (rn != kPP) {
    return false;
  }

  op.index = IndexFromElementOffset(offset);
  op.kind = kObjectPoolOpLoadDoubleWord;
  return true;
}

// A single load or store. Two addressing modes reach the object pool: the
// unsigned scaled-offset form, optionally preceded by an `add` off PP, and the
// register-offset form, whose index register is loaded by a movz or a
// movz/movk pair.
static bool DetectSingle(uword pc,
                         ObjectPoolOp& op,
                         uword limit,
                         uint32_t instr) {
  const uint32_t size = instr >> 30;
  // An integer pool access is always a whole word.
  if ((instr & kV) == 0 && size != 3) return false;
  // B23 extends the FP size field; set, it means 128-bit, so the scale is 4.
  const uint32_t scale = ((instr & kOpc1) != 0) ? 4 : size;

  if ((instr & kScaled) != 0) {
    // Unsigned scaled offset.
    uint32_t offset = ((instr >> kImm12Shift) & 0xfff) << scale;
    const uint32_t rn = (instr >> kRnShift) & 0x1f;
    if (rn != kPP) {
      // add Xd, PP, #imm ; ldr Xt, [Xd, #imm12]
      if (pc - Instr::kInstrSize < limit) return false;
      const uint32_t prev =
          *reinterpret_cast<const uint32_t*>(pc - Instr::kInstrSize);
      if ((prev & kAddImm64RnPPMask) != (kAddImm64Fixed | (kPP << kRnShift))) {
        return false;
      }
      if (((prev >> kRdShift) & 0x1f) != rn) return false;
      // Reproduced as they have it, including what looks like a latent
      // assumption (recon (c)6): the shift field is not consulted here, so the
      // immediate is taken as always shifted left by 12. Their two pair paths
      // do check it. Whether that is a bug or guaranteed by construction is
      // undetermined, so it is not "fixed" here.
      offset |= (prev << 2) & 0xfff000;
      op = LoadStoreFromSingle(*Instr::At(pc), offset);
      return true;
    }
    int32_t kind;
    if ((instr & kV) != 0) {
      switch (size) {
        case 0:
          kind = kObjectPoolOpLoadQuad;
          break;
        case 2:
          kind = kObjectPoolOpLoadFloat;
          break;
        case 3:
          kind = kObjectPoolOpLoadDouble;
          break;
        default:
          // size == 1, a 16-bit FP access. Their line 51 again.
          UNREACHABLE();
      }
    } else {
      kind = ((instr & kL) != 0) ? kObjectPoolOpLoadWord
                                  : kObjectPoolOpStoreWord;
    }
    op.index = IndexFromElementOffset(offset);
    op.kind = kind;
    return true;
  }

  // Register offset: bits 11:10 are 0b10 and Rn is PP.
  if ((instr & 0xfe0) != 0xb60) return false;
  if (pc - Instr::kInstrSize < limit) return false;
  const uint32_t prev =
      *reinterpret_cast<const uint32_t*>(pc - Instr::kInstrSize);
  if ((prev & static_cast<uint32_t>(MoveWideMask)) !=
      static_cast<uint32_t>(MoveWideFixed)) {
    return false;
  }
  // The move's destination has to be the load's index register...
  if (((prev >> kRdShift) & 0x1f) != ((instr >> 16) & 0x1f)) return false;
  // ...and, for an integer access, also its destination: LoadWordFromPoolIndex
  // materialises the offset in the register it is about to load into.
  if ((instr & kV) == 0 &&
      ((prev >> kRdShift) & 0x1f) != ((instr >> kRtShift) & 0x1f)) {
    return false;
  }

  switch ((prev >> 29) & 3) {
    case 2: {  // movz
      // hw must be zero: a single movz covers only the low 16 bits.
      if ((prev & (3 << kHWShift)) != 0) return false;
      op = LoadStoreFromSingle(*Instr::At(pc), (prev >> 5) & 0xffff);
      return true;
    }
    case 3: {  // movk, paired with the movz before it
      if (((prev >> kHWShift) & 3) != 1) return false;
      if (pc - 2 * Instr::kInstrSize < limit) return false;
      const uint32_t prev2 =
          *reinterpret_cast<const uint32_t*>(pc - 2 * Instr::kInstrSize);
      // MOVZ with hw == 0. Their mask stops at bit 30, so the sf bit is not
      // checked.
      if ((prev2 & 0x7fe00000) != 0x52800000) return false;
      if (((prev2 >> kRdShift) & 0x1f) != ((prev >> kRdShift) & 0x1f)) {
        return false;
      }
      const uint32_t offset =
          ((prev2 >> 5) & 0xffff) | (((prev >> 5) & 0xffff) << 16);
      op = LoadStoreFromSingle(*Instr::At(pc), offset);
      return true;
    }
    default:
      return false;
  }
}

bool DetectObjectPoolOp(uword pc, ObjectPoolOp& op, uword limit, int*) {
  const uint32_t instr = *reinterpret_cast<const uint32_t*>(pc);
  // LoadStoreRegMask / LoadStoreRegFixed, and then: not an FP/SIMD store.
  // There is no StoreS/D/QToPoolIndex, so V set with L clear can never be a
  // pool access.
  if ((instr & static_cast<uint32_t>(LoadStoreRegMask)) ==
          static_cast<uint32_t>(LoadStoreRegFixed) &&
      (instr & (kV | kL)) != kV) {
    // Their code branches into the pair decoder on every failure here rather
    // than returning. It can never succeed: the pair test needs bit 28 clear
    // and every load/store-register encoding has it set. So this returns.
    return DetectSingle(pc, op, limit, instr);
  }
  return DetectPair(pc, op, limit, instr);
}

intptr_t ObjectPoolEditor::InstructionCountNoPadding(const ObjectPoolOp& op) {
  const int32_t offset = ElementOffset(op.index);
  switch (op.kind) {
    case kObjectPoolOpLoadWord:
    case kObjectPoolOpStoreWord:
      return Assembler::InstructionCountForLoadStoreFromOffset(
          offset, kEightBytes, compiler::Address::Offset);
    case kObjectPoolOpLoadDoubleWord:
      return Assembler::InstructionCountForLoadStoreFromOffset(
          offset, kEightBytes, compiler::Address::PairOffset);
    case kObjectPoolOpLoadFloat:
      return Assembler::InstructionCountForLoadStoreFromOffset(
          offset, kSWord, compiler::Address::Offset);
    case kObjectPoolOpLoadDouble:
      return Assembler::InstructionCountForLoadStoreFromOffset(
          offset, kDWord, compiler::Address::Offset);
    case kObjectPoolOpLoadQuad:
      return Assembler::InstructionCountForLoadStoreFromOffset(
          offset, kQWord, compiler::Address::Offset);
    case kObjectPoolOpNone:
      UNREACHABLE();  // Their line 525.
    default:
      UNREACHABLE();  // Their line 527.
  }
}

// Emit, into [assembler], an object pool access that reads op.index, uses the
// same destination register as the sequence ending at [pc], and occupies the
// same three-instruction footprint.
//
// [pc] addresses the last instruction of the *original* sequence. op.index is
// the *target* index and need not be the one at [pc] -- that difference is the
// whole point of the file.
static void AssembleReplacement(Assembler* assembler,
                                const ObjectPoolOp& op,
                                uword pc) {
  // A validity gate and nothing more: the result is never read. Every arm
  // re-reads the register fields straight out of the instruction word, which
  // is provable -- after the branch at 0x1001a2e30 no arm touches the stack
  // slot the detected op was written to.
  ObjectPoolOp detected = {};
  if (!DetectObjectPoolOp(pc, detected, /*limit=*/0)) {
    Disassembler::Disassemble(pc - 8, pc + 0x1c);
    FATAL("Failed to detect object pool load at 0x%lx\n",
          static_cast<unsigned long>(pc));  // NOLINT: their format string.
  }

  const int32_t offset = ElementOffset(op.index);
  const intptr_t index = static_cast<intptr_t>(op.index);
  const uint32_t instr = *reinterpret_cast<const uint32_t*>(pc);
  const uint32_t rt = (instr >> kRtShift) & 0x1f;

  switch (op.kind) {
    case kObjectPoolOpNone:
      UNREACHABLE();  // Their line 419.
    case kObjectPoolOpLoadWord: {
      const Register dst = static_cast<Register>(rt);
      const uint32_t rn = (instr >> kRnShift) & 0x1f;
      // Which emitter produced the original, decided by its base register.
      // LoadWordFromPoolIndex's multi-instruction form uses the destination
      // itself as the scratch (add dst, PP, #hi ; ldr dst, [dst, #lo]), and its
      // one-instruction form loads straight off PP. Anything else went through
      // the assembler's scratch, which is what Load/LoadFromOffset uses. So the
      // branch picks the emitter that reproduces the original register usage.
      if (rn == rt || rn == kPP) {
        assembler->PadLoadStore(
            [&]() { assembler->LoadWordFromPoolIndex(dst, index, PP); }, PP,
            offset, kEightBytes, compiler::Address::Offset);
      } else {
        // Not padded here, and not padded in their code either: this arm is a
        // tail call. In their build LoadFromOffset reaches PadLoadStore through
        // Assembler::Load, which is one of the nineteen upstream emitters they
        // route through it. This fork does not make that change, so this arm
        // emits its natural length. It is the one place where the fixed
        // footprint does not hold here.
        assembler->LoadFromOffset(dst, PP, offset, kEightBytes);
      }
      break;
    }
    case kObjectPoolOpStoreWord: {
      const Register src = static_cast<Register>(rt);
      assembler->PadLoadStore(
          [&]() { assembler->StoreWordToPoolIndex(src, index, PP); }, PP,
          offset, kEightBytes, compiler::Address::Offset);
      break;
    }
    case kObjectPoolOpLoadDoubleWord: {
      const Register lower = static_cast<Register>(rt);
      const Register upper = static_cast<Register>((instr >> 10) & 0x1f);
      assembler->PadLoadStore(
          [&]() { assembler->LoadDoubleWordFromPoolIndex(lower, upper, index); },
          PP, offset, kEightBytes, compiler::Address::PairOffset);
      break;
    }
    case kObjectPoolOpLoadFloat: {
      const VRegister dst = static_cast<VRegister>(rt);
      assembler->PadLoadStore(
          [&]() { assembler->LoadSFromOffset(dst, PP, offset); }, PP, offset,
          kSWord, compiler::Address::Offset);
      break;
    }
    case kObjectPoolOpLoadDouble: {
      const VRegister dst = static_cast<VRegister>(rt);
      assembler->PadLoadStore(
          [&]() { assembler->LoadDFromOffset(dst, PP, offset); }, PP, offset,
          kDWord, compiler::Address::Offset);
      break;
    }
    case kObjectPoolOpLoadQuad: {
      const VRegister dst = static_cast<VRegister>(rt);
      assembler->PadLoadStore(
          [&]() { assembler->LoadQFromOffset(dst, PP, offset); }, PP, offset,
          kQWord, compiler::Address::Offset);
      break;
    }
    default:
      // A kind outside 0..6 falls out of their switch and returns silently.
      break;
  }
}

bool ObjectPoolEditor::Edit(uword start,
                            uword end,
                            const intptr_t* index_mapping,
                            intptr_t mapping_length) {
  static constexpr intptr_t kFootprint =
      Assembler::kObjectPoolLoadStoreMinInstructionCount;
  static constexpr intptr_t kFootprintBytes = kFootprint * Instr::kInstrSize;
  const uint32_t kNop = static_cast<uint32_t>(Instr::kNopInstruction);

  bool ok = true;
  for (uword pc = start; pc < end; pc += Instr::kInstrSize) {
    ObjectPoolOp op = {};
    if (!DetectObjectPoolOp(pc, op, /*limit=*/start)) continue;

    const intptr_t count = InstructionCountNoPadding(op);
    // pc is the last instruction of the sequence, so it begins here.
    const uword sequence = pc - (count - 1) * Instr::kInstrSize;
    // The rest of the footprint has to be padding. If it is not, the twelve
    // bytes at [sequence] are not this access's to overwrite.
    bool padded = true;
    for (intptr_t i = 0; i < kFootprint - count; i++) {
      const uword at = pc + (i + 1) * Instr::kInstrSize;
      if (at >= end || *reinterpret_cast<const uint32_t*>(at) != kNop) {
        padded = false;
        break;
      }
    }
    if (!padded) {
      // Whether theirs reports this or is fatal is undetermined -- the recon
      // could not tell which the branch at 0x1000bc7a8 leads to. Both agree on
      // the part that matters, which is that the site is not rewritten; the
      // survivable one is chosen here.
      OS::PrintErr(
          "Object pool access at 0x%" Px
          " is %" Pd " instructions and is not padded to %" Pd "\n",
          pc, count, kFootprint);
      ok = false;
      continue;
    }

    if (op.index < 0 || op.index >= mapping_length) {
      // Theirs indexes the table without a visible check. A pool index outside
      // it means the detection was a false positive, and there is nothing safe
      // to do with it, so it is declined. The check is ours.
      OS::PrintErr("Object pool access at 0x%" Px " reads index %" Pd64
                   ", outside the %" Pd "-entry mapping\n",
                   pc, op.index, mapping_length);
      ok = false;
      continue;
    }
    const intptr_t new_index = index_mapping[op.index];

    Assembler assembler(/*object_pool_builder=*/nullptr,
                        /*far_branch_level=*/0);
    // The pool-index emitters assert this. Inferred, not proven: what their
    // image writer sets is a bool at offset 0x89 into the Assembler.
    assembler.set_constant_pool_allowed(true);

    if (new_index == op.index) {
      // Their standing self-check. Re-assembling an access that is not moving
      // has to reproduce the bytes already there, because the same emitters
      // produced them during AOT compilation.
      AssembleReplacement(&assembler, op, pc);
      const intptr_t size = assembler.CodeSize();
      const uword assembled = assembler.CodeAddress(0);
      if (memcmp(reinterpret_cast<const void*>(assembled),
                 reinterpret_cast<const void*>(sequence),
                 Utils::Minimum(size, kFootprintBytes)) != 0) {
        OS::PrintErr("Expected:\n");
        Disassembler::Disassemble(assembled, assembled + size);
        OS::PrintErr("Actual:\n");
        Disassembler::Disassemble(sequence, sequence + kFootprintBytes);
        ok = false;
      }
      continue;
    }

    // Moving it. Patched in place, over the footprint the padding guarantees:
    // no relocation, no re-layout.
    //
    // Theirs decodes the sequence a second time here, with limit 0, and uses
    // that result's kind. A smaller limit only ever admits more, so the second
    // decode cannot disagree with the first; the recon's own instruction about
    // their duplicated InstructionCountNoPadding calls applies, and it is not
    // reproduced.
    const ObjectPoolOp target = {new_index, op.kind};
    AssembleReplacement(&assembler, target, pc);
    memcpy(reinterpret_cast<void*>(sequence),
           reinterpret_cast<const void*>(assembler.CodeAddress(0)),
           assembler.CodeSize());

    // Read back what was just written. THIS CHECK IS OURS -- the recon shows a
    // bare memcpy here, and their standing self-check above only fires when the
    // index did not change, which is to say it covers exactly the accesses that
    // were NOT rewritten. Without this the moved ones have no byte-level judge
    // at all: on the fixture that first exercised them, 592 sites moved and the
    // only evidence they moved correctly was that the linker's stage counts
    // matched theirs, which says nothing about the bytes.
    //
    // The position is found the way the VM's own readers find it -- step back
    // over the padding from the end of the footprint -- rather than from
    // InstructionCountNoPadding. That matters twice over. The counter and the
    // emitters are known to disagree by one for two operand ranges (see
    // ObjectPoolEditor_CountFollowsPrepareLargeOffset), so deriving the
    // position from the counter would turn a known benign divergence into a
    // false alarm. And it makes this check the exact invariant that matters:
    // what the editor writes must be what InstructionPattern reads back, which
    // is the contract SkipBackOverObjectPoolLoadPadding depends on.
    uword after = sequence + kFootprintBytes;
    while (after > sequence &&
           *reinterpret_cast<const uint32_t*>(after - Instr::kInstrSize) ==
               kNop) {
      after -= Instr::kInstrSize;
    }
    ObjectPoolOp readback = {};
    if (after == sequence ||
        !DetectObjectPoolOp(after - Instr::kInstrSize, readback,
                            /*limit=*/sequence) ||
        readback.index != new_index || readback.kind != op.kind) {
      OS::PrintErr("Object pool access at 0x%" Px " was rewritten to index %" Pd
                   " but reads back as index %" Pd64 " kind %d\n",
                   pc, new_index, readback.index, readback.kind);
      ok = false;
    }
  }
  return ok;
}

}  // namespace dart

#endif  // defined(TARGET_ARCH_ARM64) && !defined(DART_PRECOMPILED_RUNTIME)
