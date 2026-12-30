// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "dead_gates.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "attr_carry.hpp"
#include "node_util.hpp"
#include "pass/synth/cell_netlist.hpp"
#include "pass/timing/bind_graph.hpp"

namespace livehd::tmap {
namespace {
namespace fast = timing::fast;
namespace gu = graph_util;
constexpr auto kNone = fast::no_index;

// The rows of a truth table that the inputs of a gate can select, over the inputs in the order of Type::logic_inputs.
constexpr uint64_t kAllRows = ~uint64_t{0};

// Is `function` the same when input i of it stands for input order[i]?
bool alike(uint64_t function, std::span<const uint8_t> order) {
  for (uint32_t row = 0; row < 1U << order.size(); ++row) {
    uint32_t other = 0;
    for (size_t i = 0; i < order.size(); ++i) {
      other |= (row >> i & 1U) << order[i];
    }
    if ((function >> row & 1U) != (function >> other & 1U)) {
      return false;
    }
  }
  return true;
}

// What a gate becomes. Without a cell it is a constant.
struct Fold {
  bool value = false;
  uint32_t gate = kNone;                           // of the Match_library
  std::vector<std::pair<uint16_t, uint8_t>> pins;  // a pin of the old cell, and the input of the new one that reads its driver
};

// The occurrences of a cell are one node. It goes only when nothing depends on any of them.
struct Node {
  std::vector<uint32_t> cells;
  bool state = false;  // a register, latch or clock gate
  bool live = false;
  std::optional<Fold> fold;
  [[nodiscard]] bool constant() const { return fold && fold->gate == kNone; }
  [[nodiscard]] bool reads(uint32_t local) const { return !fold || std::ranges::contains(fold->pins, local, &std::pair<uint16_t, uint8_t>::first); }
};

// The cells the mapper can choose from, compared with one it chose.
class Cells {
public:
  Cells(const fast::Cell_types& types, const Match_library& library) : types_(types), library_(library) {
    const auto& inverter = library.gate(library.inverter());
    const auto load = library.reference_load_ff(), slew = library.reference_slew_ps();
    if (library.timed() && load > 0) {
      drive_ = std::max(0.F, (inverter.loaded_delay(0, slew, 2 * load) - inverter.loaded_delay(0, slew, load)) / load);
    }
  }

