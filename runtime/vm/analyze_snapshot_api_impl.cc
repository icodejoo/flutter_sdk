// Copyright (c) 2021, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "include/analyze_snapshot_api.h"
#include "vm/compiler/runtime_api.h"
#include "vm/dart.h"
#include "vm/dart_api_impl.h"
#include "vm/globals.h"
#include "vm/json_writer.h"
#include <algorithm>
#include <string>
#include <vector>
#include "vm/datastream.h"
#include "vm/object.h"
#include "vm/object_store.h"
#include "vm/shorebird/cascade_limiter.h"
#include "vm/shorebird/link_info.h"
#include "vm/image_snapshot.h"
#include "vm/snapshot.h"
#include "vm/thread.h"

namespace dart {
namespace snapshot_analyzer {

constexpr intptr_t kSnapshotAnalyzerVersion = 2;
constexpr intptr_t kStartIndex = 1;

class FieldVisitor : public ObjectPointerVisitor {
 public:
  explicit FieldVisitor(IsolateGroup* isolate_group)
      : ObjectPointerVisitor(isolate_group) {}

  void init(std::function<void(ObjectPtr)>* fun) { callback_ = fun; }

  void VisitPointers(ObjectPtr* first, ObjectPtr* last) override {
    for (ObjectPtr* current = first; current <= last; current++) {
      (*callback_)(*current);
    }
  }

#if defined(DART_COMPRESSED_POINTERS)
  void VisitCompressedPointers(uword heap_base,
                               CompressedObjectPtr* first,
                               CompressedObjectPtr* last) override {
    for (CompressedObjectPtr* current = first; current <= last; current++) {
      (*callback_)(current->Decompress(heap_base));
    }
  }
#endif

 private:
  std::function<void(ObjectPtr object)>* callback_ = nullptr;
};

class SnapshotAnalyzer {
 public:
  explicit SnapshotAnalyzer(const Dart_SnapshotAnalyzerInformation& info)
      : info_(info),
        class_fields_(IsolateGroup::Current()->class_table()->NumCids()),
        top_level_class_fields_(
            IsolateGroup::Current()->class_table()->NumTopLevelCids()) {}

  // Saves JSON format snapshot information in the output character buffer.
  void DumpSnapshotInformation(char** buffer, intptr_t* buffer_length);

 private:
  void DumpLibrary(const Library& library);
  void DumpArray(const Array& array, const char* name);
  void DumpClass(const Class& klass);
  void DumpClassInstanceSlots(const Class& klass,
                              const std::vector<const Field*>& fields);
  void DumpFunction(const Function& function);
  void DumpCode(const Code& code);
  void DumpCode(uword start_pc, uword end_pc, const char* name);
  void DumpField(const Field& field);
  void DumpString(const String& string);
  void DumpInstance(const Object& object);
  void DumpType(const Type& type);
  void DumpObjectPool(const ObjectPool& pool);

  void DumpInterestingObjects();
  void DumpMetadata();

  intptr_t GetObjectId(ObjectPtr obj) { return heap_->GetObjectId(obj); }

  const Dart_SnapshotAnalyzerInformation& info_;
  std::vector<std::vector<const Field*>> class_fields_;
  std::vector<std::vector<const Field*>> top_level_class_fields_;
  std::unordered_map<uword, const char*> stub_names_;

