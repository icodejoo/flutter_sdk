#if defined(__aarch64__)
// Copyright (c) 2026 flutter_hot_patcher. BSD license.
//
// CPU -> Simulator trampoline template (C2).
//
// C1 emitted this code at runtime and mprotected it to RX. macOS permits that;
// iOS does not, which is the whole reason DuplicateRX/vm_remap exists. So the
// template has to live in code that is already in the signed __TEXT. Upstream
// solves the same problem by taking its template from a StubCodeCompiler stub
// (StubCode::FfiCallbackTrampoline); we use a plain assembly file instead,
// which keeps the change out of the global stub list and out of snapshots.
//
// Layout, mirroring FfiCallbackMetadata:
//
//   _SimBridgeTemplateStart:
//       trampoline 0:  adr x9, #0      ; x9 = my own address
//                      b   body
//       trampoline 1:  adr x9, #0
//                      b   body
//       ...            (kSimBridgeTrampolineCount of them, 8 bytes each)
//   body:
//       adr  x10, _SimBridgeTemplateStart   ; start of *this copy* of the
//                                           ; template, PC-relative
//       add  x10, x10, #(RW offset)         ; -> helper pointer slot
//       ldr  x11, [x10]
//       mov  x4, x9                         ; identity, as 5th argument
//       br   x11
//
// Every trampoline is byte-identical, so the page duplicates cleanly and a
// trampoline's identity is purely its address. `adr` is PC-relative, so after
// vm_remap each copy resolves to its own region.
//
// The RW offset must match SimBridge::EnterFnOffset() in sim_bridge.h. It is
// asserted at runtime in SimBridge::EnsureTemplateLocked.

// 2048 trampolines = 16 KB = one page on macOS/iOS arm64.
#define TRAMPOLINE_COUNT 2048

// Must equal SimBridge::EnterFnOffset() (= kRXSize = 2 * 16 KB).
#define ENTER_FN_OFFSET 32768

.text
.align 14                      // 16 KB, so the template starts page-aligned.

#if defined(__APPLE__)
#define C_SYMBOL(name) _##name
#else
#define C_SYMBOL(name) name
#endif

.globl C_SYMBOL(SimBridgeTemplateStart)
C_SYMBOL(SimBridgeTemplateStart):
1:

.rept TRAMPOLINE_COUNT
    adr x9, .                  // x9 = address of this trampoline
    b   2f
.endr

.globl C_SYMBOL(SimBridgeTemplateBody)
C_SYMBOL(SimBridgeTemplateBody):
2:
    // x10 = start of this copy of the template (PC-relative, so it follows the
    // copy after vm_remap rather than pointing back at the original).
    adr  x10, 1b
    // x10 -> the helper pointer slot in the RW half.
    add  x10, x10, #(ENTER_FN_OFFSET >> 12), lsl #12
    ldr  x11, [x10]
    // Pass the trampoline's own address as the 5th argument; x0-x3 carry the
    // caller's arguments through untouched.
    mov  x4, x9
    br   x11

.globl C_SYMBOL(SimBridgeTemplateEnd)
C_SYMBOL(SimBridgeTemplateEnd):

#endif  // defined(__aarch64__)
