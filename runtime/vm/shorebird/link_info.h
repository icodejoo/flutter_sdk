// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_VM_SHOREBIRD_LINK_INFO_H_
#define RUNTIME_VM_SHOREBIRD_LINK_INFO_H_

#include <string>
#include <vector>

#include "vm/allocation.h"
#include "vm/globals.h"

namespace dart {

class Thread;

// Link information describing a base snapshot's class table, so a patch
// compiled later can be mapped onto it.
//
// Reproduced from Shorebird's closed dart-sdk. The file layout and the hash
// encoding were recovered from their shipped binaries; see
// flutter_hot_patcher spikes/shorebird_linkinfo_oracle/README.md. Their own
// source lives in runtime/vm/shorebird/link_info.cc (path recovered from
// assertion strings in their binaries), which is why this file is placed here.
struct ClassInfo {
  intptr_t cid;
  std::string name;
  // str(Utils::StringHash(ScrubName(name))) followed by the 1-based occurrence
  // index among classes sharing that scrubbed name. The index disambiguates
  // genuine duplicates -- e.g. the VM's Function (cid 7) and dart:core's
  // Function both hash to 909654927 and are distinguished as ...1 and ...2.
  std::string hash;
};

class ClassTableLinkInfo : public ZoneObject {
 public:
  ClassTableLinkInfo(std::vector<ClassInfo> classes, intptr_t num_cids)
      : classes_(std::move(classes)), num_cids_(num_cids) {}

  const std::vector<ClassInfo>& classes() const { return classes_; }
  intptr_t num_cids() const { return num_cids_; }

  // Binary form, matching --print_class_table_link_info_to. Uses Dart's own
  // WriteStream varint encoding:
  //   count, { cid, name, hash }, num_cids
  // Note num_cids is written *last*, not in the header.
  void WriteToFile(const char* path) const;

  // JSON form, matching --print_class_table_link_debug_info_to. Same data, and
  // the cross-check for the binary writer.
  void WriteDebugInfoToFile(const char* path) const;

 private:
  std::vector<ClassInfo> classes_;
  intptr_t num_cids_;
};

// Link information describing the fields a base snapshot contains.
struct FieldInfo {
  intptr_t id;        // Field::field_id(), i.e. the raw host_offset_or_field_id
  std::string name;   // ScrubName(field name)
  // "<Owner>.<name> <kind_bits> <occurrence>" -- their FieldHasher builds this
  // from ScrubName(owner) + '.' + ScrubName(name) + ' ' + the whole kind_bits_
  // word + ' ' + a 1-based duplicate index (hence DuplicateAwareHash).
  std::string hash;
};

class FieldTableLinkInfo : public ZoneObject {
 public:
  FieldTableLinkInfo(std::vector<FieldInfo> fields, intptr_t max_field_id)
      : fields_(std::move(fields)), max_field_id_(max_field_id) {}

  const std::vector<FieldInfo>& fields() const { return fields_; }
  intptr_t max_field_id() const { return max_field_id_; }

  // count, { id, name, hash }, max_field_id -- the scalar is again a trailer.
  void WriteToFile(const char* path) const;
  void WriteDebugInfoToFile(const char* path) const;

 private:
  std::vector<FieldInfo> fields_;
  intptr_t max_field_id_;
};

// Link information describing one dispatch-table selector row.
struct SelectorRowInfo {
  intptr_t offset;                                   // assigned table offset
  std::string hash;                                  // empty in every sample so far
  std::vector<std::pair<intptr_t, intptr_t>> ranges;  // Interval begin/end, end exclusive
};

class DispatchTableLinkInfo : public ZoneObject {
 public:
  explicit DispatchTableLinkInfo(std::vector<SelectorRowInfo> selectors)
      : selectors_(std::move(selectors)) {}

  const std::vector<SelectorRowInfo>& selectors() const { return selectors_; }

  // count, { offset, hash, nranges, (lo,hi) * nranges }. No trailing scalar,
  // unlike the class and field tables.
  void WriteToFile(const char* path) const;
  void WriteDebugInfoToFile(const char* path) const;

 private:
  std::vector<SelectorRowInfo> selectors_;
};

// Honour the dispatch table flags. Called from DispatchTableGenerator, which is
// the only place with access to the selector rows.
void PrintDispatchTableLinkInfoIfRequested(
    Thread* thread,
    std::vector<SelectorRowInfo> selectors);

// True when either dispatch table flag is set, so the generator can skip the
// (non-trivial) collection work otherwise.
bool WantsDispatchTableLinkInfo();

// Walks the class table and computes the link info for the current isolate.
ClassTableLinkInfo* GetClassTableLinkInfo(Thread* thread);

// Walks every library's classes (and their toplevel class) collecting fields.
FieldTableLinkInfo* GetFieldTableLinkInfo(Thread* thread);

// Honour the --print_*_link_info_to flags. No-op when none are set.
void PrintClassTableLinkInfoIfRequested(Thread* thread);
void PrintFieldTableLinkInfoIfRequested(Thread* thread);

}  // namespace dart

#endif  // RUNTIME_VM_SHOREBIRD_LINK_INFO_H_
