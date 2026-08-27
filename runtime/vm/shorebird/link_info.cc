// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/link_info.h"

#include "vm/shorebird/field_hasher.h"

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

#include "platform/utils.h"
#include "vm/class_table.h"
#include "vm/heap/heap.h"
#include "vm/visitor.h"
#include "vm/dart.h"
#include "vm/dart_api_state.h"
#include "vm/datastream.h"
#include "vm/flags.h"
#include "vm/json_writer.h"
#include "vm/object.h"
#include "vm/object_store.h"
#include "vm/thread.h"
#include "vm/zone_text_buffer.h"

namespace dart {

// Descriptions are copied verbatim from their gen_snapshot's --help --verbose.
// The CLI surface is part of what we are reproducing, so paraphrasing here
// would be a diff against them for no benefit.
DEFINE_FLAG(charp,
            print_class_table_link_info_to,
            nullptr,
            "Print class table link information to the given file");
DEFINE_FLAG(charp,
            print_class_table_link_debug_info_to,
            nullptr,
            "Print class table link debug information to the given file");
DEFINE_FLAG(charp,
            print_field_table_link_info_to,
            nullptr,
            "Print field table link information to the given file");
DEFINE_FLAG(charp,
            print_field_table_link_debug_info_to,
            nullptr,
            "Print field table link debug information to the given file");
DEFINE_FLAG(charp,
            print_dispatch_table_link_info_to,
            nullptr,
            "Print dispatch table link information to the given file");
DEFINE_FLAG(charp,
            print_dispatch_table_link_debug_info_to,
            nullptr,
            "Print dispatch table link debug information to the given file");

// Their description string, verbatim. A bool, not a charp: their engine reads
// it with `ldrb` and compares against 1.
//
// Both sides of the fork have one, and both are now implemented. In
// gen_snapshot it gates the three-stage mapping report, printed once for the
// class table and once for the object pool by ShorebirdLinker::LinkClassTables
// and LinkObjectPools; in the engine it gates
// Deserializer::PrintShorebirdStats.
//
// The gen_snapshot half was blocked for a long time and this comment used to
// say so. Its eight lines now match theirs exactly on their own link-info
// files -- see shorebird_info_check.sh in the spike.
DEFINE_FLAG(bool,
            print_shorebird_info,
            false,
            "Print shorebird information");

DEFINE_FLAG(charp,
            print_dd_function_identity_to,
            nullptr,
            "Print DD function identity table to the given file");
DEFINE_FLAG(charp,
            print_dd_resolution_to,
            nullptr,
            "Write per-slot DD table resolution outcome (resolved / "
            "sentinel-filled / null) to the given file as TSV. Diagnostic for "
            "analyzing which slots got dropped during DD resolution.");

// Declared, never read -- and that is not an omission on our side. Their own
// arm64 gen_snapshot never reads it either: the flag has zero code references
// (verified two ways, see spikes/shorebird_linkinfo_oracle/scripts/xref.py),
// which is why it stays silent on every build rather than only on a base build.
// It exists so --help matches; there is no behaviour to reproduce.
DEFINE_FLAG(charp,
            print_dispatch_table_debug_info_to,
            nullptr,
            "Print layout of the dispatch table to a json file");

namespace {

// Opens via the embedder's file callbacks, the way upstream's
// ClassTable::PrintToJSONObject-to-file path does.
class CallbackFile {
 public:
  explicit CallbackFile(const char* path) : path_(path) {
    open_ = Dart::file_open_callback();
    write_ = Dart::file_write_callback();
    close_ = Dart::file_close_callback();
    if (open_ == nullptr || write_ == nullptr || close_ == nullptr) {
      OS::PrintErr(
          "warning: %s requires Dart file callbacks (open/write/close); "
          "none were registered by the embedder.\n",
          path);
      return;
    }
    handle_ = open_(path, /*write=*/true);
    if (handle_ == nullptr) {
      OS::PrintErr("warning: %s: failed to open file for writing.\n", path);
    }
  }

  ~CallbackFile() {
    if (handle_ != nullptr) close_(handle_);
  }

  bool is_open() const { return handle_ != nullptr; }

