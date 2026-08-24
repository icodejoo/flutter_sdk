// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_VM_SHOREBIRD_LINK_INFO_H_
#define RUNTIME_VM_SHOREBIRD_LINK_INFO_H_

#include <memory>
#include <string>
#include <vector>

#include "vm/allocation.h"
#include "vm/globals.h"
#include "vm/growable_array.h"
#include "vm/shorebird/dd_voting.h"
#include "vm/tagged_pointer.h"

namespace dart {

class Thread;
// Forward declared rather than including vm/datastream.h, which is heavy.
class BaseWriteStream;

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

// Deliberately NOT a ZoneObject. ShorebirdLinker holds these in
// std::unique_ptr, and their own binary's mangled symbol shows the DEFAULT
// deleter:
//
//   dart::ShorebirdLinker::InitializeWithClassTableLinkInfo(
//       std::unique_ptr<dart::ClassTableLinkInfo,
//                       std::default_delete<dart::ClassTableLinkInfo>>, ...)
//
// so their type is plain-heap allocated and really is `delete`d. A ZoneObject
// cannot be: its operator new needs a current Zone (so it faults with no
// isolate) and its operator delete is UNREACHABLE(), i.e. FATAL() in every
// build mode -- not DEBUG-gated. Deriving from ZoneObject here would therefore
// abort in Release and Product too, not merely in tests.
//
// COPYABILITY IS DELIBERATELY UNCONSTRAINED, for lack of evidence -- this is
// NOT a finding that their type is copyable. Their interface tells us ownership
// moves through unique_ptr and says nothing either way about copying, so adding
// DISALLOW_COPY_AND_ASSIGN would encode a guess as a constraint. (Dropping the
// ZoneObject base did remove the copy prohibition these classes used to inherit
// from it, so this is a real change in behaviour, just not an evidenced one.)
class ClassTableLinkInfo {
 public:
  ClassTableLinkInfo(std::vector<ClassInfo> classes, intptr_t num_cids)
      : classes_(std::move(classes)), num_cids_(num_cids) {}

  const std::vector<ClassInfo>& classes() const { return classes_; }
  intptr_t num_cids() const { return num_cids_; }

  // Binary form, matching --print_class_table_link_info_to. Uses Dart's own
  // WriteStream varint encoding:
  //   count, { cid, name, hash }, num_cids
  // Note num_cids is written *last*, not in the header.
  //
  // WriteToStream is the real encoder; WriteToFile is a thin wrapper over it.
  // The split exists so round-trip tests can drive the actual encoder into
  // memory instead of re-implementing the format, which would still pass if the
  // writer and the test's copy of the format disagreed.
  void WriteToStream(BaseWriteStream* stream) const;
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

// Not a ZoneObject -- see the note on ClassTableLinkInfo.
class FieldTableLinkInfo {
 public:
  FieldTableLinkInfo(std::vector<FieldInfo> fields, intptr_t max_field_id)
      : fields_(std::move(fields)), max_field_id_(max_field_id) {}

  const std::vector<FieldInfo>& fields() const { return fields_; }
  intptr_t max_field_id() const { return max_field_id_; }

  // count, { id, name, hash }, max_field_id -- the scalar is again a trailer.
  // WriteToStream is the real encoder; see the note on ClassTableLinkInfo.
  void WriteToStream(BaseWriteStream* stream) const;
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

// Not a ZoneObject -- see the note on ClassTableLinkInfo.
class DispatchTableLinkInfo {
 public:
  explicit DispatchTableLinkInfo(std::vector<SelectorRowInfo> selectors)
      : selectors_(std::move(selectors)) {}

  const std::vector<SelectorRowInfo>& selectors() const { return selectors_; }

  // count, { offset, hash, nranges, (lo,hi) * nranges }. No trailing scalar,
  // unlike the class and field tables.
  // WriteToStream is the real encoder; see the note on ClassTableLinkInfo.
  void WriteToStream(BaseWriteStream* stream) const;
  void WriteToFile(const char* path) const;
  void WriteDebugInfoToFile(const char* path) const;

