// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_VM_SHOREBIRD_OBJECT_POOL_EDITOR_H_
#define RUNTIME_VM_SHOREBIRD_OBJECT_POOL_EDITOR_H_

#include "vm/allocation.h"
#include "vm/globals.h"

namespace dart {

// Shorebird's object_pool_editor.cc, recovered by disassembling their shipped
// gen_snapshot_arm64. The full recon, with every address, is in
// spikes/shorebird_linkinfo_oracle/OBJECT_POOL_EDITOR_RECON.md; the private
// file name string sits at 0x1004bfd5e in their binary.
//
// What the file is for. Linking a patch against a base snapshot moves object
// pool entries around, so code that reads entry 40 in the base may have to read
// entry 41 in the patch. Rewriting the *code* is only possible if the rewrite
// does not change its length -- otherwise every branch after it would have to
// move. Shorebird makes that true by giving every object pool access a fixed
// three-instruction footprint (Assembler::PadLoadStore, in the upstream arm64
// assembler), and then patching accesses in place with a plain memcpy. There is
// no relocation and no re-layout.
//
// Four functions, all confirmed by their mangled names in `nm`:
//
//   DetectObjectPoolOp                        0x1001a2720, 884 B
//   LoadStoreFromSingle              (static) 0x1001a2a94, 192 B
//   ObjectPoolEditor::InstructionCountNoPadding
//                                             0x1001a2b54, 420 B
//   AssembleReplacement              (static) 0x1001a2de8, 1016 B
//
// The two static ones have internal linkage and live in the .cc. What is *not*
// recovered is the walk that drives them: it is fully inlined into upstream's
// ImageWriter::Write, with no surviving symbol, so its name and signature are
// ours (see Edit below). Their loop's shape is recovered; the old-index to
// new-index table it consumes is not -- who owns it, and how it relates to
// ObjectPoolMappingsAggregator::GetBestMapping, is undetermined (recon (c)5).
// That is why nothing in this tree calls Edit from the image writer yet: the
// input does not exist, and Shorebird's companion change -- routing the
// nineteen upstream emitters through PadLoadStore so that snapshots come out
// padded in the first place -- is not made here either.
//
// ⚠️ Every encoding below is arm64. The implementation is compiled only for
// TARGET_ARCH_ARM64.

// What kind of object pool access a detected sequence is. The values are proven
// rather than guessed: each arm of their AssembleReplacement installs a
// distinct std::function vtable, and the vtable's operator() slot demangles to
// a name that spells out the Assembler method being called. These C++
// identifiers are ours; the numbers are theirs.
enum ObjectPoolOpKind : int32_t {
  // Not a pool access. Reaching AssembleReplacement or
  // InstructionCountNoPadding with this is UNREACHABLE in their code too
  // (their lines 419 and 525).
  kObjectPoolOpNone = 0,
  kObjectPoolOpLoadWord = 1,        // Assembler::LoadWordFromPoolIndex
  kObjectPoolOpStoreWord = 2,       // Assembler::StoreWordToPoolIndex
  kObjectPoolOpLoadDoubleWord = 3,  // Assembler::LoadDoubleWordFromPoolIndex
  kObjectPoolOpLoadFloat = 4,       // Assembler::LoadSFromOffset
  kObjectPoolOpLoadDouble = 5,      // Assembler::LoadDFromOffset
  kObjectPoolOpLoadQuad = 6,        // Assembler::LoadQFromOffset
};

// Their layout, from the stores DetectObjectPoolOp makes into it
// (`str x0,[x1]` then `str w8,[x1,#0x8]`) and from its caller zeroing exactly
// twelve bytes before the call.
struct ObjectPoolOp {
  int64_t index;
  int32_t kind;
};

// Decode the object pool access ending at [pc], walking backwards for the
// instructions that built up the offset. [pc] is the *last* instruction of the
// sequence -- the load or store itself -- and [limit] is an inclusive lower
// bound: a sequence that would need to read below it is declined rather than
// read.
//
// The fourth parameter is in their mangled name and is never read anywhere in
// the 884 bytes of their implementation -- no reference to x3 exists, and both
// of their call sites pass three arguments. LLVM only eliminates a dead
// argument, so it is unused in their source as well. What it was meant to be is
// undetermined (recon (c)1), so it is declared and ignored here too rather than
// given an invented meaning.
bool DetectObjectPoolOp(uword pc,
                        ObjectPoolOp& op,
                        uword limit,
                        int* unused = nullptr);

// AllStatic because their class has no constructor, destructor or field symbol
// anywhere in the binary -- but that is absence of evidence, not evidence: it
// would look the same if the class had state and were always inlined. Likewise
// whether InstructionCountNoPadding is a static member is undetermined (recon
// (c)2): the observed ABI takes the index in x0 and the kind in w1 with no
// `this`, which both a static member and a non-static one with an unused
// `this` compile to.
class ObjectPoolEditor : public AllStatic {
 public:
  // How many instructions this access occupies before padding. Their five
  // switch arms and the exact OperandSize / AddressType each passes are
  // recovered; for kinds 1, 2 and 3 the helper was inlined and constant-folded,
  // which is a compiler artifact and is deliberately not reproduced.
  static intptr_t InstructionCountNoPadding(const ObjectPoolOp& op);

  // Walk [start, end) -- an Instructions payload -- and, for every object pool
  // access in it, either move it to the index [index_mapping] gives or, when
  // the mapping leaves it alone, re-assemble it and check it comes out byte for
  // byte identical to what is already there.
  //
  // That second half is their own standing self-check, and it is the closest
  // thing to a free oracle this file has: it compares this decoder and these
  // emitters against code the same emitters produced during AOT compilation.
  // Its failure output is theirs, "Expected:\n" and "Actual:\n", each of which
  // occurs exactly once in their binary.
  //
  // Returns false if any self-check failed or any site had to be declined.
  // The name is ours: theirs did not survive as a symbol.
  static bool Edit(uword start,
                   uword end,
                   const intptr_t* index_mapping,
                   intptr_t mapping_length);
};

}  // namespace dart

#endif  // RUNTIME_VM_SHOREBIRD_OBJECT_POOL_EDITOR_H_
