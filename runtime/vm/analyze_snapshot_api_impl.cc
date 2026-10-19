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
#include "vm/analyze_snapshot_arm64_decode.h"
#include "vm/compiler/assembler/disassembler.h"
#include "vm/compiler/runtime_api.h"
#include "vm/flags.h"
#include "vm/dart.h"
#include "vm/dart_api_impl.h"
#include "vm/globals.h"
#include "vm/json_writer.h"
#include "vm/version.h"
#include <algorithm>
#include <string>
#include <vector>
#include "vm/datastream.h"
#include "vm/object.h"
#include "vm/object_store.h"
#include "vm/dispatch_table.h"
#include "vm/shorebird/cascade_limiter.h"
#include "vm/shorebird/link_info.h"
#include "vm/image_snapshot.h"
#include "vm/native_symbol.h"
#include "vm/snapshot.h"
#include "vm/thread.h"
#include "platform/unicode.h"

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
// Reproduces all 1380 of Shorebird's own self_hash values, and all 1380 of
// their op_subgraph_hash, on their own base.so. The classifier arms below and
// the walk in ShorebirdClassifiedHashes were transcribed from their
// AccumulateRecursive (0x100196694); SUBGRAPH_CLASSIFIER_RECON.md in the
// research tree carries the addresses for every one of them.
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