  void Write(const void* data, intptr_t length) {
    if (handle_ != nullptr && length > 0) write_(data, length, handle_);
  }

 private:
  const char* path_;
  Dart_FileOpenCallback open_ = nullptr;
  Dart_FileWriteCallback write_ = nullptr;
  Dart_FileCloseCallback close_ = nullptr;
  void* handle_ = nullptr;
};

}  // namespace

// Strings are length-prefixed, then one signed varint per character. Characters
// <= 63 therefore occupy a single byte and letters occupy two.
//
// Visible outside this file rather than kept file-local because
// cascade_limiter.cc writes the same container encoding. A second copy of this
// loop is exactly the kind of thing that drifts silently -- self_pp already cost
// this file a round that way.
void WriteString(BaseWriteStream* stream, const std::string& s) {
  stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(s.size()));
  for (char c : s) {
    stream->Write<int32_t>(static_cast<int32_t>(c));
  }
}

void ClassTableLinkInfo::WriteToStream(BaseWriteStream* stream) const {
  stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(classes_.size()));
  for (const ClassInfo& info : classes_) {
    stream->WriteUnsigned<intptr_t>(info.cid);
    WriteString(stream, info.name);
    WriteString(stream, info.hash);
  }
  // The class table size is a trailer, not a header field. Deliberately last --
  // this is precisely what makes a count-driven reader mandatory.
  stream->WriteUnsigned<intptr_t>(num_cids_);
}

void ClassTableLinkInfo::WriteToFile(const char* path) const {
  MallocWriteStream stream(/*initial_size=*/1 * MB);
  WriteToStream(&stream);

  CallbackFile file(path);
  if (file.is_open()) {
    file.Write(stream.buffer(), stream.bytes_written());
  }
}

void ClassTableLinkInfo::WriteDebugInfoToBuffer(char** buffer,
                                                intptr_t* length) const {
  JSONWriter js;
  js.OpenObject();
  js.PrintProperty64("num_cids", num_cids_);
  js.OpenArray("classes");
  for (const ClassInfo& info : classes_) {
    js.OpenObject();
    js.PrintProperty64("id", info.cid);
    js.PrintProperty("name", info.name.c_str());
    js.PrintProperty("hash", info.hash.c_str());
    js.CloseObject();
  }
  js.CloseArray();
  js.CloseObject();
  js.Steal(buffer, length);
}

void ClassTableLinkInfo::WriteDebugInfoToFile(const char* path) const {
  char* output = nullptr;
  intptr_t output_length = 0;
  WriteDebugInfoToBuffer(&output, &output_length);
  CallbackFile file(path);
  if (file.is_open()) {
    file.Write(output, output_length);
  }
  free(output);
}

std::unique_ptr<ClassTableLinkInfo> GetClassTableLinkInfo(Thread* thread) {
  Zone* zone = thread->zone();
  ClassTable* table = thread->isolate_group()->class_table();
  const intptr_t num_cids = table->NumCids();

  std::vector<ClassInfo> classes;
  // Counts occurrences of each scrubbed name, so duplicates can be told apart
  // by a 1-based index appended to the hash.
  std::map<std::string, intptr_t> seen;

  Class& cls = Class::Handle(zone);
  String& name = String::Handle(zone);
  for (intptr_t cid = 1; cid < num_cids; cid++) {
    if (!table->HasValidClassAt(cid)) continue;
    cls = table->At(cid);
    if (cls.IsNull()) continue;
    name = cls.Name();
    if (name.IsNull()) continue;

    const char* scrubbed = String::ScrubName(name);
    const std::string key(scrubbed);
    const intptr_t occurrence = ++seen[key];

    const uint32_t string_hash =
        Utils::StringHash(scrubbed, static_cast<int>(key.size()));
    std::string hash = std::to_string(string_hash);
    hash += std::to_string(occurrence);

    classes.push_back(ClassInfo{cid, key, std::move(hash)});
  }

  return std::make_unique<ClassTableLinkInfo>(std::move(classes), num_cids);
}

