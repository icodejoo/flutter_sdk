// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "vm/shorebird/wrapper.h"

#include "vm/unit_test.h"

namespace dart {
namespace shorebird {

// The constants below are Shorebird's own, read out of the DW_AT_const_value
// entries in their shipped dSYM. See
// spikes/shorebird_linkinfo_oracle/dwarf_types/{CPUToSimConfig,SimToCPUConfig}.txt
VM_UNIT_TEST_CASE(WrapperLayout_DerivedCountsMatchTheirDwarf) {
  const Layout cpu_to_sim = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  EXPECT_EQ(static_cast<intptr_t>(16384), cpu_to_sim.page_size);
  EXPECT_EQ(static_cast<intptr_t>(8), cpu_to_sim.landing_pad_size);
  EXPECT_EQ(static_cast<intptr_t>(272), cpu_to_sim.shared_body_size);
  EXPECT_EQ(static_cast<intptr_t>(32768), cpu_to_sim.rx_mapping_size);
  EXPECT_EQ(static_cast<intptr_t>(32768), cpu_to_sim.rw_mapping_size);
  EXPECT_EQ(static_cast<intptr_t>(8), cpu_to_sim.metadata_size);
  // (16384 - 272) / 8 == 2014 exactly.
  EXPECT_EQ(static_cast<intptr_t>(2014), cpu_to_sim.num_wrappers_per_page);

  const Layout sim_to_cpu = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();
  EXPECT_EQ(static_cast<intptr_t>(16384), sim_to_cpu.page_size);
  EXPECT_EQ(static_cast<intptr_t>(8), sim_to_cpu.landing_pad_size);
  // The only substantive difference between the two directions.
  EXPECT_EQ(static_cast<intptr_t>(28), sim_to_cpu.shared_body_size);
  // (16384 - 28) / 8 == 2044.5, truncated to 2044.
  EXPECT_EQ(static_cast<intptr_t>(2044), sim_to_cpu.num_wrappers_per_page);
}

// Guards that num_wrappers_per_page agrees with the three page fields it is
// computed from, so a future config change cannot silently desync them. This
// does NOT prove the count is derived rather than hardcoded: a config that
// spelled out kNumWrappersPerPage = 2014 and had fromTemplate() copy it would
// still satisfy this, because the division yields the same number. What pins
// the values themselves is WrapperLayout_DerivedCountsMatchTheirDwarf, which
// ties both the inputs and the output to their DWARF literals.
VM_UNIT_TEST_CASE(WrapperLayout_CountIsConsistentWithPageFields) {
  const Layout a = Layout::fromTemplate<WrapperLayout<CPUToSimConfig>>();
  EXPECT_EQ((a.page_size - a.shared_body_size) / a.landing_pad_size,
            a.num_wrappers_per_page);
  const Layout b = Layout::fromTemplate<WrapperLayout<SimToCPUConfig>>();
  EXPECT_EQ((b.page_size - b.shared_body_size) / b.landing_pad_size,
            b.num_wrappers_per_page);
}

VM_UNIT_TEST_CASE(WrapperLayout_StructMatchesTheirDwarfSize) {
  // Their DW_AT_byte_size for Layout is 0x60.
  EXPECT_EQ(static_cast<size_t>(0x60), sizeof(Layout));
  EXPECT_EQ(static_cast<size_t>(0x00), offsetof(Layout, page_size));
  EXPECT_EQ(static_cast<size_t>(0x08), offsetof(Layout, rx_mapping_size));
  EXPECT_EQ(static_cast<size_t>(0x10), offsetof(Layout, rw_mapping_size));
  EXPECT_EQ(static_cast<size_t>(0x18), offsetof(Layout, num_wrappers_per_page));
  EXPECT_EQ(static_cast<size_t>(0x20), offsetof(Layout, metadata_size));
  EXPECT_EQ(static_cast<size_t>(0x28), offsetof(Layout, landing_pad_size));
  EXPECT_EQ(static_cast<size_t>(0x30), offsetof(Layout, shared_body_size));
  EXPECT_EQ(static_cast<size_t>(0x38), offsetof(Layout, wrapper_page_name));
  EXPECT_EQ(static_cast<size_t>(0x40), offsetof(Layout, get_stub_code_range));
}

}  // namespace shorebird
}  // namespace dart
