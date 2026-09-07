/*
 * Copyright (c) 2021, the Dart project authors.  Please see the AUTHORS file
 * for details. All rights reserved. Use of this source code is governed by a
 * BSD-style license that can be found in the LICENSE file.
 */

#ifndef RUNTIME_INCLUDE_ANALYZE_SNAPSHOT_API_H_
#define RUNTIME_INCLUDE_ANALYZE_SNAPSHOT_API_H_

#include <stdint.h>
#include <optional>

namespace dart {
namespace snapshot_analyzer {
typedef struct {
  const uint8_t* vm_snapshot_data;
  const uint8_t* vm_snapshot_instructions;
  const uint8_t* vm_isolate_data;
  const uint8_t* vm_isolate_instructions;
  // Byte sizes of the data regions. 0 means unknown: DataRegionSize falls back
  // to the legacy unchecked read (needed for ELF/MachO loaders that do not
  // expose segment sizes). Set via AppSnapshot::SetDataSizes when available.
  intptr_t vm_snapshot_data_size;
  intptr_t vm_isolate_data_size;
} Dart_SnapshotAnalyzerInformation;

void Dart_DumpSnapshotInformationAsJson(
    const Dart_SnapshotAnalyzerInformation& info,
    char** buffer,
    intptr_t* buffer_length);

// flutter_hot_patcher B2: Shorebird-compatible output.
//
// include_disassembly is Shorebird's --disassemble. It is a parameter rather
// than a global because it only reaches this one entry point: measured on their
// binary, --disassemble changes the --shorebird JSON and leaves the plain JSON
// byte-identical (878599 bytes either way), so plumbing it any wider would
// invent a behaviour they do not have.
void Dart_DumpSnapshotInformationShorebirdAsJson(
    const Dart_SnapshotAnalyzerInformation& info,
    char** out,
    intptr_t* out_len,
    bool include_disassembly = false);

// flutter_hot_patcher: Shorebird's --dump_class_table. The JSON is
// {"num_cids": N, "classes": [{"id", "name", "hash"}, ...]}, which is the same
// shape our --print_class_table_link_debug_info_to already emits, because both
// render the same ClassTableLinkInfo.
void Dart_DumpClassTableAsJson(const Dart_SnapshotAnalyzerInformation& info,
                               char** out,
                               intptr_t* out_len);

// flutter_hot_patcher: Shorebird's --dump_blobs. The four regions concatenated
// at the lengths the VM knows, not the ELF section sizes.
void Dart_DumpBlobs(const Dart_SnapshotAnalyzerInformation& info,
                    char** out,
                    intptr_t* out_len);

// flutter_hot_patcher: Shorebird's --compute_dd_table. `max_bytes` is their
// --dd_max_bytes, whose default their own error message names as 10000. The one
// place this deviates from their exported signature is spelled out at the
// definition in analyze_snapshot_api_impl.cc.
void Dart_ComputeDDTable(const Dart_SnapshotAnalyzerInformation& info,
                         int64_t max_bytes,
                         char** out,
                         intptr_t* out_len);

// flutter_hot_patcher: Shorebird's --dump_object_pool_link_data, the binary
// ObjectPoolLinkInfo their linker consumes as --base_op_link_data /
// --patch_op_link_data. Their symbol is
//   dart::snapshot_analyzer::Dart_DumpObjectPool(char**, long*)
// -- it takes no info struct because everything it needs is on the Thread.
void Dart_DumpObjectPool(const Dart_SnapshotAnalyzerInformation& info,
                         char** out,
                         intptr_t* out_len);

// flutter_hot_patcher: Shorebird's --dump_object_pool, the same
// ObjectPoolLinkInfo rendered as JSON plus one entry per pool slot. Their
// symbol is Dart_DumpObjectPoolAsJson(char**, long*).
void Dart_DumpObjectPoolAsJson(const Dart_SnapshotAnalyzerInformation& info,
                               char** out,
                               intptr_t* out_len);

}  // namespace snapshot_analyzer
}  // namespace dart

#endif  // RUNTIME_INCLUDE_ANALYZE_SNAPSHOT_API_H_
