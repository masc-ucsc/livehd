// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "pass/liberty/clock_topology.hpp"
#include "pass/liberty/timing_model.hpp"

// The cell side of the fast timing engine: the cells of N Liberty corners
// as one table of types, with pooled single-precision NLDM tables.
//
// A type has pins, arcs and, for every corner, a pin capacitance and the tables of each arc. The tables of
// all corners and all arcs live in one pool and share their axes (the axes of a library are a handful of
// distinct vectors). A lookup is the interpolation of liberty::timing::Table::lookup, evaluated in float:
// the same cell, the same slew and load give the same delay to within float rounding.
//
// Corners are matched by cell name, and inside a cell by pin name and by (related pin, timing type,
// condition) of the arc. The first corner is the reference that decides the order of types, pins and
// arcs. A cell that is missing from another corner, or an arc that is, is a diagnostic and that corner
// uses the reference corner's numbers for it.
namespace livehd::timing::fast {

inline constexpr uint32_t no_index = std::numeric_limits<uint32_t>::max();

enum class Variable : uint8_t { none, input_slew, output_load, related_slew, constrained_slew };
enum class Direction : uint8_t { input, output, inout, internal };
enum class Sense : uint8_t { positive, negative, non_unate };
// What an arc is to the engine. `launch` is a clock-to-output arc of an edge-triggered element; the checks
// are on the constrained (data) pin with the clock as the related pin. Recovery and removal are timed as
// setup and hold. Arcs the engine does not time (pulse width, no-change, skew, unsupported tables) are `ignored` and counted.
enum class Arc_kind : uint8_t { combinational, launch, setup, hold, ignored };

struct Query {
  float input_slew = 0, output_load = 0, related_slew = 0, constrained_slew = 0;
};

struct Pin_type {
  std::string name;
  Direction direction = Direction::input;
  bool clock = false;
  std::optional<uint64_t> function{};
  // Exact support of the output function in local pin order (including wide gates).
  std::optional<std::vector<uint16_t>> support{};
  bool identity = false, inverting = false;
  bool negative_state = false;  // storage complement relative to the sampled data input
  bool gate_control = false;    // enable or test input of an integrated clock gate: high opens it
};

struct Arc {
  uint16_t from = 0, to = 0;  // local pin indices; for a check, from is the clock and to the data pin
  Sense sense = Sense::non_unate;
  Arc_kind kind = Arc_kind::combinational;
  // First of corners * 6 table ids: [corner][delay, slew, constraint][rise, fall]; no_index when absent.
  uint32_t tables = no_index;
  bool latch_data = false;
  bool falling = false;      // active clock transition of a sequential arc
  uint16_t role = 0;         // Liberty timing_type within this pin
  uint32_t when = no_index;  // index into Cell_types::conditions(); no_index without a `when`
  // A missing corner can use the reference arc for estimation, but cannot
  // certify a clock edit. One bit per corner supported by the fast engine.
  uint32_t borrowed_corners = 0;
  // Some state of the inputs uses this arc, when no input of the cell is constant. One without a `when` stands for
  // the states that the conditions of its peers leave.
  bool open = true;
};

struct Clock_shape {
  liberty::Clock_cell_kind kind = liberty::Clock_cell_kind::other;
  uint32_t output = no_index;
  std::vector<uint32_t> inputs;
  bool polarity = false;
  std::vector<bool> levels;
  bool inverted_data = false;
  bool operator==(const Clock_shape&) const = default;
};
struct Type {
  std::string name;
  float area = 0;
  uint32_t first_pin = 0;
  uint32_t first_arc = 0;
  uint16_t pin_count = 0;
  uint16_t arc_count = 0;
  bool sequential = false;
  bool falling_clock = false;
  // The engine times these cell kinds when their Liberty arcs characterize them.
  bool latch = false, memory = false, clock_gate = false;
  uint8_t gate_capture_edges = 0;  // bit 0 rising, bit 1 falling, zero for unknown or inconsistent ICG style
  bool characterized_gate = false, characterized_memory = false, characterized_latch = false;
  Clock_shape clock_shape;
  std::vector<uint16_t> logic_inputs, constant_outputs;
  bool conditional = false;

