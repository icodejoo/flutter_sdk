// Copyright (c) 2019, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_BIN_ELF_LOADER_H_
#define RUNTIME_BIN_ELF_LOADER_H_

#include "../include/dart_api.h"

typedef struct {
} Dart_LoadedElf;

/// Load an ELF object from a file.
///
/// On success, return a handle to the library which may be used to close it
/// in Dart_UnloadELF. On error, returns 'nullptr' and sets 'error'. The error
/// string should not be 'free'-d.
///
/// `file_offset` may be non-zero to read an ELF object embedded inside another
/// type of file.
///
/// Look up the Dart snapshot symbols "_kVmSnapshotData",
/// "_kVmSnapshotInstructions", "_kVmIsolateData" and "_kVmIsolateInstructions"
/// into the respectively named out-parameters.
///
/// Dart_LoadELF_Fd takes ownership of the file descriptor. Dart_LoadELF_Memory
/// does not take ownership of the memory, but borrows it for the duration of
/// the call. The memory can be release as soon as Dart_LoadELF_Memory returns.
#if defined(__Fuchsia__) || defined(__linux__) || defined(__FreeBSD__)
DART_EXPORT Dart_LoadedElf* Dart_LoadELF_Fd(int fd,
                                            uint64_t file_offset,
                                            const char** error,
                                            const uint8_t** vm_snapshot_data,
                                            const uint8_t** vm_snapshot_instrs,
                                            const uint8_t** vm_isolate_data,
                                            const uint8_t** vm_isolate_instrs);
#endif

/// Please see documentation for Dart_LoadElf_Fd.
DART_EXPORT Dart_LoadedElf* Dart_LoadELF(const char* filename,
                                         uint64_t file_offset,
                                         const char** error,
                                         const uint8_t** vm_snapshot_data,
                                         const uint8_t** vm_snapshot_instrs,
                                         const uint8_t** vm_isolate_data,
                                         const uint8_t** vm_isolate_instrs);

/// Please see documentation for Dart_LoadElf_Fd.
DART_EXPORT Dart_LoadedElf* Dart_LoadELF_Memory(
    const uint8_t* snapshot,
    uint64_t snapshot_size,
    const char** error,
    const uint8_t** vm_snapshot_data,
    const uint8_t** vm_snapshot_instrs,
    const uint8_t** vm_isolate_data,
    const uint8_t** vm_isolate_instrs);

/// Shorebird variant: isolate-only ELF (no separate VM snapshot pair) with an
/// explicit mode parameter controlling how executable segments are mapped.
/// Pass dart::bin::kReadOnly (0) on iOS where PROT_EXEC is denied for data
/// files; pass any other value to get the upstream kReadExecute mapping.
DART_EXPORT Dart_LoadedElf* Dart_LoadELF_Shorebird(
    const char* filename,
    uint64_t file_offset,
    const char** error,
    const uint8_t** snapshot_data,
    const uint8_t** snapshot_instrs,
    int mode);

/// Shorebird variant with both snapshot pairs and the mode parameter. This is
/// what Shorebird's engine for this SDK version calls through the 8-argument
/// Dart_LoadELF overload below.
DART_EXPORT Dart_LoadedElf* Dart_LoadELF_ShorebirdWithVm(
    const char* filename,
    uint64_t file_offset,
    const char** error,
    const uint8_t** vm_snapshot_data,
    const uint8_t** vm_snapshot_instrs,
    const uint8_t** vm_isolate_data,
    const uint8_t** vm_isolate_instrs,
    int mode);

/// Unloads an ELF object loaded through Dart_LoadELF{_Fd, _Memory}.
///
/// Unlike dlclose(), this does not use reference counting.
/// Dart_LoadELF{_Fd, _Memory} will return load the target library separately
/// each time it is called, and the results must be unloaded separately.
DART_EXPORT void Dart_UnloadELF(Dart_LoadedElf* loaded);

/// Returns the byte sizes of the vm and isolate snapshot data symbols as
/// recorded in the ELF dynamic symbol table. Both are 0 if ResolveSymbols was
/// not called with non-null data output parameters (e.g. isolate-only ELF).
DART_EXPORT void Dart_GetELFDataSizes(Dart_LoadedElf* loaded,
                                      intptr_t* vm_data_size,
                                      intptr_t* isolate_data_size);

#ifdef __cplusplus
namespace dart {
namespace bin {
// Shorebird: the patch ELF carries only the isolate pair (vm folded in).
// kReadOnly mirrors bin::File::kReadOnly and is passed as the mode param to
// the 6-parameter Dart_LoadELF variant below.
constexpr int kReadOnly = 0;
}  // namespace bin
}  // namespace dart

// Flutter embedder compat: older Flutter engines call Dart_LoadELF with only
// 5 args (no separate vm_snapshot pair). Maps to the isolate-only slots.
inline Dart_LoadedElf* Dart_LoadELF(const char* filename,
                                     uint64_t file_offset,
                                     const char** error,
                                     const uint8_t** vm_isolate_data,
                                     const uint8_t** vm_isolate_instrs) {
  return Dart_LoadELF(filename, file_offset, error,
                      nullptr, nullptr,
                      vm_isolate_data, vm_isolate_instrs);
}

// Shorebird variant of Dart_LoadELF: drops the separate vm snapshot pair
// (the VM isolate is folded into the isolate group in modern AOT) and adds a
// mode parameter that is now honoured: kReadOnly → PROT_READ only (required on
// iOS); any other value → PROT_READ|EXEC (upstream default).
inline Dart_LoadedElf* Dart_LoadELF(const char* filename,
                                     uint64_t file_offset,
                                     const char** error,
                                     const uint8_t** snapshot_data,
                                     const uint8_t** snapshot_instrs,
                                     int mode) {
  return Dart_LoadELF_Shorebird(filename, file_offset, error,
                                 snapshot_data, snapshot_instrs, mode);
}

// Shorebird's engine for this SDK version: both snapshot pairs and the mode.
inline Dart_LoadedElf* Dart_LoadELF(const char* filename,
                                     uint64_t file_offset,
                                     const char** error,
                                     const uint8_t** vm_snapshot_data,
                                     const uint8_t** vm_snapshot_instrs,
                                     const uint8_t** vm_isolate_data,
                                     const uint8_t** vm_isolate_instrs,
                                     int mode) {
  return Dart_LoadELF_ShorebirdWithVm(filename, file_offset, error,
                                      vm_snapshot_data, vm_snapshot_instrs,
                                      vm_isolate_data, vm_isolate_instrs, mode);
}
#endif  // __cplusplus

#endif  // RUNTIME_BIN_ELF_LOADER_H_
