// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
// Netlist/Liberty helpers shared by the legacy repair (repair.cpp) and the
// path-based resize engine (resize_engine.cpp). Internal to pass/place.
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "hhds/graph.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "place.hpp"
#include "rapidjson/document.h"
#include "repair.hpp"
#include "steiner_repair.hpp"
#include "technology_rc.hpp"
#include "work_budget.hpp"

namespace livehd::placement::detail {
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;
using Buffer = liberty::Comb_cell;
using Inventory = std::map<std::string, Buffer>;
using Special_pins = std::map<std::string, std::set<std::string>>;
using Node_index = std::unordered_map<std::string, Node>;
struct Physical_sink {
  Pin pin;
  unsigned bit = 0, width = 1;
  bool indexed = false;
};
struct Physical_rewire {
  Pin sink, previous;
  Node mask;  // inserted for a bit of a bus
};
const Buffer* combinational(Node n, const Inventory& cells);
bool identity(const Buffer& cell);
bool matches_dont_use(const std::string& name, const Options& options);
const Buffer* buffer(Node n, const Inventory& cells);
bool fixed(Node n);
bool keep_structure(Node n);
bool can_size(Node n, const Options& options);
Pin output(Node n, const Buffer& cell);
std::vector<Pin> sinks(Pin driver);
Inventory inventory(const Options& options, const physical::Technology& tech, const physical::Floorplan* frame = nullptr);
Special_pins scan_special_pins(const std::string& libs, bool protect_reset);
Special_pins scan_special_pins(const liberty::Cell_library& library, bool protect_reset);
std::set<std::string> protected_buffers(hhds::Graph& graph, const Inventory& cells, const Special_pins& special, bool protect_reset,
                                        const std::string& control_ports = {}, const Timing_feedback* timing = nullptr,
                                        const std::set<std::string>& sampled_enables = {});
void write_eco_floorplan(const physical::Floorplan& floorplan, const std::string& path);
// The technology with the masters that the frame has for native memories. Empty when it knows every master of the frame without them.
std::optional<physical::Technology> technology_of_memories(const Result& placed, const Options& options);
// A cell of `frame` with another master of the same height. On its sites it keeps its corner, so that a narrower one stays legal. Before
// that it keeps its center. `legal`: every cell is on its sites. Cells of several rows are there before the others.
physical::Component with_master(physical::Component cell, const std::string& master, const physical::Technology& tech, const physical::Floorplan& frame,
                                bool legal);
std::string physical_label(Pin p);
struct Fanout_networks {
  std::vector<bool> clock, reset;
};
Fanout_networks fanout_networks(const physical::Floorplan& frame, const Result& state, const Options& options);
gcell::Buffer_assignments deferred_forks(const Result& state, const Options& options);
std::shared_ptr<hhds::GraphIO> buffer_io(hhds::Graph& graph, const Buffer& b);
void change_master(Node n, const Buffer& from, const Buffer& to);
// The same for any cell with one output, when both masters have these pins. Pins of it that were taken before are gone.
void change_master(Node n, std::span<const std::string> inputs, const std::string& output, const std::shared_ptr<hhds::GraphIO>& to);
// The cells that sizing may put in the place of a combinational one, itself among them, the smallest first. They live as long as the
// options keep their library.
std::span<const Buffer* const> drive_ladder(const std::string& master, const Options& options);
Physical_sink physical_pin(hhds::Graph& graph, const std::string& label, const Node_index& nodes, bool driver);
Physical_rewire connect_bit(hhds::Graph& graph, const Physical_sink& sink, Pin driver);
void undo_bit_connections(std::vector<Physical_rewire>& edits);
// The accepted state's qor after an optimization engine: the `carried` blocks
// of the prior qor that its re-placement dropped, then `adjust`, then `key`
// (null: none) set to the engine's JSON report; also written to
// <output_dir>/qor.json.
void publish_engine_qor(Result& placed, const std::string& prior_qor, std::initializer_list<const char*> carried,
                        const std::function<void(rapidjson::Document&)>& adjust, const char* key, const std::string& report, const std::string& output_dir);
// Re-target timing weights after an accepted repair trial. Untimed placements
// (no weights) stay unweighted, and aggregate-only feedback has no per-net
// target to move toward.
inline void refresh_repair_weights(Result& state, const Options& options, const Timing_feedback& timing) {
  if (!state.net_weights.empty() && timing.has_pins()) {
    refresh_timing_weights(state, options, timing);
  }
}
// Cached Liberty characterization for pre-route tree proposals. A proposal is
// a private graph with only newly inserted repeaters fixed at free legal sites;
// it is not an accepted placement until its physical branches route and pass STA.
struct Repeater_graph {
  std::shared_ptr<hhds::GraphLibrary> library;
  std::shared_ptr<hhds::Graph> graph;
  Buffer_tree tree;
  std::vector<std::string> sinks;
  std::vector<physical::Component> cells;                  // tree buffer index order
  std::vector<std::pair<std::string, std::string>> ports;  // input/output Liberty names
};
class Repeater_proposer {
  const Options& options_;
  const physical::Technology& tech_;
  Inventory cells_;
  Special_pins special_;
  bool prepared_ = false;
  std::map<std::pair<std::string, std::string>, liberty::Output_drive> drives_;

public:
  Repeater_proposer(const Options&, const physical::Technology&);
  double length_limit_um(Layer_rc routing_rc) const;
  // Shared long-net characterization; defer until after the short-net batch.
  void prepare();
  std::optional<Repeater_graph> propose(const Result&, const Timing_feedback&, const std::string& driver, Layer_rc routing_rc,
                                        const livehd::placement::Work_budget& work);
};
}  // namespace livehd::placement::detail
