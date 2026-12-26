// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "hhds/graph.hpp"
#include "pass/tmap/match_library.hpp"

namespace livehd::bsyn {

inline constexpr uint32_t no_net = ~0U;

// The combinational cells of the library by name. A master with two outputs is a function for each of them.
class Cell_functions {
public:
  struct Function {
    const std::vector<std::string>* inputs;
    std::string_view output;
    uint32_t cell;                // of the library, or a pair
    std::optional<uint8_t> lane;  // of a pair
  };
  // `cells` stays with the caller.
  explicit Cell_functions(const tmap::Match_library& cells);

  const Function& operator[](uint32_t id) const { return functions_[id]; }
  // The first function of a cell, and how many it has.
  [[nodiscard]] std::pair<uint32_t, uint32_t> find(std::string_view name) const {
    const auto at = names_.find(name);
    return at == names_.end() ? std::pair{0U, 0U} : at->second;
  }
  [[nodiscard]] std::shared_ptr<hhds::GraphIO> declare(hhds::GraphLibrary& library, uint32_t id) const;
  // Half of a master with two outputs.
  [[nodiscard]] double area(uint32_t id) const {
    const auto& f = functions_[id];
    return f.lane ? cells_.pairs()[f.cell].area / 2 : cells_.gate(f.cell).area;
  }
  // The value for an input pattern.
  [[nodiscard]] bool value(uint32_t id, unsigned row) const;
  // Of a cell with one input: whether it inverts. None for all others.
  [[nodiscard]] std::optional<bool> inverts(uint32_t id) const;

private:
  void add(std::string_view name, std::initializer_list<Function> functions);

  const tmap::Match_library& cells_;
  std::vector<Function> functions_;
  absl::flat_hash_map<std::string_view, std::pair<uint32_t, uint32_t>> names_;
};

// The name of an instance. That of a color has none of its own, so it goes by its module.
[[nodiscard]] std::string instance_name(const hhds::Node_class& node);

// A module as gates between nets. All that is no combinational cell of the library stands at the ends: it drives sources, and
// reads the nets of the ends. Both have names that are the same in every netlist of the module: those of the ports, registers,
// memories and instances. What only selects or collects bits has no name of its own, so that of its operands or readers tells.
class Gate_view {
public:
  using Node = hhds::Node_class;
  using Pin = hhds::Pin_class;
  struct Gate {
    Node node;
    uint32_t function, output;
    std::vector<uint32_t> inputs;
  };
  struct Net {
    Pin pin;
    uint32_t gate = no_net;
    int value = -1;  // of a constant
  };
  struct End {
    Pin sink;
    uint32_t net;
  };
  std::vector<Gate> gates;
  std::vector<uint32_t> order;  // of the gates, each behind those it reads
  std::vector<Net> nets;
  std::vector<End> ends;
  absl::flat_hash_map<std::string, uint32_t> sources, ended;  // by name, a net and the place of an end. no_net: there are several

  Gate_view(hhds::Graph& graph, const Cell_functions& functions);
  // Each pin has one driver, and there is no loop of gates.
  [[nodiscard]] bool plain() const { return plain_ && order.size() == gates.size(); }
  // The place of the end with this name.
  [[nodiscard]] uint32_t end_of(const std::string& name) const { return at(ended, name); }
  [[nodiscard]] uint32_t source_of(const std::string& name) const { return at(sources, name); }
  // Empty: unknown. The mapper names its gates anew each time, so no source has a name that builds on one of theirs.
  [[nodiscard]] std::string name_of_source(const Pin& pin) { return name(pin, false); }
  [[nodiscard]] std::string name_of_end(const Pin& sink) { return name(sink, true); }
  // The gate that drives this pin.
  [[nodiscard]] uint32_t gate_of(const Pin& pin) const {
    const auto net = known_.find(pin.get_class_index());
    return net == known_.end() ? no_net : nets[net->second].gate;
  }

private:
  using Names = absl::flat_hash_map<hhds::Class_index, std::string>;
  static uint32_t at(const absl::flat_hash_map<std::string, uint32_t>& places, const std::string& name) {
    const auto place = places.find(name);
    return place == places.end() ? no_net : place->second;
  }
  bool add(const Node& node, const Cell_functions& functions);
  uint32_t net_of(const Pin& pin);
  const std::string& name(const Pin& pin, bool sink, unsigned depth = 0);
  std::string_view port_of(const Node& node, const Pin& pin, bool sink);
  void sort();

  bool plain_ = true;
  absl::flat_hash_map<hhds::Class_index, uint32_t> known_;
  std::array<uint32_t, 2> constants_{no_net, no_net};
  std::array<Names, 2> names_;                                                                      // of drivers, of sinks
  std::array<absl::flat_hash_map<hhds::Gid, absl::flat_hash_map<hhds::Port_id, std::string>>, 2> ports_;  // of the instances
};

}  // namespace livehd::bsyn
