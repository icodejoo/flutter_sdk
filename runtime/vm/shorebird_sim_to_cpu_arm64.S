#if defined(__aarch64__)
// Copyright (c) 2025 flutter_hot_patcher. BSD license.
// SimulatorToCPU shim for arm64.
//
// Calling convention in:
//   x0  = target (native Dart function entry point)
//   x1  = simulated r0 (first Dart arg)
//   x2  = simulated r1
//   x3  = simulated r2
//   x4  = simulated r3
//   x5  = simulated r4
//   x6  = simulated r5
//   x7  = simulated r6
//   [sp+0]  = simulated r7 (8th Dart arg)
//   [sp+8]  = thr (Thread pointer, goes into x26)
//   [sp+16] = pp  (ObjectPool pointer, goes into x27)
//
// On return: x0 = return value from native function.

.globl _ShorebirdSimToCpuCall
.align 4
_ShorebirdSimToCpuCall:
    // Prologue: save callee-saved registers we will clobber (x19, x26, x27, lr)
    stp x26, x27, [sp, #-32]!
    stp x19, x20, [sp, #16]

    // Save target in x19 (callee-saved)
    mov x19, x0

    // Shift argument registers: simulated r0..r6 were in x1..x7, move to x0..x6
    mov x0, x1
    mov x1, x2
    mov x2, x3
    mov x3, x4
    mov x4, x5
    mov x5, x6
    mov x6, x7

    // Load r7 from original stack (now at sp+32 because we pushed 32 bytes)
    ldr x7, [sp, #32]

    // Load thr and pp from original stack
    ldr x26, [sp, #40]   // Thread pointer -> x26 (THR)
    ldr x27, [sp, #48]   // ObjectPool ptr -> x27 (PP)

    // Call the native Dart function
    blr x19

    // Epilogue: restore callee-saved registers
    ldp x19, x20, [sp, #16]
    ldp x26, x27, [sp], #32
    ret

// Alias without leading underscore for Linux/ELF (arm64 only)
#if defined(__aarch64__)
.globl ShorebirdSimToCpuCall
ShorebirdSimToCpuCall:
    b _ShorebirdSimToCpuCall
#endif
#endif  // __aarch64__
