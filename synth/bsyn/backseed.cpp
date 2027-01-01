// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backseed.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <format>
#include <map>
#include <sstream>
#include <tuple>

#include "backchoice.hpp"
#include "backfactor.hpp"
#include "xag_balance.hpp"
#include "xag_cleanup.hpp"

namespace livehd::bsyn {

namespace {
// In a measured region, move a late boundary input to the last select.
// Evaluate both cofactors on the same cut, keeping every other leaf and
// sharing equal subexpressions across output bits. Only the trial seed
// pays for duplication. The mapped design still has to win on actual load.
void split_late_inputs(xag::Xag& graph, std::span<xag::Xsignal> roots, xag::Budget& work) {
  using Signal = xag::Xsignal;
  using Kind = xag::Xag::Kind;
  for (auto& root : roots) {
    if (!work.available()) {
      break;
    }
    const auto cut = xag::grow_window(graph, root, {.inputs = 8, .nodes = 32}, work);
    if (cut.status != xag::Status::feasible || cut.leaves.size() < 3 || cut.interior.size() < 3) {
      continue;
    }
    const auto level = [&](auto id) { return graph.node(id).level; };
    const auto pivot = *std::ranges::max_element(cut.leaves, {}, level);
    if (graph.node(pivot).kind != Kind::source || !level(pivot) || level(root.id) <= level(pivot) + 2 || !work.spend(2 * cut.interior.size())) {
      continue;
    }
    std::map<xag::Id, std::array<Signal, 2>> arms;
    arms[pivot] = {graph.constant(false), graph.constant(true)};
    const auto read = [&](Signal x, unsigned bit) {
      const auto it = arms.find(x.id);
      if (it == arms.end()) {
        return x;
      }
      return x.inverted ? ~it->second[bit] : it->second[bit];
    };
    for (auto id : cut.interior) {
      const auto node = graph.node(id);
      for (unsigned bit : {0u, 1u}) {
        const auto a = read(node.inputs[0], bit), b = read(node.inputs[1], bit);
        arms[id][bit] = node.kind == Kind::and_gate ? graph.land(a, b) : graph.lxor(a, b);
      }
    }
    // Split the positive node once for both output polarities.
    const Signal select{pivot, false};
    const auto [lo, hi] = arms.at(root.id);
    const auto split = lo == hi || lo == ~hi ? graph.mux(select, hi, lo) : graph.lor(graph.land(select, hi), graph.land(~select, lo));
    if (level(split.id) < level(root.id)) {
      root = root.inverted ? ~split : split;
    }
  }
}

// A bank of updates often holds one bit per output but shares the enable
// and the set/clear terms. Push the enable down to those terms so structural
// hashing can share them across the bank. For example,
//   en ? ((q | set) & ~clear) : q  =  (q | (en & set)) & ~(en & clear).
// This is a combinational identity, including when q is a region input.
void factor_updates(xag::Xag& graph, std::span<xag::Xsignal> roots, xag::Budget& work) {
  using Kind = xag::Xag::Kind;
  using Signal = xag::Xsignal;
  const auto update = [&](Signal output) -> std::optional<Signal> {
    const auto mux = xag::match_mux(graph, output.id);
    if (!mux || graph.node(mux->select.id).fanouts < 3) {
      return {};
    }
    for (bool reverse : {false, true}) {
      const auto enable = reverse ? ~mux->select : mux->select;
      const auto held = reverse ? mux->when_true : mux->when_false;
      const auto data = reverse ? mux->when_false : mux->when_true;
      // Follow a short AND/OR chain back to the held literal. Build no
      // nodes for a failed match. A complemented edge dualizes both arms.
      const auto push = [&](auto&& self, Signal term, Signal hold, unsigned depth) -> std::optional<Signal> {
        if (term == hold) {
          return hold;
        }
        if (!depth || !work.spend() || graph.node(term.id).kind != Kind::and_gate) {
          return {};
        }
        const auto inputs = graph.node(term.id).inputs;
        for (unsigned i = 0; i < 2; ++i) {
          const auto other = inputs[1 - i];
          if (graph.node(other.id).fanouts < 2) {
            continue;
          }
          if (auto inner = self(self, inputs[i], term.inverted ? ~hold : hold, depth - 1)) {
            const auto value = graph.land(*inner, graph.lor(~enable, other));
            return term.inverted ? ~value : value;
          }
        }
        return {};
      };
      if (auto value = push(push, data, held, 3)) {
        return output.inverted != mux->inverted ? ~*value : *value;
      }
    }
    return {};
  };
  for (auto& root : roots) {
    if (!work.spend()) {
      return;
    }
    if (auto value = update(root)) {
      root = *value;
    } else if (graph.node(root.id).kind == Kind::and_gate) {
      // A common reset or mask may sit above the update.
      const auto inputs = graph.node(root.id).inputs;
      for (unsigned i = 0; i < 2; ++i) {
        if (auto child = update(inputs[i])) {
          const auto masked = graph.land(*child, inputs[1 - i]);
          root = root.inverted ? ~masked : masked;
          break;
        }
      }
    }
  }
}

// Distribute a common mask over a bank of muxes. This turns a per-bit
// post-shift mask into two shared decoded selects.
void factor_masked_muxes(xag::Xag& graph, std::span<xag::Xsignal> roots, xag::Budget& work) {
  using Signal = xag::Xsignal;
  using Kind = xag::Xag::Kind;
  const auto rewrite = [&](auto&& self, Signal term, unsigned depth) -> Signal {
    if (graph.node(term.id).kind != Kind::and_gate || !work.spend()) {
      return term;
    }
    auto inputs = graph.node(term.id).inputs;
    for (size_t i = 0; i < 2; ++i) {
      const auto mask = inputs[i], data = inputs[1 - i];
      if (graph.node(mask.id).fanouts < 4 || graph.node(data.id).fanouts > 1) {
        continue;
      }
      const auto mux = xag::match_mux(graph, data.id);
      if (!mux || graph.node(mux->select.id).fanouts < 4) {
        continue;
      }
      const bool flip = data.inverted != mux->inverted;
      const auto a = graph.land(graph.land(mask, mux->select), flip ? ~mux->when_true : mux->when_true);
      const auto b = graph.land(graph.land(mask, ~mux->select), flip ? ~mux->when_false : mux->when_false);
      const auto result = graph.lor(a, b);
      return term.inverted ? ~result : result;
    }
    if (depth) {
      bool changed = false;
      for (auto& x : inputs) {
        if (graph.node(x.id).fanouts <= 1) {
          const auto next = self(self, x, depth - 1);
          changed |= next != x;
          x = next;
        }
      }
      if (changed) {
        const auto result = graph.land(inputs[0], inputs[1]);
        return term.inverted ? ~result : result;
      }
    }
    return term;
  };
  for (auto& root : roots) {
    root = rewrite(rewrite, root, 2);
  }
}

// Output reductions often differ by one input, but independent balancing
// buries the common result in different trees. For the compact cover and for parity words,
// reuse that output as one operand. The subsequent balance removes unused
// nodes and treats the shared result as a boundary.
void factor_reductions(xag::Xag& graph, std::span<xag::Xsignal> roots, xag::Budget& work, bool parity_only = false) {
  using Kind = xag::Xag::Kind;
  using Signal = xag::Xsignal;
  struct Reduction {
    size_t index;
    bool inverted;
    std::vector<Signal> terms;
  };
  constexpr size_t limit = 64;
  for (auto op : {Kind::xor_gate, Kind::and_gate}) {
    if (parity_only && op != Kind::xor_gate) {
      continue;
    }
    std::vector<Reduction> rows;
    for (size_t i = 0; i < roots.size(); ++i) {
      if (graph.node(roots[i].id).kind != op) {
        continue;
      }
      Reduction row{i, roots[i].inverted, {}};
      std::vector<Signal> pending{
          {roots[i].id, false}
      };
      while (!pending.empty() && pending.size() + row.terms.size() <= limit) {
        if (!work.spend()) {
          return;
        }
        auto x = pending.back();
        pending.pop_back();
        if (op == Kind::xor_gate) {
          row.inverted ^= x.inverted;
          x.inverted = false;
        }
        const auto& child = graph.node(x.id);
        if (child.kind == op && !x.inverted) {
          pending.insert(pending.end(), child.inputs.begin(), child.inputs.end());
        } else {
          row.terms.push_back(x);
        }
      }
      if (pending.empty()) {
        std::ranges::sort(row.terms);
        rows.push_back(std::move(row));
      }
    }
    // Sliding masks of equal width can share long runs without any
    // output being a subset of another. Leave prefix chains to the
    // subset pass below. Only regroup banks of wide masks.
    if (op == Kind::and_gate) {
      std::array<size_t, limit + 1> widths{};
      for (const auto& row : rows) {
        ++widths[row.terms.size()];
      }
      std::vector<Reduction*> masks;
      for (auto& row : rows) {
        if (row.terms.size() >= 6 && widths[row.terms.size()] >= 3) {
          masks.push_back(&row);
        }
      }
      // Looking only at adjacent terms in sorted leaf order bounds the
      // number of pairs per round. Reuse the graph's structural hash.
      bool changed = false;
      for (size_t span = 2; !masks.empty() && span <= limit; span *= 2) {
        std::map<std::pair<Signal, Signal>, unsigned> counts;
        for (const auto* row : masks) {
          const auto& v = row->terms;
          if (!work.spend(3 * v.size())) {
            return;
          }
          for (size_t j = 1; j < v.size(); ++j) {
            ++counts[{v[j - 1], v[j]}];
          }
        }
        bool merged = false;
        for (auto* row : masks) {
          auto& v = row->terms;
          size_t used = 0;
          for (size_t j = 0; j < v.size(); ++j) {
            // Prefer the more widely shared pair when two overlap.
            if (j + 1 < v.size() && counts.at({v[j], v[j + 1]}) > 1 && (j + 2 >= v.size() || counts.at({v[j], v[j + 1]}) >= counts.at({v[j + 1], v[j + 2]}))) {
              v[used++] = graph.land(v[j], v[j + 1]);
              ++j;
              merged = true;
            } else {
              v[used++] = v[j];
            }
          }
          v.resize(used);
        }
        if (!merged) {
          break;
        }
        changed = true;
      }
      if (changed) {
        for (auto* row : masks) {
          auto value = row->terms.front();
          for (size_t i = 1; i < row->terms.size(); ++i) {
            value = graph.land(value, row->terms[i]);
          }
          roots[row->index] = row->inverted ? ~value : value;
          std::ranges::sort(row->terms);
        }
      }
    }
    std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.terms.size() < b.terms.size(); });
    std::map<std::vector<Signal>, Signal> known;
    for (auto& row : rows) {
      const size_t n = row.terms.size();
      if (!work.spend(n * n)) {
        return;
      }
      if (n < 2) {
        continue;
      }
      auto& output = roots[row.index];
      auto value = row.inverted ? ~output : output;
      auto subset = row.terms;
      subset.pop_back();
      for (size_t j = n; j-- > 0;) {
        if (const auto it = known.find(subset); it != known.end()) {
          value = op == Kind::xor_gate ? graph.lxor(it->second, row.terms[j]) : graph.land(it->second, row.terms[j]);
          output = row.inverted ? ~value : value;
          break;
        }
        if (j) {
          subset[j - 1] = row.terms[j];
        }
      }
      known.try_emplace(std::move(row.terms), value);
    }
  }
}

