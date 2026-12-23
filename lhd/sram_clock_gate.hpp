// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>

#include "pass/liberty/liberty_dff.hpp"
#include "pass/synth/sram_macro.hpp"
#include "pass/timing/report.hpp"
#include "synth/ware/match_library.hpp"

namespace lhd {

// Run after macro conversion, before the mapped hierarchy is exported or placed.
struct Sram_gate_result {
  size_t candidates = 0, gated = 0;
  double added_area = 0;
  // Keep the unplaced report on the same wire lengths as the accepted trial.
  std::shared_ptr<const livehd::physical::Region_areas> regions;
};

Sram_gate_result gate_srams(hhds::Graph& top, std::span<const livehd::synth::Sram_macro> macros, livehd::timing::fast::Report_inputs inputs,
                            const livehd::liberty::Icg_cell& gate, const livehd::tmap::Match_library* cells, uint32_t min_bits, uint32_t max_fanout);

}  // namespace lhd