  JSONWriter js_;
  Thread* thread_;
  Heap* heap_;
};

void SnapshotAnalyzer::DumpLibrary(const Library& library) {
  js_.PrintProperty("type", "Library");
  js_.PrintProperty("url", String::Handle(library.url()).ToCString());

  js_.PrintProperty("toplevel_class",
                    GetObjectId(Object::RawCast(library.toplevel_class())));
}

void SnapshotAnalyzer::DumpArray(const Array& array, const char* name) {
  js_.OpenArray(name);
  for (intptr_t i = 0; i < array.Length(); ++i) {
    js_.PrintValue64(GetObjectId(array.At(i)));
  }
  js_.CloseArray();
}

void SnapshotAnalyzer::DumpClass(const Class& klass) {
  js_.PrintProperty("type", "Class");

  auto& class_fields =
      klass.IsTopLevel() ? top_level_class_fields_ : class_fields_;
  const auto& fields =
      class_fields[klass.IsTopLevel()
                       ? ClassTable::IndexFromTopLevelCid(klass.id())
                       : klass.id()];

  js_.PrintProperty("class_id", klass.id());
  js_.PrintProperty("name", String::Handle(klass.Name()).ToCString());
  js_.PrintProperty("super_class", GetObjectId(klass.SuperClass()));

  Zone* zone = thread_->zone();
  Array& array = Array::Handle(zone);

  // We use [fields] instead of [Class.fields()] as a [Field] object may not
  // appear in [Class.fields()] but may still be available (e.g. for
  // `LateInitizializationError`) so we can include all fields of the class we
  // found.
  js_.OpenArray("fields");
  for (uintptr_t i = 0; i < fields.size(); ++i) {
    js_.PrintValue64(GetObjectId(fields[i]->ptr()));
  }
  js_.CloseArray();

  // Here we write information about every slot in an instance. Even if there's
  // no corresponding [Field] object, we will write out an entry describing the
  // slot (e.g. whether it's boxed or not, ...)
  //
  // So this information is always available, whereas the "fields" above only
  // writes non-tree shaken [Field] obejcts.
  if (!klass.IsTopLevel()) {
    DumpClassInstanceSlots(klass, fields);
  }

  array = klass.functions();
  if (!array.IsNull()) {
    DumpArray(array, "functions");
  }

  array = klass.interfaces();
  if (!array.IsNull()) {
    DumpArray(array, "interfaces");
  }

  Library& library = Library::Handle(klass.library());
  if (!library.IsNull()) {
    js_.PrintProperty("library", GetObjectId(klass.library()));
  }
}

void SnapshotAnalyzer::DumpClassInstanceSlots(
    const Class& klass,
    const std::vector<const Field*>& fields) {
  const auto& super_class = Class::Handle(klass.SuperClass());
  auto& field = Field::Handle();
  auto& type = AbstractType::Handle();
  auto class_table = thread_->isolate_group()->class_table();

  const auto bitmap = class_table->GetUnboxedFieldsMapAt(klass.id());

  const intptr_t start_offset = super_class.IsNull()
                                    ? Instance::NextFieldOffset()
                                    : super_class.host_next_field_offset();
  const intptr_t end_offset = klass.host_next_field_offset();

  js_.OpenArray("instance_slots");
  intptr_t offset = start_offset;
  while (offset < end_offset) {
    const bool is_reference = !bitmap.Get(offset / kCompressedWordSize);

    js_.OpenObject();
    js_.PrintProperty("offset", offset);
    js_.PrintPropertyBool("is_reference", is_reference);

    if (offset == klass.host_type_arguments_field_offset()) {
      RELEASE_ASSERT(is_reference);
      js_.PrintProperty("slot_type", "type_arguments_field");
      js_.CloseObject();
      offset += kCompressedWordSize;
      continue;
    }

    // Try to see if the corresponding [Field] object was not tree shaken.
    bool found = false;
    for (uintptr_t i = 0; i < fields.size(); ++i) {
      field = fields[i]->ptr();
      if (field.is_static()) continue;
      if (field.HostOffset() == offset) {
        found = true;
        break;
      }
    }
    if (found) {
      type = field.type();

      intptr_t slots = 0;
      if (field.is_unboxed()) {
        if (type.IsDoubleType()) {
          slots = sizeof(double) / kCompressedWordSize;
        } else if (type.IsIntType()) {
          slots = sizeof(int64_t) / kCompressedWordSize;
        } else if (type.IsFloat32x4Type()) {
          slots = sizeof(simd128_value_t) / kCompressedWordSize;
        } else if (type.IsFloat64x2Type()) {
          slots = sizeof(simd128_value_t) / kCompressedWordSize;
        } else {
          // Rare: Could be that the field type isn't telling us the unboxed
          // type but field is still unboxed (e.g. `dynamic` field which TFA
          // inferred to be of certain type).
          //
          // In this case we treat it as unknown field below (as we don't know
          // it's size).
          slots = -1;
        }
      } else {
        slots = 1;
      }
      if (!field.is_unboxed() || slots > 0) {
        js_.PrintProperty("slot_type", "instance_field");
        js_.PrintProperty64("field", GetObjectId(field.ptr()));
        js_.CloseObject();
        offset += slots * kCompressedWordSize;
        continue;
      }
    }

    // This slot is either an unknown reference field or part of an unknown
    // unboxed field (64-bit integer/double or 128-bit float32x4/float64x2).
    // We cannot know the size or type of the unboxed field as the [Field]
    // object was tree shaken.
    js_.PrintProperty("slot_type", "unknown_slot");
    js_.CloseObject();

    offset += kCompressedWordSize;
  }
  js_.CloseArray();
}

void SnapshotAnalyzer::DumpFunction(const Function& function) {
  js_.PrintProperty("type", "Function");
  js_.PrintProperty("name", function.QualifiedScrubbedNameCString());

  js_.PrintProperty("signature",
                    String::Handle(function.InternalSignature()).ToCString());

  js_.PrintProperty("code", GetObjectId(function.CurrentCode()));
  js_.PrintProperty("owner_class", GetObjectId(function.Owner()));
  if (function.IsClosureFunction()) {
    js_.PrintProperty("parent_function",
                      GetObjectId(function.parent_function()));
  }
}

namespace {
// Try to identify stubs which were effectively copied into the isolate
// instructions section by comparing payloads.
const char* TryIdentifyIsolateSpecificStubCopy(ObjectStore* object_store,
                                               const Code& code) {
#define MATCH(member, name)                                                    \
  if (object_store->member() != Code::null() &&                                \
      StubCode::name().ptr() == object_store->member() &&                      \
      StubCode::name().Size() == code.Size() &&                                \
      memcmp(reinterpret_cast<void*>(code.PayloadStart()),                     \
             reinterpret_cast<void*>(StubCode::name().PayloadStart()),         \
             code.Size()) == 0) {                                              \
    return "_iso_stub_" #name "Stub";                                          \
  }
  OBJECT_STORE_STUB_CODE_LIST(MATCH)
#undef MATCH

  return nullptr;
}
}  // namespace

void SnapshotAnalyzer::DumpCode(const Code& code) {
  js_.PrintProperty("type", "Code");
  const auto instruction_base =
      reinterpret_cast<uint64_t>(info_.vm_isolate_instructions);

  if (code.IsUnknownDartCode()) {
    js_.PrintProperty64("offset", 0);
    js_.PrintProperty64("size", 0);
    js_.PrintProperty("name", "UnknownDartCode");
    js_.PrintProperty("section", "_kDartVmSnapshotInstructions");
    return;
  }

  // On different architectures the type of the underlying
  // dart::uword can result in an unsigned long long vs unsigned long
  // mismatch.
  const auto code_addr = static_cast<uint64_t>(code.PayloadStart());
  js_.PrintProperty64("offset", code_addr - instruction_base);
  js_.PrintProperty64("size", static_cast<uint64_t>(code.Size()));
  js_.PrintProperty("section", "_kDartIsolateSnapshotInstructions");

  if (code.owner() != Object::null()) {
    const auto& owner = Object::Handle(code.owner());
    js_.PrintProperty("owner", GetObjectId(owner.ptr()));
    if (owner.IsClass()) {
      js_.PrintfProperty("name", "new %s",
                         Class::Cast(owner).ScrubbedNameCString());
      js_.PrintPropertyBool("is_stub", true);
    } else if (owner.IsAbstractType()) {
      js_.PrintfProperty("name", "as %s",
                         AbstractType::Cast(owner).ScrubbedNameCString());
      js_.PrintPropertyBool("is_stub", true);
    } else if (owner.IsFunction()) {
      js_.PrintProperty("name", Function::Cast(owner).UserVisibleNameCString());
    } else if (owner.IsSmi()) {
      // This is a class id of the class which owned the function.
      // See Precompiler::DropFunctions.
      const auto cid = Smi::Cast(owner).Value();
      auto class_table = thread_->isolate_group()->class_table();
      if (class_table->IsValidIndex(cid) &&
          class_table->At(cid) != Class::null()) {
        const auto& cls = Class::Handle(class_table->At(cid));
        js_.PrintProperty("owner", GetObjectId(cls.ptr()));
        js_.PrintfProperty("name", "unknown function of %s",
                           Class::Cast(cls).ScrubbedNameCString());
      } else {
        js_.PrintfProperty("name", "unknown function of class #%" Pd "", cid);
      }
    } else {
      // Expected to handle all possibilities.
      UNREACHABLE();
    }
  } else {
    js_.PrintPropertyBool("is_stub", true);

    const auto it = stub_names_.find(code.EntryPoint());
    if (it != stub_names_.end()) {
      js_.PrintProperty("name", it->second);
    } else if (auto stub_name = TryIdentifyIsolateSpecificStubCopy(
                   thread_->isolate_group()->object_store(), code)) {
      js_.PrintProperty("name", stub_name);
    } else {
      // Upstream asserts this is unreachable. It is reachable on our own AOT
      // snapshots: four Code objects, eight bytes each, with a null owner, that
      // are neither in VM_STUB_CODE_LIST nor isolate-specific copies. Aborting
      // the whole dump over them makes analyze_snapshot useless against every
      // snapshot we produce, so they get the name Dart itself gives them.
      //
      // ⚠️ This is a fallback, not a diagnosis. Why our snapshots contain them
      // and Shorebird's visibly do not is still open -- their dump never
      // reaches this branch, so what they would print here is not observable,
      // and this name is ours. Our own Shorebird stubs are NOT the explanation:
      // ResumeOnCPU, RunDartOnCPU and the rest are all in VM_STUB_CODE_LIST and
      // are named through it. Checked, because they were the obvious suspects.
      js_.PrintProperty("name", code.Name());
    }
  }
}

void SnapshotAnalyzer::DumpCode(uword start_pc,
                                uword end_pc,
                                const char* name) {
  js_.PrintProperty("type", "Code");
  const auto instruction_base =
      reinterpret_cast<uint64_t>(info_.vm_isolate_instructions);

  js_.PrintProperty64("offset",
                      static_cast<uint64_t>(start_pc) - instruction_base);
  js_.PrintProperty64("size", static_cast<uint64_t>(end_pc - start_pc));
  js_.PrintProperty("name", name);
  js_.PrintProperty("section", "_kDartIsolateSnapshotInstructions");
}

void SnapshotAnalyzer::DumpField(const Field& field) {
  const auto& name = String::Handle(field.name());
  const auto& type = AbstractType::Handle(field.type());

  js_.PrintProperty("type", "Field");
  js_.PrintProperty("name", name.ToCString());
  js_.PrintProperty64("type_class", GetObjectId(field.type()));
  js_.PrintProperty("owner_class", GetObjectId(field.Owner()));
  if (field.is_static()) {
    js_.PrintProperty("instance", GetObjectId(field.StaticValue()));
    js_.PrintProperty64("static_field_offset",
                        FieldTable::FieldOffsetFor(field.field_id()));
  }
  if (field.HasInitializerFunction()) {
    js_.PrintProperty("initializer_function",
                      GetObjectId(field.InitializerFunction()));
  }

  js_.PrintPropertyBool("is_reference", !field.is_unboxed());
  if (field.is_unboxed()) {
    const char* unboxed_type = nullptr;
    if (type.IsDoubleType()) {
      unboxed_type = "double";
    } else if (type.IsIntType()) {
      unboxed_type = "int";
    } else if (type.IsFloat32x4Type()) {
      unboxed_type = "Float32x4";
    } else if (type.IsFloat64x2Type()) {
      unboxed_type = "Float64x2";
    } else {
      unboxed_type = "unknown";
    }
    js_.PrintProperty("unboxed_type", unboxed_type);
  }

  js_.OpenArray("flags");
  if (field.is_final()) js_.PrintValue("final");
  if (field.is_static()) {
    js_.PrintValue("static");
    if (field.is_shared()) js_.PrintValue("shared");
  }
  if (field.is_instance()) {
    if (field.is_late()) js_.PrintValue("late");
  }
  js_.CloseArray();
}

void SnapshotAnalyzer::DumpString(const String& string) {
  js_.PrintProperty("type", "String");
  js_.PrintProperty("value", string.ToCString());
}

void SnapshotAnalyzer::DumpInstance(const Object& object) {
  js_.PrintProperty("type", "Instance");

  js_.PrintProperty("class", GetObjectId(object.clazz()));

  FieldVisitor visitor(thread_->isolate_group());
  // Two phase algorithm, first discover all relevant objects
  // and assign ids, then write them out.
  std::function<void(ObjectPtr)> print_reference = [&](ObjectPtr value) {
    if (!value.IsHeapObject()) return;
    intptr_t index = GetObjectId(value);
    js_.PrintValue64(index);
  };
  visitor.init(&print_reference);

  js_.OpenArray("references");
  object.ptr().untag()->VisitPointers(&visitor);
  js_.CloseArray();
}

void SnapshotAnalyzer::DumpType(const Type& type) {
  js_.PrintProperty("type", "Type");

  js_.PrintProperty("type_class", GetObjectId(type.type_class()));

  const TypeArguments& arguments = TypeArguments::Handle(type.arguments());
  js_.OpenArray("type_arguments");
  for (intptr_t i = 0; i < arguments.Length(); ++i) {
    js_.PrintValue64(GetObjectId(arguments.TypeAt(i)));
  }
  js_.CloseArray();
}

void SnapshotAnalyzer::DumpObjectPool(const ObjectPool& pool) {
  js_.PrintProperty("type", "ObjectPool");
  js_.OpenArray("references");
  for (intptr_t i = 0; i < pool.Length(); ++i) {
    if (pool.TypeAt(i) == ObjectPool::EntryType::kTaggedObject) {
      // We write (index, offset, value) triplets.
      js_.PrintValue64(i);
      js_.PrintValue64(pool.OffsetFromIndex(i));
      js_.PrintValue64(GetObjectId(pool.ObjectAt(i)));
    }
  }
  js_.CloseArray();
}

void SnapshotAnalyzer::DumpInterestingObjects() {
  // Collect stubs into stub_names to enable quick name lookup
  StubCode::ForEachStub([&](const char* name, uword entry_point) {
    stub_names_[entry_point] = name;
    return true;
  });

  Zone* zone = thread_->zone();
  auto class_table = thread_->isolate_group()->class_table();
  class_table->NumCids();

  heap_->ResetObjectIdTable();
  std::vector<const Object*> discovered_objects;
  Object& object = Object::Handle(zone);
  {
    NoSafepointScope ns(thread_);

    FieldVisitor visitor(thread_->isolate_group());
    std::function<void(ObjectPtr)> handle_object = [&](ObjectPtr value) {
      if (!value.IsHeapObject()) return;

      // Ensure we never handle an object more than once.
      if (heap_->GetObjectId(value) != 0) return;

      heap_->SetObjectId(value, kStartIndex + discovered_objects.size());
      discovered_objects.push_back(&Object::Handle(zone, value));

      // Ensure all references of this object are visited first.
      value->untag()->VisitPointers(&visitor);
    };
    visitor.init(&handle_object);

    // BEGIN Visit all things we are interested in.

    // - All constants reachable via object pool
    object = thread_->isolate_group()->object_store()->global_object_pool();
    handle_object(object.ptr());

    // - All libraries
    object = thread_->isolate_group()->object_store()->libraries();
    object = GrowableObjectArray::Cast(object).data();
    object.ptr().untag()->VisitPointers(&visitor);

    // - All classes
    auto class_table = thread_->isolate_group()->class_table();
    for (intptr_t cid = 0; cid < class_table->NumCids(); ++cid) {
      if (!class_table->HasValidClassAt(cid)) continue;
      object = class_table->At(cid);
      handle_object(object.ptr());
    }

    // - All instructions tables
    const auto& instruction_tables = GrowableObjectArray::Handle(
        thread_->isolate_group()->object_store()->instructions_tables());
    for (intptr_t i = 0; i < instruction_tables.Length(); i++) {
      object = instruction_tables.At(i);
      object = InstructionsTable::Cast(object).code_objects();
      handle_object(object.ptr());
    }

    // - All VM stubs
    for (intptr_t i = 0; i < StubCode::NumEntries(); i++) {
      if (!StubCode::EntryAt(i).IsNull()) {
        handle_object(StubCode::EntryAt(i).ptr());
      }
    }

    // - Object store.
    //
    // This will include a bunch of stuff we don't care about
    // but it will also capture things like isolate specific stubs and
    // canonicalized types which themselves include references to stubs.
    thread_->isolate_group()->object_store()->VisitObjectPointers(&visitor);
  }

  // Sometimes we have [Field] objects for fields but they are not available
  // from [Class.fields] (e.g. late final fields where the slow path uses
  // [Field] from object pool to throw a nice error).
  //
  // So we manually look for all [Field]s and associate them with classes
  // instead of relying on the [Class.fields] array.
  auto& owner = Class::Handle();
  for (uintptr_t i = 0; i < discovered_objects.size(); ++i) {
    const Object& object = *discovered_objects[i];
    if (object.IsField()) {
      const auto& field = Field::Cast(object);
      owner = field.Owner();
      auto& array =
          owner.IsTopLevel() ? top_level_class_fields_ : class_fields_;
      const intptr_t index = owner.IsTopLevel()
                                 ? ClassTable::IndexFromTopLevelCid(owner.id())
                                 : owner.id();
      array[index].push_back(&field);
    }
  }

  // Print information about objects
  js_.OpenArray("objects");

  // The 0 object id is used in the VM's weak hashmap implementation
  // to indicate no value.
  js_.OpenObject();
  js_.PrintProperty("type", "NoValue");
  js_.CloseObject();

  for (size_t id = 0; id < discovered_objects.size(); ++id) {
    const auto* object = discovered_objects[id];
    js_.OpenObject();
    // TODO(balid): Remove this as it can be inferred from the array position.
    // Used for manual debugging at the moment.
    js_.PrintProperty64("id", id + kStartIndex);
    // Order matters here, Strings are a subtype of Instance, for example.
    if (object->IsNull()) {
      js_.PrintProperty("type", "Null");
    } else if (object->IsLibrary()) {
      DumpLibrary(Library::Cast(*object));
    } else if (object->IsObjectPool()) {
      DumpObjectPool(ObjectPool::Cast(*object));
    } else if (object->IsClass()) {
      DumpClass(Class::Cast(*object));
    } else if (object->IsFunction()) {
      DumpFunction(Function::Cast(*object));
    } else if (object->IsCode()) {
      DumpCode(Code::Cast(*object));
    } else if (object->IsField()) {
      DumpField(Field::Cast(*object));
    } else if (object->IsString()) {
      DumpString(String::Cast(*object));
    } else if (object->IsArray()) {
      js_.PrintProperty("type", "Array");
      const Array& array = Array::Handle(Array::RawCast(object->ptr()));
      DumpArray(array, "elements");
    } else if (object->IsType()) {
      DumpType(Type::Cast(*object));
    } else if (object->IsInstance()) {
      DumpInstance(*object);
    }
    js_.CloseObject();
  }

  // Finally dump pseudo-Code objects for all entries in the instructions
  // tables without code objects.
  uint64_t pseudo_code_id = kStartIndex + discovered_objects.size();
  const auto& instruction_tables = GrowableObjectArray::Handle(
      thread_->isolate_group()->object_store()->instructions_tables());
  auto& instructions_table = InstructionsTable::Handle();
  for (intptr_t i = 0; i < instruction_tables.Length(); i++) {
    instructions_table ^= instruction_tables.At(i);
    for (intptr_t index = 0; index < instructions_table.FirstEntryWithCode();
         index++) {
      js_.OpenObject();
      js_.PrintProperty64("id", pseudo_code_id);
      DumpCode(instructions_table.EntryPointAt(index),
               instructions_table.EntryPointAt(index + 1), "Unknown Code");
      js_.CloseObject();
      pseudo_code_id++;
    }
  }

  js_.CloseArray();
}

void SnapshotAnalyzer::DumpMetadata() {
  js_.OpenObject("metadata");
  js_.OpenObject("offsets");
  js_.OpenObject("thread");
  // TODO(balid): Use `dart::compiler::target::` versions.
  js_.PrintProperty("isolate", Thread::isolate_offset());
  js_.PrintProperty("isolate_group", Thread::isolate_group_offset());
  js_.PrintProperty("dispatch_table_array",
                    Thread::dispatch_table_array_offset());
  js_.CloseObject();
  js_.OpenObject("isolate_group");
  js_.PrintProperty("class_table", IsolateGroup::class_table_offset());
  js_.PrintProperty("cached_class_table",
                    IsolateGroup::cached_class_table_table_offset());
  js_.PrintProperty("object_store_offset", IsolateGroup::object_store_offset());
  js_.CloseObject();
  js_.CloseObject();
  js_.PrintProperty64("word_size", dart::compiler::target::kWordSize);
  js_.PrintProperty64("compressed_word_size",
                      dart::compiler::target::kCompressedWordSize);
  js_.PrintProperty64("analyzer_version", kSnapshotAnalyzerVersion);
  js_.CloseObject();
}

void SnapshotAnalyzer::DumpSnapshotInformation(char** buffer,
                                               intptr_t* buffer_length) {
  thread_ = Thread::Current();
  heap_ = thread_->isolate_group()->heap();
  DARTSCOPE(thread_);

  // Open empty object so output is valid/parsable JSON.
  js_.OpenObject();
  js_.OpenObject("snapshot_data");
  // Base addresses of the snapshot data, useful to calculate relative offsets.
  js_.PrintfProperty("vm_data", "%p", info_.vm_snapshot_data);
  js_.PrintfProperty("vm_instructions", "%p", info_.vm_snapshot_instructions);
  js_.PrintfProperty("isolate_data", "%p", info_.vm_isolate_data);
  js_.PrintfProperty("isolate_instructions", "%p",
                     info_.vm_isolate_instructions);
  js_.CloseObject();

  {
    // Debug builds assert that our thread has a lock before accessing
    // vm internal fields.
    SafepointReadRwLocker ml(thread_, thread_->isolate_group()->program_lock());
    DumpInterestingObjects();
    DumpMetadata();
  }

  // Close our empty object.
  js_.CloseObject();

  // Give ownership to caller.
  js_.Steal(buffer, buffer_length);
}

void Dart_DumpSnapshotInformationAsJson(
    const Dart_SnapshotAnalyzerInformation& info,
    char** out,
    intptr_t* out_len) {
  SnapshotAnalyzer analyzer(info);
  analyzer.DumpSnapshotInformation(out, out_len);
}

// ============================================================
// flutter_hot_patcher B2: --shorebird mode
// Outputs Shorebird-compatible JSON with function hashes.
// The hash is SHA-1 of code bytes - stable for same source code,
// changes when function body changes. Self-consistent for our pipeline.
// ============================================================

// flutter_hot_patcher B2: Inline SHA-1 implementation (avoids external deps)
// Based on RFC 3174 reference implementation.
namespace {
struct FhpSHA1Ctx {
  uint32_t state[5];
  uint32_t count[2];
  uint8_t  buffer[64];
};
static void FhpSHA1Init(FhpSHA1Ctx* ctx) {
  ctx->state[0]=0x67452301; ctx->state[1]=0xEFCDAB89;
  ctx->state[2]=0x98BADCFE; ctx->state[3]=0x10325476;
  ctx->state[4]=0xC3D2E1F0;
  ctx->count[0]=ctx->count[1]=0;
}
static inline uint32_t FhpRot(uint32_t x,int n){return (x<<n)|(x>>(32-n));}
static void FhpSHA1Transform(uint32_t state[5], const uint8_t buf[64]) {
  uint32_t a,b,c,d,e,t,w[80];
  for(int i=0;i<16;i++) w[i]=(buf[i*4]<<24)|(buf[i*4+1]<<16)|(buf[i*4+2]<<8)|buf[i*4+3];
  for(int i=16;i<80;i++) w[i]=FhpRot(w[i-3]^w[i-8]^w[i-14]^w[i-16],1);
  a=state[0];b=state[1];c=state[2];d=state[3];e=state[4];
  // ⚠️ do/while(0) is load bearing. This macro expands to six statements and
  // every use below is an unbraced `for` body, so without it only the first --
  // the t= -- was inside the loop and the whole variable rotation ran once,
  // after it. The result was a function that looked like SHA-1, ran without
  // complaint, and produced digests nothing else agrees with.
  #define FF(i,f,k) do { t=FhpRot(a,5)+(f)+e+(k)+w[i]; e=d; d=c; \
                         c=FhpRot(b,30); b=a; a=t; } while (0)
  for(int i= 0;i<20;i++) FF(i,(b&c)|(~b&d),0x5A827999);
  for(int i=20;i<40;i++) FF(i,b^c^d,0x6ED9EBA1);
  for(int i=40;i<60;i++) FF(i,(b&c)|(b&d)|(c&d),0x8F1BBCDC);
  for(int i=60;i<80;i++) FF(i,b^c^d,0xCA62C1D6);
  #undef FF
  state[0]+=a;state[1]+=b;state[2]+=c;state[3]+=d;state[4]+=e;
}
static void FhpSHA1Update(FhpSHA1Ctx* ctx, const uint8_t* data, size_t len) {
  int j = (ctx->count[0]>>3) & 63;
  if((ctx->count[0]+=len<<3)<(uint32_t)(len<<3)) ctx->count[1]++;
  ctx->count[1]+=len>>29;
  size_t i=0;
  if(len>=64-(size_t)j){ memcpy(ctx->buffer+j,data,64-j); FhpSHA1Transform(ctx->state,ctx->buffer); i=64-j; j=0; for(;i+63<len;i+=64) FhpSHA1Transform(ctx->state,data+i); }
  memcpy(ctx->buffer+j,data+i,len-i);
}
static void FhpSHA1Final(uint8_t digest[20], FhpSHA1Ctx* ctx) {
  uint8_t finalcount[8];
  for(int i=0;i<8;i++) finalcount[i]=(uint8_t)((i<4)?ctx->count[1]>>((3-i)*8):ctx->count[0]>>((7-i)*8));
  FhpSHA1Update(ctx,(uint8_t*)"\x80",1);
  while((ctx->count[0]&504)!=448) FhpSHA1Update(ctx,(uint8_t*)"\0",1);
  FhpSHA1Update(ctx,finalcount,8);
  for(int i=0;i<20;i++) digest[i]=(uint8_t)(ctx->state[i>>2]>>((3-(i&3))*8));
}
static void FhpSHA1(const uint8_t* data, size_t len, uint8_t digest[20]) {
  FhpSHA1Ctx ctx; FhpSHA1Init(&ctx); FhpSHA1Update(&ctx,data,len); FhpSHA1Final(digest,&ctx);
}
} // namespace (anonymous for SHA1)

namespace {

// Compute SHA-1 of instruction bytes as hex string.
std::string Sha1HexOf(const uint8_t* data, size_t len) {
  uint8_t digest[20];
  FhpSHA1(data, len, digest);
  char hex[41];
  for (int i = 0; i < 20; i++) {
    snprintf(hex + i * 2, 3, "%02x", digest[i]);
  }
  return std::string(hex);
}

// Collect PP slot indices used by a function.
// Shorebird's self_hash. The algorithm is reconstructed rather than guessed --
// see SUBGRAPH_HASHER_RECON.md in the research tree for how each rule was
// established and what the evidence was.
//
// It is SHA-1 over a stream of entries, not over the instruction bytes. Each
// entry is two little-endian int32s, a kind and a value, and the value is
// deliberately lossy: pool and field references carry an ordinal within the
// function rather than the real index, which is what lets the hash survive
// relinking, and a local branch carries a constant.
//
// ⚠️ Reproduces 1185 of Shorebird's own 1380 functions exactly. The remaining
// 195 need the callee walk simulated, because the ordinal counters are shared
// across it -- so this is a faithful implementation of a partly-solved
// algorithm, not a finished one. Do not read a matching hash as proof that two
// builds agree; read a differing one as proof that they do not.
enum ShorebirdEntryKind {
  kEntryCodeName = 0,
  kEntryOffsetFromPayloadStart = 1,
  kEntryObjectPoolLoadIndex = 2,
  kEntryDispatchTableCall = 3,
  kEntryExternalBranchTargetIndex = 4,
  kEntryLocalBranch = 5,
  kEntryFieldTableLoadIndex = 6,
  kEntryRawInstructionBits = 7,
  kEntryIndirectStaticCall = 8,
};

static constexpr uint32_t kArm64Nop = 0xD503201F;
static constexpr uint32_t kPPRegister = 27;
static constexpr uint32_t kTHRRegister = 26;
static constexpr uint32_t kDispatchTableRegister = 21;

// (base, dest, byte offset) for an unsigned-offset load or store.
static bool DecodeLoadStore(uint32_t w, uint32_t* base, uint32_t* dest,
                            uint32_t* offset) {
  if ((w & 0x3B000000) != 0x39000000) return false;
  *base = (w >> 5) & 0x1F;
  *dest = w & 0x1F;
  *offset = ((w >> 10) & 0xFFF) << (w >> 30);
  return true;
}

// ldar / stlr, which the field table path also reaches through.
static bool DecodeAcquireRelease(uint32_t w, uint32_t* base, uint32_t* dest) {
  const uint32_t masked = w & 0x3FDFFC00;
  if (masked != 0x08DFFC00 && masked != 0x089FFC00) return false;
  *base = (w >> 5) & 0x1F;
  *dest = w & 0x1F;
  return true;
}

// 64-bit `add xD, xN, #imm{, lsl 12}`.
//
// ⚠️ The mask is 0xFF800000, not 0x7F800000. Masking bit 31 away makes this
// never match, and a matcher that cannot fire reports the same result as a
// refuted hypothesis.
static bool DecodeAddImmediate(uint32_t w, uint32_t* base, uint32_t* dest,
                               uint32_t* imm) {
  if ((w & 0xFF800000) != 0x91000000) return false;
  *base = (w >> 5) & 0x1F;
  *dest = w & 0x1F;
  *imm = (w >> 10) & 0xFFF;
  if ((w >> 22) & 1) *imm <<= 12;
  return true;
}

// ldp / stp with a signed-offset immediate.
static bool DecodePair(uint32_t w, uint32_t* base, uint32_t* offset) {
  if ((w & 0x3A000000) != 0x28000000) return false;
  *base = (w >> 5) & 0x1F;
  *offset = ((w >> 15) & 0x7F) * 8;
  return true;
}

// Branch displacement in instructions, for the forms that carry one.
static bool DecodeBranchDelta(uint32_t w, int32_t* delta) {
  if ((w & 0x7C000000) == 0x14000000) {           // b / bl
    uint32_t off = w & 0x03FFFFFF;
    *delta = (off >= (1u << 25)) ? static_cast<int32_t>(off) - (1 << 26)
                                 : static_cast<int32_t>(off);
    return true;
  }
  if ((w & 0xFF000010) == 0x54000000 ||           // b.cond
      (w & 0x7E000000) == 0x34000000) {           // cbz / cbnz
    uint32_t off = (w >> 5) & 0x7FFFF;
    *delta = (off >= (1u << 18)) ? static_cast<int32_t>(off) - (1 << 19)
                                 : static_cast<int32_t>(off);
    return true;
  }
  if ((w & 0x7E000000) == 0x36000000) {           // tbz / tbnz
    uint32_t off = (w >> 5) & 0x3FFF;
    *delta = (off >= (1u << 13)) ? static_cast<int32_t>(off) - (1 << 14)
                                 : static_cast<int32_t>(off);
    return true;
  }
  return false;
}

// Assigns each key an ordinal on first sight and records the keys in that
// order, so the caller gets the ordinal stream and the key list from one pass.
static intptr_t Ordinal(std::map<intptr_t, intptr_t>* seen,
                        std::vector<intptr_t>* order,
                        intptr_t key) {
  auto it = seen->find(key);
  if (it != seen->end()) return it->second;
  const intptr_t next = static_cast<intptr_t>(seen->size());
  (*seen)[key] = next;
  order->push_back(key);
  return next;
}

// One scan, four outputs. self_hash, the pool references, the field table
// references and the external branch targets all come from the same walk over
// the same instructions.
//
// ⚠️ This is deliberate rather than tidy-minded. self_pp used to be produced by
// a second, independent scan, and it had silently fallen behind: it recognised
// one pool access form while the hash recognised three, so it under-reported.
// Two scans of the same thing drift, and the drift is invisible from the
// output. Anything derived from these instructions belongs here.
// One step of the "subgraph" hasher's stream. That hasher takes the instruction
// stream verbatim -- it does not classify -- so it needs one step per word, and
// the classifying scan below cannot produce them: it collapses multi-instruction
// forms into a single entry.
//
// `is_branch_out` marks a branch whose target leaves this function. The walk
// recurses there and the branch itself contributes nothing; every other step is
// a RawInstructionBits entry carrying `word`.
struct ShorebirdSubgraphStep {
  uint32_t word;
  bool is_branch_out;
  intptr_t external_rel;  // byte offset from this payload's start; may be < 0
};

struct ShorebirdCodeFacts {
  std::string self_hash;
  std::vector<intptr_t> pool_indices;   // first-seen order
  std::vector<intptr_t> field_indices;  // first-seen order
  std::vector<ShorebirdSubgraphStep> subgraph_steps;
  // Targets of `b`/`bl` instructions that land OUTSIDE this function, as byte
  // offsets relative to its own payload start (so they can be negative).
  // Resolving one to a function needs the whole table, which is why the edge
  // set is built separately, in ShorebirdCallGraph below.
  //
  // These come for free: the hash already has to tell an external branch from a
  // local one, because it encodes the former as an ordinal and the latter as a
  // bare marker.
  std::vector<intptr_t> external_targets;  // first-seen order
};

ShorebirdCodeFacts ComputeShorebirdCodeFacts(const uint8_t* code,
                                             intptr_t size) {
  std::vector<uint8_t> stream;
  std::map<intptr_t, intptr_t> pool, external, field;
  std::vector<intptr_t> pool_order, field_order, external_order;

  auto emit = [&](int32_t kind, uint32_t value) {
    for (int i = 0; i < 4; i++) stream.push_back((kind >> (i * 8)) & 0xFF);
    for (int i = 0; i < 4; i++) stream.push_back((value >> (i * 8)) & 0xFF);
  };

  const intptr_t words = size / 4;
  auto word_at = [&](intptr_t i) {
    uint32_t w;
    memcpy(&w, code + i * 4, 4);
    return w;
  };


  emit(kEntryOffsetFromPayloadStart, 0);

  intptr_t i = 0;
  while (i < words) {
    const uint32_t w = word_at(i);
    uint32_t base, dest, offset, imm;

    // A pool access with a large displacement, the PrepareLargeOffset shape.
    if (DecodeAddImmediate(w, &base, &dest, &imm) && base == kPPRegister &&
        i + 1 < words) {
      uint32_t total = imm, consumed = 2;
      uint32_t b2, d2, i2;
      if (DecodeAddImmediate(word_at(i + 1), &b2, &d2, &i2) && b2 == dest &&
          d2 == dest && i + 2 < words) {
        total += i2;
        consumed = 3;
      }
      const uint32_t tail = word_at(i + consumed - 1);
      uint32_t tb, td, to;
      bool ok = DecodeLoadStore(tail, &tb, &td, &to) && tb == dest;
      if (!ok && DecodePair(tail, &tb, &to)) ok = (tb == dest);
      if (ok) {
        emit(kEntryObjectPoolLoadIndex,
             Ordinal(&pool, &pool_order, (total + to - 16) / 8));
        i += consumed;
        while (i < words && word_at(i) == kArm64Nop) i++;
        continue;
      }
    }

    if (DecodePair(w, &base, &offset) && base == kPPRegister) {
      emit(kEntryObjectPoolLoadIndex, Ordinal(&pool, &pool_order, (offset - 16) / 8));
      i++;
      while (i < words && word_at(i) == kArm64Nop) i++;
      continue;
    }

    if (DecodeLoadStore(w, &base, &dest, &offset)) {
      if (base == kPPRegister) {
        emit(kEntryObjectPoolLoadIndex, Ordinal(&pool, &pool_order, (offset - 16) / 8));
        // The load owns its whole padded footprint; the NOPs after it are not
        // entries of their own.
        i++;
        while (i < words && word_at(i) == kArm64Nop) i++;
        continue;
      }
      if (base == kTHRRegister && i + 1 < words) {
        uint32_t nb, nd, no = 0;
        if ((DecodeLoadStore(word_at(i + 1), &nb, &nd, &no) ||
             DecodeAcquireRelease(word_at(i + 1), &nb, &nd)) &&
            nb == dest) {
          emit(kEntryFieldTableLoadIndex, Ordinal(&field, &field_order, no / 8));
          i += 2;
          continue;
        }
        uint32_t ab, ad, ai;
        if (i + 2 < words && DecodeAddImmediate(word_at(i + 1), &ab, &ad, &ai) &&
            ab == dest) {
          uint32_t tb, td, to = 0;
          if ((DecodeLoadStore(word_at(i + 2), &tb, &td, &to) ||
               DecodeAcquireRelease(word_at(i + 2), &tb, &td)) &&
              tb == ad) {
            emit(kEntryFieldTableLoadIndex, Ordinal(&field, &field_order, (ai + to) / 8));
            i += 3;
            continue;
          }
        }
      }
    }

    // Dispatch table call: <compute cid> ; ldr xN,[x21,xM,lsl 3] ; blr xN.
    if (i + 2 < words) {
      const uint32_t table = word_at(i + 1), call = word_at(i + 2);
      if ((table & 0xFFE0FC00) == 0xF8607800 &&
          ((table >> 5) & 0x1F) == kDispatchTableRegister &&
          (call & 0xFFFFFC1F) == 0xD63F0000 &&
          ((call >> 5) & 0x1F) == (table & 0x1F)) {
        emit(kEntryDispatchTableCall, 1);
        i += 3;
        continue;
      }
    }

    int32_t delta;
    if (DecodeBranchDelta(w, &delta)) {
      const int64_t target = i * 4 + static_cast<int64_t>(delta) * 4;
      if (target >= 0 && target < size) {
        emit(kEntryLocalBranch, 1);
      } else if ((w & 0x7C000000) == 0x14000000) {
        emit(kEntryExternalBranchTargetIndex,
             Ordinal(&external, &external_order, static_cast<intptr_t>(target)));
      } else {
        emit(kEntryRawInstructionBits, w);
      }
      i++;
      continue;
    }

    emit(kEntryRawInstructionBits, w);
    i++;
  }

  ShorebirdCodeFacts facts;
  facts.self_hash = Sha1HexOf(stream.data(), stream.size());
  facts.pool_indices = std::move(pool_order);
  facts.field_indices = std::move(field_order);
  facts.external_targets = std::move(external_order);

  // A second pass over the same instructions, which the note above warns
  // against -- so here is why it is not the drift that note is about. The loop
  // above advances by a variable stride, because a pool load owns its padding
  // and a field-table access spans two or three instructions. The "subgraph"
  // hasher collapses nothing, so it needs a step per word and cannot share that
  // loop. What the two must agree on is which branches leave the function, and
  // that agreement is structural: both ask DecodeBranchDelta and compare the
  // target with [0, size).
  facts.subgraph_steps.reserve(words);
  for (intptr_t k = 0; k < words; k++) {
    ShorebirdSubgraphStep step = {word_at(k), false, 0};
    int32_t delta;
    if (DecodeBranchDelta(step.word, &delta)) {
      const int64_t target = k * 4 + static_cast<int64_t>(delta) * 4;
      if (target < 0 || target >= size) {
        step.is_branch_out = true;
        step.external_rel = static_cast<intptr_t>(target);
      }
    }
    facts.subgraph_steps.push_back(step);
  }
  return facts;
}


// Enumerate all Code objects in the snapshot in offset order.
struct CodeEntry {
  std::string name;
  intptr_t index_in_entries;
  intptr_t offset;   // from isolate_snapshot_instructions base
  intptr_t size;
  const uint8_t* payload;
};

// 枚举快照中的全部 Code 对象。
//
// 早期实现遍历 cls.functions()，但 **AOT 快照里该数组多被清空**，
// 结果只找到一百多个函数、遗漏 app 自身代码；且它把 VM 区的 Code 也按
// isolate 基址算偏移，产生负值。
//
// 这里改用与上游 SnapshotAnalyzer::DumpInterestingObjects 相同的可达对象图
// 遍历：从 global object pool、libraries、class table、closure_functions 出发
// 递归 VisitPointers，沿途收集 Code。凡 payload 落在 isolate instructions
// 基址之前的（即 VM 区）一律跳过。
void CollectAllCodes(
    IsolateGroup* isolate_group,
    const uintptr_t isolate_instr_base,
    std::vector<CodeEntry>& out_codes) {
  Thread* thread = Thread::Current();
  Zone* zone = thread->zone();

  // In AOT with bare instructions -- which is every snapshot gen_snapshot
  // produces -- app functions have NO individual Code object on the heap. They
  // exist only as entries in the InstructionsTable. Walking the heap looking
  // for Code, which is what this used to do, finds 1608 objects on a hello.dart
  // snapshot and every one of them is VM or stub code: measured, all their
  // payloads land below the isolate instructions image, the closest 3.6KB under
  // its base and the furthest 74MB under.
  //
  // ⚠️ That is worth stating because the symptom pointed somewhere else for
  // three rounds. Every payload being below the base looks exactly like a wrong
  // base, and it is not: the image's start_pc is exactly
  // info.vm_isolate_instructions. The base was always right and the enumeration
  // was always wrong.
  //
  // The entries from first_entry_with_code onwards are the ones that carry a
  // Code, and they are what Shorebird's functions array is: their
  // index_in_entries runs 0..1379 on this fixture.
  Object& tables = Object::Handle(
      zone, isolate_group->object_store()->instructions_tables());
  if (tables.IsNull()) return;

  const auto& table_list = GrowableObjectArray::Cast(tables);
  InstructionsTable& table = InstructionsTable::Handle(zone);
  Array& code_objects = Array::Handle(zone);
  Code& code = Code::Handle(zone);
  Object& owner = Object::Handle(zone);

  for (intptr_t t = 0; t < table_list.Length(); t++) {
    table ^= table_list.At(t);
    if (table.IsNull()) continue;
    code_objects = table.code_objects();
    if (code_objects.IsNull()) continue;

    const intptr_t first = table.FirstEntryWithCode();
    for (intptr_t i = 0; i < code_objects.Length(); i++) {
      code ^= code_objects.At(i);
      if (code.IsNull()) continue;

      // The table's own address, not Code::PayloadStart(). In bare
      // instructions mode a Code object does not own its instructions, and
      // asking it produced payloads about 1.5MB below the image -- which looks
      // like a wrong base and is not one. EntryPointAt takes an ABSOLUTE entry
      // index, so first_entry_with_code has to be added; InstructionsLengthAt
      // takes a relative one and adds it itself.
      const uintptr_t payload =
          static_cast<uintptr_t>(table.EntryPointAt(first + i));
      if (payload == 0) continue;

      CodeEntry entry;
      owner = code.owner();
      if (!owner.IsNull() && owner.IsFunction()) {
        // Code::QualifiedName is what produces their "[Optimized] X" form; it
        // is the same function Dart uses everywhere else, so the prefix comes
        // from upstream rather than being pasted on here.
        entry.name = code.QualifiedName(
            NameFormattingParams(Object::kUserVisibleName));
      } else if (code.IsStubCode()) {
        entry.name = std::string("[Stub] ") + code.Name();
      } else {
        entry.name = code.Name();
      }
      entry.offset = static_cast<intptr_t>(payload - isolate_instr_base);
      // The table knows the real extent, including trimming the `brk #0`
      // padding off the last entry; Code::Size() does not.
      entry.size = table.InstructionsLengthAt(i);
      entry.payload = reinterpret_cast<const uint8_t*>(payload);
      entry.index_in_entries = -1;
      out_codes.push_back(std::move(entry));
    }
  }

  std::sort(out_codes.begin(), out_codes.end(),
            [](const CodeEntry& a, const CodeEntry& b) {
              return a.offset < b.offset;
            });
  out_codes.erase(std::unique(out_codes.begin(), out_codes.end(),
                              [](const CodeEntry& a, const CodeEntry& b) {
                                return a.offset == b.offset;
                              }),
                  out_codes.end());
  for (intptr_t i = 0; i < static_cast<intptr_t>(out_codes.size()); ++i) {
    out_codes[i].index_in_entries = i;
  }
}

// The direct call graph, one sorted callee list per entry.
//
// An edge u -> v exists exactly when u contains a `b` or `bl` whose target
// leaves u and lands inside v. That is not a guess about what their `callees`
// field means -- it is measured against it: on their own base.so this predicate
// reproduces all 1380 callee sets exactly, 3629 of 3629 edges, with nothing
// extra and nothing missing (dd_table_model.py, stage 1).
//
// ⚠️ Encoding forms covered: the two unconditional immediate branches only, both
// of which satisfy `w & 0x7C000000 == 0x14000000`. Conditional branches, cbz /
// tbz and the register-indirect `blr` are deliberately NOT edges, and the
// 3629/3629 match is what says they need not be -- a compiler does not reach
// another function with `b.eq`.
//
// The entry containing `offset`, or -1 if the offset falls in the padding
// between entries. Requires `codes` sorted by offset, which CollectAllCodes
// leaves it.
//
// Shared by the callee graph and the subgraph walk deliberately: they must agree
// on what "lands inside v" means, and two copies of an upper_bound would be free
// to disagree.
intptr_t ShorebirdEntryContaining(const std::vector<CodeEntry>& codes,
                                  intptr_t offset) {
  // Upper bound on offset, then step back one: the entry that could contain the
  // target is the last one starting at or before it.
  auto it = std::upper_bound(codes.begin(), codes.end(), offset,
                             [](intptr_t value, const CodeEntry& e) {
                               return value < e.offset;
                             });
  if (it == codes.begin()) return -1;
  --it;
  if (offset >= it->offset + it->size) return -1;
  return it->index_in_entries;
}

// Requires `codes` to be sorted by offset, which CollectAllCodes leaves it.
std::vector<std::vector<intptr_t>> ShorebirdCallGraph(
    const std::vector<CodeEntry>& codes,
    const std::vector<ShorebirdCodeFacts>& facts) {
  const intptr_t n = static_cast<intptr_t>(codes.size());
  std::vector<std::vector<intptr_t>> callees(n);
  for (intptr_t u = 0; u < n; u++) {
    std::set<intptr_t> edges;
    for (intptr_t rel : facts[u].external_targets) {
      const intptr_t v = ShorebirdEntryContaining(codes, codes[u].offset + rel);
      if (v >= 0) edges.insert(v);
    }
    callees[u].assign(edges.begin(), edges.end());
  }
  return callees;
}

// Shorebird's subgraph_hash, one per entry.
//
// Recovered from their analyze_snapshot rather than guessed. SubgraphHasher
// holds THREE Hashers, and their own constructor names them: "subgraph" at
// this+0x28, "object_pool" at this+0x60 and "self" at this+0x98, each a
// std::string followed by the vector<Entry> the digest is taken over. The
// entries every Hasher receives are routed by AccumulateRecursive
// (0x100196694), and the routing is what separates the three hashes:
//
//   * "self" is written only when the `int depth` argument is zero -- every
//     push to this+0xb0 sits behind `cbnz w21`. So self_hash is the root's own
//     entries and nothing else.
//   * "subgraph" receives the instruction stream verbatim: one
//     RawInstructionBits entry per word (the push at 0x100196950-0x100196960),
//     and NOT the classified ObjectPoolLoadIndex / FieldTableLoadIndex /
//     DispatchTableCall / ExternalBranchTargetIndex entries the other two get.
//     Where they collapse a multi-instruction form into one entry it keeps all
//     of the words: the truncations at 0x100197448 and 0x1001974ec pop the
//     already-emitted entries off "object_pool" and "self" only.
//   * "object_pool" additionally carries a CodeName entry, pushed once by the
//     constructor at 0x100195f68 into this+0x78 -- which is why
//     op_subgraph_hash never equals self_hash and subgraph_hash sometimes does.
//
// The walk itself: AccumulateRecursive pushes OffsetFromPayloadStart, then
// tests a std::vector<bool> at this+0x00 indexed by the entry's index in the
// instructions table and returns immediately if the bit is set (0x100196890).
// So the bound is a per-root visited set, NOT a depth limit -- `depth` is only
// the self_hash gate and the log indent. Recursion is at the call site, in
// instruction order, with depth+1 (the single self-call at 0x100196928).
//
// Measured: this reproduces the subgraph_hash of all 1380 functions in their own
// base.so exactly -- digests, not a partition. Note that their partition IS the
// discrete one (1380 distinct values), so a partition comparison would have been
// vacuous here; the criterion is digest equality.
//
// ⚠️ Encoding forms this covers, because the negative half of the claim needs
// it: a call site is any branch DecodeBranchDelta recognises (b, bl, b.cond,
// cbz/cbnz, tbz/tbnz) whose target leaves the function and lands inside another
// entry. On their base.so all 4997 of them are b/bl and all resolve, and zero
// conditional branches leave a function -- so the wider rule and the b/bl rule
// coincide on that corpus and the extra generality is untested rather than
// wrong.
std::vector<std::string> ShorebirdSubgraphHashes(
    const std::vector<CodeEntry>& codes,
    const std::vector<ShorebirdCodeFacts>& facts) {
  const intptr_t n = static_cast<intptr_t>(codes.size());
  std::vector<std::string> out;
  out.reserve(n);

  std::vector<uint8_t> stream;
  std::vector<bool> visited(n);
  // (entry, next step) -- an explicit stack rather than recursion, because the
  // callee expansion is spliced in at the call site and so the caller has to be
  // resumed mid-body.
  std::vector<std::pair<intptr_t, intptr_t>> stack;

  auto emit = [&](int32_t kind, uint32_t value) {
    for (int i = 0; i < 4; i++) stream.push_back((kind >> (i * 8)) & 0xFF);
    for (int i = 0; i < 4; i++) stream.push_back((value >> (i * 8)) & 0xFF);
  };

  for (intptr_t root = 0; root < n; root++) {
    stream.clear();
    visited.assign(n, false);
    stack.clear();

    // OffsetFromPayloadStart carries the target's offset within the entry it
    // lands in, and it is pushed BEFORE the visited test -- so a second arrival
    // at an already-expanded entry still contributes this one entry.
    emit(kEntryOffsetFromPayloadStart, 0);
    visited[root] = true;
    stack.push_back({root, 0});

    while (!stack.empty()) {
      const intptr_t u = stack.back().first;
      const intptr_t k = stack.back().second;
      const std::vector<ShorebirdSubgraphStep>& steps =
          facts[u].subgraph_steps;
      if (k >= static_cast<intptr_t>(steps.size())) {
        stack.pop_back();
        continue;
      }
      stack.back().second = k + 1;
      const ShorebirdSubgraphStep& step = steps[k];
      if (!step.is_branch_out) {
        emit(kEntryRawInstructionBits, step.word);
        continue;
      }
      const intptr_t target = codes[u].offset + step.external_rel;
      const intptr_t v = ShorebirdEntryContaining(codes, target);
      if (v < 0) {
        // Not a call: it reaches the padding between entries. Their walk would
        // index the visited bitset with -1, so this cannot be a shape their own
        // input takes -- keeping the word is the conservative reading.
        emit(kEntryRawInstructionBits, step.word);
        continue;
      }
      emit(kEntryOffsetFromPayloadStart,
           static_cast<uint32_t>(target - codes[v].offset));
      if (visited[v]) continue;
      visited[v] = true;
      stack.push_back({v, 0});
    }
    out.push_back(Sha1HexOf(stream.data(), stream.size()));
  }
  return out;
}

// Whether a function has an identity to key a DD table entry on: the owner is a
// Function, or it is an allocation stub. Type-test stubs and the owner-less
// stubs do not, even though many of them do have callers.
//
// This is the same partition print_dd_function_identity_to uses, derived
// independently from a row count there and from a table's entry count here, and
// both come out at 1179 + 87.
bool ShorebirdHasIdentity(const std::string& name) {
  return name.rfind("[Optimized]", 0) == 0 ||
         name.rfind("[Stub] Allocate ", 0) == 0;
}

}  // namespace

// Dumps Shorebird-compatible analyze_snapshot JSON (--shorebird mode).
// Output format matches Shorebird's analyze_snapshot --shorebird JSON:
//   {"shorebird":"true","snapshot_data":{...},"functions":[...]}
// Each function entry: {name, index_in_entries, offset, size,
//                       self_hash, subgraph_hash, op_subgraph_hash,
//                       self_pp, subgraph_pp, callees, ...}
// flutter_hot_patcher: Shorebird's --dump_class_table.
//
// This is wiring, not a new dump. GetClassTableLinkInfo already walks a live
// isolate's class table and produces exactly {id, name, hash} per class, and
// our --print_class_table_link_info_to output is byte-identical to theirs, so
// the hashes here are already known to agree with Shorebird's.
// Shorebird's --dump_blobs: the four snapshot regions concatenated, which their
// help describes as being for "avoiding Mach-O/ELF differences".
//
// ⚠️ The lengths are the ones the VM knows, NOT the ELF section sizes, and that
// distinction is measured rather than assumed. On their own base.so the blob is
// 669622 bytes while .rodata plus .text is 669760 -- the 138-byte difference is
// section alignment padding, and using the section sizes would have produced a
// blob that looks right and is wrong.
//
// Data regions carry their length in the snapshot header; instructions regions
// carry theirs in the image header. Neither is in
// Dart_SnapshotAnalyzerInformation, which is why this needed finding.
//
// The order -- both data regions, then both instructions regions -- is taken
// from their output: it begins with the vm data magic and the instructions
// bytes appear after all of the data.
static intptr_t DataRegionSize(const uint8_t* region) {
  if (region == nullptr) return 0;
  const Snapshot* snapshot = Snapshot::SetupFromBuffer(region);
  return snapshot == nullptr ? 0 : snapshot->length();
}

static intptr_t InstructionsRegionSize(const uint8_t* region) {
  if (region == nullptr) return 0;
  Image image(region);
  const uword start = reinterpret_cast<uword>(region);
  const uword object_start = reinterpret_cast<uword>(image.object_start());
  return static_cast<intptr_t>((object_start - start) + image.object_size());
}

void Dart_DumpBlobs(const Dart_SnapshotAnalyzerInformation& info,
                    char** out,
                    intptr_t* out_len) {
  const uint8_t* regions[4] = {
      info.vm_snapshot_data, info.vm_isolate_data,
      info.vm_snapshot_instructions, info.vm_isolate_instructions};
  const intptr_t sizes[4] = {
      DataRegionSize(regions[0]), DataRegionSize(regions[1]),
      InstructionsRegionSize(regions[2]), InstructionsRegionSize(regions[3])};

  intptr_t total = 0;
  for (intptr_t i = 0; i < 4; i++) total += sizes[i];

  char* buffer = reinterpret_cast<char*>(malloc(total));
  intptr_t cursor = 0;
  for (intptr_t i = 0; i < 4; i++) {
    if (sizes[i] > 0) memcpy(buffer + cursor, regions[i], sizes[i]);
    cursor += sizes[i];
  }
  *out = buffer;
  *out_len = total;
}

void Dart_DumpClassTableAsJson(const Dart_SnapshotAnalyzerInformation& info,
                               char** out,
                               intptr_t* out_len) {
  Thread* thread = Thread::Current();
  DARTSCOPE(thread);
  const std::unique_ptr<ClassTableLinkInfo> table =
      GetClassTableLinkInfo(thread);
  table->WriteDebugInfoToBuffer(out, out_len);
}

// Shorebird's `--compute_dd_table=<file>`: which functions go in the DD table,
// under a byte budget given by `--dd_max_bytes` (their own error message names
// the default, 10000).
//
// The algorithm is `CascadeLimiter`, from their private
// `runtime/vm/shorebird/cascade_limiter.cc`; see cascade_limiter.h for what was
// read out of the disassembly and what is our own encoding.
//
// ⚠️ INTERFACE DEVIATION, stated rather than hidden. Their exported symbol is
//   Dart_ComputeDDTable(char**, long*, char**, long*, long long, char const*,
//                       long)
// -- two output buffers, a budget, and one input buffer. We attribute only the
// budget and one output pair with any confidence, so rather than invent roles
// for the other four parameters this follows the shape of the neighbouring
// entry points in this file. Same class of known deviation as LinkOracle's
// Install() and the DDFunctionIdentity class name.
void Dart_ComputeDDTable(const Dart_SnapshotAnalyzerInformation& info,
                         int64_t max_bytes,
                         char** out,
                         intptr_t* out_len) {
  Thread* thread = Thread::Current();
  IsolateGroup* ig = thread->isolate_group();
  DARTSCOPE(thread);

  const uintptr_t isolate_instr_base =
      reinterpret_cast<uintptr_t>(info.vm_isolate_instructions);

  std::vector<CodeEntry> codes;
  {
    SafepointReadRwLocker ml(thread, ig->program_lock());
    CollectAllCodes(ig, isolate_instr_base, codes);
  }

  const intptr_t n = static_cast<intptr_t>(codes.size());
  std::vector<ShorebirdCodeFacts> facts;
  facts.reserve(n);
  std::vector<int64_t> sizes(n);
  std::vector<std::string> hashes(n);
  for (intptr_t i = 0; i < n; i++) {
    facts.push_back(ComputeShorebirdCodeFacts(codes[i].payload, codes[i].size));
    sizes[i] = static_cast<int64_t>(codes[i].size);
    // An empty hash is how CascadeLimiter::Run is told a node is ineligible;
    // see the note in cascade_limiter.h. The other half of eligibility ("has a
    // caller") it derives from the graph itself.
    if (ShorebirdHasIdentity(codes[i].name)) {
      hashes[i] = facts[i].self_hash;
    }
  }

  const std::vector<std::vector<intptr_t>> callees =
      ShorebirdCallGraph(codes, facts);
  std::unordered_map<int64_t, std::unordered_set<int64_t>> adjacency;
  for (intptr_t u = 0; u < n; u++) {
    if (callees[u].empty()) continue;
    adjacency[u].insert(callees[u].begin(), callees[u].end());
  }

  const std::vector<int64_t> selected =
      CascadeLimiter::Run(adjacency, sizes, hashes, n, max_bytes);
  const std::vector<CascadeLimiterEntry> entries =
      CascadeLimiter::BuildEntries(selected, sizes, hashes);

  MallocWriteStream stream(/*initial_size=*/64 * KB);
  CascadeLimiter::WriteEntries(&stream, entries);
  *out_len = stream.bytes_written();
  *out = reinterpret_cast<char*>(malloc(*out_len));
  memcpy(*out, stream.buffer(), *out_len);
}

void Dart_DumpSnapshotInformationShorebirdAsJson(
    const Dart_SnapshotAnalyzerInformation& info,
    char** out,
    intptr_t* out_len) {
  Thread* thread = Thread::Current();
  IsolateGroup* ig = thread->isolate_group();
  DARTSCOPE(thread);

  const uintptr_t isolate_instr_base =
      reinterpret_cast<uintptr_t>(info.vm_isolate_instructions);
  
  // Collect all Code objects
  std::vector<CodeEntry> codes;
  SafepointReadRwLocker ml(thread, ig->program_lock());
  CollectAllCodes(ig, isolate_instr_base, codes);
  
  JSONWriter js;
  js.OpenObject();
  js.PrintProperty("shorebird", "true");
  
  // snapshot_data section
  js.OpenObject("snapshot_data");
  js.PrintfProperty("vm_data", "%p", info.vm_snapshot_data);
  js.PrintfProperty("vm_instructions", "%p", info.vm_snapshot_instructions);
  js.PrintfProperty("isolate_data", "%p", info.vm_isolate_data);
  js.PrintfProperty("isolate_instructions", "%p", info.vm_isolate_instructions);
  js.CloseObject();
  
  // One scan up front, because the callee edges need every entry's targets
  // resolved against every entry's extent.
  std::vector<ShorebirdCodeFacts> all_facts;
  all_facts.reserve(codes.size());
  for (const auto& entry : codes) {
    all_facts.push_back(ComputeShorebirdCodeFacts(entry.payload, entry.size));
  }
  const std::vector<std::vector<intptr_t>> callees =
      ShorebirdCallGraph(codes, all_facts);
  const std::vector<std::string> subgraph_hashes =
      ShorebirdSubgraphHashes(codes, all_facts);

  // functions array
  js.OpenArray("functions");
  for (intptr_t ci = 0; ci < static_cast<intptr_t>(codes.size()); ci++) {
    const auto& entry = codes[ci];
    js.OpenObject();
    js.PrintProperty("name", entry.name.c_str());
    js.PrintProperty64("index_in_entries", entry.index_in_entries);
    js.PrintProperty64("offset", entry.offset);
    js.PrintProperty64("size", entry.size);

    const ShorebirdCodeFacts& facts = all_facts[ci];
    js.PrintProperty("self_hash", facts.self_hash.c_str());
    // The walk is implemented, so subgraph_hash is back -- and it is back
    // because it is checked against their artifact rather than because it is
    // plausible: ShorebirdSubgraphHashes reproduces the subgraph_hash of all
    // 1380 functions of their own base.so exactly. See the comment on that
    // function for the disassembly it came from.
    js.PrintProperty("subgraph_hash", subgraph_hashes[ci].c_str());
    // op_subgraph_hash is still DELIBERATELY ABSENT, and the reason is now
    // narrow rather than "the walk is unsolved". Its routing is known -- the
    // "object_pool" Hasher gets a leading CodeName entry, whose value is
    // Utils::StringHash of Code::Name(), plus the CLASSIFIED entry stream of
    // the whole walk with the pool and field-table ordinal maps shared across
    // it. That last part is the gap: those ordinals come from the same
    // classifier self_hash uses, and it is right for 1208 of their 1380
    // functions, so op_subgraph_hash reproduces only 842 of 1380. A hash that
    // is right five times in six is worse than a missing key, because a
    // consumer cannot tell which.
    //
    // Omitting beats emitting a wrong value here, and the reason is a specific
    // consumer rather than taste. tools/linker.py matches patch functions to
    // base functions by subgraph_hash and, in its own words, "unmatched
    // functions are silently excluded". It takes the analyzer binary as a
    // parameter, so pointing it at this one would have produced a quietly
    // degraded patch with no error anywhere. A missing key raises KeyError on
    // the first function instead.

    js.OpenArray("self_pp");
    for (intptr_t slot : facts.pool_indices) js.PrintValue64(slot);
    js.CloseArray();
    // Computable for the same reason self_pp is: the field table sequences are
    // already recognised by the scan above. subgraph_field_table stays absent,
    // because that one needs the callee walk.
    js.OpenArray("self_field_table");
    for (intptr_t slot : facts.field_indices) js.PrintValue64(slot);
    js.CloseArray();
    // callees is now computed, and unlike the other absentees it is checked
    // against theirs rather than merely plausible: on their own base.so the
    // `b`/`bl` predicate ShorebirdCallGraph uses reproduces all 1380 of their
    // callee sets, 3629 of 3629 edges, nothing extra and nothing missing.
    // Ascending, which is the order theirs come out in.
    js.OpenArray("callees");
    for (intptr_t callee : callees[ci]) js.PrintValue64(callee);
    js.CloseArray();
    // subgraph_pp, self_selectors, subgraph_selectors and subgraph_field_table
    // are DELIBERATELY ABSENT, for the same reason the subgraph hashes are: we
    // cannot compute them, and emitting a plausible value is worse than
    // emitting nothing.
    //
    // subgraph_pp was a copy of self_pp, which is wrong -- the subgraph list
    // has to include what the callees touch. The other four were hardcoded
    // empty arrays, which a consumer reads as "this function has none" rather
    // than "we did not compute this".
    //
    // Measured on the one consumer that exists: tools/linker.py reads only
    // name, offset, size and subgraph_hash, so unlike the hashes these were not
    // live bad data -- but the shape is identical and a future consumer would
    // have no way to tell. They come back when the subgraph walk exists; having
    // callees is a prerequisite for that walk, not the walk itself.
    js.CloseObject();
  }
  js.CloseArray();
  js.CloseObject();
  
  js.Steal(out, out_len);
}

}  // namespace snapshot_analyzer
}  // namespace dart
