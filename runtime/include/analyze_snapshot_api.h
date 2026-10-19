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
bool Dart_DumpSnapshotInformationShorebirdAsJson(
    const Dart_SnapshotAnalyzerInformation& info,
    char** out,
    intptr_t* out_len,
    bool include_disassembly = false,
    const char* dd_table = nullptr,
    intptr_t dd_table_len = 0);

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
//
// The second output pair is the DD caller links: one row per call from any
// function into a DD table entry, which their --dd_caller_links writes when it
// is given alongside --compute_dd_table. Their own binary computes it on every
// --compute_dd_table run and frees it unwritten when the flag is absent.
void Dart_ComputeDDTable(const Dart_SnapshotAnalyzerInformation& info,
                         int64_t max_bytes,
                         char** out,
                         intptr_t* out_len,
                         char** caller_links_out,
                         intptr_t* caller_links_len);

// flutter_hot_patcher: Shorebird's --compute_dd_slot_mapping. Their symbol is
//   Dart_ComputeDDSlotMapping(char const*, long, char const*, long,
//                             char const*, long, char**, long*)
// and the three inputs are, in that order, the DD table (--dd_table_data), the
// DD caller links (--dd_caller_links) and the DD function identity
// (--dd_function_identity, may be null). The output is a DDSlotVoters stream,
// the format gen_snapshot --dd_slot_mapping sniffs for.
//
// Returns false, leaving *out null, when an input does not parse. Theirs has
// no such path -- its readers run unguarded -- see the definition.
bool Dart_ComputeDDSlotMapping(const Dart_SnapshotAnalyzerInformation& info,
                               const char* dd_table,
                               intptr_t dd_table_len,
                               const char* caller_links,
                               intptr_t caller_links_len,
                               const char* function_identity,
                               intptr_t function_identity_len,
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
