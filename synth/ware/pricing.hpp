// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <functional>

#include "match_library.hpp"
#include "physical_record.hpp"
#include "tmap.hpp"

namespace livehd::ware {
struct Price {
  double area = 0;
  double delay = 0;      // latest endpoint
  double violation = 0;  // lateness of the reads plus the one of the writes
  double path = 0;       // latest read plus latest write
  bool clock_checks = true;
  bool better_than(const Price& other, bool fastest) const;
};

// The strength a load asks for. A larger gate also loads the gate in front of it, which grows as well:
// its extra input capacitance costs the slope of a strong inverter.
class Strength {
  const tmap::Match_library& tech;
  double slope = 0;  // ps per fF

public:
  struct Choice {
    uint32_t gate;
    double delay, upstream;  // ps, `delay` includes `upstream`
  };
  explicit Strength(const tmap::Match_library& library);
  [[nodiscard]] Choice best(uint32_t gate, double load_ff) const;
  [[nodiscard]] const tmap::Match_library& library() const { return tech; }
};

// Buffers between a gate and its readers, from the readers back. A stage of parallel buffers is there when it makes the
// net faster or the fanout limit asks for it.
struct Buffer_stage {
  uint32_t gate;
  unsigned copies;
};
// `wire_ff` is the wire capacitance of a net of that many readers: every stage adds one such net.
std::vector<Buffer_stage> buffer_stages(const Strength& strength, uint32_t driver, double pins_ff, unsigned fanout, unsigned max_fanout,
                                        const std::function<double(unsigned)>& wire_ff);

struct Block {
  double area;  // Liberty
  size_t cells;
};
// Length of an unplaced net inside this block as design timing estimates it. Zero without a wire model.
double wire_length(const synth::Ware_environment& env, unsigned fanout, unsigned terminals, double footprint, Block block);

// Local setup estimate for one candidate. The design timer still owns the
// verdict on the assembled netlist, including the actual loads at its ports.
// `sized`: the netlist holds its buffer trees, and each gate is read at the strength its load asks for.
// Otherwise a net past the fanout limit gets a balanced tree of the reference buffer.
Price price(hhds::Graph& graph, const tmap::Match_library& tech, const synth::Ware_environment& env, const synth::Physical_record::Region* profile, double area,
            double budget, const std::map<hhds::Pid, std::string>& ports, bool sized = false);
}  // namespace livehd::ware