  // The smallest cell with the function that `old` has in these rows, over some of its inputs.
  [[nodiscard]] std::optional<Fold> smaller(uint32_t old, uint32_t out, uint64_t rows) const {
    const auto& inputs = types_.type(old).logic_inputs;
    const auto truth = *types_.pin(old, out).function;
    if ((truth & rows) == 0 || (truth & rows) == rows) {
      return Fold{.value = (truth & rows) != 0, .gate = kNone, .pins = {}};
    }
    std::optional<Fold> best;
    const auto rank = [&](uint32_t gate) { return std::tuple(library_.gate(gate).area, gate); };
    for (uint32_t some = 1; some + 1 < 1U << inputs.size(); ++some) {
      std::vector<uint16_t> read;
      for (size_t i = 0; i < inputs.size(); ++i) {
        if (some >> i & 1U) {
          read.push_back(inputs[i]);
        }
      }
      const auto k = static_cast<unsigned>(read.size());
      uint64_t function = 0;
      bool decided = true;  // the inputs left out do not matter
      for (uint32_t row = 0; decided && row < 1U << k; ++row) {
        auto same = rows;
        for (unsigned i = 0, at = 0; i < inputs.size(); ++i) {
          if (some >> i & 1U) {
            same &= row >> at++ & 1U ? kVar[i] : ~kVar[i];
          }
        }
        const auto ones = truth & same;
        decided = ones == 0 || ones == same;
        function |= uint64_t{ones != 0} << row;
      }
      if (!decided) {
        continue;
      }
      function = replicate(function, k);
      Match one;  // the only match of a function of one input
      std::span<const Match> matches;
      if (k > 1) {
        matches = library_.matches(function, k);
      } else if (function == ~kVar[0] || (function == kVar[0] && library_.buffer())) {
        one.gate = function == kVar[0] ? *library_.buffer() : library_.inverter();
        matches = {&one, 1};
      }
      // A match has one order of the pins that are alike. Their delays differ.
      std::vector<uint8_t> order(k);
      std::iota(order.begin(), order.end(), uint8_t{0});
      do {
        if (!alike(function, order)) {
          continue;
        }
        for (const auto& match : matches) {
          if (match.neg) {
            continue;
          }
          for (const auto gate : library_.sizes(match.gate)) {
            if (best && rank(gate) >= rank(best->gate)) {
              continue;
            }
            Fold next{.gate = gate, .pins = {}};
            for (unsigned i = 0; i < k; ++i) {
              next.pins.emplace_back(read[i], match.leaf_pin[order[i]]);
            }
            if (as_good(old, out, rows, next)) {
              best = std::move(next);
            }
          }
        }
      } while (std::ranges::next_permutation(order).found);
    }
    return best;
  }

private:
  // What a path through a pin of a cell costs, ps: until the output changes, and until that edge is over.
  using Cost = std::array<float, 2>;
  [[nodiscard]] Cost cost(uint32_t type, uint32_t out, uint64_t rows, uint32_t pin, size_t corner, unsigned edge, const fast::Query& at) const {
    Cost worst{-std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()};
    for (const auto& arc : types_.arcs_into(type, out)) {
      if (arc.from != pin || arc.kind != fast::Arc_kind::combinational) {
        continue;
      }
      if (const auto state = arc.when == kNone ? std::nullopt : types_.condition_truth(arc.when); state && !(*state & rows)) {
        continue;
      }
      const auto delay = types_.table(arc, corner, 0, edge), slew = types_.table(arc, corner, 1, edge);
      if (delay != kNone && slew != kNone) {
        const auto d = types_.lookup(delay, at);
        worst = {std::max(worst[0], d), std::max(worst[1], d + types_.lookup(slew, at))};
      }
    }
    return worst;
  }

  // Not larger, no tighter limit, and not slower, neither the gate nor what drives it nor what it drives. The tables are nearly
  // linear in the load, so its two ends are enough.
  [[nodiscard]] bool as_good(uint32_t old, uint32_t out, uint64_t rows, const Fold& next) const {
    const auto& ports = library_.cells().type(next.gate);
    const auto type = types_.find(library_.gate(next.gate).name);
    const auto to = type == kNone ? kNone : types_.find_pin(type, ports.output);
    if (to == kNone || types_.type(type).area > types_.type(old).area) {
      return false;
    }
    for (size_t corner = 0; corner < types_.corners(); ++corner) {
      const auto most = types_.max_capacitance(old, out, corner);
      if (types_.max_capacitance(type, to, corner) < most) {
        return false;
      }
      for (const auto& [pin, input] : next.pins) {
        const auto from = types_.find_pin(type, ports.inputs[input]);
        for (unsigned edge = 0; edge < 2; ++edge) {
          const auto in_front = drive_ * std::max(0.F, types_.pin_cap(type, from, corner, edge) - types_.pin_cap(old, pin, corner, edge));
          for (const auto load : {0.F, std::isfinite(most) ? most : 10 * library_.reference_load_ff()}) {
            for (const auto slew : {library_.unloaded_slew_ps(), library_.reference_slew_ps()}) {
              const fast::Query at{.input_slew = slew, .output_load = load};
              const auto now = cost(old, out, rows, pin, corner, edge, at), then = cost(type, to, kAllRows, from, corner, edge, at);
              if (then[0] + in_front > now[0] || then[1] + in_front > now[1]) {
                return false;
              }
            }
          }
        }
      }
    }
    return true;
  }