static constexpr uint32_t kPPRegister = 27;
static constexpr uint32_t kIP0Register = 16;
static constexpr uint32_t kIP1Register = 17;
// The whole body of their dart::LoadStoreFromSingle (0x100195774) once the kind
// half of its return value is dropped: 0x1001957d0-0x1001957f8 is `sub #1`,
// `subs #0xf`, `sub #8`, `csel mi`, `asr #3` -- C's truncating division, not an
// arithmetic shift, so a negative offset rounds toward zero.
static intptr_t PoolIndexFromOffset(int64_t offset) {
  return static_cast<intptr_t>((offset - 16) / 8);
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

// DecodeImmLogical, ApplyMoveWide, ApplyAddShift and
// DecodeLogicalImmediateToReg now live in vm/analyze_snapshot_arm64_decode.h
// (included at the top of this file) so that they can be unit tested without
// dragging in the VM. See that header for why.

// An object pool reference opening at words[i], as (index, instructions).
//
// A transcription of 0x100196b98-0x1001975a0. Seven shapes, all of them ending
// in their LoadStoreFromSingle:
//
//   ldr/str Xt,[PP,#imm12]                                            1
//   add Xd,PP,#imm ; ldr/str Xt,[Xd,#imm12]                           2
//   movz Wm,#imm16 ; ldr Xt,[PP,Xm]                                   2
//   movz Wm,#lo ; movk Wm,#hi,lsl 16 ; ldr Xt,[PP,Xm]                 3
//   ldp Xt,Xt2,[PP,#imm7]                                             1
//   add x16,PP,#imm ; ldp Xt,Xt2,[x16,#imm7]                          2
//   add Xd,PP,#imm ; add x16,Xd,#imm ; ldp Xt,Xt2,[x16,#imm7]         3
//
// ⚠️ `i` is the index of the LOAD, and the address-forming instructions are
// BEHIND it -- their classifier looks backwards and then pops the entries it
// already emitted for them (see ComputeShorebirdCodeFacts). Matching forwards
// from the first instruction instead agrees on the one-instruction shapes,
// which are the overwhelming majority, and shifts the stream on the others.
static bool DecodePoolReference(const uint32_t* words, intptr_t count,
                                intptr_t i, intptr_t* index, int32_t* used) {
  const uint32_t w = words[i];

  // --- single load/store, 0x100196b98 ---------------------------------
  if ((w & 0x3A000000) == 0x38000000 && (w & 0x04400000) != 0x04000000 &&
      ((w & 0x04000000) != 0 || (w >> 30) == 3)) {
    const uint32_t scale = (w & 0x00800000) != 0 ? 4 : (w >> 30);
    if ((w & 0x01000000) != 0) {                    // unsigned imm12
      int64_t offset = static_cast<int64_t>((w >> 10) & 0xFFF) << scale;
      const uint32_t rn = (w >> 5) & 0x1F;
      if (rn == kPPRegister) {
        *index = PoolIndexFromOffset(offset);
        *used = 1;
        return true;
      }
      if (i < 1) return false;
      const uint32_t prev = words[i - 1];           // 0x100196d9c
      if ((prev & 0x9F0003E0) != 0x91000360 || (prev & 0x1F) != rn) {
        return false;
      }
      // ⚠️ Shifted by 12 unconditionally: nothing between 0x100196d9c and
      // 0x100196ddc looks at the add's `sh` bit.
      offset += static_cast<int64_t>((prev >> 10) & 0xFFF) << 12;
      *index = PoolIndexFromOffset(offset);
      *used = 2;
      return true;
    }
    // register offset off PP, 0x100196cf8
    if ((w & 0xFE0) != 0xB60 || i < 1) return false;
    const uint32_t prev = words[i - 1];
    if ((prev & 0x1F800000) != 0x12800000) return false;   // move wide imm
    const uint32_t rd = prev & 0x1F;
    if (rd != ((w >> 16) & 0x1F)) return false;
    if ((w & 0x04000000) == 0 && rd != (w & 0x1F)) return false;
    const uint32_t opc = (prev >> 29) & 3;
    if (opc == 3) {                                        // movk, 0x100197550
      if ((prev & 0x600000) != 0x200000 || i < 2) return false;
      const uint32_t prev2 = words[i - 2];
      if ((prev2 & 0x7FE00000) != 0x52800000 || (prev2 & 0x1F) != rd) {
        return false;
      }
      *index = PoolIndexFromOffset(((prev2 >> 5) & 0xFFFF) |
                                   (((prev >> 5) & 0xFFFF) << 16));
      *used = 3;
      return true;
    }
    if (opc == 2) {                                        // movz, 0x100196d60
      if ((prev & 0x600000) != 0) return false;
      *index = PoolIndexFromOffset((prev >> 5) & 0xFFFF);
      *used = 2;
      return true;
    }
    return false;
  }

  // --- 64-bit load pair, 0x100196bd4 -----------------------------------
  if ((w & 0xFB400000) != 0xA9400000) return false;
  const uint32_t rn = (w >> 5) & 0x1F;
  int64_t offset = (w >> 12) & 0x3F8;             // imm7 * 8, unsigned
  if (rn == kPPRegister) {
    *index = PoolIndexFromOffset(offset);
    *used = 1;
    return true;
  }
  if (rn != kIP0Register || i < 1) return false;
  const uint32_t prev = words[i - 1];             // 0x100196c64
  uint32_t b, d, imm;
  if ((prev & 0x9F00001F) != 0x91000010) return false;
  if (!DecodeAddImmediate(prev, &b, &d, &imm)) return false;
  offset += imm;
  if (b == kPPRegister) {
    *index = PoolIndexFromOffset(offset);
    *used = 2;
    return true;
  }
  if (b != kIP0Register || i < 2) return false;
  const uint32_t prev2 = words[i - 2];            // 0x100196df0
  if ((prev2 & 0x9F0003E0) != 0x91000360) return false;
  if (!DecodeAddImmediate(prev2, &b, &d, &imm)) return false;
  *index = PoolIndexFromOffset(offset + imm);
  *used = 3;
  return true;
}

// A field-table access opening at words[i], as (key, instructions).
//
// 0x10019705c-0x1001971a4. 🔑 The gate is `(w & 0x0A3FFBE0) == 0x08003B40`,
// which pins Rn to THR *and* bits 11..21, leaving imm12 in {0x0e, 0x0f} for a
// 64-bit load -- THR+0x70 or THR+0x78, `field_table_values_`. A rule that fires
// on any `ldr Xt,[THR,#anything]` scores nearly as well on self_hash alone and
// wrecks it once the ordinal counter is shared across the walk, because every
// spurious hit shifts every later ordinal.
static bool DecodeFieldReference(const uint32_t* words, intptr_t count,
                                 intptr_t i, intptr_t* key, int32_t* used) {
  if ((words[i] & 0x0A3FFBE0) != 0x08003B40 || i + 1 >= count) return false;
  const uint32_t rt = words[i] & 0x1F;
  const uint32_t second = words[i + 1];
  uint32_t extra = 0, access, middle;
  int32_t n;
  if ((second & 0x1F000000) == 0x11000000) {            // add immediate
    if ((second & 0x1F) != kIP1Register ||
        ((second >> 5) & 0x1F) != rt || i + 2 >= count) {
      return false;
    }
    extra = (second >> 10) & 0xFFF;
    if ((second & 0xC00000) == 0x400000) extra <<= 12;
    access = words[i + 2];
    middle = second;
    n = 3;
  } else if ((second & 0x1F800000) == 0x12000000) {     // logical immediate
    if ((second & 0x1F) != kIP1Register || i + 2 >= count) return false;
    const uint32_t third = words[i + 2];
    if ((third & 0x0A1F0000) != 0x08110000) return false;
    if (((third >> 5) & 0x1F) != rt) return false;
    *key = static_cast<intptr_t>(DecodeImmLogical(second));
    *used = 3;
    return true;
  } else {
    access = second;
    middle = words[i];
    n = 2;
  }
  if ((access & 0x0A000000) != 0x08000000) return false;
  if ((middle & 0x1F000000) != 0x11000000 &&
      (middle & 0x1F800000) != 0x12000000) {
    if (((access >> 5) & 0x1F) != rt) return false;
  }
  *key = static_cast<intptr_t>(((access >> 7) & 0x7FF8) + extra);
  *used = n;
  return true;
}

// No selector could be recovered from this dispatch head.
//
// This has to be a value no selector can take, and 0 is not one: selector 0 is
// `sub lr, x0, #kOriginElement`, which theirs reports for 803 functions in the
// prog fixture. Using 0 for "unknown" made those indistinguishable from the
// heads below that simply were not decoded, and ShorebirdSelfAndOpHashes
// dropped both.
static constexpr intptr_t kNoSelector = -1;

// NC2 for F66. Set to 0 to force the two heads this change taught to decode --
// the movz/movk one and the logical-immediate one -- back to kNoSelector,
// leaving everything else (including the rebuild) identical. REAL GAP must go
// back to its pre-F66 value of 2268; if it does not, the drop was not caused by
// this decode. Driven by
// spikes/shorebird_linkinfo_oracle/nc2_f66_force_noselector.sh.
#ifndef F66_DECODE_DISPATCH_IMMEDIATES
#define F66_DECODE_DISPATCH_IMMEDIATES 1
#endif

// F66/NC3. subgraph_selectors used to be deduplicated per function with a
// std::set, which made our list a subset of theirs by construction (9870
// element slots against their 32262) and therefore made every containment
// statement about this field a property of the dedup rather than of the
// decode. NC3 measured the undeduped list: it reproduces theirs exactly --
// multiset-equal AND ordered-equal on 1380/1380 (hello), 1380/1380 (base_dd)
// and 3216/3216 (prog) functions, 0 missing and 0 extra slots, hitting their
// 3561 / 3561 / 28701 denominators on the nose. Theirs does not dedup, so
// neither do we: the default is now 0.
//
// Set to 1 to restore the old dedup. That state is the negative control for
// the above and stays reachable from
// spikes/shorebird_linkinfo_oracle/nc3_f66_dedup_multiset.sh, which is
// default-agnostic and measures both.
#ifndef F66_SUBGRAPH_SELECTOR_DEDUP
#define F66_SUBGRAPH_SELECTOR_DEDUP 0
#endif

// F67. The third one-sided dedup, found by the F66 falsification pass and
// disclosed nowhere before it: ComputeShorebirdCodeFacts keeps a `pool_seen`
// std::set and only appends an index to facts.pool_indices the first time it
// is seen. facts.pool_indices feeds self_pp (and self_pp_indices), so every
// statement about self_pp inherited the same defect F66 removed from
// subgraph_selectors: our list was a sub-multiset of theirs BY CONSTRUCTION,
// and "contained" said nothing about the decode.
//
// The switch exists so that both states are reachable from one committed
// command. spikes/shorebird_linkinfo_oracle/nc3_f67_pool_seen_multiset.sh is
// default-agnostic: it reads whichever value is committed, measures it, flips,
// measures again, restores and proves the binary comes back byte for byte.
//
// Measured (hello+prog, the two independent fixtures; theirs = 9619 self_pp
// element slots):
//   dedup ON  ours 8263 slots, 1356 missing, 462 functions not ordered-equal
//   dedup OFF ours 9617 slots,    2 missing,   2 functions not ordered-equal
// diff_units.sh shorebird went 41344 -> 39425 with the dedup off. Theirs plainly
// does not deduplicate, so neither do we: the default is 0.
//
// ⚠️ Two prog functions still come up one slot short -- index_in_entries 1580
// and 1633, ours 14 slots against their 15, both missing pool index 1332 -- so
// the undeduped self_pp is ordered-equal on 4594 of 4596 functions. Those two
// slots have now been MIS-ATTRIBUTED TWICE. Both retractions are recorded here
// so that neither story can be quoted without the other:
//   (1) first written up as "our WALK differs from theirs at two sites";
//       retracted 2026-09-15 -- that comparison had two uncontrolled
//       variables, not one.
//   (2) then written up as "our gen_snapshot emits parseNumber without the
//       +Infinity pool load, nothing in this file is implicated"; retracted
//       2026-09-15 by F68's falsification pass, which MEASURED it and found it
//       false. THIS FILE IS IMPLICATED -- see the pool branch of
//       ComputeShorebirdCodeFacts, :1350-1383 below (:1318-1331 before this
//       comment block grew).
//
// (1)'s reasoning still stands as far as it goes, and every number it produced
// is still true. The ours/theirs comparison has two independent variables: two
// analyze_snapshot binaries AND two input snapshots. as.prog.ours.so and
// as.prog.theirs.so are not the same file (1928488 vs 1928496 bytes), so a
// per-function output difference can just as well be reporting that the
// machine code being analysed differs. Controlling for that -- partition every
// function by whether its bytes, sliced out of each .so via
// index_in_entries -> offset+size, are byte-identical on both sides -- gives:
//   byte-identical code: 776 functions, self_pp ORDERED-EQUAL on 776 of 776
//   code differs:       3820 functions, not ordered-equal on 2
// Both offenders are ...parseNumber, whose code we emit 40 bytes shorter than
// they do (2628/2352 vs 2668/2392, sharing only a 32-byte prefix); pool entry
// 1332 is byte-identical in both pools (+Infinity, 0x7ff0000000000000).
//
// (2) does NOT stand. "That code simply does not contain the reference" was
// never measured -- it was inferred from the partition. The pass measured it:
// our prog .so DOES contain the pool-1332 load, in BOTH offenders, at the same
// position in the reference stream as theirs and with the same instruction
// word 0xfd54db60 (ldr d0,[x27,#10672]) -- at function-relative offset 1456
// (ours) / 1480 (theirs) in fn#1580 and 1180 / 1204 in fn#1633. Decoding every
// x27-relative scaled load over each function's byte range yields, for both
// offenders, on OUR side:
//   [1342,1343,1344,1345,1332,1334,1335,1335,1346,15,16,16,16,1346,15]
// -- identical to THEIRS' decoded refs AND to THEIRS' self_pp. Ours' self_pp
// is that same list minus the 1332. That decoder reproduces theirs' self_pp on
// 1377/1380 hello + 3213/3216 prog functions and ours' on 1377/1380 + 3211/
// 3216; the only refs present in the code but absent from a side's self_pp are
// 2, both ours, both of kind (size=3, V=1).
//
// => The shortfall is a defect of THIS FILE'S DECODER, in the pool branch
// of ComputeShorebirdCodeFacts at :1350-1383 (:1318-1331 before this block
// grew), not a codegen gap. The pool form is charged a fixed three words there
// (`int32_t ahead = 3 - used;` then `i += 1 + ahead`), so a decoded pool load
// swallows the two words behind it. Counting refs that fall within 2 words of
// the previous ref gives prog OURS 2, prog THEIRS 0, hello both 0 -- exactly
// the two that go missing. Their layout has NOPs at that site; our tighter
// codegen does not, so the fixed skip eats a genuine reference. The 44
// subgraph_pp slots are the same two depth-0 slots propagated to 44 callers.
//
// CAVEAT, keep it: their analyzer may carry the same three-word skip and
// simply never be triggered by their own layout. That is not directly testable
// -- the snapshot version hash makes their analyze_snapshot refuse our .so and
// ours refuse theirs ("Wrong full snapshot version, expected '8b59e404...'
// found '839937dd...'", rc=255).
// F135 (2026-09-27) tested it a different way -- patching words into a copy of
// each side's OWN .so: their analyzer also swallows a pool load placed inside
// the window (Q68 row T1, self_pp unchanged on both sides). What it does NOT
// swallow is a direct branch; see the pool branch of ComputeShorebirdCodeFacts.
//
// Also retracted: "we do emit index 1332 elsewhere (hello 2x, prog 1x)", which
// (2) leaned on, is misleading -- pool index labels are PER FIXTURE.
// dump_object_pool entry 1332 is 0x7ff0000000000000 (unknown) in prog but
// Type: _EventDispatch@5048458 (obj) in hello, and the two fixtures' pools
// agree at equal index on only 1323/1421 (hello) and 3665/3849 (prog). Only
// the prog 1x (double._tryParseDouble) is on topic.
//
// Tracked as F68, which is now the analyze_snapshot POOL-SKIP card. Reprint
// the partition numbers with
// spikes/shorebird_linkinfo_oracle/nc4_f68_pool_skip_1332.sh (--negctl runs
// both controls: the byte flip that proves the partition is read from the .so
// bytes, and the self_pp rewrite that proves the stream comparison itself can
// go red). Reprint the decoder numbers with nc5_f68_x27_ref_decode.sh.
// F66's "values right, walk unproven" now applies only to code-differing
// functions; on byte-identical code the walk is proven for self_pp.
//
// 1 = dedup ON (the historical behaviour). 0 = emit every pool reference the
// classifier fires on, in walk order.
#ifndef F67_POOL_SEEN_DEDUP
#define F67_POOL_SEEN_DEDUP 0
#endif

// F55. The FOURTH and FIFTH one-sided dedups of this collector, found by the
// F55 locus round (evidence_shorebird_field_dedup.sh, verify_all.sh check 42)
// and disclosed nowhere before it:
//
//   field_seen           (declared :1342, used :1393) -> facts.field_indices
//                                                     -> self_field_table
//   field_subgraph_seen  (declared :1820, used :1887) -> subgraph_field
//                                                     -> subgraph_field_table
//
// Same shape as F66's selector_subgraph_seen and F67's pool_seen: our list was
// a sub-multiset of theirs BY CONSTRUCTION, so every containment statement
// about these two fields was a property of the dedup and not of the decode.
// evidence_shorebird_components.sh in fact printed both fields as EQUAL
// (distinct_missing 0) -- the dedup is precisely what made them look closed.
//
// What the locus round measured, with the dedup still ON: applying
// first-occurrence dedup to THEIR side of these two fields makes their lists
// equal ours element for element and in order, on 1380/1380 (hello),
// 1380/1380 (base_dd) and 3216/3216 (prog) functions, mismatch 0, on both
// fields. Their side holds 58/58/97 duplicate slots on self_field_table and
// 1656/1656/11086 on subgraph_field_table. Theirs plainly does not dedup, so
// neither do we: both defaults are 0.
//
// Measured on this change (fresh ProductSimARM64 analyze_snapshot, same three
// .so inputs, gen_snapshot untouched):
//   dedup ON   self_field_table bucket 281   subgraph_field_table bucket 15824
//              diff_units.sh shorebird  UNITS 39425
//   dedup OFF  self_field_table bucket 0     subgraph_field_table bucket 0
//              diff_units.sh shorebird  UNITS 23320
// The 16105-unit reduction is shown CAUSAL without a second build: re-applying
// first-occurrence dedup to the two fields of the artifact PRODUCED by the
// dedup-OFF binary returns UNITS to 39425 exactly (F66's method -- a number
// that only appears after a rebuild has not been shown to come from the
// change).
//
// Independently of the harness metric, the two fields are now ordered-equal to
// theirs on every function: 1380/1380 (hello), 1380/1380 (base_dd), 3216/3216
// (prog) on BOTH fields, slot totals ours == theirs exactly (237/237, 2816/2816,
// 530/530, 18419/18419), 0 missing and 0 extra. With the dedup ON the same
// measurement gave 1349/1380, 1185/1380, 3155/3216, 2466/3216.
//
// ⚠️ REAL GAP DOES NOT MOVE, and that is the honest reading of this change.
// evidence_shorebird_components.sh reports real_gap=4 both before and after,
// because real_gap counts distinct_missing and distinct_missing for these two
// fields was ALREADY 0 -- set containment was perfect while 12897 element slots
// were being discarded. That is exactly how the dedup hid: the components
// script printed both fields as [EQUAL] with the dedup on. What moved is
// count_gap (self_field_table 155 -> 0, subgraph_field_table 12742 -> 0, via
// ours_dup 0 -> 155 and 0 -> 12742) and the harness metric. After this change
// the [EQUAL] is earned rather than manufactured, and that script says so on
// its own EQUAL-basis line: "same values, same multiplicities, not produced by
// any one-sided dedup".
//
// ⚠️ evidence_shorebird_field_dedup.sh GOES RED on an artifact produced by this
// binary, rc=1, and that is correct rather than a regression: its central
// relation is first_occurrence_dedup(theirs) == ours, which asserts the very
// defect this change removes. With ours == theirs the relation fails on the
// 31/31/61 and 195/195/750 functions where theirs holds a duplicate, its IFF
// fails symmetrically (predicted 31, observed 0), and its two named buckets
// trip the VACUOUS guard at "0 units to explain in the original". The check
// needs retargeting to assert raw ordered equality; until then its LOCUS grep
// still passes, because the grep matches the source text of the dedup lines and
// they survive inside the disabled #if.
//
// ⚠️ What this does NOT claim: only that the VALUES now match, elementwise and
// in order, on every function paired by index_in_entries. It does not prove our
// traversal takes their path -- F66's "values right, walk unproven" caveat
// carries over verbatim, and the two fields ride the same DFS whose order F67's
// notes above still flag.
//
// 1 = dedup ON (the historical behaviour). 0 = emit every field reference the
// classifier fires on, in walk order. The two are separate switches so that a
// negative control can name WHICH bucket it moved. Measured, one rebuild per
// state, same three .so inputs:
//   SELF=1 SUBGRAPH=0  self_field_table 281, subgraph_field_table 0, UNITS 23601
//   SELF=0 SUBGRAPH=1  self_field_table 0, subgraph_field_table 15824, UNITS 39144
//   SELF=1 SUBGRAPH=1  both buckets back, UNITS 39425 (the original, restored
//                      through the build path -- a second, independent
//                      demonstration of causality alongside the artifact
//                      re-apply above)
// 23320 + 281 + 15824 = 39425, so the two buckets are additive and each switch
// moves exactly and only its own.
//
// Confinement of the real change, measured by diffing the artifacts our own two
// binaries produced: the ONLY per-function fields that differ are the two named
// ones, on 31/195 (hello), 31/195 (base_dd) and 61/750 (prog) functions -- the
// counts the locus script predicted. subgraph_hash and op_subgraph_hash are
// byte-identical across the flip, confirming the dedup fed only the emitted
// list and never the hash stream. The one top-level difference is
// snapshot_data, whose four load addresses are ASLR-dependent and differ
// run-to-run on an unchanged binary; they do not move UNITS.
#ifndef F55_SELF_FIELD_TABLE_DEDUP
#define F55_SELF_FIELD_TABLE_DEDUP 0
#endif
#ifndef F55_SUBGRAPH_FIELD_TABLE_DEDUP
#define F55_SUBGRAPH_FIELD_TABLE_DEDUP 0
#endif

// `add lr, x0, x17` makes the row index (origin + x17), so whatever was
// materialised into IP1 is a selector offset from kOriginElement, exactly like
// the #imm12 of the add/sub head below.
//
// ⚠️ Read SIGNED. Both `movn` and the rotated logical immediates materialise
// small negative numbers as all-ones-prefixed 64-bit patterns -- `mov x17,
// #-16` is the word for 0xFFFFFFFFFFFFFFF0 -- and the add then wraps, i.e.
// subtracts. Taking that unsigned puts the selector 2^64 away from the table
// and, being a plausible-looking large integer, would not obviously be wrong.
static intptr_t SelectorFromAddend(uint64_t value) {
#if !F66_DECODE_DISPATCH_IMMEDIATES
  return kNoSelector;
#else
  return DispatchTable::kOriginElement +
         static_cast<intptr_t>(static_cast<int64_t>(value));
#endif
}

// Instructions consumed by a dispatch-table call opening at words[i].
//
// 0x100196e64-0x100196fe4. The tail is always `ldr lr,[x21,lr,lsl 3]` ;
// `blr lr`; the head is one of four ways of getting the row index into LR, and
// the length is 3, 4 or 5:
//
//   mov lr, x0                                                    3
//   add/sub lr, x0, #imm12{,lsl 12}                               3
//   <logical immediate -> x17> ; add lr, x0, x17                  4
//   movz x17,#imm ; add lr, x0, x17                               4
//   movz x17,#lo ; movk x17,#hi ; add lr, x0, x17                 5
//
// Keying off the ldr/blr pair alone -- what the previous rule did -- is right
// for the three-instruction heads and one word short on the others.
static bool DecodeDispatchCall(const uint32_t* words, intptr_t count,
                               intptr_t i, int32_t* used,
                               intptr_t* selector_offset = nullptr) {
  const uint32_t w = words[i];
  intptr_t j;
  int32_t n;
  if ((w & 0x1F000000) == 0x0A000000) {
    if ((w & 0x201F001F) != 0x2000001E) return false;
    j = i + 1;
    n = 3;
    // `mov lr, x0` is the row index with no adjustment, so the selector is the
    // origin itself. Reporting 0 here lost it on 898 functions in prog.
    if (selector_offset) *selector_offset = DispatchTable::kOriginElement;
  } else if ((w & 0x1F800000) == 0x12800000) {          // move wide immediate
    if ((w & 0x1F) != kIP1Register || i + 1 >= count) return false;
    j = i + 1;
    n = 4;
    // movz/movk into IP1 then `add lr, x0, x17`.
    //
    // ⚠️ The shape test is NOT narrowed to reconstruct the value. Requiring
    // opc==movz here would change which streams match and therefore how many
    // words get consumed, which shifts every entry after this one. Shape
    // matching stays exactly as it was; the value decoder is separately strict
    // and falls back to kNoSelector when it cannot know the answer.
    uint64_t value = 0;
    bool decoded = ApplyMoveWide(w, /*first=*/true, &value);
    if ((words[j] & 0x1F800000) == 0x12800000) {
      if ((words[j] & 0x1F) != kIP1Register) return false;
      decoded = decoded && ApplyMoveWide(words[j], /*first=*/false, &value);
      j++;
      n = 5;
    }
    if (j >= count || (words[j] & 0x1F1F03FF) != 0x0B11001E) return false;
    decoded = decoded && ApplyAddShift(words[j], &value);
    j++;
    if (selector_offset) {
      *selector_offset = decoded ? SelectorFromAddend(value) : kNoSelector;
    }
  } else if ((w & 0x1F800000) == 0x12000000) {          // logical immediate
    if ((w & 0x1F) != kIP1Register || i + 1 >= count) return false;
    if ((words[i + 1] & 0x1F1F03FF) != 0x0B11001E) return false;
    j = i + 2;
    n = 4;
    // Logical immediate into IP1, then `add lr, x0, x17`. Same rule as above:
    // the shape test is untouched, and only orr-from-xzr yields a value this
    // can vouch for.
    uint64_t value = 0;
    bool decoded = DecodeLogicalImmediateToReg(w, &value) &&
                   ApplyAddShift(words[i + 1], &value);
    if (selector_offset) {
      *selector_offset = decoded ? SelectorFromAddend(value) : kNoSelector;
    }
  } else if ((w & 0x1F0003FF) == 0x1100001E) {          // add/sub lr, x0, #imm
    j = i + 1;
    n = 3;
    if (selector_offset) {
      bool is_sub = (w & 0x40000000) != 0;
      intptr_t shift = (w >> 22) & 0x3;
      intptr_t imm12 = (w >> 10) & 0xFFF;
      intptr_t imm = (shift == 1) ? (imm12 << 12) : imm12;
      *selector_offset = DispatchTable::kOriginElement + (is_sub ? -imm : imm);
    }
  } else {
    return false;
  }
  if (j + 1 >= count) return false;
  if ((words[j] & 0x0A0003FF) != 0x080002BE) return false;
  if ((words[j + 1] & 0xFE0003FF) != 0xD60003C0) return false;
  *used = n;
  return true;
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

// One step of the classifying scan. Unlike ShorebirdSubgraphStep this may cover
// more than one instruction: a pool access owns exactly three words
// (kObjectPoolLoadStoreMinInstructionCount), a field access two or three, a
// dispatch-table call three to five.
//
// The ORDINALS ARE NOT HERE, deliberately. They come from maps that live on
// SubgraphHasher (+0x100 and +0x198) and are updated at every depth of the
// walk, so the value a pool reference contributes to a hash depends on
// everything the walk did before reaching it. That is the whole reason
// self_hash is not a function of the entry's own bytes.
struct ShorebirdClassifiedStep {
  enum Tag { kRaw, kLocalBranch, kCall, kPool, kField, kDispatch };
  int8_t tag;
  int32_t words;
  intptr_t value;  // raw bits | rel target | pool index | field key
};

struct ShorebirdCodeFacts {
  std::vector<ShorebirdClassifiedStep> classified;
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
  ShorebirdCodeFacts facts;
  const intptr_t words = size / 4;
  std::vector<uint32_t> code_words(words);
  for (intptr_t k = 0; k < words; k++) memcpy(&code_words[k], code + k * 4, 4);
  const uint32_t* w_at = code_words.data();

  std::set<intptr_t> external_seen;
#if F55_SELF_FIELD_TABLE_DEDUP
  std::set<intptr_t> field_seen;
#endif
#if F67_POOL_SEEN_DEDUP
  std::set<intptr_t> pool_seen;
#endif

  // Classifies the direct branch `w` at word `at`, if it is one. Shared by the
  // main walk and by the pool form's skip window (F135, below).
  //
  // F143 (2026-09-27): an external target used to only get the kCall
  // treatment for unconditional b/bl (`(w & 0x7C000000) == 0x14000000`). A
  // conditional form (b.cond/cbz/cbnz/tbz/tbnz) whose target is external fell
  // through to kRaw -- hashed as a raw instruction word -- while theirs
  // treats it exactly like an external b/bl: an ordinal into the same
  // external-branch table, consumed by the same "branch leaving the entry"
  // path below (self_hash e975549a... etc, probe rows N7/N7b/N7c/N7d/N7f).
  // DecodeBranchDelta already narrows `w` to a branch form (b/bl/b.cond/
  // cbz/cbnz/tbz/tbnz), so once local-branch is ruled out there is nothing
  // left to gate on: every remaining shape is an external branch and gets the
  // same kCall treatment, regardless of the condition/compare bits.
  auto classify_branch = [&](intptr_t at, uint32_t w) -> bool {
    int32_t delta;
    if (!DecodeBranchDelta(w, &delta)) return false;
    const int64_t target = at * 4 + static_cast<int64_t>(delta) * 4;
    if (target >= 0 && target < size) {
      facts.classified.push_back({ShorebirdClassifiedStep::kLocalBranch, 1, 0});
    } else {
      facts.classified.push_back({ShorebirdClassifiedStep::kCall, 1,
                                  static_cast<intptr_t>(target)});
      if (external_seen.insert(static_cast<intptr_t>(target)).second) {
        facts.external_targets.push_back(static_cast<intptr_t>(target));
      }
    }
    return true;
  };

  intptr_t i = 0;
  while (i < words) {
    const uint32_t w = w_at[i];

    intptr_t index;
    int32_t used;
    if (DecodePoolReference(w_at, words, i, &index, &used)) {
      // 🔑 The classifier fires on the LOAD and pops the RawInstructionBits
      // entries it already emitted for the used-1 instructions that formed the
      // address: 0x100197440 `subs w9,w14,#2`, 0x10019744c `mvn x9,x9` (making
      // the delta (1-n)*8), 0x100197458 storing the shortened `end` back. Then
      // 0x100197434 `mov w9,#3; sub w9,w9,w14` skips 3-n instructions forward,
      // so the form owns exactly kObjectPoolLoadStoreMinInstructionCount words.
      const int32_t back = used - 1;
      ASSERT(static_cast<intptr_t>(facts.classified.size()) >= back);
      for (int32_t k = 0; k < back; k++) {
        ASSERT(facts.classified.back().tag == ShorebirdClassifiedStep::kRaw &&
               facts.classified.back().words == 1);
        facts.classified.pop_back();
      }
      // F135 (2026-09-27). The skip window after a pool load. Measured against
      // THEIR analyze_snapshot by patching words into hello fn#13 (pool load at
      // word 4, window = words 5-6; spikes/shorebird_linkinfo_oracle/
      // reports_20260925/f135_window_patch_probe.py -- F142 landed this script
      // and retargeted it at the iOS out_pm artifacts; the older
      // Q68_window_patch_probe.py is mac-only history, not a runnable probe):
      //  * pool loads, field loads, mov, blr inside the window are swallowed on
      //    both sides -- the fixed 3-n budget itself matches theirs (this is
      //    also why the F68 self_pp slots are a codegen-layout effect, not an
      //    over-eager decoder: their analyzer carries the same skip);
      //  * but a DIRECT BRANCH (anything DecodeBranchDelta accepts) inside the
      //    window is handed to classify_branch and does NOT spend the budget:
      //    `bl` at word 5 hashes identically to `bl` at word 7 with 5-6 left as
      //    NOPs (their self_hash d539947c both ways), i.e. the window slides
      //    past the branch and swallows word 7 instead. Measured to match
      //    theirs for local b/bl/b.cond/cbz/tbz and for external b/bl.
      // Before this, ours swallowed the branch too: callees [19] vs their
      // [19,25], self_hash c9dafe74 vs d539947c.
      // F143 (2026-09-27): the N7/N7b-d/N7f gap above is closed. classify_branch
      // now gives every external branch DecodeBranchDelta accepts -- not just
      // b/bl -- the kCall treatment, so a conditional (b.cond/cbz/cbnz/tbz/tbnz)
      // landing outside the function matches theirs the same way an external
      // b/bl already did, inside the window or not.
      facts.classified.push_back({ShorebirdClassifiedStep::kPool, used, index});
#if F67_POOL_SEEN_DEDUP
      if (pool_seen.insert(index).second) facts.pool_indices.push_back(index);
#else
      facts.pool_indices.push_back(index);
#endif
      int32_t budget = 3 - used;
      intptr_t j = i + 1;
      while (budget > 0 && j < words) {
        if (!classify_branch(j, w_at[j])) budget--;
        j++;
      }
      i = j;
      continue;
    }

    if (DecodeFieldReference(w_at, words, i, &index, &used)) {
      facts.classified.push_back(
          {ShorebirdClassifiedStep::kField, used, index});
#if F55_SELF_FIELD_TABLE_DEDUP
      if (field_seen.insert(index).second) facts.field_indices.push_back(index);
#else
      facts.field_indices.push_back(index);
#endif
      i += used;
      continue;
    }

    intptr_t sel_offset = kNoSelector;
    if (DecodeDispatchCall(w_at, words, i, &used, &sel_offset)) {
      facts.classified.push_back({ShorebirdClassifiedStep::kDispatch, used, sel_offset});
      i += used;
      continue;
    }

    if (classify_branch(i, w)) {
      i++;
      continue;
    }

    facts.classified.push_back({ShorebirdClassifiedStep::kRaw, 1, w});
    i++;
  }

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
    ShorebirdSubgraphStep step = {w_at[k], false, 0};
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
        // kScrubbedName (not kUserVisibleName) so that mixin-application classes
        // render their full &-joined chain (e.g.
        // "__Map&_HashVMBase&MapMixin&_HashBase._hashCode") rather than only
        // the last mixin's name. Function names are identical under both
        // visibilities (both call UserVisibleNameCString); only the class prefix
        // differs for mixin-application owners.
        entry.name = code.QualifiedName(
            NameFormattingParams(Object::kScrubbedName));
      } else if (code.IsStubCode()) {
        const char* stub_name = code.Name();
        // Some stubs (e.g. _iso_stub_SlowTypeTestStub, [unknown stub]) are
        // already named with a "[..." prefix by the runtime; don't add "[Stub] "
        // a second time.
        entry.name = (stub_name[0] == '[')
                         ? stub_name
                         : std::string("[Stub] ") + stub_name;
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

// The per-entry callee list the DD caller links and the DD slot mapping index
// into -- NOT the sorted, deduplicated set above, which is what the --shorebird
// JSON prints.
//
// Their AnalyzeFunctions (0x1002505a8) fills FunctionAnalysisData+0x70 from the
// edge list SubgraphHasher records at +0x1d8: AccumulateRecursive pushes
// {IndexOf(branch pc), IndexOf(target)} at 0x100196900 for every branch that
// leaves the entry and lands inside one (both IndexOf calls must be != -1), at
// every depth of the walk, then recurses. AnalyzeFunctions keeps the edges whose
// source is the root (0x100250ee8: `cmp x8, x26`) and push_backs their targets
// in recording order (0x100250f00). A source equals the root only for the
// root's own instructions -- the per-root visited set admits it once -- so this
// is one element per external branch of the entry, in instruction order,
// duplicates kept.
//
// A DDCallerLink's third field is a position in THIS list, and the slot mapping
// reads callees[caller][position] back out of it, so the list has to be the
// same one or every vote lands on the wrong target.
//
// The branches come from `classified`'s kCall steps, the same ones the self
// hash numbers as ExternalBranchTargetIndex -- so the skip window after a pool
// load (F135) and the conditional forms (F143) apply here exactly as they do
// there.
std::vector<std::vector<intptr_t>> ShorebirdOrderedCallees(
    const std::vector<CodeEntry>& codes,
    const std::vector<ShorebirdCodeFacts>& facts) {
  const intptr_t n = static_cast<intptr_t>(codes.size());
  std::vector<std::vector<intptr_t>> callees(n);
  for (intptr_t u = 0; u < n; u++) {
    for (const ShorebirdClassifiedStep& step : facts[u].classified) {
      if (step.tag != ShorebirdClassifiedStep::kCall) continue;
      const intptr_t v =
          ShorebirdEntryContaining(codes, codes[u].offset + step.value);
      if (v >= 0) callees[u].push_back(v);
    }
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

// Shorebird's self_hash and op_subgraph_hash, one pair per entry.
//
// These are the other two of SubgraphHasher's three Hashers -- "self" (its
// vector at this+0xb0) and "object_pool" (this+0x78) -- and they take the
// CLASSIFIED stream, where "subgraph" takes the words verbatim. What separates
// them from each other:
//
//   * every push into "self" sits behind `cbnz w21`, so it receives entries
//     only at depth 0. It is still NOT a function of the entry's own bytes,
//     because the ordinal maps it reads are members of SubgraphHasher and are
//     updated at every depth.
//   * "object_pool" opens with a CodeName entry carrying
//     Utils::StringHash(Code::Name()), pushed once by the constructor at
//     0x100195f68 into this+0x78 -- and that is the only Hasher that gets one.
//   * an external branch is where the two diverge structurally: "self" encodes
//     it as ExternalBranchTargetIndex with a per-root ordinal (the try_emplace
//     at 0x100196a28 is inside the depth-0 branch), while "object_pool"
//     recurses and splices the callee's stream in at that point.
//
// 🔑 The pool ordinal COUNTS REPEATS. At 0x100196c28 the index is pushed onto
// the walk-global vector at +0xe8 unconditionally, and only then does
// try_emplace(index, that_vector.size() - 1) run against the map at +0x100
// (0x100196c34-0x100196c50). So a first-seen index is numbered by how many pool
// REFERENCES the walk has made, not how many distinct indices it has seen. The
// field table at +0x180/+0x198 works the same way. The external-target map at
// +0x128 does NOT -- it stores map.size(), which is distinct -- and the two
// rules had to be read separately rather than assumed uniform.
//
// Measured on their own base.so: 1380 of 1380 self_hash and 1380 of 1380
// op_subgraph_hash, as digests. Their self_hash takes 1170 distinct values over
// 1380 functions and their op_subgraph_hash takes 1380, so for the latter the
// truth partition is the discrete one and a partition comparison would have
// been vacuous; digest equality is the criterion for both.
//
// 🔑 The same walk also yields self_pp and subgraph_pp, and it has to: they are
// the SAME vector the ordinal above is read off. `self_pp_indices` is every
// pool reference the root itself makes and `subgraph_pp_indices` is every pool
// reference the whole walk makes, both IN ORDER AND WITH REPEATS -- a repeated
// index appears again. Measured against their own --dump_object_pool of their
// own base.so: 1380 of 1380 for each. Deduplicating either one drops to
// 1250/1380 and 932/1380 respectively, which is what made the repeats a
// finding rather than an assumption.
struct ShorebirdClassifiedHashes {
  std::vector<std::string> self_hash;
  std::vector<std::string> op_subgraph_hash;
  std::vector<std::vector<intptr_t>> self_pp;
  std::vector<std::vector<intptr_t>> subgraph_pp;
  std::vector<std::vector<intptr_t>> subgraph_field_table;
  std::vector<std::vector<intptr_t>> self_selectors;
  std::vector<std::vector<intptr_t>> subgraph_selectors;
};

ShorebirdClassifiedHashes ShorebirdSelfAndOpHashes(
    const std::vector<CodeEntry>& codes,
    const std::vector<ShorebirdCodeFacts>& facts) {
  const intptr_t n = static_cast<intptr_t>(codes.size());
  ShorebirdClassifiedHashes out;
  out.self_hash.reserve(n);
  out.op_subgraph_hash.reserve(n);
  out.self_pp.reserve(n);
  out.subgraph_pp.reserve(n);
  out.subgraph_field_table.reserve(n);
  out.self_selectors.reserve(n);
  out.subgraph_selectors.reserve(n);

  std::vector<uint8_t> self_stream, op_stream;
  std::vector<bool> visited(n);
  std::vector<std::pair<intptr_t, intptr_t>> stack;

  auto push = [](std::vector<uint8_t>* s, int32_t kind, uint32_t value) {
    for (int i = 0; i < 4; i++) s->push_back((kind >> (i * 8)) & 0xFF);
    for (int i = 0; i < 4; i++) s->push_back((value >> (i * 8)) & 0xFF);
  };

  for (intptr_t root = 0; root < n; root++) {
    self_stream.clear();
    op_stream.clear();
    visited.assign(n, false);
    stack.clear();

    std::map<intptr_t, intptr_t> pool_map, field_map, external;
    intptr_t pool_refs = 0, field_refs = 0;
    std::vector<intptr_t> self_pp, subgraph_pp;
    std::vector<intptr_t> subgraph_field;
#if F55_SUBGRAPH_FIELD_TABLE_DEDUP
    std::set<intptr_t> field_subgraph_seen;
#endif
    std::vector<intptr_t> self_selectors, subgraph_selectors;
#if F66_SUBGRAPH_SELECTOR_DEDUP
    std::set<intptr_t> selector_subgraph_seen;
#endif

    push(&op_stream, kEntryCodeName,
         Utils::StringHash(codes[root].name.c_str(),
                           static_cast<int>(codes[root].name.size())));
    push(&op_stream, kEntryOffsetFromPayloadStart, 0);
    push(&self_stream, kEntryOffsetFromPayloadStart, 0);
    visited[root] = true;
    stack.push_back({root, 0});

    while (!stack.empty()) {
      const bool depth0 = stack.size() == 1;
      const intptr_t u = stack.back().first;
      const intptr_t k = stack.back().second;
      const std::vector<ShorebirdClassifiedStep>& steps = facts[u].classified;
      if (k >= static_cast<intptr_t>(steps.size())) {
        stack.pop_back();
        continue;
      }
      stack.back().second = k + 1;
      const ShorebirdClassifiedStep& step = steps[k];

      int32_t kind = -1;
      uint32_t value = 0;
      switch (step.tag) {
        case ShorebirdClassifiedStep::kRaw:
          kind = kEntryRawInstructionBits;
          value = static_cast<uint32_t>(step.value);
          break;
        case ShorebirdClassifiedStep::kLocalBranch:
          kind = kEntryLocalBranch;
          value = 1;
          break;
        case ShorebirdClassifiedStep::kDispatch:
          kind = kEntryDispatchTableCall;
          value = 1;
          if (step.value != kNoSelector) {
#if F66_SUBGRAPH_SELECTOR_DEDUP
            if (selector_subgraph_seen.insert(step.value).second) {
              subgraph_selectors.push_back(step.value);
            }
#else
            subgraph_selectors.push_back(step.value);
#endif
            if (depth0) {
              self_selectors.push_back(step.value);
            }
          }
          break;
        case ShorebirdClassifiedStep::kPool: {
          pool_refs++;
          subgraph_pp.push_back(step.value);
          if (depth0) self_pp.push_back(step.value);
          auto it = pool_map.find(step.value);
          if (it == pool_map.end()) {
            it = pool_map.emplace(step.value, pool_refs - 1).first;
          }
          kind = kEntryObjectPoolLoadIndex;
          value = static_cast<uint32_t>(it->second);
          break;
        }
        case ShorebirdClassifiedStep::kField: {
          field_refs++;
#if F55_SUBGRAPH_FIELD_TABLE_DEDUP
          if (field_subgraph_seen.insert(step.value).second) {
            subgraph_field.push_back(step.value);
          }
#else
          subgraph_field.push_back(step.value);
#endif
          auto it = field_map.find(step.value);
          if (it == field_map.end()) {
            it = field_map.emplace(step.value, field_refs - 1).first;
          }
          kind = kEntryFieldTableLoadIndex;
          value = static_cast<uint32_t>(it->second);
          break;
        }
        default:
          break;
      }
      if (kind >= 0) {
        push(&op_stream, kind, value);
        if (depth0) push(&self_stream, kind, value);
        continue;
      }

      // A branch leaving the entry.
      const intptr_t target = codes[u].offset + step.value;
      if (depth0) {
        auto it = external.find(target);
        if (it == external.end()) {
          it = external.emplace(target,
                                static_cast<intptr_t>(external.size())).first;
        }
        push(&self_stream, kEntryExternalBranchTargetIndex,
             static_cast<uint32_t>(it->second));
      }
      const intptr_t v = ShorebirdEntryContaining(codes, target);
      if (v < 0) {
        // Reaches the padding between entries; their walk would index the
        // visited bitset with -1, so this is not a shape their input takes.
        push(&op_stream, kEntryRawInstructionBits,
             facts[u].subgraph_steps.empty() ? 0
                                             : facts[u].subgraph_steps[0].word);
        continue;
      }
      push(&op_stream, kEntryOffsetFromPayloadStart,
           static_cast<uint32_t>(target - codes[v].offset));
      if (visited[v]) continue;
      visited[v] = true;
      stack.push_back({v, 0});
    }
    out.self_hash.push_back(Sha1HexOf(self_stream.data(), self_stream.size()));
    out.op_subgraph_hash.push_back(
        Sha1HexOf(op_stream.data(), op_stream.size()));
    out.self_pp.push_back(std::move(self_pp));
    out.subgraph_pp.push_back(std::move(subgraph_pp));
    out.subgraph_field_table.push_back(std::move(subgraph_field));
    out.self_selectors.push_back(std::move(self_selectors));
    out.subgraph_selectors.push_back(std::move(subgraph_selectors));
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
// Data region layout: [Dart snapshot | alignment pad | Shorebird extra block]
//   - Dart snapshot occupies snapshot->length() bytes from region start.
//   - Shorebird appends a self-describing extra block whose total byte count
//     (measured from the Dart snapshot end) is stored as a LE uint32 at the
//     first 64-byte-aligned address after the snapshot.  When the snapshot was
//     compiled without Shorebird extras that field is zero, so this formula
//     degrades to snapshot->length().
//   - Measured on our own .so: vm_data=35145 (5321+29824), iso_data=267035
//     (93883+173152); total blob 666708 matches Shorebird byte for byte.
//
// Instructions regions carry their length in the image header (Image::snapshot_
// size_), which already covers the full region including any Shorebird extras.
//
// The order -- both data regions, then both instructions regions -- is taken
// from their output: it begins with the vm data magic and the instructions
// bytes appear after all of the data.
// region_size: byte count of the mapped region as reported by the loader.
// The extra-block header is only read when it falls within the region;
// otherwise (no Shorebird extras) we fall back to snap_len.
static intptr_t DataRegionSize(const uint8_t* region, intptr_t region_size) {
  if (region == nullptr) return 0;
  const Snapshot* snapshot = Snapshot::SetupFromBuffer(region);
  if (snapshot == nullptr) return 0;
  const intptr_t snap_len = snapshot->length();
  // Find the LE uint32 extra-block-size field at the 64-byte-aligned address
  // immediately after the snapshot. Extra size 0 means no Shorebird extras.
  constexpr intptr_t kExtraAlignment = 64;
  const intptr_t aligned_off =
      (snap_len + kExtraAlignment - 1) & ~(kExtraAlignment - 1);
  uint32_t extra_size = 0;
  if (aligned_off + static_cast<intptr_t>(sizeof(extra_size)) <= region_size) {
    memmove(&extra_size, region + aligned_off, sizeof(extra_size));
  }
  return snap_len + static_cast<intptr_t>(extra_size);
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
      DataRegionSize(regions[0], info.vm_snapshot_data_size),
      DataRegionSize(regions[1], info.vm_isolate_data_size),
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
//
// The output pairs are now both attributed: the first is the table, the second
// the DD caller links, which main writes to --dd_caller_links (0x1000043b8) and
// otherwise frees. The input (char const*, long) is --dd_table_data
// (0x100004340, read with errors suppressed). It is not taken here: theirs
// hands it to AnalyzeFunctions, and on two probes -- hello's own table and
// prog's table passed to hello -- both outputs came out byte-identical to the
// run without it, so whatever it changes is not visible in these two files.
void Dart_ComputeDDTable(const Dart_SnapshotAnalyzerInformation& info,
                         int64_t max_bytes,
                         char** out,
                         intptr_t* out_len,
                         char** caller_links_out,
                         intptr_t* caller_links_len) {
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
  }
  const ShorebirdClassifiedHashes classified =
      ShorebirdSelfAndOpHashes(codes, facts);
  for (intptr_t i = 0; i < n; i++) {
    // An empty hash is how BuildEntries is told a node is ineligible; see the
    // note in cascade_limiter.h. Run itself gets every node's hash: theirs cuts
    // without looking at the kind and filters afterwards (0x10024f49c).
    if (ShorebirdHasIdentity(codes[i].name)) {
      hashes[i] = classified.self_hash[i];
    }
  }

  const std::vector<std::vector<intptr_t>> callees =
      ShorebirdCallGraph(codes, facts);
  std::unordered_map<int64_t, std::unordered_set<int64_t>> adjacency;
  for (intptr_t u = 0; u < n; u++) {
    if (callees[u].empty()) continue;
    adjacency[u].insert(callees[u].begin(), callees[u].end());
  }

  // ⚠️ The eligibility filter runs AFTER the greedy, not inside it. Their Run
  // loop (0x10024ec4c-0x10024f070) asks only "has callers" and "cost > budget"
  // before cutting into the set; the "[Optimized] or allocation stub" filter
  // is applied while walking the cut set into entries (0x10024f49c: owner cid
  // is Function or Class). So a type-test stub or an owner-less stub CAN be
  // cut, stops the caller closures of everything behind it, and occupies a
  // node in the cut set -- which reorders that set. Measured: filtering inside
  // Run gave the same table bytes but 59 prog caller links with the wrong slot
  // (equal-hash positions 92/93, 180/181, 249-251, 277-281); filtering after
  // makes ddt and ddcl byte-identical to theirs at nine budgets (1 .. 100000)
  // on hello and prog.
  const std::vector<int64_t> selected =
      CascadeLimiter::Run(adjacency, sizes, classified.self_hash, n, max_bytes);
  std::vector<int64_t> origin;
  const std::vector<CascadeLimiterEntry> entries =
      CascadeLimiter::BuildEntries(selected, sizes, hashes, &origin);

  MallocWriteStream stream(/*initial_size=*/64 * KB);
  CascadeLimiter::WriteEntries(&stream, entries);
  *out_len = stream.bytes_written();
  *out = reinterpret_cast<char*>(malloc(*out_len));
  memcpy(*out, stream.buffer(), *out_len);

  // The DD caller links, 0x10024fac8-0x1002502c4 in theirs.
  //
  // First a node -> table position map, filled from the SORTED entry array
  // (0x10024fe5c stores the loop counter, i.e. the position, as the value; a
  // repeated node keeps the last position). Then every entry u, in index order,
  // and every position k of its ordered callee list: when callees[u][k] is a
  // table node, one link {self_hash[u], position, k}. The hash is the caller's
  // self_hash for every entry, not only the eligible ones -- FunctionAnalysisData
  // +0x00 is filled for all of them -- so a stub calling into the table gets a
  // link too.
  //
  // Wire format, from the writer at 0x1002500b0:
  //     count:u, { caller_hash:str, dd_index:u, callee_position:u } * count
  // The unordered_map<long, vector<long>> they build alongside (0x100250074) is
  // not written; it is the dd_index -> links index the slot mapping rebuilds.
  std::unordered_map<intptr_t, intptr_t> position_of;
  for (size_t i = 0; i < origin.size(); i++) {
    position_of[static_cast<intptr_t>(origin[i])] = static_cast<intptr_t>(i);
  }
  const std::vector<std::vector<intptr_t>> ordered =
      ShorebirdOrderedCallees(codes, facts);
  intptr_t link_count = 0;
  for (intptr_t u = 0; u < n; u++) {
    for (intptr_t target : ordered[u]) {
      if (position_of.count(target) != 0) link_count++;
    }
  }
  MallocWriteStream links(/*initial_size=*/64 * KB);
  links.WriteUnsigned<intptr_t>(link_count);
  for (intptr_t u = 0; u < n; u++) {
    for (size_t k = 0; k < ordered[u].size(); k++) {
      auto it = position_of.find(ordered[u][k]);
      if (it == position_of.end()) continue;
      WriteString(&links, classified.self_hash[u]);
      links.WriteUnsigned<intptr_t>(it->second);
      links.WriteUnsigned<intptr_t>(static_cast<intptr_t>(k));
    }
  }
  *caller_links_len = links.bytes_written();
  *caller_links_out = reinterpret_cast<char*>(malloc(*caller_links_len));
  memcpy(*caller_links_out, links.buffer(), *caller_links_len);
}

namespace {

// A bounds-checked reader for the varint streams the DD inputs use. Dart's
// ReadStream checks its bounds with ASSERT, which Release and Product compile
// out, so a truncated input would read past the buffer -- the failure mode the
// research tree already recorded for their own parser (a 4-byte file driving a
// terabyte reserve). This one refuses instead.
//
// Encoding is Dart's datastream: data bytes are 0..127 little-endian groups of
// seven bits, and the final byte is >= 128, carrying (b - 128) for unsigned
// values and (b - 192) for signed ones (kEndUnsignedByteMarker /
// kEndByteMarker).
class DDInputReader {
 public:
  DDInputReader(const char* data, intptr_t len)
      : cur_(reinterpret_cast<const uint8_t*>(data)),
        end_(reinterpret_cast<const uint8_t*>(data) + (data ? len : 0)) {}

  intptr_t pending() const { return end_ - cur_; }

  bool Unsigned(int64_t* value) { return Varint(128, value); }

  // A DD string: length, then one SIGNED varint per character.
  bool String(std::string* s) {
    int64_t len;
    if (!Unsigned(&len) || len < 0 || len > pending()) return false;
    s->clear();
    s->reserve(static_cast<size_t>(len));
    for (int64_t i = 0; i < len; i++) {
      int64_t c;
      if (!Varint(192, &c)) return false;
      s->push_back(static_cast<char>(c));
    }
    return true;
  }

  // `count` rows, each at least `min_row_bytes` long, must fit in what is
  // left. Checked before anything is allocated for them.
  bool Plausible(int64_t count, intptr_t min_row_bytes) const {
    return count >= 0 && count <= pending() / min_row_bytes;
  }

 private:
  bool Varint(int end_marker, int64_t* value) {
    uint64_t r = 0;
    for (int shift = 0; shift < 64; shift += 7) {
      if (cur_ >= end_) return false;
      const uint8_t b = *cur_++;
      if (b > 127) {
        *value = static_cast<int64_t>(
            r | (static_cast<uint64_t>(static_cast<int64_t>(b) - end_marker)
                 << shift));
        return true;
      }
      r |= static_cast<uint64_t>(b) << shift;
    }
    return false;
  }

  const uint8_t* cur_;
  const uint8_t* end_;
};

struct DDCallerLinkRow {
  std::string caller_hash;
  int64_t dd_index;
  int64_t callee_position;
};

}  // namespace

// Shorebird's --compute_dd_slot_mapping, 0x10025351c in theirs.
//
// ⚠️ The output is a DDSlotVoters stream, NOT a DDSlotMapping. Three pieces of
// their code say so independently: the header is the DDSlotVoters magic and
// version (0x10025502c stores 0xDDCA7E55, then kVersion -- a DDSlotMapping has
// no header at all); each row's payload is written by two FunctionKey::
// WriteToStream calls, 0x20 bytes apart (0x1002551d4 / 0x1002551e0), which is a
// SlotVoter's caller_key and target_key; and the only vector-of-row type the
// function instantiates is std::vector<dart::SlotVoter> (its
// __throw_length_error at 0x100255534). gen_snapshot --dd_slot_mapping takes
// either, by sniffing those four bytes.
//
// What it does, in their order:
//
//  1. Parse the table (DDTableLinkInfo::ReadFromStream). Only one number of it
//     is used here: DDTableLinkInfo+0x68, which its constructor sets to
//     max(entry.index) + 1 (0x1001947e0). Slots are 0 .. that - 1.
//  2. Parse the caller links inline and index them by dd_index (0x100253988).
//  3. AnalyzeFunctions(thread, nullptr) -- the parsed table is NOT passed
//     (0x1002539c4 `mov x2, #0x0`) -- for every entry's self_hash and ordered
//     callee list.
//  4. If an identity buffer is present, parse it into index -> FunctionKey
//     (a repeated index overwrites, 0x100253f5c) and expand it to one key per
//     entry, zero where absent. With no identity every key is zero, every voter
//     is dropped by step 6, and the output is the bare nine-byte header -- which
//     is exactly what their binary emits when --dd_function_identity is omitted.
//  5. Index entries by self_hash (unordered_map<string, vector<long>>, ascending
//     entry index within a hash).
//  6. For each slot in ascending order, for each link with that dd_index in
//     link order, for each entry carrying the link's caller hash: target =
//     callees[caller][link.callee_position]. Skip unless caller, position and
//     target are all in range and neither key is all-zero (0x100254930-
//     0x1002549f0). Each survivor is a SlotVoter{key(caller), key(target)}.
//  7. A slot with at least one voter goes into an unordered_map keyed by slot,
//     inserted in ascending slot order, and the stream is written in that map's
//     iteration order. DDSlotVoters::AddVoter builds the same container the same
//     way (operator[] on first voter, no reserve), so its WriteToStream emits the
//     same order.
//
// ⚠️ DEVIATION, deliberate: theirs parses all three inputs with no bounds checks
// (step 1 dereferences the parse result unconditionally). This returns false on
// a truncated or malformed input instead of reading past it. Trailing bytes are
// tolerated, as nothing in their reader can be seen to reject them.
bool Dart_ComputeDDSlotMapping(const Dart_SnapshotAnalyzerInformation& info,
                               const char* dd_table,
                               intptr_t dd_table_len,
                               const char* caller_links,
                               intptr_t caller_links_len,
                               const char* function_identity,
                               intptr_t function_identity_len,
                               char** out,
                               intptr_t* out_len) {
  *out = nullptr;
  *out_len = 0;

  // 1. The table: count, { hash:str, index:u, size:u } * count.
  int64_t slot_count = 0;
  {
    DDInputReader r(dd_table, dd_table_len);
    int64_t count;
    if (!r.Unsigned(&count) || !r.Plausible(count, 3)) {
      OS::PrintErr("Error: DD table: bad entry count\n");
      return false;
    }
    std::string hash;
    for (int64_t i = 0; i < count; i++) {
      int64_t index, size;
      if (!r.String(&hash) || !r.Unsigned(&index) || !r.Unsigned(&size)) {
        OS::PrintErr("Error: DD table: truncated at entry %" Pd64 " of %" Pd64
                     "\n",
                     i, count);
        return false;
      }
      if (index >= slot_count) slot_count = index + 1;
    }
  }

  // 2. The caller links, and the dd_index -> link rows index.
  std::vector<DDCallerLinkRow> links;
  std::unordered_map<int64_t, std::vector<size_t>> links_for_slot;
  {
    DDInputReader r(caller_links, caller_links_len);
    int64_t count;
    if (!r.Unsigned(&count) || !r.Plausible(count, 3)) {
      OS::PrintErr("Error: DD caller links: bad link count\n");
      return false;
    }
    links.reserve(static_cast<size_t>(count));
    for (int64_t i = 0; i < count; i++) {
      DDCallerLinkRow row;
      if (!r.String(&row.caller_hash) || !r.Unsigned(&row.dd_index) ||
          !r.Unsigned(&row.callee_position)) {
        OS::PrintErr("Error: DD caller links: truncated at link %" Pd64
                     " of %" Pd64 "\n",
                     i, count);
        return false;
      }
      links_for_slot[row.dd_index].push_back(links.size());
      links.push_back(std::move(row));
    }
  }

  // 4 (parsed before 3 so a malformed file is refused before the analysis).
  const bool have_identity =
      function_identity != nullptr && function_identity_len >= 1;
  std::unordered_map<int64_t, FunctionKey> identity;
  if (have_identity) {
    DDInputReader r(function_identity, function_identity_len);
    int64_t count;
    if (!r.Unsigned(&count) || !r.Plausible(count, 6)) {
      OS::PrintErr("Error: DD function identity: bad row count\n");
      return false;
    }
    for (int64_t i = 0; i < count; i++) {
      int64_t index, lib, owner, offset, kind, sig;
      if (!r.Unsigned(&index) || !r.Unsigned(&lib) || !r.Unsigned(&owner) ||
          !r.Unsigned(&offset) || !r.Unsigned(&kind) || !r.Unsigned(&sig)) {
        OS::PrintErr("Error: DD function identity: truncated at row %" Pd64
                     " of %" Pd64 "\n",
                     i, count);
        return false;
      }
      FunctionKey key;
      key.library_kernel_offset = static_cast<intptr_t>(lib);
      key.owner_class_kernel_offset = static_cast<intptr_t>(owner);
      key.kernel_offset = static_cast<intptr_t>(offset);
      key.kind = static_cast<uint8_t>(kind);
      key.signature_hash = static_cast<uint32_t>(sig);
      identity[index] = key;
    }
  }

  // 3. The analysis: self_hash and the ordered callee list per entry.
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
  for (intptr_t i = 0; i < n; i++) {
    facts.push_back(ComputeShorebirdCodeFacts(codes[i].payload, codes[i].size));
  }
  const ShorebirdClassifiedHashes classified =
      ShorebirdSelfAndOpHashes(codes, facts);
  const std::vector<std::vector<intptr_t>> callees =
      ShorebirdOrderedCallees(codes, facts);

  const FunctionKey kZeroKey = {0, 0, 0, 0, 0};
  std::vector<FunctionKey> keys(n, kZeroKey);
  for (intptr_t i = 0; i < n; i++) {
    auto it = identity.find(i);
    if (it != identity.end()) keys[i] = it->second;
  }
  auto is_zero = [](const FunctionKey& k) {
    return k.library_kernel_offset == 0 && k.owner_class_kernel_offset == 0 &&
           k.kernel_offset == 0 && k.kind == 0 && k.signature_hash == 0;
  };

  // 5.
  std::unordered_map<std::string, std::vector<intptr_t>> entries_with_hash;
  for (intptr_t i = 0; i < n; i++) {
    if (classified.self_hash[i].empty()) continue;
    entries_with_hash[classified.self_hash[i]].push_back(i);
  }

  // 6 and 7.
  DDSlotVoters voters;
  for (int64_t slot = 0; slot < slot_count; slot++) {
    auto rows = links_for_slot.find(slot);
    if (rows == links_for_slot.end()) continue;
    for (size_t row_index : rows->second) {
      const DDCallerLinkRow& link = links[row_index];
      auto callers = entries_with_hash.find(link.caller_hash);
      if (callers == entries_with_hash.end()) continue;
      for (intptr_t caller : callers->second) {
        if (caller < 0 || caller >= n) continue;
        const int64_t pos = link.callee_position;
        if (pos < 0 ||
            pos >= static_cast<int64_t>(callees[caller].size())) {
          continue;
        }
        const intptr_t target = callees[caller][pos];
        if (target < 0 || target >= n) continue;
        if (is_zero(keys[caller]) || is_zero(keys[target])) continue;
        voters.AddVoter(static_cast<intptr_t>(slot), keys[caller],
                        keys[target]);
      }
    }
  }

  MallocWriteStream stream(/*initial_size=*/1 * KB);
  voters.WriteToStream(&stream);
  *out_len = stream.bytes_written();
  *out = reinterpret_cast<char*>(malloc(*out_len));
  memcpy(*out, stream.buffer(), *out_len);
  return true;
}

// flutter_hot_patcher: Shorebird's GetObjectPoolLinkInfo(Thread*),
// analyze_snapshot 0x10024cb9c. It is the producer behind BOTH
// --dump_object_pool_link_data and --dump_object_pool; the format it fills in
// has been decodable since ObjectPoolLinkInfo landed, and this is the half that
// was missing.
//
// Three parts, in the order their function builds them:
//
//   1. `pairs`: their first loop (0x10024cc2c-0x10024cc40) walks the global
//      object pool's entry_bits, masks the low two bits and keeps every index
//      whose value is 1 -- kPairFirst. Nothing about the entry's contents is
//      examined. See ObjectPoolBuilderEntry::PairPosition for where the mark
//      comes from and why bits 0..1 is not a guess.
//
//   2. `codes`: one CodeInfo per instructions-table entry, in the same order
//      the --shorebird functions array uses, carrying the two hashes and the
//      two pool-reference lists the subgraph walk produces.
//
//   3. `num_pool_entries`: the pool's length.
//
// ⚠️ NOT reproduced, deliberately: their ObjectPoolBuilder also carries a
// std::vector<PairEntry> (the only symbol it leaves is that vector's
// __throw_length_error). Nothing in AddObject, NewFromBuilder or
// GetObjectPoolLinkInfo touches it, and the pair marks alone account for every
// index in `pairs` on their own fixture, so what it is for is not established
// and it is not invented here.
static std::unique_ptr<ObjectPoolLinkInfo> GetObjectPoolLinkInfo(
    Thread* thread,
    const Dart_SnapshotAnalyzerInformation& info) {
  IsolateGroup* ig = thread->isolate_group();
  Zone* zone = thread->zone();

  const ObjectPool& pool =
      ObjectPool::Handle(zone, ig->object_store()->global_object_pool());
  const intptr_t num_pool_entries = pool.IsNull() ? 0 : pool.Length();

  std::vector<int32_t> pairs;
  for (intptr_t i = 0; i < num_pool_entries; i++) {
    if (pool.PairPositionAt(i) ==
        compiler::ObjectPoolBuilderEntry::kPairFirst) {
      pairs.push_back(static_cast<int32_t>(i));
    }
  }

  const uintptr_t isolate_instr_base =
      reinterpret_cast<uintptr_t>(info.vm_isolate_instructions);
  std::vector<CodeEntry> codes;
  {
    SafepointReadRwLocker ml(thread, ig->program_lock());
    CollectAllCodes(ig, isolate_instr_base, codes);
  }

  std::vector<ShorebirdCodeFacts> facts;
  facts.reserve(codes.size());
  for (const auto& entry : codes) {
    facts.push_back(ComputeShorebirdCodeFacts(entry.payload, entry.size));
  }
  const ShorebirdClassifiedHashes classified =
      ShorebirdSelfAndOpHashes(codes, facts);

  std::vector<CodeInfo> infos;
  infos.reserve(codes.size());
  for (intptr_t i = 0; i < static_cast<intptr_t>(codes.size()); i++) {
    std::vector<uintptr_t> self_pp(classified.self_pp[i].begin(),
                                   classified.self_pp[i].end());
    std::vector<uintptr_t> subgraph_pp(classified.subgraph_pp[i].begin(),
                                       classified.subgraph_pp[i].end());
    infos.emplace_back(classified.self_hash[i], classified.op_subgraph_hash[i],
                       std::move(self_pp), std::move(subgraph_pp));
  }

  return std::make_unique<ObjectPoolLinkInfo>(
      std::move(infos), std::move(pairs), num_pool_entries);
}

void Dart_DumpObjectPool(const Dart_SnapshotAnalyzerInformation& info,
                         char** out,
                         intptr_t* out_len) {
  Thread* thread = Thread::Current();
  DARTSCOPE(thread);
  const std::unique_ptr<ObjectPoolLinkInfo> link_info =
      GetObjectPoolLinkInfo(thread, info);

  MallocWriteStream stream(/*initial_size=*/64 * KB);
  link_info->WriteToStream(&stream);
  *out_len = stream.bytes_written();
  *out = reinterpret_cast<char*>(malloc(*out_len));
  memcpy(*out, stream.buffer(), *out_len);
}

// One pool slot as their --dump_object_pool renders it.
//
// This is upstream's ObjectPool::DebugPrint body with the two changes their
// string table shows (analyze_snapshot 0x29aae8, a second copy of the upstream
// block at 0x290024 with different contents):
//
//   * a "<%" Pd " len string> (obj)" case upstream does not have, taken when
//     the object is a String whose Utf8 length would not fit the 256-byte
//     buffer. The threshold is theirs: `cmp x0, #0xf9` after Utf8::Length at
//     0x10024e178, and the String test just above it is a virtual call to
//     vtable+0x10 -- Object::HandleTag() -- compared against 0x5d = kStringCid.
//   * "0x%" Px " (unknown)" where upstream prints "(raw)". Both strings are in
//     the binary; the upstream one belongs to the upstream copy of the block.
// Their snprintf buffer is 256 bytes (`mov w1,#0x100` at 0x10024e198) and the
// long-string cutoff is 249 (`cmp x0,#0xf9` at 0x10024e178).
static constexpr intptr_t kPoolEntryBufferSize = 256;
static constexpr intptr_t kPoolEntryStringCutoff = 249;

static void AppendPoolEntryDescription(Zone* zone,
                                       const ObjectPool& pool,
                                       intptr_t i,
                                       char* buffer,
                                       intptr_t buffer_size) {
  if (pool.TypeAt(i) == ObjectPool::EntryType::kTaggedObject) {
    const Object& obj = Object::Handle(zone, pool.ObjectAt(i));
    // ⚠️ Two different lengths, and mixing them up is invisible on short
    // strings: the CUTOFF is measured in Utf8 bytes (0x10024e174 calls
    // Utf8::Length before `cmp x0,#0xf9`) but the number PRINTED is the
    // String's own length (0x10024e218-0x10024e220 loads length_ and shifts the
    // Smi tag off instead). Using Utf8::Length for both put 2844 where their
    // dump of the same string says 2112.
    if (obj.IsString() &&
        Utf8::Length(String::Cast(obj)) >= kPoolEntryStringCutoff) {
      Utils::SNPrint(buffer, buffer_size, "<%" Pd " len string> (obj)",
                     String::Cast(obj).Length());
      return;
    }
    Utils::SNPrint(buffer, buffer_size, "%s (obj)", obj.ToCString());
    return;
  }
  if (pool.TypeAt(i) == ObjectPool::EntryType::kNativeFunction) {
    const uword pc = pool.RawValueAt(i);
    uintptr_t start = 0;
    const char* name = NativeSymbolResolver::LookupSymbolName(pc, &start);
    if (name != nullptr) {
      Utils::SNPrint(buffer, buffer_size, "%s (native function)", name);
      NativeSymbolResolver::FreeSymbolName(name);
      return;
    }
    const char* dso_name;
    uword dso_base;
    if (NativeSymbolResolver::LookupSharedObject(pc, &dso_base, &dso_name)) {
      Utils::SNPrint(buffer, buffer_size, "%s+0x%" Px " (native function)",
                     dso_name, pc - dso_base);
      NativeSymbolResolver::FreeSymbolName(dso_name);
      return;
    }
    Utils::SNPrint(buffer, buffer_size, "0x%" Px " (native function)", pc);
    return;
  }
  Utils::SNPrint(buffer, buffer_size, "0x%" Px " (unknown)",
                 pool.RawValueAt(i));
}

void Dart_DumpObjectPoolAsJson(const Dart_SnapshotAnalyzerInformation& info,
                               char** out,
                               intptr_t* out_len) {
  Thread* thread = Thread::Current();
  IsolateGroup* ig = thread->isolate_group();
  DARTSCOPE(thread);
  Zone* zone = thread->zone();

  const std::unique_ptr<ObjectPoolLinkInfo> link_info =
      GetObjectPoolLinkInfo(thread, info);

  JSONWriter js;
  js.OpenObject();
  js.PrintProperty64("object_pool_size", link_info->num_pool_entries());

  js.OpenArray("code_infos");
  for (const CodeInfo& code : link_info->codes()) {
    js.OpenObject();
    js.PrintProperty("op_subgraph_hash", code.op_subgraph_hash_.c_str());
    js.PrintProperty("self_hash", code.self_hash_.c_str());
    js.OpenArray("self_pp_indices");
    for (uintptr_t slot : code.self_pp_indices_) {
      js.PrintValue64(static_cast<int64_t>(slot));
    }
    js.CloseArray();
    js.OpenArray("subgraph_pp_indices");
    for (uintptr_t slot : code.subgraph_pp_indices_) {
      js.PrintValue64(static_cast<int64_t>(slot));
    }
    js.CloseArray();
    js.CloseObject();
  }
  js.CloseArray();

  js.OpenArray("pairs");
  for (int32_t index : link_info->pair_constraints()) {
    js.PrintValue64(index);
  }
  js.CloseArray();

  js.OpenArray("entries");
  const ObjectPool& pool =
      ObjectPool::Handle(zone, ig->object_store()->global_object_pool());
  const intptr_t length = pool.IsNull() ? 0 : pool.Length();
  char buffer[kPoolEntryBufferSize];
  for (intptr_t i = 0; i < length; i++) {
    js.OpenObject();
    js.PrintProperty64("index", i);
    js.PrintProperty64("offset", ObjectPool::element_offset(i));
    AppendPoolEntryDescription(zone, pool, i, buffer, kPoolEntryBufferSize);
    js.PrintProperty("code", buffer);
    js.CloseObject();
  }
  js.CloseArray();

  js.CloseObject();
  js.Steal(out, out_len);
}

// Shorebird's --disassemble, which adds a "disassembly" key to every entry of
// the --shorebird functions array. Everything about the shape below is measured
// against their own binary on their own base.so rather than chosen:
//
//   * The value is an array of human-readable instruction strings with no
//     addresses and no hex bytes -- just the mnemonic and operands, which is
//     exactly DisassemblyFormatter's human_buffer.
//   * One string per instruction, covering [payload, payload + size). Checked
//     across all 1380 of their entries: instruction_count * 4 == size for every
//     single one, and every entry has the key (none omitted, including size 0).
//   * Branch targets are printed RELATIVE ("bl +100", not an absolute address).
//     That is FLAG_disassemble_relative: disassembler_arm64.cc:423 switches to
//     "%+" Pd64 under that flag and prints an address otherwise. Their output
//     contains 0 branches rendered with an 0x address, so the flag is on.
//
// The flag is scoped to this dump rather than left set, because it is a global
// the rest of the VM reads.
class ShorebirdDisassemblyCollector : public DisassemblyFormatter {
 public:
  explicit ShorebirdDisassemblyCollector(std::vector<std::string>* out)
      : out_(out) {}

  void ConsumeInstruction(char* hex_buffer,
                          intptr_t hex_size,
                          char* human_buffer,
                          intptr_t human_size,
                          Object* object,
                          uword pc) override {
    out_->push_back(human_buffer);
  }

  // Disassemble() routes comments and "..." markers through Print(). Theirs
  // emits neither -- the array is instructions only, one per 4 bytes -- so
  // swallowing these is what reproduces their output, not laziness.
  void Print(const char* format, ...) override {}

 private:
  std::vector<std::string>* out_;
};

static std::vector<std::string> ShorebirdDisassembleEntry(uword start,
                                                          uword size) {
  std::vector<std::string> lines;
#if !defined(PRODUCT) || defined(FORCE_INCLUDE_DISASSEMBLER)
  const bool saved_relative = FLAG_disassemble_relative;
  FLAG_disassemble_relative = true;
  ShorebirdDisassemblyCollector collector(&lines);
  Disassembler::Disassemble(start, start + size, &collector);
  FLAG_disassemble_relative = saved_relative;
#endif
  return lines;
}

bool Dart_DumpSnapshotInformationShorebirdAsJson(
    const Dart_SnapshotAnalyzerInformation& info,
    char** out,
    intptr_t* out_len,
    bool include_disassembly,
    const char* dd_table,
    intptr_t dd_table_len) {
  *out = nullptr;
  *out_len = 0;
  std::map<int64_t, std::string> slot_hashes;
  std::unordered_map<std::string, int64_t> hash_slots;
  if (dd_table != nullptr) {
    DDInputReader reader(dd_table, dd_table_len);
    int64_t count;
    if (!reader.Unsigned(&count) || !reader.Plausible(count, 3)) {
      OS::PrintErr("Error: DD table: bad entry count\n");
      return false;
    }
    for (int64_t i = 0; i < count; i++) {
      std::string hash;
      int64_t slot, size;
      if (!reader.String(&hash) || !reader.Unsigned(&slot) ||
          !reader.Unsigned(&size)) {
        OS::PrintErr("Error: DD table: truncated at entry %" Pd64 " of %" Pd64
                     "\n", i, count);
        return false;
      }
      // The two maps have independent last-write semantics: duplicate slots
      // replace the table row; duplicate hashes replace a function's dd_slot.
      slot_hashes[slot] = hash;
      hash_slots[hash] = slot;
    }
  }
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
  
  // snapshot_data section, in Shorebird's schema and key order. Reverse-
  // engineered from their analyze_snapshot (F145): lengths are ELF region
  // distances, hashes are Jenkins one-at-a-time seeded with the length and
  // without the final avalanche, and every value is printed as a string.
  // The VM instructions hash skips the first 256 bytes and stops at 64 KiB;
  // only regions longer than 64 KiB have been observed, so the formula below
  // is unverified for shorter ones.
  {
    const uint8_t* vm_data = info.vm_snapshot_data;
    const uint8_t* vm_instr = info.vm_snapshot_instructions;
    const intptr_t vm_data_length = info.vm_isolate_data - vm_data;
    const intptr_t vm_instr_length = info.vm_isolate_instructions - vm_instr;
    constexpr intptr_t kAdjustedStart = 256;
    constexpr intptr_t kAdjustedLimit = 64 * KB;
    const intptr_t adjusted_length = Utils::Maximum<intptr_t>(
        Utils::Minimum(vm_instr_length, kAdjustedLimit) - kAdjustedStart, 0);
    auto hash = [](const uint8_t* bytes, intptr_t length) {
      uint32_t h = static_cast<uint32_t>(length);
      for (intptr_t i = 0; i < length; i++) {
        h += bytes[i];
        h += h << 10;
        h ^= h >> 6;
      }
      return h;
    };
    constexpr intptr_t kVersionOffset = 20;
    constexpr intptr_t kVersionLength = 32;
    js.OpenObject("snapshot_data");
    js.PrintProperty("dart_version", Version::String());
    js.PrintfProperty("snapshot_version", "%.*s",
                      static_cast<int>(kVersionLength),
                      reinterpret_cast<const char*>(vm_data + kVersionOffset));
    js.PrintfProperty("adjusted_vm_instructions_length", "%" Pd,
                      adjusted_length);
    js.PrintfProperty("vm_data_length", "%" Pd, vm_data_length);
    js.PrintfProperty("adjusted_vm_instructions_hash", "%u",
                      hash(vm_instr + kAdjustedStart, adjusted_length));
    js.PrintfProperty("vm_data_hash", "%u", hash(vm_data, vm_data_length));
    js.CloseObject();
  }
  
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
  const ShorebirdClassifiedHashes classified =
      ShorebirdSelfAndOpHashes(codes, all_facts);

  // functions array
  js.OpenArray("functions");
  for (intptr_t ci = 0; ci < static_cast<intptr_t>(codes.size()); ci++) {
    const auto& entry = codes[ci];
    js.OpenObject();
    js.PrintProperty("name", entry.name.c_str());
    js.PrintProperty64("index_in_entries", entry.index_in_entries);
    js.PrintProperty64("offset", entry.offset);
    js.PrintProperty64("size", entry.size);

    // Between "size" and "subgraph_hash", which is where theirs puts it. The
    // position is measured, not incidental: all 1380 of their entries have the
    // first six keys in the order
    //   name, index_in_entries, offset, size, disassembly, subgraph_hash
    if (include_disassembly) {
      js.OpenArray("disassembly");
      for (const auto& line : ShorebirdDisassembleEntry(
               reinterpret_cast<uword>(entry.payload), entry.size)) {
        js.PrintValue(line.c_str());
      }
      js.CloseArray();
    }

    const ShorebirdCodeFacts& facts = all_facts[ci];
    // Key order matches theirs: subgraph_hash, op_subgraph_hash, self_hash.
    // Measured from their base.so output -- all 1380 entries have this order.
    js.PrintProperty("subgraph_hash", subgraph_hashes[ci].c_str());
    js.PrintProperty("op_subgraph_hash",
                     classified.op_subgraph_hash[ci].c_str());
    js.PrintProperty("self_hash", classified.self_hash[ci].c_str());
    const auto dd_slot = hash_slots.find(classified.self_hash[ci]);
    if (dd_slot != hash_slots.end()) {
      js.PrintProperty64("dd_slot", dd_slot->second);
    }

    js.OpenArray("self_pp");
    for (intptr_t slot : facts.pool_indices) js.PrintValue64(slot);
    js.CloseArray();
    // subgraph_pp is the DFS-inclusive version: every pool reference the root
    // itself and its entire callee subgraph make, in walk order with repeats.
    // Verified against their own base.so via --dump_object_pool_link_data
    // (subgraph_pp_indices, 1380/1380 on their own binary) which uses the same
    // classified.subgraph_pp[ci] source. ShorebirdSelfAndOpHashes already does
    // the callee walk internally (lines 1626-1709); this is the output of that.
    js.OpenArray("subgraph_pp");
    for (intptr_t slot : classified.subgraph_pp[ci]) js.PrintValue64(slot);
    js.CloseArray();
    // self_field_table: field slot indices accessed by this function only.
    js.OpenArray("self_field_table");
    for (intptr_t slot : facts.field_indices) js.PrintValue64(slot);
    js.CloseArray();
    // subgraph_field_table: union of field slot indices across the entire DFS
    // callee subgraph, deduplicated in first-seen walk order.
    js.OpenArray("subgraph_field_table");
    for (intptr_t slot : classified.subgraph_field_table[ci]) js.PrintValue64(slot);
    js.CloseArray();
    // Key order matches theirs: self_selectors, subgraph_selectors, callees.
    js.OpenArray("self_selectors");
    for (intptr_t sel : classified.self_selectors[ci]) js.PrintValue64(sel);
    js.CloseArray();
    js.OpenArray("subgraph_selectors");
    for (intptr_t sel : classified.subgraph_selectors[ci]) js.PrintValue64(sel);
    js.CloseArray();
    // callees is verified against theirs: `b`/`bl` predicate ShorebirdCallGraph
    // reproduces all 1380 callee sets, 3629/3629 edges, ascending order.
    js.OpenArray("callees");
    for (intptr_t callee : callees[ci]) js.PrintValue64(callee);
    js.CloseArray();
    js.CloseObject();
  }
  js.CloseArray();
  if (!slot_hashes.empty()) {
    js.OpenArray("dd_table");
    for (const auto& entry : slot_hashes) {
      js.OpenObject();
      js.PrintProperty64("slot_index", entry.first);
      js.PrintProperty("self_hash", entry.second.c_str());
      js.CloseObject();
    }
    js.CloseArray();
  }
  js.CloseObject();

  js.Steal(out, out_len);
  return true;
}

}  // namespace snapshot_analyzer
}  // namespace dart
