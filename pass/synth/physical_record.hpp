// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The workdir physical record: what a placed run measured at the mapped roots of every region,
// kept for the next mapping of the same logic.
//
// A region is written twice. When it is mapped, the mapper leaves its cover: the digest of the logic it mapped and,
// for cell i of the mapped body (instance g<i>_<cell>), the literal of the subject graph the cell realizes. After a
// placement stage the flow adds what it measured at those cells: position, output load and slew, the raw setup slack
// with the period of its timing relation, and the length of the driven net, plus where the region's ports are. A
// root is named by (structure, literal), so a later mapping of the same logic finds it whatever cells it picks; a
// region whose logic changed finds only its ports. A port bit keeps the boundary time the timer gave it (the arrival of
// an input, the required time of an output): the next mapping of the region is timed against its real surroundings.
//
// Slack is recorded raw, beside one row per timing relation with its period and worst slack. No selection, bit or
// score of timing::Critical_targets is stored: a warm run derives criticality again under the synth.timing.*
// policy of its own invocation.
//
// One shard, physical_record.json, beside the mapped-region cache of the workdir.
#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hhds {
class Graph;
class Node_class;
}
namespace livehd::physical {
struct Parasitics;
}
namespace livehd::timing {
struct Feedback;
}
namespace livehd::synth {

// What one placement stage measured, in the placement's and the timer's own terms.
struct Physical_sample {
  // A port bit of a region module, by a cell of the mapped body on it: the cell an output port is driven by, or one
  // cell an input port drives with the pin it enters by.
  struct Port {
    std::string name;
    bool output = false;
    std::string cell;  // the instance in the body, g<i>_<cell>
    std::string pin;   // of an input port: the cell's pin
  };
  // The cell of a mapped region body a placed instance is.
  struct Owner {
    std::string_view module;                       // the region module; empty: not a cell of a mapped region (a cell the flow added)
    std::string_view cell;                         // its name in the body
    bool state = false;                            // a register of the body, not a cell of the cover
    std::optional<std::string_view> occurrence{};  // hierarchy path before placement shortens a physical name
  };
  std::string stage;   // fp, macro or final
  std::string timing;  // the engine and model of the slacks
  double dbu_per_um = 1000;
  const physical::Parasitics* parasitics = nullptr;             // cells, their nets and the wire
  const timing::Feedback* timing_pins = nullptr;                // per pin label
  std::function<Owner(std::string_view)> region_of;             // by placed instance name
  std::map<std::string, std::vector<Port>, std::less<>> ports;  // by region module
};

// Ephemeral feedback for one recovery pass. Port keys are bit names in the
// region definition. Reused instances contribute conservative worst cases.
struct Depth_feedback {
  struct Port {
    float arrival = 0, slew = 0, load = 0, required = std::numeric_limits<float>::infinity();
    uint32_t before = 0, after = 0;
  };
  struct Region {
    std::map<std::string, Port, std::less<>> ports;
    // Mean total wire capacitance (fF) and resistance (ohms) by fanout.
    std::map<unsigned, std::pair<float, float>> wire_by_fanout;
    float launch = 0;
    bool critical = false;
  };
  std::map<std::string, Region, std::less<>> regions;
  double guard = 0.02;
  double growth = 0.01;
};

struct Physical_record {
  static constexpr uint32_t kNoRoot = std::numeric_limits<uint32_t>::max();