  bool untimed() const { return (memory && !characterized_memory) || (clock_gate ? !characterized_gate : latch && !characterized_latch); }
};

struct Pooled_table {
  uint32_t x_axis = no_index, y_axis = no_index;  // no_index: a scalar axis
  uint32_t values = 0;                            // offset into the value pool, row-major x then y
  Variable x_var = Variable::none, y_var = Variable::none;
  uint16_t nx = 1, ny = 1;
};

class Cell_types {
public:
  static constexpr uint32_t input_port_type = 0;   // one output pin "o": a primary input
  static constexpr uint32_t output_port_type = 1;  // one input pin "i": a primary output

  // `names` are the corner names, same order as `corners`; both non-empty and of equal size.
  static Cell_types build(std::span<const liberty::timing::Library* const> corners, std::span<const std::string> names);

  [[nodiscard]] size_t corners() const { return corner_names_.size(); }
  [[nodiscard]] const std::string& corner_name(size_t corner) const { return corner_names_[corner]; }
  // The library's slew measurement in a corner: the lower/upper slew thresholds (fractions of the swing), the output
  // (delay) threshold and slew_derate_from_library; the wire model uses them to read a sink's delay and slew off the
  // driver ramp through the RC tree the way OpenSTA's dmp delay calculator does.
  struct Slew_measure {
    float lower = .2f, upper = .8f, middle = .5f, derate = 1.f;
  };
  [[nodiscard]] const Slew_measure& slew_measure(size_t corner) const {
    static const Slew_measure fallback;
    return corner < slew_measure_.size() ? slew_measure_[corner] : fallback;
  }
  [[nodiscard]] size_t types() const { return types_.size(); }
  // Return the first disagreement on a master used by this netlist.
  [[nodiscard]] std::string_view model_conflict(std::span<const uint32_t> cell_types) const;
  [[nodiscard]] const Type& type(uint32_t index) const { return types_[index]; }
  [[nodiscard]] uint32_t find(std::string_view cell) const;
  [[nodiscard]] uint32_t find_pin(uint32_t type, std::string_view pin) const;
  [[nodiscard]] const Pin_type& pin(uint32_t type, uint32_t local) const { return pins_[types_[type].first_pin + local]; }
  [[nodiscard]] std::span<const Arc> arcs(uint32_t type) const { return {arcs_.data() + types_[type].first_arc, types_[type].arc_count}; }
  // The arcs that end on a pin (delay arcs into an output pin, checks on a data pin). They are contiguous
  // in arcs(type), so the index of one inside the type is its offset from arcs(type).data().
  [[nodiscard]] std::span<const Arc> arcs_into(uint32_t type, uint32_t local) const {
    const auto pin = types_[type].first_pin + local;
    return {arcs_.data() + pin_first_arc_[pin], pin_arc_count_[pin]};
  }
  // The arcs that start at a pin, as offsets in arcs(type).
  [[nodiscard]] std::span<const uint16_t> arcs_from(uint32_t type, uint32_t local) const { return leaving_.of(types_[type].first_pin + local); }
  // The pins an arc connects a pin to, each once. A wide cell has dozens of arcs, one per condition, between two pins.
  struct Link {
    uint16_t pin = 0;
    uint16_t combinational = 0, timed = 0;  // arcs that are combinational, and that are combinational or launch
  };
  [[nodiscard]] std::span<const Link> links_from(uint32_t type, uint32_t local) const { return links_from_.of(types_[type].first_pin + local); }
  [[nodiscard]] std::span<const Link> links_into(uint32_t type, uint32_t local) const { return links_into_.of(types_[type].first_pin + local); }
  [[nodiscard]] size_t arc_total() const { return arcs_.size(); }