// A native cover may contain new peephole divisors. Rebuild their exact
// functions in the same subject, then give every added node an XAG value.
bool mirror(Backseed& seed) {
  auto& g = seed.subject;
  auto& logic = seed.region.logic;
  while (seed.reverse.size() < g.nodes.size()) {
    auto id = static_cast<uint32_t>(seed.reverse.size());
    const auto& n = g.nodes[id];
    if (n.kind == tmap::Subject::Kind::source || n.in[0] / 2 >= id || n.in[1] / 2 >= id) {
      return false;
    }
    auto a = seed.signal(n.in[0]), b = seed.signal(n.in[1]);
    auto x = n.kind == tmap::Subject::Kind::and2 ? logic.graph.land(a, b) : logic.graph.lxor(a, b);
    seed.reverse.push_back(x);
    if (x.id == seed.literals.size()) {
      seed.literals.push_back(2 * id + unsigned(x.inverted));
    }
  }
  return true;
}

// `choices` pairs a signal with an equal one earlier in the graph: the mapper may cover the first from the second.
std::unique_ptr<Backseed> translate(std::unique_ptr<Backseed> seed, bool native_xor, xag::Budget& work, std::string& reason,
                                    std::span<const std::pair<xag::Xsignal, xag::Xsignal>> choices = {}) {
  using Kind = xag::Xag::Kind;
  auto& logic = seed->region.logic;
  auto& g = seed->subject;
  if (!work.spend(logic.graph.size() + logic.outputs.size() + logic.state.size())) {
    reason = "incomplete XAG translation";
    return {};
  }
  g.xor_nodes = native_xor;
  g.latches = static_cast<uint32_t>(logic.state.size());
  seed->literals.resize(logic.graph.size());
  for (uint32_t id = 1; id < logic.graph.size(); ++id) {
    const auto& n = logic.graph.node(id);
    if (n.kind == Kind::source) {
      const auto i = g.sources.size();
      if (n.source_index != i || i >= logic.inputs.size() + logic.state.size()
          || (i < logic.inputs.size() ? logic.inputs[i] : logic.state[i - logic.inputs.size()].q) != xag::Xsignal{id, false}) {
        reason = "changed XAG source binding";
        return {};
      }
      seed->literals[id] = g.add_source();
    } else {
      const auto a = seed->literal(n.inputs[0]), b = seed->literal(n.inputs[1]);
      seed->literals[id] = n.kind == Kind::and_gate ? g.add_and(a, b) : g.add_xor(a, b);
    }
  }
  if (g.sources.size() != logic.inputs.size() + logic.state.size()) {
    reason = "missing XAG source";
    return {};
  }
  for (const auto& [rep, member] : choices) {
    const auto r = seed->literal(rep), m = seed->literal(member);
    const auto is_gate = [&](uint32_t lit) {
      const auto kind = g.nodes[lit / 2].kind;
      return kind == tmap::Subject::Kind::and2 || kind == tmap::Subject::Kind::xor2;
    };
    if (m / 2 >= r / 2 || !is_gate(r) || !is_gate(m)) {
      continue;  // the translation folded one of them
    }
    // Members precede their representative and equal its positive literal.
    auto& members = g.choices[r / 2];
    if (const auto lit = m ^ (r & 1U); std::ranges::find(members, lit) == members.end()) {
      members.push_back(lit);
      ++seed->aig_roots;
    }
  }
  for (const auto& o : logic.outputs) {
    g.outputs.push_back(seed->literal(o.signal));
  }
  for (size_t i = 0; i < logic.state.size(); ++i) {
    // The semantic import normalized D. Restore the selected QN encoding
    // exactly once, at the boundary consumed by Region_writer.
    const auto& bit = seed->region.source.bits.at(seed->region.state_bits.at(i));
    g.outputs.push_back(seed->literal(logic.state[i].d) ^ uint32_t(bit.d.inverted));
  }
  seed->reverse.resize(g.nodes.size());
  std::vector<bool> known(g.nodes.size());
  for (unsigned id = 0; id < seed->literals.size(); ++id) {
    const auto lit = seed->literals[id];
    if (!known[lit / 2]) {
      seed->reverse[lit / 2] = {id, bool(lit & 1)};
    }
    known[lit / 2] = true;
  }
  for (unsigned i = 1; i < g.nodes.size(); ++i) {
    if (known[i]) {
      continue;
    }
    const auto& node = g.nodes[i];
    if (node.kind != tmap::Subject::Kind::and2 || !work.spend()) {
      reason = "unbound subject node";
      return {};
    }
    const auto x = logic.graph.land(seed->signal(node.in[0]), seed->signal(node.in[1]));
    seed->reverse[i] = x;
    if (x.id == seed->literals.size()) {
      seed->literals.push_back(2 * i + unsigned(x.inverted));
    }
  }
  return seed;
}

}  // namespace

