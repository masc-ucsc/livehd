// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "specialize.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "bit_facts.hpp"
#include "bitwidth.hpp"
#include "fold_body.hpp"
#include "fold_engine.hpp"
#include "hash_util.hpp"
#include "inline_sub.hpp"
#include "node_util.hpp"
#include "sweep.hpp"

namespace livehd::specialize {
namespace gu = livehd::graph_util;

namespace {
bool nonnegative_index(const std::optional<hhds::Subnode_loop>& loop, const hhds::GraphIO& io) {
  if (!loop || !loop->index_input || loop->count == 0 || loop->first < 0) {
    return false;
  }
  for (const auto& port : io.get_input_pin_decls()) {
    if (port.port_id == *loop->index_input) {
      const unsigned bits = std::max<uint32_t>(1, port.bits);
      const int64_t maximum = bits >= (port.unsign ? 63u : 64u) ? INT64_MAX : (int64_t{1} << (bits - (port.unsign ? 0 : 1))) - 1;
      if (loop->first > maximum) {
        return false;
      }
      if (loop->step == 0) {
        return true;
      }
      return loop->step > 0 ? loop->count - 1 <= static_cast<uint64_t>(maximum - loop->first) / static_cast<uint64_t>(loop->step)
                            : loop->count - 1 <= static_cast<uint64_t>(loop->first) / (uint64_t{0} - static_cast<uint64_t>(loop->step));
    }
  }
  return false;
}
std::vector<hhds::Node_class> zero_index_shifts(hhds::Graph& graph, hhds::Port_id index) {
  hhds::Pin_class ordinal;
  for (const auto& port : graph.get_io()->get_input_pin_decls()) {
    if (port.port_id == index) {
      ordinal = graph.get_input_pin(port.name);
    }
  }
  std::vector<hhds::Node_class> result;
  if (ordinal.is_invalid()) {
    return result;
  }
  for (auto node : graph.body().nodes()) {
    const auto op = gu::type_op_of(node);
    if ((op == Ntype_op::SRA || op == Ntype_op::SHL) && gu::get_driver_of_sink_name(node, "a").is_known_false()
        && gu::get_driver_of_sink_name(node, "b") == ordinal) {
      result.push_back(node);
    }
  }
  return result;
}

// A body whose `__valid` activation is tied to a nonzero constant
// starts a token every cycle, so the valid chain tolg built for it (token_delay:
// plain 1-bit flops delaying `__valid`, reset to "no token") reads 1 from the
// first cycle, as in a callee with no activation port at all (an unconditional
// call means the same whether or not the callee is also called conditionally
// elsewhere). Each such chain flop is replaced by its input before the
// constant goes in, so the stage enables and the chain itself fold away. Only a
// direct delay: a chain flop with a clear mux, an enable or a wider q stays.
void fold_activation_chain(hhds::Graph& graph, std::string_view port_name, const Dlop& value) {
  if (port_name != "__valid" || value.has_unknowns() || !value.is_known_true()) {
    return;
  }
  const auto input = graph.get_input_pin(port_name);
  if (input.is_invalid()) {
    return;
  }
  // Worklist: a removed flop hands its readers to `input`, so a flop that read it
  // becomes the next candidate. Each flop has one `din`, so it is queued once.
  std::vector<hhds::Node_class> work;
  const auto queue_din_flop = [&](const auto& edge) {
    auto flop = edge.sink.get_master_node();
    if (gu::type_op_of(flop) == Ntype_op::Flop && Ntype::get_sink_name(Ntype_op::Flop, static_cast<int>(edge.sink.get_port_id())) == "din") {
      work.push_back(flop);
    }
  };
  for (const auto& edge : gu::Edge_vec(input.out_edges().begin(), input.out_edges().end())) {
    queue_din_flop(edge);
  }
  while (!work.empty()) {
    auto flop = work.back();
    work.pop_back();
    if (!gu::get_driver_of_sink_name(flop, "enable").is_invalid() || !gu::get_driver_of_sink_name(flop, "pipe_min").is_invalid()) {
      continue;
    }
    const auto q = flop.get_driver_pin(0);
    if (q.is_invalid() || gu::bits_of(q) != 1) {
      continue;
    }
    for (const auto& reader : gu::Edge_vec(q.out_edges().begin(), q.out_edges().end())) {
      reader.sink.del_sink(q);
      reader.sink.connect_driver(input);
      if (reader.sink.get_master_node() != flop) {  // a self-loop reader dies with the flop
        queue_din_flop(reader);
      }
    }
    flop.del_node();
  }
}
}  // namespace

namespace {
// One constant-folding round over a body: the e-graph engine (livehd::fold_body), then width inference follows.
void fold(const std::shared_ptr<hhds::Graph>& graph, Fold_cost cost, std::string_view site) {
  Fold_options options;
  options.cost = cost;
  options.site = site;
  fold_body(graph, options);
}
}  // namespace

void refold_private_body(const std::shared_ptr<hhds::Graph>& graph, Refold_cost refold_cost, std::string_view site) {
  const Fold_cost cost = refold_cost == Refold_cost::sim ? Fold_cost::sim : refold_cost == Refold_cost::synth ? Fold_cost::synth : fold_default_cost();
  fold(graph, cost, site);
  Bitwidth{16}.do_trans(graph);
  // cprop deliberately works on unlimited-precision integers, so 1 | x is
  // generally not an annihilator. Here widths have just been inferred. When
  // every operand is an unsigned single bit, OR with one is exactly one,
  // including a configured ready network whose other operand feeds itself.
  // Remove that structural feedback before the graph's cycle check.
  std::vector<hhds::Node_class> nodes;
  for (auto node : graph->body().nodes()) {
    nodes.push_back(node);
  }
  bool folded = false;
  for (auto node : nodes) {
    if (node.is_invalid() || gu::type_op_of(node) != Ntype_op::Or) {
      continue;
    }
    bool bounded = true, one = false;
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        if (driver.is_const()) {
          const auto& value = gu::const_of(driver);
          if (!value.has_unknowns() && value.is_just_i64() && value.to_just_i64() >= 0 && value.to_just_i64() <= 1) {
            one |= value.to_just_i64() == 1;
          } else {
            bounded = false;
          }
        } else {
          bounded &= gu::bits_of(driver) == 1 && gu::is_unsign(driver);
        }
      }
    }
    if (!bounded || !one) {
      continue;
    }
    const auto output = node.get_driver_pin(0);
    const auto readers = gu::Edge_vec(output.out_edges().begin(), output.out_edges().end());
    const auto value = gu::create_const(*graph, *Dlop::create_integer(1));
    for (const auto& edge : readers) {
      edge.sink.del_sink(output);
      value.connect_sink(edge.sink);
    }
    node.del_node();
    folded = true;
  }
  if (folded) {
    fold(graph, cost, site);
    Bitwidth{16}.do_trans(graph);
  }
}

namespace {
// refold_private_body, then (Options::sweep_state) the per-definition constant-state sweep to a fixpoint: each
// round that proves a flop bit constant is folded again so the constant reaches the logic behind the register.
void refold_with_options(const Options& options, const std::shared_ptr<hhds::Graph>& graph) {
  refold_private_body(graph);
  if (!options.sweep_state) {
    return;
  }
  for (int round = 0; round < 16; ++round) {
    const auto stats = livehd::sweep::sweep_state(*graph, {.observe_markers = true});
    if (!stats.changed()) {
      return;
    }
    refold_private_body(graph);
  }
}
}  // namespace