void FieldTableLinkInfo::WriteToStream(BaseWriteStream* stream) const {
  stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(fields_.size()));
  for (const FieldInfo& info : fields_) {
    stream->WriteUnsigned<intptr_t>(info.id);
    WriteString(stream, info.name);
    WriteString(stream, info.hash);
  }
  // Trailer, as with the class table.
  stream->WriteUnsigned<intptr_t>(max_field_id_);
}

void FieldTableLinkInfo::WriteToFile(const char* path) const {
  MallocWriteStream stream(/*initial_size=*/1 * MB);
  WriteToStream(&stream);

  CallbackFile file(path);
  if (file.is_open()) {
    file.Write(stream.buffer(), stream.bytes_written());
  }
}

void FieldTableLinkInfo::WriteDebugInfoToFile(const char* path) const {
  JSONWriter js;
  js.OpenObject();
  js.PrintProperty64("max_field_id", max_field_id_);
  js.OpenArray("fields");
  for (const FieldInfo& info : fields_) {
    js.OpenObject();
    js.PrintProperty64("id", info.id);
    js.PrintProperty("name", info.name.c_str());
    js.PrintProperty("hash", info.hash.c_str());
    js.CloseObject();
  }
  js.CloseArray();
  js.CloseObject();

  char* output = nullptr;
  intptr_t output_length = 0;
  js.Steal(&output, &output_length);
  CallbackFile file(path);
  if (file.is_open()) {
    file.Write(output, output_length);
  }
  free(output);
}

// Their CollectAllStaticFields walks the heap (the decompiled code calls
// Heap::ResetObjectIdTable and UntaggedObject::VisitPointers), not the library
// dictionaries. That matters: by the time DoCompileAll finishes, the precompiler
// has dropped fields from Class::fields(), but the Field objects themselves are
// still live on the heap. Iterating class dictionaries finds a strict subset --
// 360 of 622 on our fixture.
std::unique_ptr<FieldTableLinkInfo> GetFieldTableLinkInfo(Thread* thread) {
  Zone* zone = thread->zone();

  GrowableArray<FieldPtr> raw_fields;
  {
    HeapIterationScope iteration(thread);
    class Collector : public ObjectVisitor {
     public:
      explicit Collector(GrowableArray<FieldPtr>* out) : out_(out) {}
      void VisitObject(ObjectPtr obj) override {
        if (obj->GetClassId() == kFieldCid) {
          out_->Add(Field::RawCast(obj));
        }
      }
     private:
      GrowableArray<FieldPtr>* out_;
    } collector(&raw_fields);
    iteration.IterateObjects(&collector);
  }

  Field& field = Field::Handle(zone);
  String& name = String::Handle(zone);

  std::vector<FieldInfo> fields;
  // Holds the duplicate counts, so it must outlive the loop: the second field
  // with a given qualified name is only distinguishable from the first because
  // this remembers the first.
  FieldHasher hasher;
  intptr_t max_field_id = 0;

  for (intptr_t i = 0; i < raw_fields.length(); i++) {
    field = raw_fields[i];
    name = field.name();
    if (name.IsNull()) continue;

    // The hash has to be taken before the name, because taking it is what
    // records the occurrence.
    std::string hash = hasher.DuplicateAwareHash(field);
    std::string field_name = FieldHasher::ScrubbedFieldName(field);

    const intptr_t id = field.field_id();
    max_field_id = Utils::Maximum(max_field_id, id);
    fields.push_back(FieldInfo{id, std::move(field_name), std::move(hash)});
  }

  std::stable_sort(fields.begin(), fields.end(),
                   [](const FieldInfo& a, const FieldInfo& b) {
                     return a.id < b.id;
                   });

  return std::make_unique<FieldTableLinkInfo>(std::move(fields), max_field_id);
}

void PrintFieldTableLinkInfoIfRequested(Thread* thread) {
  const bool want_binary = FLAG_print_field_table_link_info_to != nullptr;
  const bool want_json = FLAG_print_field_table_link_debug_info_to != nullptr;
  if (!want_binary && !want_json) return;

  const std::unique_ptr<FieldTableLinkInfo> info = GetFieldTableLinkInfo(thread);
  if (want_binary) info->WriteToFile(FLAG_print_field_table_link_info_to);
  if (want_json) {
    info->WriteDebugInfoToFile(FLAG_print_field_table_link_debug_info_to);
  }
}