std::unique_ptr<Backseed> build_backseed(const synth::Lnet& net, const synth::Source_state_table& source, bool native_xor, std::string_view mode,
                                         xag::Budget& work, std::string& reason, xag::Chain_prefix chains, std::span<const uint32_t> late, bool factor,
                                         bool split_late, bool word) {
  if (mode != "balanced" && mode != "clean" && mode != "native") {
    reason = "unknown XAG seed";
    return {};
  }
  using Clock = std::chrono::steady_clock;
  auto start = Clock::now();
  const auto elapsed = [&] {
    const auto now = Clock::now();
    const auto ms = std::chrono::duration<double, std::milli>(now - start).count();
    start = now;
    return ms;
  };
  // Structural translation has to accommodate the region we already
  // blasted. Allow three XAG gates per mux, while preserving the existing
  // allowance for smaller networks and the high bit for literal polarity.
  // Process admission and the separate optimization budgets still apply.
  const auto structural_limit = static_cast<uint32_t>(std::clamp<uint64_t>(3ULL * net.size() + 1, 2000000, UINT32_MAX >> 1));
  auto imported = xag::import_region(net, source, work, structural_limit);
  if (!imported.region) {
    reason = imported.reason;
    return {};
  }
  auto seed = std::make_unique<Backseed>();
  seed->region = std::move(*imported.region);
  auto& logic = seed->region.logic;
  seed->import_ms = elapsed();
  if (!late.empty()) {
    // State outputs follow the inputs and launch at level zero.
    std::vector<uint32_t> levels(late.begin(), late.end());
    levels.resize(logic.graph.input_names().size());
    logic.graph.arrive(levels);
  }
  if (mode == "native") {
    // Keep the ordinary native mapper's exact graph order, even where
    // Shannon expansion and semantic import chose different decompositions.
    auto& g = seed->subject;
    g = tmap::subject_from_lnet(net, native_xor);
    auto names = logic.graph.input_names();
    if (names.size() != g.sources.size() || !work.spend(g.nodes.size())) {
      reason = "native source count or budget";
      return {};
    }
    logic.graph = xag::Xag{};
    logic.original_nodes.clear();
    seed->reverse.emplace_back();
    seed->literals.push_back(0);
    for (size_t i = 0; i < names.size(); ++i) {
      auto x = logic.graph.input(names[i]);
      seed->literals.push_back(2 * g.sources[i]);
      seed->reverse.push_back(x);
      if (i < logic.inputs.size()) {
        logic.inputs[i] = x;
      } else {
        logic.state[i - logic.inputs.size()].q = x;
      }
    }
    if (!mirror(*seed) || std::ranges::find(g.outputs, tmap::Subject::kUndriven) != g.outputs.end()) {
      reason = "unbound native subject";
      return {};
    }
    size_t index = 0;
    for (auto& o : logic.outputs) {
      o.signal = seed->signal(g.outputs.at(index++));
    }
    for (size_t i = 0; i < logic.state.size(); ++i) {
      const auto& bit = source.bits.at(seed->region.state_bits.at(i));
      logic.state[i].d = seed->signal(g.outputs.at(index++) ^ uint32_t(bit.d.inverted));
    }
    return seed;
  }
  std::vector<xag::Xsignal> roots;
  for (const auto& o : logic.outputs) {
    roots.push_back(o.signal);
  }
  for (const auto& s : logic.state) {
    roots.push_back(s.d);
  }
  if (split_late && !late.empty()) {
    auto trial = work.slice(65536);
    split_late_inputs(logic.graph, roots, trial);
    work.absorb(trial);
  }
  if (roots.size() > 1) {
    // Other forms of a word. The caller asks for this seed when the first one says that it saves gates.
    auto trial = work.slice(4000000);
    if (word) {
      seed->word_saved = factor_word(logic.graph, roots, trial);
      // Expose nested parities as taps before building the shared prefix.
      if (!factor && roots.size() <= 4096 && chains != xag::Chain_prefix::ripple) {
        factor_reductions(logic.graph, roots, trial, true);
      }
    } else {
      auto graph = logic.graph;
      auto ends = roots;
      seed->word_saved = factor_word(graph, ends, trial);
    }
    work.absorb(trial);
  }
  if (factor && roots.size() > 1 && roots.size() <= 4096) {
    auto trial = work.slice(2000000);
    factor_updates(logic.graph, roots, trial);
    factor_masked_muxes(logic.graph, roots, trial);
    factor_reductions(logic.graph, roots, trial);
    work.absorb(trial);
  }
  // A shared node is a boundary of the balance. A chain read at every stage is a prefix computation and gets one
  // prefix network for all its stages. Nothing is copied here: copies are timed one at a time on the mapped design.
  auto balanced = xag::balance_xag(logic.graph, roots, work, structural_limit, 128, chains);
  if (balanced.status != xag::Status::feasible || balanced.outputs.size() != roots.size() || balanced.graph.input_names() != logic.graph.input_names()) {
    reason = "incomplete XAG balance or changed boundary";
    return {};
  }
  logic.graph = std::move(balanced.graph);
  logic.original_nodes.clear();
  seed->chains = balanced.chains;
  seed->chain_taps = balanced.chain_taps;
  size_t i = 0;
  for (auto& o : logic.outputs) {
    o.signal = balanced.outputs[i++];
  }
  for (auto& s : logic.state) {
    s.d = balanced.outputs[i++];
  }
  uint32_t next = 1;
  for (auto& x : logic.inputs) {
    x = {next++, false};
  }
  for (auto& s : logic.state) {
    s.q = {next++, false};
  }
  seed->balance_ms = elapsed();
  if (mode == "clean") {
    xag::Residual_options options;
    options.sat_sweep = true;
    options.mux_balance = true;
    options.mux_balance_per_chain = true;
    // A priority tree can add one group-select OR per three-AND mux. Allow that
    // full third (rounded up) in the trial seed. BSYN checks mapped area and
    // timing when comparing covers, including the original balanced seed.
    options.mux_balance_area_pct = 34;
    auto search = work.slice(200000000);
    auto cleaned = xag::clean_region(logic, options, search);
    work.absorb(search);
    if (search.resource_exhausted || (!cleaned.region && cleaned.status != xag::Status::search_exhausted)) {
      reason = cleaned.reason;
      return {};
    }
    if (cleaned.region) {
      logic = std::move(*cleaned.region);
    }
    seed->cleanup_ms = elapsed();
  }
  if (logic.inputs.size() != net.inputs().size() || logic.state.size() != net.latches().size() || logic.outputs.size() != net.outputs().size()) {
    reason = "changed XAG boundary";
    return {};
  }
  return translate(std::move(seed), native_xor, work, reason);
}

