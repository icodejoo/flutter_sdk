// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/field_hasher.h"

#include <string>
#include <utility>

#include "vm/object.h"

namespace dart {

std::string FieldHasher::ScrubbedFieldName(const Field& field) {
  const String& name = String::Handle(field.name());
  if (name.IsNull()) return std::string();
  const bool is_extension =
      field.is_extension_member() || field.is_extension_type_member();
  return std::string(String::ScrubName(name, is_extension));
}

std::string FieldHasher::QualifiedName(const Field& field) {
  const Class& owner = Class::Handle(field.Owner());
  std::string owner_name;
  if (!owner.IsNull()) {
    const String& name = String::Handle(owner.Name());
    if (!name.IsNull()) owner_name = String::ScrubName(name);
  }
  std::string qualified = std::move(owner_name);
  qualified += '.';
  qualified += ScrubbedFieldName(field);
  return qualified;
}

std::string FieldHasher::DuplicateAwareHash(const Field& field) {
  const std::string qualified = QualifiedName(field);
  const intptr_t occurrence = ++seen_[qualified];

  std::string hash = qualified;
  hash += ' ';
  // Shorebird masks out NoSanitizeThreadBit (16) and HasDeeplyImmutableTypeBit
  // (17): they describe the thread/memory model, not field identity, so leaving
  // them in would make the link info depend on properties irrelevant to
  // matching. Verified against their output -- those two bits never appear in
  // it, and masking them reconciles all 11 previously differing entries.
  constexpr uint32_t kUnstableKindBits = (1u << 16) | (1u << 17);
  hash += std::to_string(field.kind_bits() & ~kUnstableKindBits);
  // Duplicates are marked by REPEATING " 1", not by an incrementing counter:
  // ClassID's 93 field names each appear twice, emitted as "... 3 1" and
  // "... 3 1 1". The first " 1" is therefore always present, and each further
  // occurrence appends another one.
  for (intptr_t n = 0; n < occurrence; n++) {
    hash += " 1";
  }
  return hash;
}

}  // namespace dart