void PrintClassTableLinkInfoIfRequested(Thread* thread) {
  const bool want_binary = FLAG_print_class_table_link_info_to != nullptr;
  const bool want_json = FLAG_print_class_table_link_debug_info_to != nullptr;
  if (!want_binary && !want_json) return;

  const std::unique_ptr<ClassTableLinkInfo> info = GetClassTableLinkInfo(thread);
  if (want_binary) info->WriteToFile(FLAG_print_class_table_link_info_to);
  if (want_json) {
    info->WriteDebugInfoToFile(FLAG_print_class_table_link_debug_info_to);
  }
}


namespace {

// The string encoding shared by every link-info file: an unsigned length
// followed by that many *signed* varints, one per character. Two different
// terminator markers are in play -- 0x80 for unsigned, 0xC0 for signed -- and
// mixing them up decodes hex digits into five-figure numbers, which is how
// this was got wrong the first time.
// True iff a whole varint is still in the buffer.
//
// Every guard here used to be `PendingBytes() > 0`, which promises exactly ONE
// byte -- and a varint is one to ten. ReadStream's decoder (datastream.h) keeps
// consuming while the byte is <= kMaxUnsignedDataPerByte (127) and stops on the
// first byte >= 128, identically for the signed and the unsigned form, so a
// buffer that ends mid-varint has no terminator to stop on and ReadByte walks
// off the end. Its own bound there is an ASSERT: Debug aborts, and Release --
// where these readers actually run -- reads out of bounds in silence.
//
// linker.cc solves the same problem for its own readers by over-allocating and
// filling the slack with 0xFF terminators, which it can do because it owns the
// allocation. These readers are handed buffers by their callers, so the bound
// has to be checked rather than arranged.
bool HasWholeVarint(const ReadStream* stream) {
  const uint8_t* const p = stream->AddressOfCurrentPosition();
  const intptr_t pending = stream->PendingBytes();
  for (intptr_t i = 0; i < pending; i++) {
    if (p[i] > kMaxUnsignedDataPerByte) return true;
  }
  return false;
}

bool ReadString(ReadStream* stream, std::string* out) {
  if (!HasWholeVarint(stream)) return false;
  const intptr_t length = stream->ReadUnsigned<intptr_t>();
  // A length is bounded by what is left: one character costs at least one byte.
  if (length < 0 || length > stream->PendingBytes()) return false;
  out->clear();
  out->reserve(static_cast<size_t>(length));
  for (intptr_t i = 0; i < length; i++) {
    if (!HasWholeVarint(stream)) return false;
    out->push_back(static_cast<char>(stream->Read<int32_t>()));
  }
  return true;
}

bool ReadIndexVector(ReadStream* stream, std::vector<uintptr_t>* out) {
  if (!HasWholeVarint(stream)) return false;
  const intptr_t count = stream->ReadUnsigned<intptr_t>();
  if (count < 0 || count > stream->PendingBytes()) return false;
  out->clear();
  out->reserve(static_cast<size_t>(count));
  for (intptr_t i = 0; i < count; i++) {
    if (!HasWholeVarint(stream)) return false;
    out->push_back(stream->ReadUnsigned<uintptr_t>());
  }
  return true;
}

void WriteIndexVector(BaseWriteStream* stream,
                      const std::vector<uintptr_t>& values) {
  stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(values.size()));
  for (uintptr_t v : values) {
    stream->WriteUnsigned<uintptr_t>(v);
  }
}

}  // namespace

bool Sha256Hash::ReadFromStream(ReadStream* stream) {
  return ReadString(stream, &value_);
}

void Sha256Hash::WriteToStream(BaseWriteStream* stream) const {
  WriteString(stream, value_);
}