xag::Residual_result optimize_ands(const xag::Xag& graph, std::span<const xag::Xsignal> outputs, xag::Budget& work) {
  // Sweep, balance, rewrite four-input cuts and resubstitute with at most
  // two inserted ANDs. Keep the divisor set small at this stage because
  // the two-node search is cubic in its size.
  xag::Residual_options options;
  options.allow_xor = false;
  options.sweep = options.balance = options.mux_balance = options.mux_balance_per_chain = true;
  options.sweep_inputs = options.resub_inputs = 6;
  options.divisors = 8;
  return xag::optimize_residual(graph, outputs, options, work);
}

namespace {

// The AND-only implementation of a region: its POs, then its D pins.
struct And_logic {
  xag::Xag graph;
  std::vector<xag::Xsignal> roots;
  xag::Residual_report report;
};

std::vector<xag::Xsignal> roots_of(const Backseed& seed) {
  std::vector<xag::Xsignal> roots;
  for (const auto& o : seed.region.logic.outputs) {
    roots.push_back(o.signal);
  }
  for (const auto& s : seed.region.logic.state) {
    roots.push_back(s.d);
  }
  return roots;
}

std::optional<And_logic> and_logic(const Backseed& original, xag::Budget& work, std::string& reason, const And_optimizer& optimize) {
  const auto& graph = original.region.logic.graph;
  constexpr uint32_t limit = 2000000;
  const auto original_roots = roots_of(original);
  const auto aig = xag::expand_xors(graph, original_roots, limit, work);
  if (!aig) {
    reason = "AIG expansion budget or node limit";
    return {};
  }
  auto optimized = optimize(aig->graph, aig->outputs, work);
  if (work.resource_exhausted || !optimized.network || optimized.network->outputs.size() != original_roots.size()) {
    reason = "incomplete AIG optimization";
    return {};
  }
  const auto& roots = optimized.network->outputs;
  auto balanced = xag::balance_xag(optimized.network->graph, roots, work, limit, 128);
  if (balanced.status != xag::Status::feasible || balanced.outputs.size() != roots.size() || balanced.graph.input_names() != graph.input_names()) {
    reason = "incomplete AIG balance or changed boundary";
    return {};
  }
  return And_logic{std::move(balanced.graph), std::move(balanced.outputs), std::move(optimized.report)};
}

// A seed of the same region over other logic, whose sources keep their order.
std::unique_ptr<Backseed> with_logic(const Backseed& original, And_logic other, xag::Budget& work, std::string& reason,
                                     std::span<const std::pair<xag::Xsignal, xag::Xsignal>> choices = {}) {
  auto seed = std::make_unique<Backseed>();
  seed->aig_swept = other.report.sweep_wins;
  seed->aig_rewrites = other.report.rewrite_wins;
  seed->aig_resubs = other.report.resub_wins;
  seed->region.source = original.region.source;
  seed->region.state_bits = original.region.state_bits;
  const auto& source = original.region.logic;
  auto& logic = seed->region.logic;
  logic.status = source.status;
  logic.graph = std::move(other.graph);
  logic.inputs.resize(source.inputs.size());
  logic.outputs = source.outputs;
  logic.state = source.state;
  uint32_t next = 1;
  for (auto& input : logic.inputs) {
    input = {next++, false};
  }
  size_t index = 0;
  for (auto& o : logic.outputs) {
    o.signal = other.roots[index++];
  }
  for (auto& s : logic.state) {
    s.q = {next++, false};
    s.d = other.roots[index++];
  }
  return translate(std::move(seed), original.subject.xor_nodes, work, reason, choices);
}

}  // namespace