  const fast::Cell_types& types_;
  const Match_library& library_;
  float drive_ = 0;  // ps that a fF costs a small gate
};

// The cells of a mapped design that can go, and what a constant leaves of its gates.
class Design {
public:
  Design(const fast::Bound_graph& bound, bool registers) : bound_(bound), nl_(*bound.netlist), gate_of_(nl_.cells(), kNone) {
    using Index = decltype(hhds::Node_class{}.get_definition_index());
    std::map<std::pair<decltype(Index::gid), decltype(Index::value)>, uint32_t> known;
    for (uint32_t c = 0; c < nl_.cells(); ++c) {
      const auto& node = bound.cell_node[c];
      const auto& type = nl_.types().type(nl_.type_of(c));
      const bool state = type.sequential || type.latch || type.clock_gate;
      if (node.is_invalid() || gu::type_op_of(node) != Ntype_op::Sub || type.memory || (state && !registers) || node.attr(attrs::user_cell).has()) {
        continue;
      }
      const auto index = node.get_definition_index();
      const auto [it, fresh] = known.try_emplace(std::pair{index.gid, index.value}, static_cast<uint32_t>(gates_.size()));
      if (fresh) {
        gates_.push_back({.cells = {}, .state = state, .fold = {}});
      }
      gate_of_[c] = it->second;
      gates_[it->second].cells.push_back(c);
    }
  }

  // Follows the constants and picks the cells.
  void fold(const Match_library& library, const fast::Fanout_binding& binding) {
    find_clocks(binding);
    const auto rows = selected_rows();
    const Cells cells(nl_.types(), library);
    std::map<std::pair<uint32_t, uint64_t>, std::optional<Fold>> known;  // by the type of the cell
    for (auto& gate : gates_) {
      uint64_t some = 0;  // that an occurrence of the gate can select
      for (const auto c : gate.cells) {
        some |= rows[c];
      }
      const auto output = some == kAllRows ? kNone : output_of(gate.cells.front());
      if (output == kNone) {
        continue;
      }
      const auto type = nl_.type_of(gate.cells.front());
      const auto [it, fresh] = known.try_emplace({type, some});
      if (fresh) {
        it->second = cells.smaller(type, output, some);
      }
      gate.fold = it->second;
    }
  }

  // Marks what the cells that stay depend on, over any number of gates and registers.
  void observe(const fast::Fanout_binding& binding) {
    std::vector<uint32_t> work;
    const auto see = [&](Node& gate) {
      if (!gate.constant() && !std::exchange(gate.live, true)) {
        work.push_back(static_cast<uint32_t>(&gate - gates_.data()));
      }
    };
    for (uint32_t c = 0; c < nl_.cells(); ++c) {  // the ports of the design are cells too
      if (gate_of_[c] == kNone) {
        each_driver(c, [&](uint32_t, Node& driver) { see(driver); });
      }
    }
    for (const auto& [pin, _] : binding.memory_clocks) {
      if (const auto g = gate_of_[nl_.cell_of(pin)]; g != kNone) {
        see(gates_[g]);
      }
    }
    for (size_t next = 0; next < work.size(); ++next) {
      const auto& gate = gates_[work[next]];
      for (const auto c : gate.cells) {
        each_driver(c, [&](uint32_t pin, Node& driver) {
          if (gate.reads(nl_.local_of(pin))) {
            see(driver);
          }
        });
      }
    }
  }

  void apply(hhds::GraphLibrary& library, const Match_library& cells, Dead_gates& out) {
    for (const auto& gate : gates_) {
      if (gate.live) {
        continue;
      }
      auto node = bound_.cell_node[gate.cells.front()];
      const auto value = Dlop::create_integer(gate.constant() && gate.fold->value);
      move_readers(node, [&] { return gu::create_const(*node.get_graph(), *value); });
      node.del_node();
      ++(gate.state ? out.registers : out.gates);
      (gate.state ? out.register_area : out.area) += area(gate);
    }
    for (const auto& gate : gates_) {
      if (gate.fold && gate.live) {
        const auto& type = cells.cells().type(gate.fold->gate);
        exchange(gate, synth::declare_cell(library, type));
        ++out.folded;
        out.folded_area += area(gate) - static_cast<double>(gate.cells.size()) * type.area;
      }
    }
  }

private:
  [[nodiscard]] double area(const Node& gate) const { return static_cast<double>(gate.cells.size()) * nl_.types().type(nl_.type_of(gate.cells.front())).area; }