// A node this pass created (a folded clone's new cells, the fit_to_port masks
// around a published output constant) has no color. In a colored graph it
// would land in color 0 -- a stray region of its own -- so it takes the color
// of a colored neighbor (drivers first, then readers), to a fixpoint. ONLY
// those nodes: a node pass.color left uncolored on purpose (a clock-gate
// barrier the mapper keeps native) stays uncolored. Graph IO and constants are
// never colored.
//
// The colors are those of the sweep "visit every open node in body order;
// take the color of the first colored non-constant driver, else of the first
// colored reader; repeat until a sweep colors nothing", computed in O(V + E)
// rather than one sweep per link of a chain colored from its far end. Node n
// is colored in sweep
//   k(n) = min over the neighbors m that may color it of
//          0          m colored on entry
//          k(m)       m precedes n in body order (the same sweep reaches it)
//          k(m) + 1   otherwise                   (the next sweep)
// -- a 0-1 shortest path (deque BFS) -- and visiting the open nodes in
// (k, body order) shows each one exactly the colored neighbors the sweep
// would have shown it.
void inherit_colors(hhds::Graph& g, const absl::flat_hash_set<uint64_t>* existed) {
  std::vector<hhds::Node_class> open;
  absl::flat_hash_map<hhds::Class_index, uint32_t> order;  // open node -> its body-order position
  bool colored = false;
  for (auto n : g.body().nodes()) {
    if (gu::has_color(n)) {
      colored = true;
    } else if (existed == nullptr || !existed->contains(static_cast<uint64_t>(n.get_debug_nid()))) {
      order.emplace(n.get_class_index(), static_cast<uint32_t>(open.size()));
      open.push_back(n);
    }
  }
  if (!colored || open.empty()) {
    return;
  }
  constexpr uint32_t kNever = UINT32_MAX;
  const auto open_index = [&](const hhds::Node_class& n) -> uint32_t {
    const auto it = order.find(n.get_class_index());
    return it == order.end() ? kNever : it->second;
  };
  // The first colored neighbor, in the sweep's preference: drivers (through a
  // non-constant pin) in pin order, then readers.
  const auto colored_neighbor = [](const hhds::Node_class& n) -> std::optional<hhds::Node_class> {
    for (const auto& sink : n.inp_sorted_pins()) {
      for (const auto& drv : sink.get_driver_pins()) {
        if (!drv.is_const() && gu::has_color(drv.get_master_node())) {
          return drv.get_master_node();
        }
      }
    }
    for (const auto& e : n.out_edges()) {
      if (gu::has_color(e.sink.get_master_node())) {
        return e.sink.get_master_node();
      }
    }
    return std::nullopt;
  };
  std::vector<uint32_t> sweep(open.size(), kNever);
  std::deque<uint32_t> work;
  for (uint32_t i = 0; i < open.size(); ++i) {
    if (colored_neighbor(open[i])) {
      sweep[i] = 0;
      work.push_back(i);
    }
  }
  // Once m is colored it may color its readers (m drives them) and its
  // drivers (m reads them).
  const auto relax = [&](uint32_t m, const hhds::Node_class& n) {
    const auto j = open_index(n);
    if (j == kNever) {
      return;
    }
    const uint32_t at = m < j ? sweep[m] : sweep[m] + 1;
    if (at < sweep[j]) {
      sweep[j] = at;
      if (at == sweep[m]) {
        work.push_front(j);
      } else {
        work.push_back(j);
      }
    }
  };
  while (!work.empty()) {
    const auto m = work.front();
    work.pop_front();
    for (const auto& e : open[m].out_edges()) {
      if (!e.driver.is_const()) {
        relax(m, e.sink.get_master_node());
      }
    }
    for (const auto& sink : open[m].inp_sorted_pins()) {
      for (const auto& drv : sink.get_driver_pins()) {
        relax(m, drv.get_master_node());
      }
    }
  }
  // Visit in (sweep, body order): one bucket per sweep, each filled in order.
  std::vector<std::vector<uint32_t>> buckets;
  for (uint32_t i = 0; i < open.size(); ++i) {
    if (sweep[i] == kNever) {
      continue;
    }
    if (buckets.size() <= sweep[i]) {
      buckets.resize(sweep[i] + 1);
    }
    buckets[sweep[i]].push_back(i);
  }
  for (const auto& bucket : buckets) {
    for (const auto i : bucket) {
      if (const auto from = colored_neighbor(open[i])) {
        gu::set_color(open[i], gu::color_of(*from));
      }
    }
  }
}