std::unique_ptr<ObjectPoolLinkInfo> ObjectPoolLinkInfo::ReadFromStream(
    ReadStream* stream) {
  if (!HasWholeVarint(stream)) return nullptr;
  const intptr_t count = stream->ReadUnsigned<intptr_t>();
  // Each record costs at least four bytes (two empty strings, two empty
  // vectors), so anything past that is a malformed count and not a big file.
  // Bounding before reserving matters: the check inside ReadStream is an
  // ASSERT, compiled out of release, and an unbounded count reaches reserve().
  if (count < 0 || count > stream->PendingBytes()) return nullptr;

  std::vector<CodeInfo> codes;
  codes.reserve(static_cast<size_t>(count));
  for (intptr_t i = 0; i < count; i++) {
    CodeInfo info;
    if (!ReadString(stream, &info.self_hash_)) return nullptr;
    if (!ReadString(stream, &info.op_subgraph_hash_)) return nullptr;
    if (!ReadIndexVector(stream, &info.self_pp_indices_)) return nullptr;
    if (!ReadIndexVector(stream, &info.subgraph_pp_indices_)) return nullptr;
    codes.push_back(std::move(info));
  }

  // Their element type is int32_t (the mapper indexes this with
  // `ldrsw ... lsl #2`), but the wire form is the same unsigned varint list.
  std::vector<uintptr_t> raw;
  if (!ReadIndexVector(stream, &raw)) return nullptr;
  std::vector<int32_t> pair_constraints;
  pair_constraints.reserve(raw.size());
  for (uintptr_t v : raw) {
    if (v > static_cast<uintptr_t>(kMaxInt32)) return nullptr;
    pair_constraints.push_back(static_cast<int32_t>(v));
  }

  if (!HasWholeVarint(stream)) return nullptr;
  const intptr_t num_pool_entries = stream->ReadUnsigned<intptr_t>();
  if (num_pool_entries < 0) return nullptr;

  return std::unique_ptr<ObjectPoolLinkInfo>(new ObjectPoolLinkInfo(
      std::move(codes), std::move(pair_constraints), num_pool_entries));
}

void ObjectPoolLinkInfo::WriteToStream(BaseWriteStream* stream) const {
  stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(codes_.size()));
  for (const CodeInfo& info : codes_) {
    WriteString(stream, info.self_hash_);
    WriteString(stream, info.op_subgraph_hash_);
    WriteIndexVector(stream, info.self_pp_indices_);
    WriteIndexVector(stream, info.subgraph_pp_indices_);
  }
  stream->WriteUnsigned<intptr_t>(
      static_cast<intptr_t>(pair_constraints_.size()));
  for (int32_t v : pair_constraints_) {
    stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(v));
  }
  // Trailing, like the class and field tables' sizes.
  stream->WriteUnsigned<intptr_t>(num_pool_entries_);
}

void DispatchTableLinkInfo::WriteToStream(BaseWriteStream* stream) const {
  stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(selectors_.size()));
  for (const SelectorRowInfo& row : selectors_) {
    stream->WriteUnsigned<intptr_t>(row.offset);
    WriteString(stream, row.hash);
    stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(row.ranges.size()));
    for (const auto& range : row.ranges) {
      stream->WriteUnsigned<intptr_t>(range.first);
      stream->WriteUnsigned<intptr_t>(range.second);
    }
  }
  // No trailing scalar here, unlike the class and field tables.
}

void DispatchTableLinkInfo::WriteToFile(const char* path) const {
  MallocWriteStream stream(/*initial_size=*/64 * KB);
  WriteToStream(&stream);

  CallbackFile file(path);
  if (file.is_open()) {
    file.Write(stream.buffer(), stream.bytes_written());
  }
}

void DispatchTableLinkInfo::WriteDebugInfoToFile(const char* path) const {
  JSONWriter js;
  js.OpenObject();
  js.PrintProperty64("num_selectors", static_cast<int64_t>(selectors_.size()));
  js.OpenArray("selectors");
  for (const SelectorRowInfo& row : selectors_) {
    js.OpenObject();
    js.PrintProperty64("offset", row.offset);
    js.PrintProperty("hash", row.hash.c_str());
    js.OpenArray("ranges");
    for (const auto& range : row.ranges) {
      js.OpenArray();
      js.PrintValue64(range.first);
      js.PrintValue64(range.second);
      js.CloseArray();
    }
    js.CloseArray();
    js.CloseObject();
  }
  js.CloseArray();
  js.CloseObject();

  char* output = nullptr;
  intptr_t output_length = 0;
  js.Steal(&output, &output_length);
  CallbackFile file(path);
  if (file.is_open()) {
    file.Write(output, output_length);
  }
  free(output);
}