  // Each input of a cell that a gate drives, and that gate.
  void each_driver(uint32_t cell, auto&& visit) {
    for (auto pin = nl_.first_pin(cell); pin < nl_.first_pin(cell + 1); ++pin) {
      const auto net = nl_.net_of(pin);
      const auto driver = net == kNone ? kNone : nl_.driver_of(net);
      if (driver != kNone && driver != pin && gate_of_[nl_.cell_of(driver)] != kNone) {
        visit(pin, gates_[gate_of_[nl_.cell_of(driver)]]);
      }
    }
  }

  // The gates in front of a clock pin, over any number of gates.
  void find_clocks(const fast::Fanout_binding& binding) {
    clocked_.resize(gates_.size());
    std::vector<uint32_t> work;
    const auto reach = [&](uint32_t g) {
      if (g != kNone && !gates_[g].state && !clocked_[g]) {
        clocked_[g] = true;
        work.push_back(g);
      }
    };
    for (uint32_t pin = 0; pin < nl_.pins(); ++pin) {
      if (nl_.is_driver(pin) ? binding.memory_clocks.contains(pin) : nl_.net_of(pin) != kNone && nl_.pin_type(pin).clock) {
        if (const auto driver = nl_.driver_of(nl_.net_of(pin)); driver != kNone) {
          reach(gate_of_[nl_.cell_of(driver)]);
        }
      }
    }
    for (size_t next = 0; next < work.size(); ++next) {
      for (const auto c : gates_[work[next]].cells) {
        each_driver(c, [&](uint32_t, const Node& driver) { reach(static_cast<uint32_t>(&driver - gates_.data())); });
      }
    }
  }

  // The output of a gate that can change, when it is one with a known function of at most six inputs.
  [[nodiscard]] uint32_t output_of(uint32_t cell) const {
    if (const auto g = gate_of_[cell]; g == kNone || gates_[g].state || clocked_[g]) {
      return kNone;
    }
    const auto type = nl_.type_of(cell);
    uint32_t output = kNone;
    for (uint32_t local = 0; local < nl_.types().type(type).pin_count; ++local) {
      const auto& pin = nl_.types().pin(type, local);
      if (pin.direction != fast::Direction::input) {
        if (output != kNone || pin.direction != fast::Direction::output || !pin.function) {
          return kNone;
        }
        output = local;
      }
    }
    return output;
  }

  // Of every cell, the rows of its truth table that its inputs can select: not all of them when one is a constant, or when two read
  // the same net. A gate with one result in all of its rows is a constant for its readers.
  [[nodiscard]] std::vector<uint64_t> selected_rows() const {
    std::vector<uint64_t> rows(nl_.cells(), kAllRows);
    std::vector<bool> known(nl_.pins());
    std::vector<std::pair<uint32_t, bool>> work;  // sinks with a constant
    const auto assign = [&](uint32_t sink, bool one) {
      if (!known[sink]) {
        known[sink] = true;
        work.emplace_back(sink, one);
      }
    };
    const auto settle = [&](uint32_t cell) {
      const auto output = output_of(cell);
      const auto net = output == kNone ? kNone : nl_.net_of(nl_.pin(cell, output));
      if (net == kNone) {
        return;
      }
      const auto ones = *nl_.types().pin(nl_.type_of(cell), output).function & rows[cell];
      if (ones == 0 || ones == rows[cell]) {
        for (const auto sink : nl_.sinks_of(net)) {
          assign(sink, ones != 0);
        }
      }
    };
    for (uint32_t c = 0; c < nl_.cells(); ++c) {
      const auto& inputs = nl_.types().type(nl_.type_of(c)).logic_inputs;
      for (size_t i = 0; i < inputs.size(); ++i) {
        for (size_t j = i + 1; j < inputs.size(); ++j) {
          if (const auto net = nl_.net_of(nl_.pin(c, inputs[i])); net != kNone && net == nl_.net_of(nl_.pin(c, inputs[j]))) {
            rows[c] &= ~(kVar[i] ^ kVar[j]);
          }
        }
      }
      if (rows[c] != kAllRows) {
        settle(c);
      }
    }
    for (const auto& [pin, one] : nl_.constants()) {
      assign(pin, one);
    }
    for (size_t next = 0; next < work.size(); ++next) {
      const auto [pin, one] = work[next];
      const auto cell = nl_.cell_of(pin);
      const auto& inputs = nl_.types().type(nl_.type_of(cell)).logic_inputs;
      if (const auto at = std::ranges::find(inputs, nl_.local_of(pin)); at != inputs.end()) {
        rows[cell] &= one ? kVar[at - inputs.begin()] : ~kVar[at - inputs.begin()];
        settle(cell);
      }
    }
    return rows;
  }