  // Input pin capacitance in fF, `transition` 0 rise, 1 fall; 0 for a pin without one.
  [[nodiscard]] float pin_cap(uint32_t type, uint32_t local, size_t corner, unsigned transition) const {
    return caps_[((types_[type].first_pin + local) * corners() + corner) * 2 + transition].nominal;
  }
  [[nodiscard]] float pin_cap(uint32_t type, uint32_t local, size_t corner, unsigned transition, bool early) const {
    const auto& cap = caps_[((types_[type].first_pin + local) * corners() + corner) * 2 + transition];
    return early ? cap.minimum : cap.maximum;
  }
  // Electrical limits of a pin in a corner; infinity when the library gives no_index.
  [[nodiscard]] float max_capacitance(uint32_t type, uint32_t local, size_t corner) const {
    return max_cap_[(types_[type].first_pin + local) * corners() + corner];
  }
  [[nodiscard]] float max_transition(uint32_t type, uint32_t local, size_t corner) const {
    return max_tran_[(types_[type].first_pin + local) * corners() + corner];
  }
  // Table id of an arc: group 0 delay, 1 slew, 2 constraint; transition 0 rise, 1 fall; no_index when absent.
  [[nodiscard]] uint32_t table(const Arc& arc, size_t corner, unsigned group, unsigned transition) const {
    return arc_tables_[arc.tables + (corner * 3 + group) * 2 + transition];
  }
  [[nodiscard]] float lookup(uint32_t table, const Query& query) const;
  // Pulse checks share the NLDM pool but are not propagation arcs.
  struct Pulse_limits {
    std::array<std::optional<float>, 2> scalar{};
    std::array<std::vector<uint32_t>, 2> tables{};
    bool supported = true;
  };
  [[nodiscard]] const Pulse_limits* pulse_limits(uint32_t type, uint32_t local, size_t corner) const {
    const auto found = pulse_.find((types_[type].first_pin + local) * corners() + corner);
    return found == pulse_.end() ? nullptr : &found->second;
  }

  [[nodiscard]] std::optional<uint64_t> condition_truth(uint32_t index) const { return condition_truths_[index]; }
  [[nodiscard]] const std::string& condition(uint32_t index) const { return conditions_[index]; }
  // What the build left out or substituted; one line each, never silent.
  [[nodiscard]] const std::vector<std::string>& diagnostics() const { return diagnostics_; }
  [[nodiscard]] size_t ignored_arcs() const { return ignored_arcs_; }
  // Heap bytes held by the tables, for the memory report.
  [[nodiscard]] size_t bytes() const;
  [[nodiscard]] size_t table_count() const { return tables_.size(); }
  [[nodiscard]] size_t axis_count() const { return axes_.size(); }
  [[nodiscard]] size_t value_count() const { return values_.size(); }

private:
  struct Axis {
    uint32_t offset = 0, size = 0;
  };
  [[nodiscard]] static float coordinate(Variable variable, const Query& query);
  uint32_t add_table(const liberty::timing::Table& table);
  uint32_t add_axis(const std::vector<double>& values);

  std::vector<std::string> corner_names_;
  std::vector<Slew_measure> slew_measure_;
  std::vector<Type> types_;
  std::unordered_map<uint32_t, std::string> model_conflicts_;
  std::vector<Pin_type> pins_;
  std::vector<Arc> arcs_;
  std::vector<uint32_t> pin_first_arc_;  // per pin: index into arcs_
  std::vector<uint16_t> pin_arc_count_;
  // Lists by pin, back to back.
  template <class T>
  struct By_pin {
    std::vector<uint32_t> first{0};
    std::vector<T> items;
    [[nodiscard]] std::span<const T> of(uint32_t pin) const { return {items.data() + first[pin], first[pin + 1] - first[pin]}; }
  };
  By_pin<uint16_t> leaving_;
  By_pin<Link> links_from_, links_into_;
  void index_arcs();
  std::vector<uint32_t> arc_tables_;
  struct Pin_cap {
    float nominal = 0, minimum = 0, maximum = 0;
  };
  std::vector<Pin_cap> caps_;
  std::vector<float> max_cap_, max_tran_;
  std::unordered_map<size_t, Pulse_limits> pulse_;
  std::vector<Pooled_table> tables_;
  std::vector<Axis> axes_;
  std::vector<float> axis_values_, values_;
  std::vector<std::optional<uint64_t>> condition_truths_;
  std::vector<std::string> conditions_, diagnostics_;
  std::unordered_map<std::string, uint32_t> by_name_;
  std::unordered_map<std::string, uint32_t> axis_by_content_;
  size_t ignored_arcs_ = 0;
};

}  // namespace livehd::timing::fast
