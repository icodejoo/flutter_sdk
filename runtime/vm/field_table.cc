// Copyright (c) 2020, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/field_table.h"

#include "platform/atomic.h"
#include "vm/flags.h"
#include "vm/growable_array.h"
#include "vm/heap/heap.h"
#include "vm/object.h"
#include "vm/object_graph.h"
#include "vm/object_store.h"
#include "vm/raw_object.h"
#include "vm/shorebird/link_info.h"
#include "vm/shorebird/linker.h"
#include "vm/visitor.h"

namespace dart {

FieldTable::~FieldTable() {
  FreeOldTables();
  delete old_tables_;  // Allocated in FieldTable::FieldTable()
  free(table_);        // Allocated in FieldTable::Grow()
}

bool FieldTable::IsReadyToUse() const {
  DEBUG_ASSERT(
      IsolateGroup::Current()->IsReloading() ||
      IsolateGroup::Current()->program_lock()->IsCurrentThreadReader());
  return is_ready_to_use_;
}

void FieldTable::MarkReadyToUse() {
  // The isolate will mark it's field table ready-to-use upon initialization of
  // the isolate. Only after it was marked as ready-to-use will it participate
  // in new static field registrations.
  //
  // By requiring a read lock here we ensure no other thread is is registering a
  // new static field at this moment (it would need exclusive writer lock).
  DEBUG_ASSERT(
      IsolateGroup::Current()->program_lock()->IsCurrentThreadReader());
  ASSERT(!is_ready_to_use_);
  is_ready_to_use_ = true;
}

void FieldTable::FreeOldTables() {
  while (old_tables_->length() > 0) {
    free(old_tables_->RemoveLast());
  }
}

intptr_t FieldTable::FieldOffsetFor(intptr_t field_id) {
  return field_id * sizeof(ObjectPtr);  // NOLINT
}

bool FieldTable::Register(const Field& field, intptr_t expected_field_id) {
  DEBUG_ASSERT(
      IsolateGroup::Current()->program_lock()->IsCurrentThreadWriter());
  ASSERT(is_ready_to_use_);

  if (free_head_ < 0) {
    bool grown_backing_store = false;

    // flutter_hot_patcher: Shorebird's field-table linking. Transcribed from
    // their FieldTable::Register (0x1000b6e9c..0x1000b7130), which inlines
    // ShorebirdLinker::shared() and reads base_field_table_ (+0x30):
    //   - on the first registration into an empty table, reserve every id the
    //     base used: Grow(trunc(max_field_id / 256) * 256 + 256), top_ =
    //     max_field_id + 1;
    //   - a field whose DuplicateAwareHash is in the base takes the base's id
    //     (top_ is not advanced -- the id is already below it);
    //   - anything else falls through to append-at-top_.
    // Without --base_ft_link_data base_field_table() is null and this is the
    // upstream path unchanged.
    const FieldTableLinkInfo* base =
        ShorebirdLinker::shared()->base_field_table();
    if (base != nullptr) {
      if (capacity_ == 0) {
        const intptr_t max_field_id = base->max_field_id();
        Grow((max_field_id / kCapacityIncrement) * kCapacityIncrement +
             kCapacityIncrement);
        top_ = max_field_id + 1;
        grown_backing_store = true;
      }
      if (expected_field_id == -1) {
        const intptr_t base_id =
            base->LookupFieldId(shorebird_hasher_.DuplicateAwareHash(field));
        if (base_id != -1) {
          // Theirs has no bound check here; the reservation above makes it
          // unnecessary in the gen_snapshot flow. Kept as a guard only, so a
          // table that was already populated before the base was supplied
          // cannot write past table_.
          if (base_id >= capacity_) {
            Grow(base_id + kCapacityIncrement);
            grown_backing_store = true;
          }
          field.set_field_id(base_id);
          table_[base_id] = Object::sentinel().ptr();
          if (base_id >= top_) top_ = base_id + 1;
          return grown_backing_store;
        }
      }
    }

    // Theirs takes expected_field_id as the slot when given (upstream only
    // asserts it equals top_), and bumps top_ only when the slot is top_.
    ASSERT(base != nullptr || expected_field_id == -1 ||
           expected_field_id == top_);
    const intptr_t id = expected_field_id == -1 ? top_ : expected_field_id;
    if (id == capacity_) {
      Grow(id + kCapacityIncrement);
      grown_backing_store = true;
    }

    ASSERT(id < capacity_);
    field.set_field_id(id);
    table_[id] = Object::sentinel().ptr();

    if (id == top_) ++top_;
    return grown_backing_store;
  }

  // Reuse existing free element. This is "slow path" that should only be
  // triggered after hot reload.
  intptr_t reused_free = free_head_;
  free_head_ = Smi::Value(Smi::RawCast(table_[free_head_]));
  field.set_field_id(reused_free);
  table_[reused_free] = Object::sentinel().ptr();
  return false;
}

void FieldTable::Free(intptr_t field_id) {
  table_[field_id] = Smi::New(free_head_);
  free_head_ = field_id;
}

void FieldTable::AllocateIndex(intptr_t index) {
  if (index >= capacity_) {
    const intptr_t new_capacity = index + kCapacityIncrement;
    Grow(new_capacity);
  }

  ASSERT(table_[index] == ObjectPtr());
  if (index >= top_) {
    top_ = index + 1;
  }
}

void FieldTable::Grow(intptr_t new_capacity) {
  ASSERT(new_capacity > capacity_);

  auto old_table = table_;
  auto new_table = static_cast<ObjectPtr*>(
      malloc(new_capacity * sizeof(ObjectPtr)));  // NOLINT
  intptr_t i;
  for (i = 0; i < top_; i++) {
    new_table[i] = old_table[i];
  }
  for (; i < new_capacity; i++) {
    new_table[i] = ObjectPtr();
  }
  capacity_ = new_capacity;
  old_tables_->Add(old_table);
  // Ensure that new_table_ is populated before it is published
  // via store to table_.
  std::atomic_ref(table_).store(new_table, std::memory_order_release);
  if (isolate_group_ != nullptr) {
    isolate_group_->ForEachIsolate(
        [&](Isolate* isolate) {
          if (isolate->mutator_thread() != nullptr) {
            isolate->mutator_thread()->shared_field_table_values_ = table_;
          }
        },
        /*at_safepoint=*/false);
  } else if (isolate_ != nullptr && isolate_->mutator_thread() != nullptr) {
    isolate_->mutator_thread()->field_table_values_ = table_;
  }
}

FieldTable* FieldTable::Clone(Isolate* for_isolate,
                              IsolateGroup* for_isolate_group) {
  DEBUG_ASSERT(
      IsolateGroup::Current()->program_lock()->IsCurrentThreadReader());

  FieldTable* clone = new FieldTable(for_isolate, for_isolate_group);
  ASSERT(clone->table_ == nullptr);
  if (table_ == nullptr) {
    ASSERT(capacity_ == 0);
    ASSERT(top_ == 0);
    ASSERT(free_head_ == -1);
  } else {
    auto new_table = static_cast<ObjectPtr*>(
        malloc(capacity_ * sizeof(ObjectPtr)));  // NOLINT
    memmove(new_table, table_, capacity_ * sizeof(ObjectPtr));
    clone->table_ = new_table;
    clone->capacity_ = capacity_;
    clone->top_ = top_;
    clone->free_head_ = free_head_;
  }
  return clone;
}

void FieldTable::VisitObjectPointers(ObjectPointerVisitor* visitor) {
  // GC might try to visit field table before it's isolate done setting it up.
  if (table_ == nullptr) {
    return;
  }

  ASSERT(visitor != nullptr);
  visitor->set_gc_root_type("static fields table");
  visitor->VisitPointers(&table_[0], &table_[top_ - 1]);
  visitor->clear_gc_root_type();
}

}  // namespace dart