bool WantsDispatchTableLinkInfo() {
  return FLAG_print_dispatch_table_link_info_to != nullptr ||
         FLAG_print_dispatch_table_link_debug_info_to != nullptr;
}

void PrintDispatchTableLinkInfoIfRequested(
    Thread* thread,
    std::vector<SelectorRowInfo> selectors) {
  if (!WantsDispatchTableLinkInfo()) return;
  // Heap-allocated, not zone-allocated: DispatchTableLinkInfo is no longer a
  // ZoneObject (see link_info.h). `thread` is retained in the signature because
  // it is part of the declared API and the generator's call site passes it.
  (void)thread;
  auto info = std::make_unique<DispatchTableLinkInfo>(std::move(selectors));
  if (FLAG_print_dispatch_table_link_info_to != nullptr) {
    info->WriteToFile(FLAG_print_dispatch_table_link_info_to);
  }
  if (FLAG_print_dispatch_table_link_debug_info_to != nullptr) {
    info->WriteDebugInfoToFile(FLAG_print_dispatch_table_link_debug_info_to);
  }
}

void DDFunctionIdentity::WriteToStream(BaseWriteStream* stream) const {
  stream->WriteUnsigned<intptr_t>(static_cast<intptr_t>(rows_.size()));
  for (const DDFunctionIdentityRow& row : rows_) {
    stream->WriteUnsigned<intptr_t>(row.index);
    row.key.WriteToStream(stream);
  }
  // No trailing scalar, like the dispatch table.
}

void DDFunctionIdentity::WriteToFile(const char* path) const {
  MallocWriteStream stream(/*initial_size=*/64 * KB);
  WriteToStream(&stream);

  CallbackFile file(path);
  if (file.is_open()) {
    file.Write(stream.buffer(), stream.bytes_written());
  }
}

bool WantsDDFunctionIdentity() {
  return FLAG_print_dd_function_identity_to != nullptr;
}

void WriteThroughFileCallbacks(const char* path,
                               const void* data,
                               intptr_t length) {
  CallbackFile file(path);
  if (file.is_open()) {
    file.Write(data, length);
  }
}

void PrintDDFunctionIdentityIfRequested(Thread* thread,
                                        const GrowableArray<CodePtr>& codes) {
  if (!WantsDDFunctionIdentity()) return;

  Zone* zone = thread->zone();
  auto& code = Code::Handle(zone);
  auto& owner = Object::Handle(zone);
  auto& function = Function::Handle(zone);
  auto& cls = Class::Handle(zone);

  // Rows are parked in an unordered_map keyed by the code index and written out
  // in that map's iteration order, which is what puts the file in their order
  // rather than in index order. Do NOT reserve(): the bucket-count history is
  // the order. See the note on DDFunctionIdentity for the evidence.
  std::unordered_map<intptr_t, FunctionKey> by_index;

  for (intptr_t i = 0; i < codes.length(); i++) {
    code = codes[i];

    // Three-way split on Code::owner(), which is exactly the discriminator the
    // measured row predicate needs: a Class for allocation stubs, a Type for
    // type-test stubs, null for the remaining VM stubs, otherwise a Function.
    if (code.IsStubCode() || code.IsTypeTestStubCode()) continue;

    owner = code.owner();
    if (code.IsAllocationStubCode()) {
      cls ^= owner.ptr();
      by_index.emplace(i, FunctionKey::ForAllocStub(cls));
    } else if (owner.IsFunction()) {
      function ^= owner.ptr();
      by_index.emplace(i, FunctionKey::FromFunction(function));
    }
  }

  std::vector<DDFunctionIdentityRow> rows;
  rows.reserve(by_index.size());
  for (const auto& entry : by_index) {
    rows.push_back({entry.first, entry.second});
  }

  DDFunctionIdentity info(std::move(rows));
  info.WriteToFile(FLAG_print_dd_function_identity_to);
}

}  // namespace dart
