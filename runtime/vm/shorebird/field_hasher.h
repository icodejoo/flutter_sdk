// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_VM_SHOREBIRD_FIELD_HASHER_H_
#define RUNTIME_VM_SHOREBIRD_FIELD_HASHER_H_

#include <map>
#include <string>

#include "platform/globals.h"

namespace dart {

class Field;

// Their `dart::FieldHasher`, from runtime/vm/shorebird/field_hasher.cc -- one
// of the private files the dSYM's assertion strings name.
//
// One symbol survives in their gen_snapshot:
//
//   0x100194024  dart::FieldHasher::DuplicateAwareHash(dart::Field const&)
//
// The signature is the whole design. It takes a Field and nothing else, yet it
// is "duplicate aware", so the count of names already seen cannot be a
// parameter -- it has to be state. That is why this is an object rather than a
// free function.
//
// ⚠️ Whether their state is a member or a function-local static is not
// decidable from the symbol: a static method and a non-static one demangle
// identically here. A member was chosen because it is testable -- a
// function-local static would carry duplicate counts across unrelated dumps in
// the same process, which is exactly the kind of thing that only shows up in
// the second dump.
//
// What the hash is, established earlier by comparing our field table dump
// against theirs entry by entry:
//
//   "<Owner>.<field> <kind_bits>" followed by " 1" once per occurrence
//
// so a name seen once ends "... 3 1" and the same name seen again ends
// "... 3 1 1". It repeats rather than counts, which is why the type here is a
// string and not a number.
class FieldHasher {
 public:
  FieldHasher() {}

  // Returns the link-info hash for `field`, and records the name so that a
  // later field with the same qualified name gets a longer suffix.
  //
  // Not const, and not reorderable: two fields with the same qualified name
  // get different answers depending on which is asked first. The field table
  // producer walks the heap in a fixed order, and this depends on that.
  std::string DuplicateAwareHash(const Field& field);

  // The qualified name -- "<Owner>.<field>" -- used as the duplicate key and as
  // the hash's prefix. Exposed because the producer needs the scrubbed field
  // name for its own FieldInfo entry, and computing it twice would be two
  // chances to disagree.
  static std::string QualifiedName(const Field& field);

  // The scrubbed field name on its own, which is what FieldInfo stores.
  static std::string ScrubbedFieldName(const Field& field);

 private:
  // How many times each qualified name has been hashed so far.
  std::map<std::string, intptr_t> seen_;

  DISALLOW_COPY_AND_ASSIGN(FieldHasher);
};

}  // namespace dart

#endif  // RUNTIME_VM_SHOREBIRD_FIELD_HASHER_H_