std::unique_ptr<Backseed> and_topology(const Backseed& original, xag::Budget& work, std::string& reason, const And_optimizer& optimize) {
  auto ands = and_logic(original, work, reason, optimize);
  return ands ? with_logic(original, std::move(*ands), work, reason) : nullptr;
}

std::unique_ptr<Backseed> mix_topologies(const Backseed& original, xag::Budget& work, std::string& reason, const And_optimizer& optimize) {
  auto ands = and_logic(original, work, reason, optimize);
  if (!ands) {
    return {};
  }
  auto both = choice_graph(original.region.logic.graph, roots_of(original), ands->graph, ands->roots, work);
  if (!both) {
    reason = "incomplete mixed graph";
    return {};
  }
  auto seed = with_logic(original, {std::move(both->graph), std::move(both->roots), std::move(ands->report)}, work, reason, both->choices);
  if (seed) {
    seed->aig_merged = both->merged;
    seed->aig_alike = both->candidates;
  }
  return seed;
}

std::string Backseed::bindings() const {
  std::ostringstream out;
  out << "binding3 " << form << ' ' << tight << ' ' << structure << ' ' << subject_size() << ' ' << cover.size();
  for (size_t i = 0; i < cover.size(); ++i) {
    out << ' ' << cover[i] << ' ' << types.at(i) << ' ' << inputs.at(i).size();
    for (auto lit : inputs[i]) {
      out << ' ' << lit;
    }
  }
  return out.str();
}

