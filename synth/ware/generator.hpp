// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>

#include "design_prepare.hpp"
#include "match_library.hpp"
#include "pass_partition.hpp"
#include "region_qor.hpp"

namespace livehd::ware {

// An arithmetic stage identified by both functions over the same physical pins.
// Lane order, output phases and pin spellings belong to the library.
struct Stage {
  const tmap::Paired_cell* cell = nullptr;
  unsigned sum = 0;
  bool invert_sum = false, invert_carry = false;
};
Stage find_stage(std::span<const tmap::Paired_cell> cells, unsigned inputs);

struct Register_file {
  int rows, bits, reads;
};

// One mapping invocation owns the claims. A declined request leaves the generic
// lowering intact. A claimed memory must be consumed before the design escapes.
class Generator {
  std::shared_ptr<const tmap::Match_library> tech;
  std::optional<liberty::Dff_cell> flop;
  Stage half, full;
  bool products;
  std::map<std::string, Register_file> memories;

public:
  Generator(std::shared_ptr<const tmap::Match_library> library, std::optional<liberty::Dff_cell> dff, bool allow_add, bool allow_mult);
  void extract(synth::Prepared_design& design) const;
  // Keep an eligible operation intact on the USYN logical round trip.
  bool defer(const partition::Region_body& region) const;
  bool claim(std::string_view name, const hhds::Node_class& memory);
  bool build(const partition::Region_body& region, std::vector<synth::Region_qor>& report);
  bool pending() const { return !memories.empty(); }
};
}  // namespace livehd::ware
