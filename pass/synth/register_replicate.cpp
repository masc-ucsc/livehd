// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "register_replicate.hpp"

#include <algorithm>
#include <bit>
#include <format>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "diag.hpp"
#include "hhds/attrs/name.hpp"
#include "hhds/attrs/srcid.hpp"
#include "node_util.hpp"

namespace livehd::synth {
namespace gu = livehd::graph_util;

namespace {

// A node whose value is ready at a register boundary: a graph input, a state element, an instance.
bool is_boundary(const hhds::Node_class& node) { return gu::is_type_register(node) || gu::is_type_sub(node) || gu::type_op_of(node) == Ntype_op::IO; }

uint32_t log2_ceil(uint64_t v) { return v <= 1 ? 0 : static_cast<uint32_t>(std::bit_width(v - 1)); }

// Logic levels of a word-level cell (a structural estimate, no library).
uint32_t levels_of(const hhds::Node_class& node) {
  const auto op = gu::type_op_of(node);
  const auto width = [&] {
    int32_t bits = 1;
    for (auto sink : node.inp_sorted_pins()) {
      for (auto drv : sink.get_driver_pins()) {
        bits = std::max(bits, gu::bits_of(drv));
      }
    }
    return static_cast<uint64_t>(bits);
  };
  switch (op) {
    case Ntype_op::Get_mask:
    case Ntype_op::Sext    :
    case Ntype_op::Concat  :
    case Ntype_op::Not     :
    case Ntype_op::AttrSet : return 0;
    case Ntype_op::And     :
    case Ntype_op::Or      :
    case Ntype_op::Xor     : {
      size_t inputs = 0;
      for (auto sink : node.inp_sorted_pins()) {
        inputs += sink.get_driver_pins().size();
      }
      return std::max<uint32_t>(1, log2_ceil(inputs));
    }
    case Ntype_op::Ror :
    case Ntype_op::EQ  : return 1 + log2_ceil(width());
    case Ntype_op::Sum :
    case Ntype_op::LT  :
    case Ntype_op::GT  :
    case Ntype_op::SHL :
    case Ntype_op::SRA : return 2 + log2_ceil(width());
    case Ntype_op::Mult:
    case Ntype_op::Div :
    case Ntype_op::Rem : return 4 + 2 * log2_ceil(width());
    case Ntype_op::Mux : {
      size_t inputs = 0;
      for (auto sink : node.inp_sorted_pins()) {
        inputs += sink.get_driver_pins().size();
      }
      return 1 + log2_ceil(inputs > 1 ? inputs - 1 : 1);
    }
    default: return 1;
  }
}

// Arrival (levels from a boundary to a cell's output) and tail (levels from a cell's input to a boundary) of every
// combinational cell, in one forward and one backward topological sweep. A combinational loop leaves its cells at 0.
struct Depths {
  absl::flat_hash_map<hhds::Node_class, uint32_t> arrival, tail;
  uint32_t deepest = 0;