  // `pin()` makes what they read from now on.
  static void move_readers(const hhds::Node_class& from, auto&& pin) {
    std::vector<std::pair<hhds::Pin_class, hhds::Pin_class>> edges;
    for (const auto& edge : from.out_edges()) {
      edges.emplace_back(edge.driver, edge.sink);
    }
    for (auto& [driver, sink] : edges) {
      sink.del_sink(driver);
      pin().connect_sink(sink);
    }
  }

  void exchange(const Node& gate, const synth::Cell_decl& decl) const {
    auto old = bound_.cell_node[gate.cells.front()];
    const auto type = nl_.type_of(gate.cells.front());
    auto node = gu::create_typed_node(*old.get_graph(), Ntype_op::Sub);
    node.set_subnode(decl.io);
    gu::carry_node_attrs(old, node);
    gu::carry_srcid(old, node);
    // The writer of a region ends the name of a cell with that of its master.
    if (const auto& master = nl_.types().type(type).name; std::string_view{old.get_name()}.ends_with("_" + master)) {
      auto name = std::string{old.get_name()};
      node.attr(hhds::attrs::name).set(name.replace(name.size() - master.size(), master.size(), decl.name));
    }
    for (const auto& [local, input] : gate.fold->pins) {
      if (const auto driver = old.get_sink_pin(nl_.types().pin(type, local).name).get_driver_pin(); !driver.is_invalid()) {
        driver.connect_sink(node.create_sink_pin(decl.input_names[input]));
      }
    }
    const auto from = old.get_driver_pin(nl_.types().pin(type, output_of(gate.cells.front())).name);
    const auto output = node.create_driver_pin(decl.output_name);
    gu::carry_pin_attrs(from, output);
    gu::set_ubits(output, 1);
    move_readers(old, [&] { return output; });
    old.del_node();
  }

  const fast::Bound_graph& bound_;
  const fast::Netlist& nl_;
  std::vector<Node> gates_;
  std::vector<uint32_t> gate_of_;  // of each cell of the netlist
  std::vector<bool> clocked_;      // of each gate
};
}  // namespace

Dead_gates remove_dead_gates(hhds::GraphLibrary& library, hhds::Graph& top, const fast::Report_inputs& inputs, const Match_library& cells, bool registers) {
  Dead_gates out;
  const auto types = fast::cell_types(inputs);
  fast::Fanout_binding binding;
  const auto bound = fast::bind_hier(top, *types, nullptr, &binding);
  if (!bound.unsupported.empty() || bound.opaque_cells || bound.unmapped_nodes || bound.unresolved_sinks || bound.multiple_driver_sinks) {
    return out;
  }
  Design design(bound, registers);
  design.fold(cells, binding);
  design.observe(binding);
  design.apply(library, cells, out);
  return out;
}
}  // namespace livehd::tmap
