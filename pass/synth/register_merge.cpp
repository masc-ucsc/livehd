// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "register_merge.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/inlined_vector.h"
#include "node_util.hpp"

namespace livehd::synth {

namespace {

namespace gu = livehd::graph_util;

// All IDs are local to one definition. For constants keep the original value-spelling
// equivalence, including distinct constant types that print the same way.
struct Constant_drivers {
  absl::flat_hash_map<hhds::Class_index, hhds::Class_index> by_pin;
  absl::flat_hash_map<std::string, hhds::Class_index>       by_value;

  hhds::Class_index id(const hhds::Pin_class& driver) {
    const auto pin = driver.get_class_index();
    if (!driver.is_const()) {
      return pin;
    }
    auto [it, fresh] = by_pin.try_emplace(pin);
    if (fresh) {
      it->second = by_value.try_emplace(gu::const_of(driver).to_pyrope(), pin).first->second;
    }
    return it->second;
  }
};

struct Register_key {
  int32_t                                                             width;
  bool                                                                unsign;
  absl::InlinedVector<std::pair<hhds::Port_id, hhds::Class_index>, 4> inputs;
  bool                                                                operator==(const Register_key&) const = default;
  template <class H>
  friend H AbslHashValue(H h, const Register_key& key) {
    return H::combine(std::move(h), key.width, key.unsign, key.inputs);
  }
};

std::optional<Register_key> register_key(const hhds::Node_class& node, Constant_drivers& constants) {
  const auto q = node.get_driver_pin(0);
  const auto width = gu::bits_of(q);
  if (width == 0) {
    return std::nullopt;
  }
  Register_key key{width, gu::is_unsign(q), {}};
  for (auto sink : node.inp_sorted_pins()) {
    const auto drivers = sink.get_driver_pins();
    if (drivers.size() != 1) {
      return std::nullopt;
    }
    key.inputs.emplace_back(sink.get_port_id(), constants.id(drivers.front()));
  }
  return key;
}

}  // namespace

std::optional<Register_merge_stats> merge_equal_registers(std::span<const std::shared_ptr<hhds::Graph>> definitions,
                                                          Preparation_budget*                           budget) {
  Register_merge_stats stats;
  constexpr uint64_t   kMaxRounds = 16;
  // New twins appear only where a register just merged (its readers moved), so a definition is rescanned only after it merged.
  std::vector<bool> dirty(definitions.size(), true);
  for (bool again = true; again && stats.rounds < kMaxRounds;) {
    again = false;
    ++stats.rounds;
    for (size_t index = 0; index < definitions.size(); ++index) {
      const auto& graph = definitions[index];
      if (!graph || !dirty[index]) {
        continue;
      }
      dirty[index] = false;
      Constant_drivers                                           constants;
      absl::flat_hash_map<Register_key, hhds::Node_class>        survivors;
      std::vector<std::pair<hhds::Node_class, hhds::Node_class>> merges;  // duplicate, survivor
      for (auto node : graph->body().nodes()) {
        if (!admit_preparation(budget, "register-merge-scan")) {
          return std::nullopt;
        }
        if (gu::type_op_of(node) != Ntype_op::Flop) {
          continue;
        }
        auto key = register_key(node, constants);
        if (!key) {
          continue;
        }
        const auto [it, added] = survivors.try_emplace(std::move(*key), node);
        if (!added) {
          merges.emplace_back(node, it->second);
        }
      }
      for (const auto& [duplicate, survivor] : merges) {
        if (!admit_preparation(budget, "register-merge")) {
          return std::nullopt;
        }
        const auto dup_q = duplicate.get_driver_pin(0);
        const auto sur_q = survivor.get_driver_pin(0);
        std::vector<hhds::Pin_class> readers;
        for (auto edge : dup_q.out_edges()) {
          readers.push_back(edge.sink);
        }
        for (const auto& sink : readers) {
          sink.del_sink(dup_q);
          sur_q.connect_sink(sink);
        }
        ++stats.registers;
        stats.bits += static_cast<uint64_t>(gu::bits_of(dup_q));
        gu::drop_drivers(duplicate);
        duplicate.del_node();
        dirty[index] = true;
        again        = true;
      }
    }
  }
  return stats;
}

}  // namespace livehd::synth