  explicit Depths(hhds::Graph* graph) {
    std::vector<hhds::Node_class> comb;
    absl::flat_hash_map<hhds::Node_class, uint32_t> pending, weight;
    for (auto node : graph->body().nodes()) {
      if (is_boundary(node)) {
        continue;
      }
      comb.push_back(node);
      weight[node] = levels_of(node);
      uint32_t n = 0;
      for (auto sink : node.inp_sorted_pins()) {
        for (auto drv : sink.get_driver_pins()) {
          if (!drv.is_const() && !gu::is_graph_input_pin(drv) && !is_boundary(drv.get_master_node())) {
            ++n;
          }
        }
      }
      pending[node] = n;
    }
    std::vector<hhds::Node_class> ready, order;
    for (const auto& node : comb) {
      if (pending[node] == 0) {
        ready.push_back(node);
      }
    }
    while (!ready.empty()) {
      const auto node = ready.back();
      ready.pop_back();
      order.push_back(node);
      uint32_t in = 0;
      for (auto sink : node.inp_sorted_pins()) {
        for (auto drv : sink.get_driver_pins()) {
          if (const auto it = arrival.find(drv.get_master_node()); !drv.is_const() && it != arrival.end()) {
            in = std::max(in, it->second);
          }
        }
      }
      const auto at = arrival[node] = in + weight[node];
      deepest = std::max(deepest, at);
      for (auto drv : node.out_sorted_pins()) {
        for (auto edge : drv.out_edges()) {
          const auto reader = edge.sink.get_master_node();
          if (const auto it = pending.find(reader); it != pending.end() && it->second > 0 && --it->second == 0) {
            ready.push_back(reader);
          }
        }
      }
    }
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
      uint32_t out = 0;
      for (auto drv : it->out_sorted_pins()) {
        for (auto edge : drv.out_edges()) {
          if (const auto t = tail.find(edge.sink.get_master_node()); t != tail.end()) {
            out = std::max(out, t->second);
          }
        }
      }
      tail[*it] = out + weight[*it];
    }
  }
  [[nodiscard]] uint32_t arrival_of(const hhds::Pin_class& driver) const {
    const auto it = arrival.find(driver.get_master_node());
    return driver.is_const() || it == arrival.end() ? 0 : it->second;
  }
  [[nodiscard]] uint32_t tail_of(const hhds::Node_class& reader) const {
    const auto it = tail.find(reader);
    return it == tail.end() ? 0 : it->second;
  }
};

// A reader of Q: one edge, with the readers it stands for (a slice or a concatenation passes them on).
struct Reader {
  hhds::Pin_class sink;
  int32_t color = 0;
  uint32_t loads = 1;
  uint32_t urgency = 0;  // levels after it
};

// The bit-level loads behind one reader of `driver`: a 1-bit select of a 32-bit mux is 32 gate inputs, a 32-bit operand
// of a 32-bit adder about one per bit; a slice or a concatenation passes its readers on.
uint32_t loads_through(const hhds::Pin_class& driver, const hhds::Pin_class& sink, int depth) {
  const auto node = sink.get_master_node();
  const auto op = gu::type_op_of(node);
  const auto out = node.get_driver_pin(0);
  if (depth <= 0 || out.is_invalid() || (op != Ntype_op::Get_mask && op != Ntype_op::Sext && op != Ntype_op::Concat)) {
    const int64_t in_bits = std::max<int64_t>(1, gu::bits_of(driver));
    const int64_t out_bits = out.is_invalid() || gu::is_type_register(node) ? in_bits : std::max<int64_t>(1, gu::bits_of(out));
    return static_cast<uint32_t>(std::clamp<int64_t>((out_bits + in_bits - 1) / in_bits, 1, 1 << 16));
  }
  uint32_t n = 0;
  for (auto edge : out.out_edges()) {
    n += loads_through(out, edge.sink, depth - 1);
    if (n > (1U << 16)) {
      break;
    }
  }
  return std::max<uint32_t>(1, n);
}

}  // namespace