 private:
  std::vector<SelectorRowInfo> selectors_;
};

// One row of the DD function identity table: a code-entry index paired with the
// identity of whatever that code belongs to.
struct DDFunctionIdentityRow {
  intptr_t index;   // position in the serializer's code list
  FunctionKey key;
};

// The table dumped by --print_dd_function_identity_to.
//
// Despite the name this does NOT depend on the DD subsystem: it is emitted on a
// plain base build with no link data and no --dd_slot_mapping. What it needs is
// the serializer's code list plus FunctionKey, both of which exist.
//
// The row predicate was established per-entry against their base.ddid, using
// `analyze_snapshot --shorebird` (whose `functions` list shares this exact index
// space -- 1380 entries, index_in_entries 0..1379) rather than by arithmetic on
// counts. Over that fixture, with zero exceptions in either direction:
//
//   Code::IsAllocationStubCode()  -> row, kind = kAllocStubKind       (87)
//   Code::IsTypeTestStubCode()    -> no row  ([Stub] Type Test Type:) (110)
//   Code::IsStubCode()            -> no row  ([unknown stub])         (4)
//   otherwise (owner is Function) -> row, kind = Function::kind()     (1179)
//
// The emission ORDER is not index order: it is the iteration order of a
// libc++ std::unordered_map<intptr_t, ...> that the rows were inserted into
// with ascending index. Two properties of that container produce the shape:
// inserting into an empty bucket pushes the node onto the front of the single
// intrusive list (so untouched keys come out descending), and __do_rehash
// leaves the list alone except for nodes whose new bucket is already occupied
// (so colliding keys stay clustered). The bucket count walks 2, 5, 11, 23, 47,
// 97, 197, 397, 797, 1597 -- smallest prime >= 2x the previous -- and every
// short run in their tail is a collision that happened at one of those widths:
// keys 47..48 collided when the width was 47, 97..103 when it was 97, and so
// on down to 797..825.
//
// So the collection here parks rows in an unordered_map rather than a vector,
// and the file is byte-identical to theirs on all six fixtures. Two rules
// follow: insert in ascending index order, and never reserve() -- a different
// bucket-count history is a different file.
class DDFunctionIdentity {
 public:
  explicit DDFunctionIdentity(std::vector<DDFunctionIdentityRow> rows)
      : rows_(std::move(rows)) {}

  const std::vector<DDFunctionIdentityRow>& rows() const { return rows_; }

  // count, { index, library_kernel_offset, owner_class_kernel_offset,
  //          kernel_offset, kind, signature_hash } * count
  // i.e. the row index followed by FunctionKey's five varints, no trailer.
  // WriteToStream is the real encoder; see the note on ClassTableLinkInfo.
  void WriteToStream(BaseWriteStream* stream) const;
  void WriteToFile(const char* path) const;

 private:
  std::vector<DDFunctionIdentityRow> rows_;
};

// True when --print_dd_function_identity_to is set, so the serializer can skip
// the collection walk otherwise.
bool WantsDDFunctionIdentity();

// Writes a byte range through the embedder's file callbacks, warning rather
// than crashing when the embedder registered none -- which is what their own
// "requires Dart file callbacks (open/write/close)" message does. Shared by the
// dumps that live outside this file.
void WriteThroughFileCallbacks(const char* path,
                               const void* data,
                               intptr_t length);

// Honour --print_dd_function_identity_to. `codes` is the serializer's code list
// in index order; row i of the dump keys off position i here.
void PrintDDFunctionIdentityIfRequested(Thread* thread,
                                        const GrowableArray<CodePtr>& codes);

// Honour the dispatch table flags. Called from DispatchTableGenerator, which is
// the only place with access to the selector rows.
void PrintDispatchTableLinkInfoIfRequested(
    Thread* thread,
    std::vector<SelectorRowInfo> selectors);

// True when either dispatch table flag is set, so the generator can skip the
// (non-trivial) collection work otherwise.
bool WantsDispatchTableLinkInfo();

// Walks the class table and computes the link info for the current isolate.
// Heap-allocated (not Zone), so the caller owns it -- these types are no longer
// ZoneObjects; see the note on ClassTableLinkInfo.
std::unique_ptr<ClassTableLinkInfo> GetClassTableLinkInfo(Thread* thread);

// Walks every library's classes (and their toplevel class) collecting fields.
std::unique_ptr<FieldTableLinkInfo> GetFieldTableLinkInfo(Thread* thread);

// Honour the --print_*_link_info_to flags. No-op when none are set.
void PrintClassTableLinkInfoIfRequested(Thread* thread);
void PrintFieldTableLinkInfoIfRequested(Thread* thread);

}  // namespace dart

#endif  // RUNTIME_VM_SHOREBIRD_LINK_INFO_H_
