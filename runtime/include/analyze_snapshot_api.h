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
} Dart_SnapshotAnalyzerInformation;

void Dart_DumpSnapshotInformationAsJson(
    const Dart_SnapshotAnalyzerInformation& info,
    char** buffer,
    intptr_t* buffer_length);

// flutter_hot_patcher B2: Shorebird-compatible output.
void Dart_DumpSnapshotInformationShorebirdAsJson(
    const Dart_SnapshotAnalyzerInformation& info,
    char** out,
    intptr_t* out_len);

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

}  // namespace snapshot_analyzer
}  // namespace dart

#endif  // RUNTIME_INCLUDE_ANALYZE_SNAPSHOT_API_H_