std::unique_ptr<Backseed> Backseed::restore(std::string_view data) {
  std::istringstream in{std::string(data)};
  auto seed = std::make_unique<Backseed>();
  size_t count = 0;
  std::string tag;
  if (!(in >> tag >> seed->form >> seed->tight >> seed->structure >> seed->cached_nodes >> count) || tag != "binding3" || seed->structure.size() != 16
      || !seed->cached_nodes || count > data.size() / 6) {
    return {};
  }
  for (size_t i = 0; i < count; ++i) {
    uint32_t lit, type, pins;
    if (!(in >> lit >> type >> pins) || (lit != tmap::Map_result::kNoRoot && lit / 2 >= seed->cached_nodes) || pins > tmap::kMaxGatePins) {
      return {};
    }
    seed->cover.push_back(lit);
    seed->types.push_back(type);
    auto& row = seed->inputs.emplace_back(pins);
    for (auto& input : row) {
      if (!(in >> input) || input / 2 >= seed->cached_nodes) {
        return {};
      }
    }
  }
  if (in.peek() != std::char_traits<char>::eof()) {
    return {};
  }
  return seed;
}

std::optional<uint32_t> Backseed::instance(std::string_view name) const {
  if (!name.starts_with("g")) {
    return {};
  }
  uint32_t index = 0;
  const auto end = name.data() + name.size();
  const auto [p, ec] = std::from_chars(name.data() + 1, end, index);
  if (ec != std::errc{} || p == end || *p != '_' || index >= cover.size()) {
    return {};
  }
  return index;
}