namespace {
// A partial rebuild can retain a version with this content-keyed name while re-lowering its caller.
// Refresh that slot in place: creating another IO of the same name leaves name lookup and Sub gid lookup
// referring to different bodies. Preserve the graph handle as well, since callers retain their root handles.
std::shared_ptr<hhds::Graph> copy_specialized_body(std::vector<std::shared_ptr<hhds::Graph>>& graphs, const std::shared_ptr<hhds::Graph>& body,
                                                   const std::shared_ptr<hhds::GraphIO>& source_io, std::string_view name) {
  auto* library = source_io->get_library();
  auto io = library->find_io(name);
  auto graph = io ? io->get_graph() : std::shared_ptr<hhds::Graph>{};
  if (!io) {
    io = library->create_io(name);
  }
  std::vector<std::string> inputs, outputs;
  for (const auto& port : io->get_input_pin_decls()) {
    inputs.emplace_back(port.name);
  }
  for (const auto& port : io->get_output_pin_decls()) {
    outputs.emplace_back(port.name);
  }
  if (graph) {
    graph->clear();
  }
  for (const auto& port : inputs) {
    io->delete_input(port);
  }
  for (const auto& port : outputs) {
    io->delete_output(port);
  }
  for (const auto& port : source_io->get_input_pin_decls()) {
    io->add_input(port.name, port.port_id, port.loop_break);
    io->set_bits(port.name, port.bits);
    io->set_unsign(port.name, port.unsign);
  }
  for (const auto& port : source_io->get_output_pin_decls()) {
    io->add_output(port.name, port.port_id);
    io->set_bits(port.name, port.bits);
    io->set_unsign(port.name, port.unsign);
  }
  if (!graph) {
    graph = io->create_graph();
  }
  if (!library->replace_body_from(name, *body)) {
    throw std::runtime_error("pass.specialize: could not copy " + std::string{body->get_name()});
  }
  const auto origin = body->get_input_node().attr(livehd::attrs::specialization_origin);
  graph->get_input_node().attr(livehd::attrs::specialization_origin).set(origin.has() ? origin.get() : std::string(source_io->get_name()));
  if (std::ranges::none_of(graphs, [&](const auto& existing) { return existing.get() == graph.get(); })) {
    graphs.push_back(graph);
  }
  return graph;
}

// Do not introduce a combinational cycle. Stop at registers and decline
// opaque or large cones instead of computing a design-wide dependency map.
bool independent_output(const hhds::Pin_class& pin, const hhds::Pin_class& input, unsigned& budget) {
  if (budget == 0 || pin == input) {
    return false;
  }
  --budget;
  if (pin.is_const() || gu::is_graph_input_pin(pin)) {
    return true;
  }
  const auto node = pin.get_master_node();
  if (gu::type_op_of(node) == Ntype_op::Flop) {
    return true;
  }
  if (!gu::is_computed_comb_op(gu::type_op_of(node)) || gu::is_type_sub(node)) {
    return false;
  }
  for (const auto& sink : node.inp_sorted_pins()) {
    if (!independent_output(sink.get_driver_pin(), input, budget)) {
      return false;
    }
  }
  return true;
}

// Only duplicate a limit if it exposes a redundant range check in the callee:
// (mask & min(x, k)) > x. Leave unrelated feedback and its fanout alone.
bool checks_limit(const hhds::Pin_class& input, const hhds::Pin_class& x) {
  for (const auto& edge : input.out_edges()) {
    const auto mask = edge.sink.get_master_node();
    // mux_gate_word gives the same class two spellings. Accept either
    // extraction from the previous aegraph slot.
    if (gu::type_op_of(mask) == Ntype_op::Mux && edge.sink.get_port_id() == 2 && mask.inp_sorted_pins().size() == 3) {
      const auto off = mask.get_sink_pin(1).get_driver_pin();
      if (!off.is_const() || !gu::const_of(off).is_known_zero()) {
        continue;
      }
    } else if (gu::type_op_of(mask) != Ntype_op::And || mask.inp_sorted_pins().size() != 2) {
      continue;
    }
    for (const auto& use : mask.out_edges()) {
      const auto cmp = use.sink.get_master_node();
      if (gu::type_op_of(cmp) == Ntype_op::GT && use.sink.get_port_id() == 0 && cmp.inp_sorted_pins().size() == 2
          && cmp.get_sink_pin(1).get_driver_pin() == x) {
        return true;
      }
    }
  }
  return false;
}

// A caller can feed min(output, K) back into the same instance. Bind this
// expression on a private clone just like a constant. The original body
// remains usable independently, or by callers with a different limit.
struct Feedback_limit {
  std::string input;
  std::string output;
  unsigned bits;
  int64_t cap;
};

std::optional<Feedback_limit> feedback_limit(const hhds::Node_class& call, const hhds::Pin_class& driver, const hhds::GraphIO::DeclaredIoPin& port,
                                             const hhds::Graph& body) {
  if (!port.unsign || port.loop_break || port.bits == 0 || port.bits > 62) {
    return {};
  }
  const auto mux = driver.get_master_node();
  if (gu::type_op_of(mux) != Ntype_op::Mux || mux.inp_sorted_pins().size() != 3 || call.subnode_loop()) {
    return {};
  }
  const auto sel = mux.get_sink_pin(0).get_driver_pin();
  const auto k = mux.get_sink_pin(1).get_driver_pin();
  auto x = mux.get_sink_pin(2).get_driver_pin();
  if (sel.is_invalid() || k.is_invalid() || x.is_invalid() || !k.is_const() || sel.is_const() || x.is_const()) {
    return {};
  }
  const auto& v = gu::const_of(k);
  if (!v.is_integer() || v.has_unknowns() || !v.is_just_i64() || v.to_just_i64() <= 0
      || std::bit_width(static_cast<uint64_t>(v.to_just_i64())) > static_cast<int>(port.bits)) {
    return {};
  }
  if (gu::type_op_of(x.get_master_node()) == Ntype_op::Get_mask) {
    // Only values through k-1 reach this arm. A narrower slice must still hold every one.
    const auto range = gu::bit_range(x.get_master_node());
    if (!range || range->first != 0 || std::bit_width(static_cast<uint64_t>(v.to_just_i64() - 1)) > range->second) {
      return {};
    }
    x = gu::get_driver_of_sink_name(x.get_master_node(), "a");
  }
  const auto cmp = sel.get_master_node();
  if (x.is_invalid() || x.is_const() || x.get_master_node() != call || gu::type_op_of(cmp) != Ntype_op::LT) {
    return {};
  }
  const auto a = gu::inp_drivers_of(cmp, "as"), b = gu::inp_drivers_of(cmp, "bs");
  if (a.size() != 1 || b.size() != 1 || a.front() != x || b.front() != k) {
    return {};
  }
  for (const auto& out : body.get_io()->get_output_pin_decls()) {
    if (out.port_id != x.get_port_id() || out.loop_break || !out.unsign || !out.bits) {
      continue;
    }
    const auto output = body.get_output_pin(out.name);
    if (output.is_invalid()) {
      return {};
    }
    const auto value = output.get_driver_pin();
    const auto input = body.get_input_pin(port.name);
    unsigned budget = 64;
    if (value.is_invalid() || value.is_const() || !gu::is_unsign(value) || gu::bits_of(value) <= 0 || static_cast<unsigned>(gu::bits_of(value)) > out.bits
        || !checks_limit(input, value) || !independent_output(value, input, budget)) {
      return {};
    }
    return Feedback_limit{port.name, out.name, port.bits, v.to_just_i64()};
  }
  return {};
}

void localize_limit(hhds::Graph& body, const Feedback_limit& limit) {
  const auto input = body.get_input_pin(limit.input);
  const auto x = body.get_output_pin(limit.output).get_driver_pin();
  auto k = gu::create_const(body, *Dlop::create_integer(limit.cap));
  auto cmp = gu::create_typed_node(body, Ntype_op::LT);
  x.connect_sink(gu::setup_sink_pid(cmp, 0));
  k.connect_sink(gu::setup_sink_pid(cmp, 1));
  auto mux = gu::create_typed_node(body, Ntype_op::Mux);
  cmp.create_driver_pin(0).connect_sink(gu::setup_sink_pid(mux, 0));
  k.connect_sink(gu::setup_sink_pid(mux, 1));
  gu::fit_to_port(body, x, limit.bits, false).connect_sink(gu::setup_sink_pid(mux, 2));
  const auto value = mux.create_driver_pin(0);
  const auto readers = gu::Edge_vec(input.out_edges().begin(), input.out_edges().end());
  for (const auto& e : readers) {
    e.sink.del_sink(input);
    value.connect_sink(e.sink);
  }
}

// max_versions > 1: one content-named clone per distinct binding, at
// most `max_versions` per callee (a further binding leaves that instance on the
// shared definition).
int specialize_per_binding(std::vector<std::shared_ptr<hhds::Graph>>& graphs, const Options& options) {
  absl::flat_hash_map<std::string, absl::flat_hash_set<std::string>> versions;  // callee -> binding keys
  // closure of a callee holds no state (memoized per definition)
  std::map<const hhds::Graph*, bool> state_free_memo;
  std::function<bool(const hhds::Graph*)> state_free = [&](const hhds::Graph* g) {
    if (auto it = state_free_memo.find(g); it != state_free_memo.end()) {
      return it->second;
    }
    state_free_memo[g] = false;  // recursion guard
    bool ok = true;
    for (auto n : g->body().nodes()) {
      if (gu::is_type_register(n)) {
        ok = false;
        break;
      }
      if (gu::type_op_of(n) == Ntype_op::Sub) {
        const auto callee = n.get_subnode_graph();
        if (!callee || !state_free(callee.get())) {
          ok = false;
          break;
        }
      }
    }
    state_free_memo[g] = ok;
    return ok;
  };
  const auto disabled = "+" + livehd::fold_rules_disable() + "+";
  const bool expose_limits = !disabled.contains("+group:arith+") && !disabled.contains("+gt_masked_limit+");
  std::map<std::string, std::shared_ptr<hhds::Graph>> specializations;
  std::set<const hhds::Graph*> pending_refold;
  // The nodes each input graph held before this pass (only for inherit_colors).
  absl::flat_hash_map<const hhds::Graph*, absl::flat_hash_set<uint64_t>> existed;
  if (options.inherit_colors) {
    for (const auto& graph : graphs) {
      auto& set = existed[graph.get()];
      for (auto n : graph->body().nodes()) {
        set.insert(static_cast<uint64_t>(n.get_debug_nid()));
      }
    }
  }
  // A specialized clone: its copied nodes are the callee's (colors included).
  absl::flat_hash_map<const hhds::Graph*, const hhds::Graph*> cloned_from;
  if (options.refold_all) {
    for (const auto& graph : graphs) {
      pending_refold.insert(graph.get());
    }
  }
  bool changed = true;
  while (changed) {
    changed = false;
    const auto existing = graphs;
    for (const auto& graph : existing) {
      // Scan all call sites each round: a callee may have published a constant
      // since its parent was visited. Only bodies rewritten by this pass need
      // another expensive fold/inference sweep. The old global retry folded
      // every unaffected definition after any specialization in the library.
      if (pending_refold.erase(graph.get()) != 0) {
        refold_with_options(options, graph);
        if (options.modified) {
          options.modified->insert(graph.get());
        }
        // A fold can publish an output for a parent already visited this round.
        // Keep one following scan even if this body's call sites need no edits.
        changed = true;
      }
      std::vector<hhds::Node_class> nodes;
      for (auto node : graph->body().nodes()) {
        nodes.push_back(node);
      }
      for (auto node : nodes) {
        if (!gu::is_type_sub(node)) {
          continue;
        }
        auto body = node.get_subnode_graph();
        auto io = node.get_subnode_io();
        if (!body || !io) {
          continue;
        }
        if (options.state_free_only && !state_free(body.get())) {
          continue;
        }
        std::vector<std::pair<hhds::Port_id, hhds::Pin_class>> constants;
        std::optional<Feedback_limit> limit;
        std::string key(io->get_name());
        const auto loop = node.subnode_loop();
        const bool nonnegative = nonnegative_index(loop, *io);
        if (nonnegative) {
          key += ":nonnegative_index=" + std::to_string(*loop->index_input);
        }
        std::vector<std::pair<hhds::Port_id, hhds::Port_id>> carries;
        if (loop) {
          for (const auto& c : node.subnode_group().carries()) {
            carries.emplace_back(c.input_port(), c.output_port());
          }
        }
        for (const auto& port : io->get_input_pin_decls()) {
          if (loop && (loop->index_input == port.port_id || loop->activation_input == port.port_id || std::ranges::any_of(carries, [&](const auto& c) {
                         return c.first == port.port_id;
                       }))) {
            continue;
          }
          if (port.name == gu::check_commit_port) {
            continue;  // it reaches no output, and a clone for the constant false has only dead assertions
          }
          const auto input = body->get_input_pin(port.name);
          if (input.out_edges().begin() == input.out_edges().end()) {
            continue;
          }
          const auto sink = node.get_sink_pin(port.port_id);
          if (sink.is_invalid()) {
            continue;
          }
          for (const auto& driver : sink.get_driver_pins()) {
            // Bind one feedback expression at a time. Another pass over the
            // clone rechecks independence before binding any further input.
            if (expose_limits && !limit && !driver.is_const()) {
              limit = feedback_limit(node, driver, port, *body);
              if (limit) {
                key += std::format(":limit{}={}:{}:{}", port.port_id, limit->output.size(), limit->output, limit->cap);
              }
            }
            if (!driver.is_const() || gu::const_of(driver).has_unknowns()) {
              continue;
            }
            constants.emplace_back(port.port_id, driver);
            key += ":" + std::to_string(port.port_id) + "=" + std::string(gu::const_of(driver).to_pyrope());
          }
        }
        const bool fold_index = nonnegative && !zero_index_shifts(*body, *loop->index_input).empty();
        const bool bind = !constants.empty() || fold_index || limit.has_value();
        bool in_budget = true;
        if (bind) {
          // over the version budget: this instance keeps the shared definition
          auto& seen = versions[std::string{io->get_name()}];
          in_budget = seen.contains(key) || std::cmp_less(seen.size(), options.max_versions);
          if (in_budget) {
            seen.insert(key);
          }
        }
        if (bind && in_budget) {
          if (auto found = specializations.find(key); found != specializations.end()) {
            body = found->second;
          } else {
            // Named by CONTENT (callee + the constant binding), never by a
            // gid or a counter: stable across runs, so a region/kernel cache
            // keyed on module names keeps hitting.
            const auto name = std::format("{}__k{:016x}", io->get_name(), livehd::hash_util::fnv1a64(key));
            auto specialized = copy_specialized_body(graphs, body, io, name);
            if (limit) {
              localize_limit(*specialized, *limit);
            }
            for (const auto& [pid, value] : constants) {
              const auto constant = gu::create_const(*specialized, gu::const_of(value));
              for (const auto& port : io->get_input_pin_decls()) {
                if (port.port_id == pid) {
                  fold_activation_chain(*specialized, port.name, gu::const_of(value));
                  const auto input = specialized->get_input_pin(port.name);
                  const auto readers = gu::Edge_vec(input.out_edges().begin(), input.out_edges().end());
                  for (const auto& edge : readers) {
                    edge.sink.del_sink(input);
                    gu::fit_to_port(*specialized, constant, std::max<uint32_t>(1, port.bits), !port.unsign).connect_sink(edge.sink);
                  }
                }
              }
            }
            fold(specialized, fold_default_cost(), "specialize.constants");
            // Zero shifted by an ordinal stays zero over the descriptor's
            // proven nonnegative domain. Cprop deliberately ignores hints, so
            // expose this instance-specific fact here, without expanding it.
            if (nonnegative) {
              for (auto shift : zero_index_shifts(*specialized, *loop->index_input)) {
                const auto driver = shift.get_driver_pin(0);
                const auto readers = gu::Edge_vec(driver.out_edges().begin(), driver.out_edges().end());
                for (const auto& edge : readers) {
                  edge.sink.del_sink(driver);
                  gu::create_const(*specialized, *Dlop::create_integer(0)).connect_sink(edge.sink);
                }
                shift.del_node();
              }
              fold(specialized, fold_default_cost(), "specialize.constants");
            }
            Bitwidth{16}.do_trans(specialized);
            if (options.inherit_colors) {
              cloned_from[specialized.get()] = body.get();  // a body copy keeps the callee's nids
            }
            specializations.emplace(key, specialized);
            pending_refold.insert(specialized.get());
            body = std::move(specialized);
          }
          if (loop) {
            node.set_subnode(body->get_io(), *loop);
          } else {
            node.set_subnode(body->get_io());
          }
          changed = true;
          pending_refold.insert(graph.get());
        }
        // A statically returned value can bypass the instance. Zero trips and
        // early exit must not accidentally acquire the body's constant.
        for (const auto& port : body->get_io()->get_output_pin_decls()) {
          const auto output = body->get_output_pin(port.name);
          auto value = output.get_driver_pin();
          bool identity_carry = false;
          if (loop) {
            for (const auto& carry : carries) {
              if (carry.second == port.port_id) {
                for (const auto& input : io->get_input_pin_decls()) {
                  if (input.port_id == carry.first && value == body->get_input_pin(input.name)) {
                    const auto sink = node.get_sink_pin(carry.first);
                    for (const auto& seed : sink.get_driver_pins()) {
                      if (seed.get_master_node() != node && seed.is_const()) {
                        const int bits = std::max<uint32_t>(1, input.bits);
                        const auto fitted = input.unsign ? gu::const_of(seed).get_mask_op(0, bits) : gu::const_of(seed).sext_op(Dlop::create_integer(bits));
                        value = gu::create_const(*graph, *fitted);
                        identity_carry = true;
                        break;
                      }
                    }
                  }
                }
              }
            }
          }
          if (value.is_invalid() || !value.is_const() || gu::const_of(value).has_unknowns()) {
            continue;
          }
          if (loop && !identity_carry) {
            if (loop->count == 0 || loop->activation_input) {
              continue;
            }
          }
          const auto driver = node.get_driver_pin(port.port_id);
          if (driver.is_invalid()) {
            continue;
          }
          const auto readers = gu::Edge_vec(driver.out_edges().begin(), driver.out_edges().end());
          for (const auto& edge : readers) {
            if (edge.sink.get_master_node() != node) {
              edge.sink.del_sink(driver);
              auto replacement = gu::create_const(*graph, gu::const_of(value));
              replacement = gu::fit_to_port(*graph, replacement, std::max<uint32_t>(1, port.bits), !port.unsign);
              replacement = gu::fit_to_port(*graph, replacement, std::max(1, gu::bits_of(driver)), !gu::is_unsign(driver));
              replacement.connect_sink(edge.sink);
              changed = true;
              pending_refold.insert(graph.get());
            }
          }
        }
      }
    }
  }
  if (options.inherit_colors) {
    for (const auto& graph : graphs) {
      const absl::flat_hash_set<uint64_t>* before = nullptr;
      if (auto it = existed.find(graph.get()); it != existed.end()) {
        before = &it->second;
      } else if (auto src = cloned_from.find(graph.get()); src != cloned_from.end()) {
        if (auto e = existed.find(src->second); e != existed.end()) {
          before = &e->second;  // a table copy: the clone's nids are the callee's
        }
      }
      if (before != nullptr) {
        inherit_colors(*graph, before);
      }
    }
  }
  return static_cast<int>(specializations.size());
}
}  // namespace
namespace {

// A definition whose closure holds no state (no Flop/Latch/Fflop/Memory, no
// body-less blackbox).
bool is_state_free(const hhds::Graph& g, absl::flat_hash_map<const hhds::Graph*, bool>& memo) {
  if (auto it = memo.find(&g); it != memo.end()) {
    return it->second;
  }
  memo[&g] = false;  // recursion guard
  bool ok = true;
  for (auto n : g.body().nodes()) {
    if (gu::is_type_register(n)) {
      ok = false;
      break;
    }
    if (gu::type_op_of(n) == Ntype_op::Sub) {
      const auto callee = n.get_subnode_graph();
      if (!callee || !is_state_free(*callee, memo)) {
        ok = false;
        break;
      }
    }
  }
  memo[&g] = ok;
  return ok;
}

// One instance of a definition, in a parent that is part of the design.
struct Site {
  hhds::Graph* parent = nullptr;
  hhds::Node_class node;
};

// What crosses into one definition from ALL its instances, joined: the one
// specialization every instance can share (max_versions == 1).
struct Context {
  std::vector<std::pair<hhds::Port_id, Dlop>> constants;          // input tied to the same constant everywhere
  std::vector<std::tuple<hhds::Port_id, uint32_t, bool>> widths;  // input narrower than declared: (pid, bits, unsign)
  // Bits of an unsigned input that every instance drives with the same value, when the input is not one constant: a
  // lane of a packed bus that is always 0, a tied valid (bit_facts::known_bits of each instance's driver, joined).
  std::vector<std::pair<hhds::Port_id, synth::bit_facts::Known>> bits;
  bool zero_index_fold = false;
  std::string key;  // content of the context (names the copy)
  [[nodiscard]] bool empty() const { return constants.empty() && widths.empty() && bits.empty() && !zero_index_fold; }
};

// Bits of `fresh` that `applied` does not hold yet, merged into `applied`. `fresh` keeps only those.
uint64_t new_known_bits(synth::bit_facts::Known& fresh, synth::bit_facts::Known& applied) {
  if (applied.zero.empty()) {
    applied.zero.assign(fresh.zero.size(), false);
    applied.one.assign(fresh.one.size(), false);
  }
  uint64_t n = 0;
  for (size_t i = 0; i < fresh.zero.size() && i < applied.zero.size(); ++i) {
    fresh.zero[i] = fresh.zero[i] && !applied.zero[i] && !applied.one[i];
    fresh.one[i] = fresh.one[i] && !applied.zero[i] && !applied.one[i];
    if (fresh.zero[i] || fresh.one[i]) {
      applied.zero[i] = applied.zero[i] || fresh.zero[i];
      applied.one[i] = applied.one[i] || fresh.one[i];
      ++n;
    }
  }
  return n;
}

std::string known_text(const synth::bit_facts::Known& k) {  // LSB first: 0 / 1 known, '.' not; runs compressed by the hash
  std::string out(k.zero.size(), '.');
  for (size_t i = 0; i < k.zero.size(); ++i) {
    out[i] = k.zero[i] ? '0' : k.one[i] ? '1' : '.';
  }
  return out;
}

// Every reader of `pin` reads it with `known` spelled out: `(pin & keep) | ones`, or the constant when every bit is
// known. Returns false when nothing reads it.
bool read_known(hhds::Graph& g, const hhds::Pin_class& pin, const synth::bit_facts::Known& known, const hhds::Node_class& skip = {}) {
  const auto readers = gu::Edge_vec(pin.out_edges().begin(), pin.out_edges().end());
  if (readers.empty()) {
    return false;
  }
  const auto value = synth::bit_facts::known_pin(g, pin, known);  // its own cells read `pin`: not in `readers`
  bool changed = false;
  for (const auto& edge : readers) {
    if (!skip.is_invalid() && edge.sink.get_master_node() == skip) {
      continue;
    }
    edge.sink.del_sink(pin);
    value.connect_sink(edge.sink);
    changed = true;
  }
  return changed;
}

std::vector<hhds::Pin_class> site_drivers(const Site& s, hhds::Port_id pid) {
  std::vector<hhds::Pin_class> out;
  const auto sink = s.node.get_sink_pin(pid);
  if (sink.is_invalid()) {
    return out;
  }
  for (const auto& d : sink.get_driver_pins()) {
    if (d.get_master_node() != s.node) {  // a loop's carry self-edge is no context
      out.push_back(d);
    }
  }
  return out;
}

constexpr uint32_t kMaxKnownWidth = 1U << 20;  // wider ports keep their bits

// `with_bits`: also the per-bit facts (false when no parent of an instance changed since they were last joined: the
// walk behind each fact is the costly part of a round).
Context join_context(const hhds::Graph& body, const hhds::GraphIO& io, const std::vector<Site>& sites, bool with_bits) {
  Context ctx;
  // Inputs a rolled loop drives per ordinal (index, activation, carries) never
  // take one value for the whole body.
  absl::flat_hash_set<hhds::Port_id> per_ordinal;
  bool all_nonnegative = !sites.empty();
  std::optional<hhds::Port_id> index;
  for (const auto& s : sites) {
    const auto loop = s.node.subnode_loop();
    if (!loop) {
      all_nonnegative = false;
      continue;
    }
    if (loop->index_input) {
      per_ordinal.insert(*loop->index_input);
    }
    if (loop->activation_input) {
      per_ordinal.insert(*loop->activation_input);
    }
    for (const auto& c : s.node.subnode_group().carries()) {
      per_ordinal.insert(c.input_port());
    }
    all_nonnegative = all_nonnegative && nonnegative_index(loop, io) && (!index || *index == *loop->index_input);
    if (loop->index_input) {
      index = loop->index_input;
    }
  }
  for (const auto& port : io.get_input_pin_decls()) {
    if (per_ordinal.contains(port.port_id)) {
      continue;
    }
    const auto input = body.get_input_pin(port.name);
    if (input.is_invalid() || input.out_edges().begin() == input.out_edges().end()) {
      continue;  // unread: nothing to gain
    }
    // constant: every instance drives the SAME fully known constant
    std::optional<std::string> value;
    std::optional<Dlop> first;
    bool same_const = true;
    // width: every instance's driver fits, with one signedness
    uint32_t max_bits = 0;
    std::optional<bool> unsign;
    bool widths_ok = true;
    for (const auto& s : sites) {
      const auto drivers = site_drivers(s, port.port_id);
      if (drivers.size() != 1) {
        same_const = widths_ok = false;
        break;
      }
      const auto& d = drivers.front();
      if (d.is_const() && !gu::const_of(d).has_unknowns()) {
        const auto text = std::string{gu::const_of(d).to_pyrope()};
        if (!value) {
          value = text;
          first = gu::const_of(d);
        } else if (*value != text) {
          same_const = false;
        }
      } else {
        same_const = false;
      }
      const int b = gu::bits_of(d);
      const bool u = gu::is_unsign(d);
      if (b <= 0 || (unsign && *unsign != u)) {
        widths_ok = false;
      } else {
        unsign = u;
        max_bits = std::max<uint32_t>(max_bits, static_cast<uint32_t>(b));
      }
    }
    if (same_const && first) {
      ctx.constants.emplace_back(port.port_id, *first);
      ctx.key += std::format(":c{}={}", port.port_id, *value);
      continue;
    }
    // per bit: what every instance's driver is known to carry (an unsigned port, so a zero above a narrow driver and
    // a known one read the same inside)
    if (with_bits && port.unsign && port.bits > 0 && port.bits <= kMaxKnownWidth) {
      std::optional<synth::bit_facts::Known> joined;
      for (const auto& s : sites) {
        const auto drivers = site_drivers(s, port.port_id);
        if (drivers.size() != 1) {
          joined.reset();
          break;
        }
        const auto known = synth::bit_facts::known_bits(drivers.front(), static_cast<int>(port.bits));
        if (!joined) {
          joined = known;
        } else {
          for (size_t i = 0; i < joined->zero.size(); ++i) {
            joined->zero[i] = joined->zero[i] && known.zero[i];
            joined->one[i] = joined->one[i] && known.one[i];
          }
        }
        if (std::ranges::none_of(joined->zero, std::identity{}) && std::ranges::none_of(joined->one, std::identity{})) {
          joined.reset();
          break;
        }
      }
      if (joined) {
        ctx.key += std::format(":b{}={}", port.port_id, known_text(*joined));
        ctx.bits.emplace_back(port.port_id, std::move(*joined));
      }
    }
    // narrower than declared, same sign, or an unsigned value into a signed port
    if (widths_ok && unsign && port.bits > 0 && max_bits < port.bits && (*unsign || !port.unsign)) {
      ctx.widths.emplace_back(port.port_id, max_bits, *unsign);
      ctx.key += std::format(":w{}={}{}", port.port_id, max_bits, *unsign ? 'u' : 's');
    }
  }
  if (all_nonnegative && index && !zero_index_shifts(const_cast<hhds::Graph&>(body), *index).empty()) {
    ctx.zero_index_fold = true;
    ctx.key += std::format(":nonnegative_index={}", *index);
  }
  return ctx;
}

// Apply `ctx` to `g` (a copy this pass owns): fit the narrower inputs, tie
// the constant inputs. The INTERFACE never changes (every consumer marshals a
// port at its declared width): a narrower input is a Get_mask/Sext right after
// the input pin, so cprop and bitwidth see the range the instances provide.
void apply_context(hhds::Graph& g, const Context& ctx) {
  auto io = g.get_io();
  for (const auto& [pid, bits, unsign] : ctx.widths) {
    for (const auto& port : io->get_input_pin_decls()) {
      if (port.port_id != pid) {
        continue;
      }
      const auto input = g.get_input_pin(port.name);
      const auto readers = gu::Edge_vec(input.out_edges().begin(), input.out_edges().end());
      if (readers.empty()) {
        continue;
      }
      const auto fitted = gu::fit_to_port(g, input, static_cast<int>(bits), !unsign);
      for (const auto& edge : readers) {
        edge.sink.del_sink(input);
        fitted.connect_sink(edge.sink);
      }
    }
  }
  for (const auto& [pid, known] : ctx.bits) {
    for (const auto& port : io->get_input_pin_decls()) {
      if (port.port_id == pid) {
        (void)read_known(g, g.get_input_pin(port.name), known);
      }
    }
  }
  for (const auto& [pid, value] : ctx.constants) {
    for (const auto& port : io->get_input_pin_decls()) {
      if (port.port_id != pid) {
        continue;
      }
      fold_activation_chain(g, port.name, value);
      const auto constant = gu::create_const(g, value);
      const auto input = g.get_input_pin(port.name);
      const auto readers = gu::Edge_vec(input.out_edges().begin(), input.out_edges().end());
      for (const auto& edge : readers) {
        edge.sink.del_sink(input);
        gu::fit_to_port(g, constant, std::max<uint32_t>(1, port.bits), !port.unsign).connect_sink(edge.sink);
      }
    }
  }
}

// The range a child's output provably has is a property of the child alone,
// so the PARENT may use it without customizing anything: an instance output
// narrower than declared is read through a Get_mask/Sext of that width.
// `done` keeps one fit per (instance, port). Returns true when the parent
// changed.
bool narrow_site_outputs(const Site& s, absl::flat_hash_set<std::pair<uint64_t, uint64_t>>& done) {
  auto node = s.node;
  auto body = node.get_subnode_graph();
  bool changed = false;
  if (!body || node.subnode_loop()) {
    return false;  // a rolled loop's outputs are its carries: left alone
  }
  for (const auto& port : body->get_io()->get_output_pin_decls()) {
    const auto out = body->get_output_pin(port.name);
    if (out.is_invalid() || port.bits == 0) {
      continue;
    }
    const auto drv = out.get_driver_pin();
    if (drv.is_invalid() || drv.is_const() || gu::is_graph_input_pin(drv)) {
      continue;
    }
    const int b = gu::bits_of(drv);
    const bool u = gu::is_unsign(drv);
    if (b <= 0 || static_cast<uint32_t>(b) >= port.bits || (!u && port.unsign)) {
      continue;
    }
    const auto key
        = std::make_pair(static_cast<uint64_t>(node.get_debug_nid()) ^ (reinterpret_cast<uintptr_t>(s.parent) << 20), static_cast<uint64_t>(port.port_id));
    if (!done.insert(key).second) {
      continue;
    }
    const auto driver = node.get_driver_pin(port.port_id);
    if (driver.is_invalid()) {
      continue;
    }
    const auto readers = gu::Edge_vec(driver.out_edges().begin(), driver.out_edges().end());
    if (readers.empty()) {
      continue;
    }
    const auto fitted = gu::fit_to_port(*s.parent, driver, b, !u);
    for (const auto& edge : readers) {
      if (edge.sink.get_master_node() == node) {
        continue;
      }
      edge.sink.del_sink(driver);
      fitted.connect_sink(edge.sink);
      changed = true;
    }
  }
  return changed;
}

// Publish a callee's constant outputs into one instance's parent (an output
// the callee drives with a constant, or a zero-trip-safe identity carry of a
// constant seed). Returns true when the parent changed.
bool publish_outputs(const Site& s) {
  auto node = s.node;
  auto body = node.get_subnode_graph();
  auto io = node.get_subnode_io();
  auto* graph = s.parent;
  const auto loop = node.subnode_loop();
  bool changed = false;
  std::vector<std::pair<hhds::Port_id, hhds::Port_id>> carries;
  if (loop) {
    for (const auto& c : node.subnode_group().carries()) {
      carries.emplace_back(c.input_port(), c.output_port());
    }
  }
  for (const auto& port : body->get_io()->get_output_pin_decls()) {
    const auto output = body->get_output_pin(port.name);
    auto value = output.get_driver_pin();
    bool identity_carry = false;
    if (loop) {
      for (const auto& carry : carries) {
        if (carry.second != port.port_id) {
          continue;
        }
        for (const auto& input : io->get_input_pin_decls()) {
          if (input.port_id == carry.first && value == body->get_input_pin(input.name)) {
            for (const auto& seed : node.get_sink_pin(carry.first).get_driver_pins()) {
              if (seed.get_master_node() != node && seed.is_const()) {
                const int bits = std::max<uint32_t>(1, input.bits);
                const auto fitted = input.unsign ? gu::const_of(seed).get_mask_op(0, bits) : gu::const_of(seed).sext_op(Dlop::create_integer(bits));
                value = gu::create_const(*graph, *fitted);
                identity_carry = true;
                break;
              }
            }
          }
        }
      }
    }
    if (value.is_invalid() || !value.is_const() || gu::const_of(value).has_unknowns()) {
      continue;
    }
    if (loop && !identity_carry && (loop->count == 0 || loop->activation_input)) {
      continue;  // zero trips or an early exit must not acquire the body's constant
    }
    const auto driver = node.get_driver_pin(port.port_id);
    if (driver.is_invalid()) {
      continue;
    }
    const auto readers = gu::Edge_vec(driver.out_edges().begin(), driver.out_edges().end());
    for (const auto& edge : readers) {
      if (edge.sink.get_master_node() == node) {
        continue;
      }
      edge.sink.del_sink(driver);
      auto replacement = gu::create_const(*graph, gu::const_of(value));
      replacement = gu::fit_to_port(*graph, replacement, std::max<uint32_t>(1, port.bits), !port.unsign);
      replacement = gu::fit_to_port(*graph, replacement, std::max(1, gu::bits_of(driver)), !gu::is_unsign(driver));
      replacement.connect_sink(edge.sink);
      changed = true;
    }
  }
  return changed;
}

// The per-bit half of publish_outputs: the bits of an instance output that are known (read through THIS instance:
// into its definition and, at one of its inputs, on to what this instance drives it with) are read as such by the
// parent's readers. `applied` keeps what each (instance, port) already spells. Returns true when the parent changed.
using Applied_outputs = absl::flat_hash_map<std::tuple<const hhds::Graph*, uint64_t, uint64_t>, synth::bit_facts::Known>;
bool publish_known_bits(const Site& s, Applied_outputs& applied) {
  auto node = s.node;
  auto body = node.get_subnode_graph();
  if (!body || !body->get_io() || node.subnode_loop()) {
    return false;
  }
  bool changed = false;
  for (const auto& port : body->get_io()->get_output_pin_decls()) {
    if (!port.unsign || port.bits == 0 || port.bits > kMaxKnownWidth) {
      continue;
    }
    const auto driver = node.get_driver_pin(port.port_id);
    if (driver.is_invalid() || !gu::is_unsign(driver) || driver.out_edges().begin() == driver.out_edges().end()) {
      continue;
    }
    const int width = gu::bits_of(driver) > 0 ? std::min<int>(gu::bits_of(driver), static_cast<int>(port.bits)) : 0;
    if (width <= 0) {
      continue;
    }
    auto known = synth::bit_facts::known_bits(driver, gu::bits_of(driver));
    auto& have = applied[{s.parent, static_cast<uint64_t>(node.get_debug_nid()), static_cast<uint64_t>(port.port_id)}];
    if (new_known_bits(known, have) == 0) {
      continue;
    }
    changed |= read_known(*s.parent, driver, have, node);
  }
  return changed;
}

// max_versions == 1: per definition, the context ALL its instances share. A
// definition that receives one gets ONE copy `<name>__k<hash>` (the original
// stays untouched -- a later run, or another flow, may still want it) and
// every instance is re-pointed at it; a copy this pass made is refined in
// place. Parents change only where they reference the child. To a fixpoint,
// top-down (contexts flow into children) then bottom-up (constant outputs and
// narrower copy outputs flow into parents).
int specialize_shared(std::vector<std::shared_ptr<hhds::Graph>>& graphs, const Options& options) {
  absl::flat_hash_map<const hhds::Graph*, bool> state_free_memo;
  absl::flat_hash_set<const hhds::Graph*> created;  // copies this pass owns
  std::set<const hhds::Graph*> pending;             // bodies to refold
  absl::flat_hash_map<const hhds::Graph*, absl::flat_hash_set<uint64_t>> existed;
  absl::flat_hash_map<const hhds::Graph*, const hhds::Graph*> cloned_from;
  absl::flat_hash_set<std::pair<const hhds::Graph*, hhds::Port_id>> fitted_inputs;  // (copy, input) already fitted
  absl::flat_hash_set<std::pair<uint64_t, uint64_t>> fitted_outputs;
  absl::flat_hash_map<std::pair<const hhds::Graph*, hhds::Port_id>, synth::bit_facts::Known> known_inputs;  // (copy, input)
  Applied_outputs known_outputs;
  if (options.inherit_colors) {
    for (const auto& graph : graphs) {
      auto& set = existed[graph.get()];
      for (auto n : graph->body().nodes()) {
        set.insert(static_cast<uint64_t>(n.get_debug_nid()));
      }
    }
  }
  if (options.refold_all) {
    for (const auto& graph : graphs) {
      pending.insert(graph.get());
    }
  }
  // The design's roots: the definitions nothing instantiates (before any copy).
  absl::flat_hash_set<const hhds::Graph*> instantiated;
  for (const auto& g : graphs) {
    for (auto n : g->body().nodes()) {
      if (gu::is_type_sub(n)) {
        if (auto c = n.get_subnode_graph()) {
          instantiated.insert(c.get());
        }
      }
    }
  }
  std::vector<std::shared_ptr<hhds::Graph>> roots;
  for (const auto& g : graphs) {
    if (!instantiated.contains(g.get())) {
      roots.push_back(g);
    }
  }
  int copies = 0;
  // The bodies changed since the per-bit facts were last read (every one in the first round): a fact is a walk over
  // its drivers, so only the instances whose parent or definition changed are asked again.
  bool all_dirty = true;
  absl::flat_hash_set<const hhds::Graph*> dirty;
  for (int round = 0; round < 8; ++round) {
    absl::flat_hash_set<const hhds::Graph*> next_dirty;
    for (const auto& g : graphs) {
      if (pending.erase(g.get()) != 0) {
        refold_with_options(options, g);
        dirty.insert(g.get());
        if (options.modified) {
          options.modified->insert(g.get());
        }
      }
    }
    // Parents-first order over the design reachable from the roots, and every
    // instance of each definition.
    std::vector<std::shared_ptr<hhds::Graph>> order;
    absl::flat_hash_map<const hhds::Graph*, std::vector<Site>> sites;
    absl::flat_hash_set<const hhds::Graph*> seen;
    std::vector<std::shared_ptr<hhds::Graph>> postorder;
    const auto visit = [&](auto& self, const std::shared_ptr<hhds::Graph>& g) -> void {
      if (!seen.insert(g.get()).second) {
        return;
      }
      for (auto n : g->body().nodes()) {
        if (!gu::is_type_sub(n)) {
          continue;
        }
        if (auto c = n.get_subnode_graph()) {
          sites[c.get()].push_back(Site{.parent = g.get(), .node = n});
          self(self, c);
        }
      }
      postorder.push_back(g);
    };
    for (const auto& r : roots) {
      visit(visit, r);
    }
    order.assign(postorder.rbegin(), postorder.rend());
    bool changed = false;
    // top-down: the shared context into each child
    for (const auto& body : order) {
      auto it = sites.find(body.get());
      if (it == sites.end() || !body->get_io()) {
        continue;
      }
      if (options.state_free_only && !created.contains(body.get()) && !is_state_free(*body, state_free_memo)) {
        if (!options.stateful_in_place) {
          continue;
        }
        created.insert(body.get());  // refined in place from here on, like a copy this pass owns
      }
      const bool parents_changed = all_dirty || std::ranges::any_of(it->second, [&](const Site& site) { return dirty.contains(site.parent); });
      auto ctx = join_context(*body, *body->get_io(), it->second, parents_changed);
      if (created.contains(body.get())) {
        std::erase_if(ctx.widths, [&](const auto& w) { return fitted_inputs.contains({body.get(), std::get<0>(w)}); });
        // a copy is refined in place: only the bits it does not spell yet (the merged set is what its readers read)
        std::erase_if(ctx.bits, [&](auto& b) {
          auto& have = known_inputs[{body.get(), b.first}];
          if (new_known_bits(b.second, have) == 0) {
            return true;
          }
          b.second = have;
          return false;
        });
      }
      if (ctx.empty()) {
        continue;
      }
      std::shared_ptr<hhds::Graph> target = body;
      if (!created.contains(body.get())) {
        auto* library = body->get_io()->get_library();
        const auto name = std::format("{}__k{:016x}", body->get_name(), livehd::hash_util::fnv1a64(ctx.key));
        if (auto known = library->find_io(name); known && known->get_graph() && created.contains(known->get_graph().get())) {
          target = known->get_graph();
        } else {
          target = copy_specialized_body(graphs, body, body->get_io(), name);
          created.insert(target.get());
          cloned_from[target.get()] = body.get();
          ++copies;
        }
        for (const auto& s : it->second) {
          auto node = s.node;
          if (const auto loop = node.subnode_loop()) {
            node.set_subnode(target->get_io(), *loop);
          } else {
            node.set_subnode(target->get_io());
          }
          pending.insert(s.parent);
        }
      }
      apply_context(*target, ctx);
      for (const auto& w : ctx.widths) {
        fitted_inputs.insert({target.get(), std::get<0>(w)});
      }
      if (target != body) {
        for (const auto& b : ctx.bits) {
          known_inputs[{target.get(), b.first}] = b.second;  // what the new copy spells from the start
        }
      }
      if (ctx.zero_index_fold) {
        for (const auto& s : it->second) {
          const auto loop = s.node.subnode_loop();
          for (auto shift : zero_index_shifts(*target, *loop->index_input)) {
            const auto driver = shift.get_driver_pin(0);
            const auto readers = gu::Edge_vec(driver.out_edges().begin(), driver.out_edges().end());
            for (const auto& edge : readers) {
              edge.sink.del_sink(driver);
              gu::create_const(*target, *Dlop::create_integer(0)).connect_sink(edge.sink);
            }
            shift.del_node();
          }
          break;
        }
      }
      refold_with_options(options, target);
      if (options.modified) {
        options.modified->insert(target.get());
      }
      next_dirty.insert(target.get());
      changed = true;
    }
    // bottom-up: constant outputs into parents; narrower outputs of copies
    for (const auto& body : postorder) {
      auto it = sites.find(body.get());
      if (it == sites.end()) {
        continue;
      }
      for (const auto& s : it->second) {
        if (narrow_site_outputs(s, fitted_outputs)) {
          pending.insert(s.parent);
          changed = true;
        }
        if (publish_outputs(s)) {
          pending.insert(s.parent);
          changed = true;
        }
        if ((all_dirty || dirty.contains(body.get()) || dirty.contains(s.parent) || next_dirty.contains(body.get())) && publish_known_bits(s, known_outputs)) {
          pending.insert(s.parent);
          changed = true;
        }
      }
    }
    if (!changed && pending.empty()) {
      break;
    }
    dirty = std::move(next_dirty);
    all_dirty = false;
  }
  for (const auto& g : graphs) {
    if (pending.erase(g.get()) != 0) {
      refold_with_options(options, g);
      if (options.modified) {
        options.modified->insert(g.get());
      }
    }
  }
  // An original every instance left STAYS in `graphs`: a simulation testbench
  // may drive any module directly, and a later flow may still want it.
  if (options.inherit_colors) {
    for (const auto& graph : graphs) {
      const absl::flat_hash_set<uint64_t>* before = nullptr;
      if (auto e = existed.find(graph.get()); e != existed.end()) {
        before = &e->second;
      } else if (auto src = cloned_from.find(graph.get()); src != cloned_from.end()) {
        if (auto e2 = existed.find(src->second); e2 != existed.end()) {
          before = &e2->second;  // a table copy: the clone's nids are the source's
        }
      }
      if (before != nullptr) {
        inherit_colors(*graph, before);
      }
    }
  }
  return copies;
}

}  // namespace

std::shared_ptr<hhds::Graph> clone_definition(std::vector<std::shared_ptr<hhds::Graph>>& graphs, const std::shared_ptr<hhds::Graph>& body,
                                              std::string_view name) {
  return copy_specialized_body(graphs, body, body->get_io(), name);
}

int specialize_constants(std::vector<std::shared_ptr<hhds::Graph>>& graphs, const Options& options) {
  if (options.max_versions <= 0) {
    return 0;  // no hierarchical traversal: every instance boundary as compiled
  }
  if (options.max_versions == 1) {
    return specialize_shared(graphs, options);
  }
  // Compile binds whole constants and checked feedback limits before the design forks into individual flows.
  // The per-bit facts belong to the shared mode above, which each flow runs on its own
  // private copy once its partition is chosen (the simulator before its color plan, synthesis after pass.color): a
  // partly constant argument (`{16'b0, x}`) is common, and a renamed copy of every definition that takes one would
  // change the names of the compiled design itself (state matching, LEC pairing and the simulator's per-definition
  // files key on them).
  return specialize_per_binding(graphs, options);
}
}  // namespace livehd::specialize
