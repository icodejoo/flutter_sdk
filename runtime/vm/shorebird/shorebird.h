// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_VM_SHOREBIRD_SHOREBIRD_H_
#define RUNTIME_VM_SHOREBIRD_SHOREBIRD_H_

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "platform/globals.h"

namespace dart {

class IsolateGroup;

// 返回指定组的基线指令范围，未配置时两个边界均为零。
uword BaseSnapshotInstructions(const IsolateGroup* group);
uword BaseSnapshotInstructionsEnd(const IsolateGroup* group);

// 每组独立持有 SBLT 索引段或旧版偏移表。
class LinkOracle {
 public:
  // their :77. A 4-byte enum, not a bool: the DWARF gives the underlying type
  // as `unsigned int` and both enumerator values.
  enum RunTarget : uint32_t {
    cpu = 0,
    sim = 1,
  };

  // their :79, 0x10 bytes. `offset` really is const in their DWARF, which makes
  // the struct non-assignable; that is reproduced rather than smoothed over.
  struct RunTargetOffset {
    const int64_t offset;  // their :80, @0x00
    RunTarget target;      // their :81, @0x08

    bool is_cpu() const { return target == RunTarget::cpu; }  // their :83
    bool is_sim() const { return target == RunTarget::sim; }  // their :84
  };

  // their :59. Parses the front of a `.vmcode` image. Returns nullptr when the
  // buffer cannot hold the table it declares, so a truncated or hostile file is
  // rejected here rather than read out of bounds later.
  static std::unique_ptr<LinkOracle> fromBuffer(const uint8_t* buffer,
                                                size_t size);

  // 返回按 16 KiB 对齐的头长度，截断或格式错误时返回零。
  static size_t ReadHeaderSize(const uint8_t* buffer, size_t size);

  // their :56. False for a table that pairs nothing -- a patch in which every
  // function changed still produces a well-formed header with zero entries.
  bool HasPatch() const;

  // 返回组内持有的 header，供同组创建 isolate 时复制 flags。
  const uint8_t* header() const { return backing_.get(); }

  // their :75.
  size_t header_size() const { return header_size_; }

  // SBLT 返回连续段数，旧表返回配对数。
  intptr_t entry_count() const;

  // SBLT 使用包含无 Code 前缀的完整指令表索引。
  bool uses_indices() const { return int32_at(0) == kMagic; }
  RunTargetOffset RunTargetFromPatchIndex(intptr_t index) const;

  // 反序列化时记录已验证的地址对，供组内各模拟器查找。
  void RecordEntry(uword patch, uword base) { entries_.emplace(patch, base); }
  uword LinkedEntry(uword patch) const {
    const auto it = entries_.find(patch);
    return it == entries_.end() ? 0 : it->second;
  }

  // their :97. Patch-side offset in, run target out. A hit means the linker
  // proved this function unchanged, so the base's native code at the paired
  // offset runs on the CPU; a miss means the patch's own code must be simulated
  // at the offset it came in on.
  RunTargetOffset RunTargetFromPatchOffset(int64_t patch_offset) const;

  // their :104. The reverse query.
  //
  // NOT EXERCISED BY THEM: the DWARF has the declaration and no inlined
  // instance anywhere in their engine, and `nm` finds no out-of-line copy, so
  // in the build we can see it is dead -- the same situation as
  // `print_dispatch_table_debug_info_to` in gen_snapshot. Its behaviour here is
  // the symmetric reading of the same table and cannot be confirmed against
  // them; do not treat it as verified.
  RunTargetOffset RunTargetFromBaseOffset(int64_t base_offset) const;

 private:
  LinkOracle(std::unique_ptr<uint8_t[]> backing, size_t header_size);
  static constexpr int32_t kMagic = 0x544c4253;  // SBLT
  struct Run {
    int32_t patch;
    int32_t base;
    int32_t length;
  };
  std::vector<Run> runs_;
  std::unordered_map<uword, uword> entries_;

  // 校验三列变长整数，按需保存连续索引段。
  static bool DecodeRuns(const uint8_t* buffer,
                         size_t size,
                         std::vector<Run>* runs);

  // their :31. Little-endian, matching the writer in tools/linker.py.
  static int32_t int32_in(const uint8_t* buffer, size_t offset);

  // their :35.
  int32_t int32_at(size_t offset) const;

  // their :39. Fills both direction caches from the header bytes.
  void BuildCaches();

  std::unique_ptr<uint8_t[]> backing_;                  // their :28, @0x00
  size_t header_size_;                                  // their :29, @0x08
  std::unordered_map<int, int> patch_to_cpu_offset_;    // their :44, @0x10
  std::unordered_map<int, int> cpu_to_patch_offset_;    // their :50, @0x38

  DISALLOW_COPY_AND_ASSIGN(LinkOracle);
};

}  // namespace dart

#endif  // RUNTIME_VM_SHOREBIRD_SHOREBIRD_H_