bool Backseed::bind_cover(const synth::Cell_netlist& net, const tmap::Match_library& lib) {
  if (net.cells.size() != cover.size() || net.sources.size() + net.latches.size() != subject.sources.size()) {
    return false;
  }
  std::vector<uint32_t> values(net.signals.size(), tmap::Map_result::kNoRoot);
  size_t next = 0;
  for (auto input : net.sources) {
    values.at(input) = 2 * subject.sources.at(next++);
  }
  for (auto latch : net.latches) {
    values.at(latch.q) = 2 * subject.sources.at(next++);
  }
  for (size_t i = 0; i < net.cells.size(); ++i) {
    const auto& c = net.cells[i];
    types.push_back(c.type);
    if (cover[i] != tmap::Map_result::kNoRoot && cover[i] / 2 >= reverse.size()) {
      return false;
    }
    values.at(c.output) = cover[i];
    if (c.type == lib.constant(false) || c.type == lib.constant(true)) {
      values.at(c.output) = unsigned(c.type == lib.constant(true));
    }
  }
  // The mapped list need not be topological. Resolve each unnamed
  // inner cell once, refusing cycles or unsupported arity.
  constexpr auto missing = tmap::Map_result::kNoRoot;
  std::vector<bool> active(net.cells.size());
  const auto before = subject.nodes.size();
  const auto value = [&](auto&& self, uint32_t ref, unsigned depth) -> uint32_t {
    if (values.at(ref) != missing) {
      return values[ref];
    }
    if (depth > 256 || net.signals.at(ref).kind != synth::Cell_netlist::Kind::cell) {
      return missing;
    }
    const auto index = net.signals.at(ref).index;
    const auto& c = net.cells.at(index);
    if (active[index] || c.fanins.empty() || c.fanins.size() > tmap::kMaxGatePins || c.type >= lib.size()) {
      return missing;
    }
    active[index] = true;
    std::array<uint32_t, tmap::kMaxGatePins> fanins{};
    for (unsigned i = 0; i < c.fanins.size(); ++i) {
      fanins[i] = self(self, c.fanins[i], depth + 1);
      if (fanins[i] == missing) {
        return missing;
      }
    }
    const auto& type = lib.cells().type(c.type);
    const auto expand = [&](auto&& go, unsigned pins, unsigned pattern) -> uint32_t {
      if (!pins) {
        return unsigned(type.evaluate(pattern));
      }
      const auto lo = go(go, pins - 1, pattern);
      const auto hi = go(go, pins - 1, pattern | (1u << (pins - 1)));
      return subject.add_mux(fanins[pins - 1], hi, lo);
    };
    auto lit = expand(expand, static_cast<unsigned>(c.fanins.size()), 0);
    active[index] = false;
    cover[index] = lit;
    return values[ref] = lit;
  };
  for (const auto& c : net.cells) {
    if (value(value, c.output, 0) == missing) {
      return false;
    }
    auto& row = inputs.emplace_back();
    for (auto ref : c.fanins) {
      const auto lit = value(value, ref, 0);
      if (lit == tmap::Map_result::kNoRoot) {
        return false;
      }
      row.push_back(lit);
    }
  }
  if (before != subject.nodes.size()) {
    if (!mirror(*this)) {
      return false;
    }
    structure = std::format("{:016x}", tmap::digest(subject));
  }
  return true;
}
}  // namespace livehd::bsyn