  // One mapped root as the placement and the timer saw it.
  struct Root {
    uint32_t literal = kNoRoot;      // of the region's subject graph: 2 * node + complement
    float x_um = 0, y_um = 0;        // the cell
    float load_ff = 0, slew_ps = 0;  // at its output
    // Setup slack at its output, not clipped; +inf without a timed path. period_ps is the budget of the relation the
    // slack belongs to (0: unknown).
    float slack_ps = std::numeric_limits<float>::infinity();
    float period_ps = 0;
    float net_um = 0;   // wire length of the net it drives
    float wire_ff = 0;  // and the capacitance of that wire: what its output pin sees
    // Wire length down to the cells it feeds: net_um plus the nets of the cells the flow added behind it (repair
    // buffers). The same as net_um on a net that was not split. A lumped RC of this length is not its delay.
    float tree_um = 0;
    float wire_delay_ps = 0;  // maximum Elmore delay to a sink of the measured root
    bool operator==(const Root&) const = default;
  };
  // One port bit of a region as the placement and the timer saw it.
  struct Port {
    float x_um = 0, y_um = 0;  // an output: the cell that drives it; an input: its driver outside the region
    // The boundary time, ps after the launching clock edge, not shaped by any policy: the arrival at the pin an input
    // enters the region by, the required time at the output of the cell that drives an output. With its setup slack
    // and the period of the relation the slack belongs to, as for a root. +inf slack: no timed path, no time.
    float time_ps = 0;
    float slack_ps = std::numeric_limits<float>::infinity();
    float period_ps = 0;
    bool operator==(const Port&) const = default;
  };
  struct Region {
    // From the mapping.
    std::string structure;        // digest of the logic that was mapped
    std::vector<uint32_t> cover;  // cell index -> literal; kNoRoot for a constant or a tree buffer
    // From a placement stage; empty until one measures this cover.
    std::string stage;         // fp, macro or final
    uint32_t occurrences = 0;  // instances of the region; the one with the least slack is kept
    std::vector<Root> roots;   // by literal, ascending
    // Mean wire capacitance a root of this region drove, fF. It stands for a cell with no measured root: a tree
    // buffer, and every cell of another structure of the module.
    float wire_ff = 0;
    std::map<std::string, Port> ports;  // by port bit
    // A register of the body, by its name in the body -> wire_ff, net_um and tree_um of the net it drives (as for a
    // root). A register is no root of the cover; its name is what a later run finds it by.
    std::map<std::string, std::array<float, 3>, std::less<>> state;
    bool operator==(const Region&) const = default;
  };
  // One timing relation of the measurement.
  struct Relation {
    float period_ps = 0, worst_slack_ps = 0;
    bool operator==(const Relation&) const = default;
  };

  std::string timing;                                  // the engine and model the slacks come from
  std::map<std::string, Region, std::less<>> regions;  // by region module
  std::vector<Relation> relations;                     // by period, ascending

  // A region mapped now. The same structure and cover keep what was measured on it; a new cover of the same structure
  // keeps the roots too (they are named by literal). Another structure of the module, which is another decomposition
  // of the same region, loses the roots and keeps the ports, the registers and the mean wire.
  // True when the region's record changed.
  bool mapped(const std::string& module, std::string structure, std::vector<uint32_t> cover);
  struct Harvest {
    uint32_t regions = 0, occurrences = 0, roots = 0, ports = 0, state = 0;
  };
  // Records the sample on every region that has a cover and cells in the placement. Of the instances of a region the
  // one with the least slack is kept. Slacks of another timing model are dropped first.
  Harvest measure(const Physical_sample& sample);
  // How critical a recorded root is under a window of `window_percent` (synth.timing.window_percent), by the
  // timing-criticality window rule on the recorded slack and the row of its timing relation: the score in [0, 1] (above 0.5: the
  // slack is negative), or below 0 outside the window and without a timed path. It is derived at every use, so a run
  // with another window reads the same record.
  [[nodiscard]] float score(const Root& root, double window_percent) const { return score(root.slack_ps, root.period_ps, window_percent); }
  // The same for any recorded slack with the period of its relation (a port bit).
  [[nodiscard]] float score(float slack_ps, float period_ps, double window_percent) const;
  // The measured root of `literal` in the region, when the region still has that structure.
  [[nodiscard]] const Root* find(std::string_view module, std::string_view structure, uint32_t literal) const;

  [[nodiscard]] std::string text() const;
  // Throws std::runtime_error on text that is not a record.
  [[nodiscard]] static Physical_record parse(std::string_view text);
  [[nodiscard]] static std::string path(const std::string& directory) { return directory + "/physical_record.json"; }
  // A directory without the shard is an empty record.
  [[nodiscard]] static Physical_record load(const std::string& directory);
  void save(const std::string& directory) const;  // atomic
  bool operator==(const Physical_record&) const = default;
};

// The port bits of a mapped region body that a cell of the body is on directly (Physical_sample::ports).
[[nodiscard]] std::vector<Physical_sample::Port> region_ports(hhds::Graph& body);

// The other output bits of a mapped region body that carry a signal: each is a bit of an input, given with it. No cell of
// the body is on the way.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> passed_bits(hhds::Graph& body);

// The name of a memory's pin among the ports of the region around it, without the bit. Empty for a memory without a name.
[[nodiscard]] std::string memory_port(const hhds::Node_class& memory, uint32_t port, bool input);

}  // namespace livehd::synth