Register_replicate_stats replicate_registers(hhds::Graph* graph, const Register_replicate_options& options) {
  Register_replicate_stats stats;
  if (graph == nullptr || options.copies == 0 || options.max_fanout < 2) {
    return stats;
  }
  struct Candidate {
    hhds::Node_class flop;
    std::vector<Reader> readers;
    uint32_t loads = 0;
  };
  std::vector<Candidate> candidates;
  for (auto node : graph->body().nodes()) {
    if (gu::type_op_of(node) != Ntype_op::Flop) {
      continue;
    }
    const auto q = node.get_driver_pin(0);
    if (q.is_invalid() || gu::bits_of(q) <= 0) {
      continue;
    }
    Candidate c{node, {}, 0};
    for (auto edge : q.out_edges()) {
      if (gu::is_graph_output_pin(edge.sink)) {
        ++c.loads;  // stays on the register
        continue;
      }
      Reader r{edge.sink, gu::node_color_of(edge.sink.get_master_node()), loads_through(q, edge.sink, 8), 0};
      c.loads += r.loads;
      c.readers.push_back(r);
    }
    if (c.loads > options.max_fanout && c.readers.size() >= 2) {
      candidates.push_back(std::move(c));
    }
  }
  stats.candidates = candidates.size();
  if (candidates.empty()) {
    return stats;
  }
  const Depths depths(graph);
  for (auto& c : candidates) {
    const auto& flop = c.flop;
    // Q critical, D not: the logic after Q is deeper than the logic before any input of the register.
    uint32_t before = 0;
    for (auto sink : flop.inp_sorted_pins()) {
      for (auto drv : sink.get_driver_pins()) {
        before = std::max(before, depths.arrival_of(drv));
      }
    }
    uint32_t after = 0;
    for (auto& r : c.readers) {
      const auto reader = r.sink.get_master_node();
      r.urgency = is_boundary(reader) ? 0 : depths.tail_of(reader);
      after = std::max(after, r.urgency);
    }
    const bool critical = after >= before + 2 && 2 * after >= depths.deepest;
    if (diag::enabled("synth.fanout", "fanout-replicate")) {
      diag::info("synth.fanout", "fanout-replicate", "progress")
          .msg("register '{}' in color {}: {} loads in {} reader(s), {} level(s) before D, {} after Q, deepest {}: {}", gu::pin_name_of(flop.get_driver_pin(0)),
               gu::node_color_of(flop), c.loads, c.readers.size(), before, after, depths.deepest, critical ? "replicate" : "not Q-critical")
          .emit();
    }
    if (!critical) {
      ++stats.not_critical;
      continue;
    }
    const auto q = flop.get_driver_pin(0);
    const auto own = gu::node_color_of(flop);
    const auto pin_name = std::string{gu::pin_name_of(q)};
    const auto node_name = std::string{flop.attr(hhds::attrs::name).get_or("")};
    uint32_t made = 0;
    const auto replica = [&](int32_t color, const std::vector<Reader*>& moved) {
      auto copy = gu::create_typed_node(*graph, Ntype_op::Flop);
      // Connecting the copy mutates the body: iterate a snapshot.
      for (const auto& sink : flop.inp_pins_snapshot()) {
        const auto to = gu::setup_sink_pid(copy, sink.get_port_id());
        for (auto drv : sink.get_driver_pins()) {
          drv.connect_sink(to);
        }
      }
      auto out = copy.create_driver_pin(0);
      gu::set_bits(out, gu::bits_of(q));
      if (gu::is_unsign(q)) {
        gu::set_unsign(out);
      } else {
        gu::set_sign(out);
      }
      ++made;
      if (!pin_name.empty()) {
        gu::set_pin_name(out, std::format("{}__rep{}", pin_name, made));
      }
      if (!node_name.empty()) {
        copy.attr(hhds::attrs::name).set(std::format("{}__rep{}", node_name, made));
      }
      if (auto a = flop.attr(hhds::attrs::srcid); a.has()) {
        copy.attr(hhds::attrs::srcid).set(a.get());
      }
      gu::set_color(copy, color);
      for (auto* r : moved) {
        r->sink.del_sink(q);
        out.connect_sink(r->sink);
      }
      ++stats.copies;
      stats.bits += static_cast<uint64_t>(gu::bits_of(q));
      stats.crossing += color != own ? 1 : 0;
    };
    // Readers in other colors, the color with the most loads first: one replica each, moved into that color.
    absl::flat_hash_map<int32_t, std::vector<Reader*>> by_color;
    absl::flat_hash_map<int32_t, uint32_t> color_loads;
    for (auto& r : c.readers) {
      by_color[r.color].push_back(&r);
      color_loads[r.color] += r.loads;
    }
    std::vector<int32_t> others;
    for (const auto& [color, readers] : by_color) {
      if (color != own) {
        others.push_back(color);
      }
    }
    std::sort(others.begin(), others.end(), [&](int32_t a, int32_t b) { return color_loads[a] != color_loads[b] ? color_loads[a] > color_loads[b] : a < b; });
    uint32_t left = options.copies;
    uint32_t remaining = c.loads;
    for (const auto color : others) {
      // A lone reader elsewhere stays on the register when the register alone is within the cap without it.
      if (left == 0 || (color_loads[color] < 2 && remaining <= options.max_fanout)) {
        continue;
      }
      replica(color, by_color[color]);
      remaining -= color_loads[color];
      by_color.erase(color);
      --left;
    }
    // Copies still allowed: split what the register still drives in its own color, most urgent readers first.
    if (left > 0 && remaining > options.max_fanout) {
      std::vector<Reader*> mine;
      uint32_t mine_loads = 0;
      for (const auto& [color, readers] : by_color) {
        for (auto* r : readers) {
          if (color == own) {
            mine.push_back(r);
            mine_loads += r->loads;
          }
        }
      }
      const uint32_t parts = std::min<uint32_t>(left + 1, (remaining + options.max_fanout - 1) / options.max_fanout);
      if (parts >= 2 && mine.size() >= 2) {
        std::stable_sort(mine.begin(), mine.end(), [](const Reader* a, const Reader* b) { return a->urgency > b->urgency; });
        // The register keeps the first (most urgent) share; each replica takes the next.
        const uint32_t share = (mine_loads + parts - 1) / parts;
        size_t at = 0;
        uint32_t kept = 0;
        while (at < mine.size() && kept + mine[at]->loads <= share) {
          kept += mine[at++]->loads;
        }
        at = std::max<size_t>(at, 1);
        for (uint32_t p = 1; p < parts && at < mine.size(); ++p) {
          std::vector<Reader*> moved;
          uint32_t got = 0;
          while (at < mine.size() && (moved.empty() || got + mine[at]->loads <= share)) {
            got += mine[at]->loads;
            moved.push_back(mine[at++]);
          }
          if (p + 1 == parts) {
            while (at < mine.size()) {
              moved.push_back(mine[at++]);
            }
          }
          replica(own, moved);
        }
      }
    }
    if (made > 0) {
      ++stats.registers;
    }
  }
  return stats;
}

}  // namespace livehd::synth
