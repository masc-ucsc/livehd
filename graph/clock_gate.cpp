// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_gate.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/inlined_vector.h"
#include "attr_carry.hpp"
#include "diag.hpp"
#include "node_util.hpp"
#include "register_lanes.hpp"

namespace livehd::clock_gate {

namespace {

namespace gu = livehd::graph_util;
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;

// A pin by what it is: the node that drives it and its port (the same net reached through two Pin_class handles gets one id).
uint64_t pin_id(const Pin& p) { return (static_cast<uint64_t>(p.get_master_node().get_class_index().value) << 16) ^ static_cast<uint64_t>(p.get_port_id()); }

// A 1-bit condition (the sign of a 1-bit value does not change whether it is zero). A graph input keeps its width on the interface.
bool one_bit(const Pin& p) {
  if (p.is_invalid() || p.is_const()) {
    return false;
  }
  if (gu::bits_of(p) != 0) {
    return gu::bits_of(p) == 1;
  }
  if (gu::is_graph_input_pin(p)) {
    const auto io = p.get_master_node().get_graph()->get_io();
    return io && io->get_bits(p.get_pin_name()) == 1;
  }
  return false;
}

// Ignore width adapters only when they preserve bit zero. For the state
// control, either clock polarity identifies the same sampling domain.
Pin clock_source(Pin pin, bool allow_inversion = false) {
  for (int depth = 0; depth < 64 && one_bit(pin) && !gu::is_graph_input_pin(pin); ++depth) {
    const auto node = pin.get_master_node();
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Get_mask) {
      const auto range = gu::bit_range(node);
      if (!range || range->first != 0 || range->second != 1) {
        break;
      }
    } else if (allow_inversion && op == Ntype_op::Not) {
      const auto inputs = gu::inp_sink_drivers(node);
      if (inputs.size() != 1) {
        break;
      }
      pin = inputs.front().driver;
      continue;
    } else if (allow_inversion && op == Ntype_op::EQ) {
      const auto inputs = gu::inp_sink_drivers(node);
      if (inputs.size() != 2 || (!inputs[0].driver.is_known_false() && !inputs[1].driver.is_known_false())) {
        break;
      }
      pin = inputs[inputs[0].driver.is_known_false() ? 1 : 0].driver;
      continue;
    } else if (op != Ntype_op::Sext) {
      break;
    }
    pin = gu::get_driver_of_sink_name(node, "a");
  }
  return pin;
}

bool const_known_true(const Pin& p) {
  return p.is_const() && !gu::const_of(p).has_unknowns() && gu::const_of(p).is_numeric() && !gu::const_of(p).is_known_zero();
}

// A one-bit sign extension or low-bit slice cannot change a one-bit reset condition. Stop before a wider
// source: testing its low bit is not the same as testing the whole value for zero.
Pin reset_source(const Pin& p) {
  const auto source = clock_source(p);
  return one_bit(source) ? source : p;
}

// EQ(x, 0) is logical negation. A bitwise Not does not carry the same unlimited-integer meaning.
bool logical_complements(const Pin& a, const Pin& b) {
  const auto negates = [](const Pin& value, const Pin& other) {
    if (value.is_invalid() || value.is_const() || gu::is_graph_input_pin(value) || gu::type_op_of(value.get_master_node()) != Ntype_op::EQ) {
      return false;
    }
    const auto inputs = gu::inp_sink_drivers(value.get_master_node());
    return inputs.size() == 2
           && ((inputs[1].driver.is_known_false() && reset_source(inputs[0].driver) == other)
               || (inputs[0].driver.is_known_false() && reset_source(inputs[1].driver) == other));
  };
  return negates(a, b) || negates(b, a);
}

// The conjuncts of an enable: the 1-bit operands of an And, else the driver itself. An unset or constant-true enable has none
// (always enabled). nullopt when the enable cannot be taken apart safely: a constant false, or a driver wider than one bit (it
// reads as "non-zero", which is not the AND of its bits).
std::optional<std::vector<Pin>> conjuncts_of(const Pin& driver) {
  if (driver.is_invalid() || const_known_true(driver)) {
    return std::vector<Pin>{};
  }
  if (driver.is_const() || !one_bit(driver)) {
    return std::nullopt;
  }
  // A reset qualifier often wraps another AND. Walk the one-bit DAG
  // iteratively so nested and shared terms each vote only once per register.
  std::vector<Pin> out;
  absl::InlinedVector<Pin, 8> pending{driver};
  absl::flat_hash_set<uint64_t> seen;
  while (!pending.empty()) {
    const auto current = pending.back();
    pending.pop_back();
    if (!seen.insert(pin_id(current)).second) {
      continue;
    }
    const auto node = current.get_master_node();
    if (gu::type_op_of(node) != Ntype_op::And) {
      out.push_back(current);
      continue;
    }
    const auto start = pending.size();
    bool split = true;
    for (const auto& input : gu::inp_sink_drivers(node)) {
      const auto& term = input.driver;
      if (const_known_true(term) && gu::const_of(term).bit_test(0)) {
        continue;
      }
      if (!one_bit(term)) {
        split = false;
        break;
      }
      pending.push_back(term);
    }
    if (!split || pending.size() == start) {
      pending.resize(start);
      out.push_back(current);
    }
  }
  if (out.empty()) {
    return std::nullopt;
  }
  std::ranges::sort(out, {}, pin_id);
  return out;
}

bool admit_(const Admit& admit, std::string_view stage, uint64_t work = 1) { return !admit || admit(stage, work); }

bool plain_cell(const Node& n) {
  if (gu::type_op_of(n) != Ntype_op::Clock_cell) {
    return false;
  }
  // Collapse and implication operate on mandatory conjuncts only. A gate
  // with a separate optional decision is a domain boundary for both.
  if (!gu::get_driver_of_sink_name(n, "clock_gate_optional_enable").is_invalid()) {
    return false;
  }
  const auto clk = gu::get_driver_of_sink_name(n, "clk_ref");
  const auto div = gu::get_driver_of_sink_name(n, "div");
  const auto inv = gu::get_driver_of_sink_name(n, "invert");
  if (clk.is_invalid() || clk.is_const()) {
    return false;
  }
  if (!div.is_invalid() && !(div.is_const() && gu::const_of(div).is_just_i64() && gu::const_of(div).to_just_i64() == 1)) {
    return false;
  }
  return inv.is_invalid() || inv.is_known_false();
}

// What the plain gates above `clk` already check: their conjuncts (outermost first, deduplicated) and the clock they all hang from.
struct Gate_context {
  std::vector<Pin> conj;
  std::set<uint64_t> ids;
  Pin root;  // `clk` itself when nothing gates it
  bool gated = false;
};

Gate_context context_of(Pin clk) {
  Gate_context ctx;
  std::vector<Pin> inner_first;
  for (int guard = 0; guard < 64 && !clk.is_invalid() && !clk.is_const(); ++guard) {
    const auto node = clk.get_master_node();
    if (!plain_cell(node)) {
      break;
    }
    const auto conj = conjuncts_of(gu::get_driver_of_sink_name(node, "en"));
    // An enable we cannot safely factor is a domain boundary. In particular,
    // crossing a constant-false gate would turn a stopped clock back on.
    if (!conj) {
      break;
    }
    ctx.gated = true;
    for (const auto& c : *conj) {
      inner_first.push_back(c);
    }
    clk = gu::get_driver_of_sink_name(node, "clk_ref");
  }
  ctx.root = clk;
  for (auto it = inner_first.rbegin(); it != inner_first.rend(); ++it) {
    if (ctx.ids.insert(pin_id(*it)).second) {
      ctx.conj.push_back(*it);
    }
  }
  return ctx;
}

void inherit_color(const Node& node, const Pin& near) {
  if (near.is_invalid() || near.is_const() || gu::is_graph_input_pin(near)) {
    return;
  }
  const auto master = near.get_master_node();
  if (gu::has_color(master)) {
    gu::set_color(node, gu::color_of(master));
  }
}

Pin stamped(const Pin& p) {
  gu::set_bits(p, 1);
  gu::set_unsign(p);
  return p;
}

// These caches live within one graph body. Keep the operand order chosen by the builder.
using Pin_sequence = absl::InlinedVector<hhds::Class_index, 4>;
Pin_sequence operand_ids(const std::vector<Pin>& pins) {
  Pin_sequence ids;
  ids.reserve(pins.size());
  for (const auto& pin : pins) {
    ids.push_back(pin.get_class_index());
  }
  return ids;
}

// And over `pins` (one pin is itself), cached by its operand identity so equal enables share one node.
class Builder {
public:
  explicit Builder(hhds::Graph& graph) : graph_(graph) {}

  Pin all_of(const std::vector<Pin>& pins) {
    if (pins.size() == 1) {
      return pins.front();
    }
    auto key = operand_ids(pins);
    if (const auto it = ands_.find(key); it != ands_.end()) {
      return it->second;
    }
    auto n = gu::create_typed_node(graph_, Ntype_op::And);
    for (const auto& p : pins) {
      gu::setup_sink_pid(n, 0).connect_driver(p);
    }
    inherit_color(n, pins.front());
    return ands_.emplace(std::move(key), stamped(n.create_driver_pin(0))).first->second;
  }

  Pin either(const Pin& a, const Pin& b) {
    const auto key = std::pair{a.get_class_index(), b.get_class_index()};
    if (const auto it = ors_.find(key); it != ors_.end()) {
      return it->second;
    }
    auto n = gu::create_typed_node(graph_, Ntype_op::Or);
    gu::setup_sink_pid(n, 0).connect_driver(a);
    gu::setup_sink_pid(n, 0).connect_driver(b);
    inherit_color(n, a);
    return ors_.emplace(key, stamped(n.create_driver_pin(0))).first->second;
  }

  // Reuse an explicit !sel. A false-arm write in a split word can
  // then join an ordinary if (!sel) register on the very same gate.
  Pin negated(const Pin& p) {
    const auto id = pin_id(p);
    if (const auto it = nots_.find(id); it != nots_.end()) {
      return it->second;
    }
    for (auto edge : p.out_edges()) {
      const auto node = edge.sink.get_master_node();
      if (gu::type_op_of(node) == Ntype_op::EQ && !gu::has_runtime_check(node)) {
        const auto out = node.get_driver_pin(0);
        if (one_bit(out) && logical_complements(out, p)) {
          return nots_.emplace(id, out).first->second;
        }
      }
    }
    auto n = gu::create_typed_node(graph_, Ntype_op::EQ);
    gu::setup_sink_pid(n, 0).connect_driver(p);
    gu::setup_sink_pid(n, 0).connect_driver(gu::create_const(graph_, *Dlop::create_integer(0)));
    inherit_color(n, p);
    return nots_.emplace(id, stamped(n.create_driver_pin(0))).first->second;
  }

  Pin gate(const Pin& clk, const Pin& enable, const Pin& optional = {}) {
    auto cell = gu::create_typed_node(graph_, Ntype_op::Clock_cell);
    clk.connect_sink(gu::setup_sink_by_name(cell, "clk_ref"));
    if (!enable.is_invalid()) {
      enable.connect_sink(gu::setup_sink_by_name(cell, "en"));
    }
    if (!optional.is_invalid()) {
      optional.connect_sink(gu::setup_sink_by_name(cell, "clock_gate_optional_enable"));
    }
    return stamped(cell.create_driver_pin(0));
  }

private:
  hhds::Graph& graph_;
  absl::flat_hash_map<Pin_sequence, Pin> ands_;
  absl::flat_hash_map<std::pair<hhds::Class_index, hhds::Class_index>, Pin> ors_;
  std::map<uint64_t, Pin> nots_;
};

// Replace the whole enable of `node` by the AND of `conj` (none: always enabled).
void set_enable(Builder& build, const Node& node, const std::vector<Pin>& conj) {
  auto sink = gu::setup_sink_by_name(node, "enable");
  sink.del_sink();
  if (!conj.empty()) {
    sink.connect_driver(build.all_of(conj));
  }
}

void redirect_readers(const Pin& from, const Pin& to) {
  std::vector<Pin> readers;
  for (auto edge : from.out_edges()) {
    readers.push_back(edge.sink);
  }
  for (const auto& sink : readers) {
    sink.del_sink(from);
    to.connect_sink(sink);
  }
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Step 1: collapse
// ---------------------------------------------------------------------------------------------------------------------------------

struct Reg {
  Node node;
  Pin clk;    // the clock net it sits on now
  Pin reset;  // synchronous reset driver (invalid: none)
  bool negreset = false;
  std::vector<Pin> conj;  // what is left of its enable
  uint32_t bits = 0;
  bool moved = false;
};

// A register this pass may touch, or nullopt.
std::optional<Reg> eligible(const Node& node, std::string_view* reason = nullptr) {
  const auto reject = [reason](std::string_view why) -> std::optional<Reg> {
    if (reason) {
      *reason = why;
    }
    return {};
  };
  if (gu::type_op_of(node) != Ntype_op::Flop) {
    return reject("not-flop");
  }
  const auto q = node.get_driver_pin(0);
  if (q.is_invalid() || gu::bits_of(q) <= 0) {
    return reject("unknown-width");
  }
  const auto clk = gu::get_driver_of_sink_name(node, "clock_pin");
  if (clk.is_invalid() || clk.is_const()) {
    return reject("missing-or-constant-clock");
  }
  const auto posclk = gu::get_driver_of_sink_name(node, "posclk");
  if (!posclk.is_invalid() && !const_known_true(posclk)) {
    return reject("unsupported-edge");  // a negative edge (or a dynamic polarity): no plain gate fits
  }
  for (const char* name : {"pipe_min", "pipe_max"}) {
    const auto p = gu::get_driver_of_sink_name(node, name);
    if (!p.is_invalid() && !(p.is_const() && gu::const_of(p).is_just_i64() && gu::const_of(p).to_just_i64() == 1)) {
      return reject("pipeline-depth");
    }
  }
  Reg r;
  r.node = node;
  r.clk = clk;
  r.bits = static_cast<uint32_t>(gu::bits_of(q));
  const auto async = gu::get_driver_of_sink_name(node, "async");
  const auto reset = gu::get_driver_of_sink_name(node, "reset_pin");
  bool is_async = false;
  if (!async.is_invalid()) {
    if (!async.is_const()) {
      return reject("dynamic-async");  // a dynamic async flag
    }
    is_async = const_known_true(async);
  }
  // An asynchronous reset does not depend on the clock. A synchronous one wins over the enable, so the gate must stay open for it.
  if (!reset.is_invalid() && !is_async) {
    if (reset.is_const() || !one_bit(reset)) {
      return reject("unsupported-reset");
    }
    r.reset = reset;
    const auto neg = gu::get_driver_of_sink_name(node, "negreset");
    if (!neg.is_invalid()) {
      if (!neg.is_const()) {
        return reject("dynamic-reset-polarity");
      }
      r.negreset = const_known_true(neg);
    }
  }
  auto conj = conjuncts_of(gu::get_driver_of_sink_name(node, "enable"));
  if (!conj) {
    return reject("unsupported-enable");
  }
  r.conj = std::move(*conj);
  // On a synchronous reset edge the enable is irrelevant. Its inactive
  // reset term is true on every other edge, so offering it as a shared
  // factor would produce reset_active | !reset_active. Only moved registers
  // are rewritten, and their gate always includes reset_active.
  if (!r.reset.is_invalid()) {
    const auto source = reset_source(r.reset);
    std::erase_if(r.conj, [&](const Pin& p) {
      const auto term = reset_source(p);
      return r.negreset ? term == source : logical_complements(term, source);
    });
  }
  return r;
}

// Follow one contiguous run of D bits through wiring and binary choices.
// Only the identical positions of this flop's own Q can be holds. Other
// leaves are writes, even if they read the same word at a different offset.
// Each recursion can shorten the run, e.g. when one mux arm crosses a
// concatenation boundary. No original producer is modified.
class Feedback {
  struct Write {
    Pin data;
    int offset;
    Pin enable{};  // absent: unconditional
    bool hold = false;
  };

  hhds::Graph& graph;
  Builder& build;
  Pin q;
  int dest = 0;
  int run = 0;
  int budget = 0;
  absl::flat_hash_map<hhds::Class_index, std::vector<gu::Concat_lane>> concats;

  Pin slice(const Write& w) {
    if (w.offset == 0 && !w.data.is_const() && gu::bits_of(w.data) == run && gu::is_unsign(w.data)) {
      return w.data;
    }
    auto get = gu::create_get_mask(graph, w.data, w.offset, w.offset + run);
    inherit_color(get, q);
    auto out = get.create_driver_pin(0);
    gu::set_ubits(out, run);
    return out;
  }

  // Under a hold on one arm the other arm alone supplies D. If both
  // arms can write, retain their priority and select their enables too.
  Write choice(Pin data, int offset, Pin sel, Pin low, Pin high) {
    if (!one_bit(sel) || low.is_invalid() || high.is_invalid()) {
      return {data, offset};
    }
    auto a = trace(low, offset);
    auto b = trace(high, offset);
    if (a.hold && b.hold) {
      return a;
    }
    if (a.hold || b.hold) {
      auto w = a.hold ? b : a;
      const auto guard = a.hold ? sel : build.negated(sel);
      w.enable = w.enable.is_invalid() || guard == w.enable ? guard : build.all_of({guard, w.enable});
      return w;
    }
    if (a.enable.is_invalid() && b.enable.is_invalid()) {
      return {data, offset};
    }
    Pin en;
    if (a.enable.is_invalid()) {
      en = build.either(build.negated(sel), b.enable);
    } else if (b.enable.is_invalid()) {
      en = build.either(sel, a.enable);
    } else if (a.enable == b.enable) {
      en = a.enable;
    } else {
      en = build.either(build.all_of({build.negated(sel), a.enable}), build.all_of({sel, b.enable}));
    }
    auto mux = gu::create_typed_node(graph, Ntype_op::Mux);
    inherit_color(mux, data);
    mux.create_sink_pin(0).connect_driver(sel);
    mux.create_sink_pin(1).connect_driver(slice(a));
    mux.create_sink_pin(2).connect_driver(slice(b));
    auto out = mux.create_driver_pin(0);
    gu::set_ubits(out, run);
    return {out, 0, en};
  }

  // In a proven one-hot choice any number of arms (or the default)
  // can hold. Keep the other data arms parallel. The last write may
  // serve as the data default because its value is unused on a hold.
  Write onehot(Pin data, int offset, std::span<const Pin> pins) {
    const bool default_hold = trace(pins.back(), offset).hold;
    Pin selected;
    absl::InlinedVector<Pin, 7> remaining;
    for (size_t i = 0; i + 1 < pins.size(); i += 2) {
      const auto sel = pins[i];
      if (!one_bit(sel)) {
        return {data, offset};
      }
      const bool hold = trace(pins[i + 1], offset).hold;
      if (hold != default_hold) {
        selected = selected.is_invalid() ? sel : build.either(selected, sel);
      }
      if (!hold) {
        remaining.push_back(sel);
        remaining.push_back(pins[i + 1]);
      }
    }
    if (selected.is_invalid()) {
      return {data, offset, {}, default_hold};
    }
    const Pin guard = default_hold ? selected : build.negated(selected);
    if (default_hold) {
      remaining[remaining.size() - 2] = remaining.back();
      remaining.pop_back();
    } else {
      remaining.push_back(pins.back());
    }
    if (remaining.size() == 1) {
      return {remaining.front(), offset, guard};
    }
    auto mux = gu::create_typed_node(graph, Ntype_op::Hotmux);
    inherit_color(mux, data);
    gu::set_proven(mux, gu::kFormalOnehot);
    for (size_t i = 0; i < remaining.size(); ++i) {
      const bool value = i % 2 || i + 1 == remaining.size();
      mux.create_sink_pin(static_cast<hhds::Port_id>(i)).connect_driver(value ? slice({remaining[i], offset}) : remaining[i]);
    }
    auto out = mux.create_driver_pin(0);
    gu::set_ubits(out, run);
    return {out, 0, guard};
  }

  Write trace(Pin data, int offset) {
    const Write leaf{data, offset};
    if (data == q) {
      return {data, offset, {}, offset == dest};
    }
    // Bound work on reconvergent DAGs. An opaque subtree remains intact.
    if (--budget < 0 || data.is_invalid() || data.is_const() || gu::is_graph_input_pin(data)) {
      return leaf;
    }
    const auto node = data.get_master_node();
    const auto op = gu::type_op_of(node);
    if (gu::has_runtime_check(node)) {
      return leaf;
    }
    if (op == Ntype_op::Get_mask || op == Ntype_op::Set_mask) {
      const auto range = gu::bit_range(node);
      if (!range) {
        return leaf;
      }
      const auto [lo, hi] = *range;
      if (op == Ntype_op::Get_mask) {
        if (offset >= hi - lo) {
          return leaf;
        }
        run = std::min(run, hi - lo - offset);
        return trace(gu::drv_at(node, 0), lo + offset);
      }
      if (offset < lo) {
        run = std::min(run, lo - offset);
      } else if (offset < hi) {
        run = std::min(run, hi - offset);
        return trace(gu::drv_at(node, 4), offset - lo);
      }
      return trace(gu::drv_at(node, 0), offset);
    }
    if (op == Ntype_op::Sext || op == Ntype_op::SRA || op == Ntype_op::SHL) {
      const auto amount = gu::drv_at(node, 1);
      if (!amount.is_const() || !gu::const_of(amount).is_just_i64() || gu::const_of(amount).has_unknowns()) {
        return leaf;
      }
      const auto n = gu::const_of(amount).to_just_i64();
      if (n < 0 || n > INT32_MAX) {
        return leaf;
      }
      if (op == Ntype_op::Sext) {
        if (offset >= n) {
          return leaf;
        }
        run = std::min(run, static_cast<int>(n) - offset);
      } else if (op == Ntype_op::SHL && offset < n) {
        run = std::min(run, static_cast<int>(n) - offset);
        return leaf;
      } else {
        if (op == Ntype_op::SRA && n > INT32_MAX - offset - run) {
          return leaf;
        }
        offset += static_cast<int>(op == Ntype_op::SRA ? n : -n);
      }
      return trace(gu::drv_at(node, 0), offset);
    }
    if (op == Ntype_op::Concat) {
      auto [it, fresh] = concats.try_emplace(node.get_class_index());
      if (fresh) {
        it->second = gu::concat_lanes(node);
      }
      const auto& lanes = it->second;
      const auto lane = std::lower_bound(lanes.begin(), lanes.end(), offset, [](const auto& l, int bit) { return l.offset > bit; });
      if (lane == lanes.end() || offset - lane->offset >= lane->width) {
        return leaf;
      }
      run = std::min(run, lane->width - (offset - lane->offset));
      return trace(lane->value, offset - lane->offset);
    }
    if (op == Ntype_op::Mux || op == Ntype_op::Hotmux) {
      const bool parallel = op == Ntype_op::Hotmux && gu::proven_of(node) == gu::kFormalOnehot;
      const auto limit = parallel ? static_cast<size_t>(budget * 2 + 1) : 3;
      absl::InlinedVector<Pin, 5> pins;
      for (auto sink : node.inp_sorted_pins()) {
        if (pins.size() >= limit || sink.get_port_id() != pins.size() || sink.get_driver_pin().is_invalid()) {
          return leaf;
        }
        pins.push_back(sink.get_driver_pin());
      }
      if (pins.size() > 3 && pins.size() % 2 == 1) {
        return onehot(data, offset, pins);
      }
      if (pins.size() == 3) {
        const auto low = op == Ntype_op::Mux ? 1 : 2;
        return choice(data, offset, pins[0], pins[low], pins[3 - low]);
      }
    }
    return leaf;
  }

  // A partial assignment often leaves the OR of all lanes' write
  // predicates on the word. On a write of this lane that term is true.
  // Keep every other outer condition, including an enclosing load.
  Pin combine(const std::vector<Pin>& outer, Pin update, uint32_t minimum) {
    std::vector<Pin> terms{update};
    for (const auto& term : outer) {
      if (term == update) {
        continue;
      }
      // Keep the shared word predicate available to subthreshold runs.
      if (static_cast<uint32_t>(run) >= minimum && gu::type_op_of(term.get_master_node()) == Ntype_op::Or) {
        const auto inputs = gu::inp_sink_drivers(term.get_master_node());
        if (std::ranges::any_of(inputs, [&](const auto& input) { return input.driver == update; })) {
          continue;
        }
      }
      terms.push_back(term);
    }
    return build.all_of(terms);
  }

public:
  Feedback(hhds::Graph& g, Builder& b) : graph(g), build(b) {}

  void extract(const Node& node, uint32_t minimum) {
    const auto din = gu::get_driver_of_sink_name(node, "din");
    if (din.is_invalid() || din.is_const() || gu::is_graph_input_pin(din)) {
      return;
    }
    const auto reg = eligible(node);
    if (!reg) {
      return;
    }
    const auto enable = gu::get_driver_of_sink_name(node, "enable");
    q = node.get_driver_pin(0);
    concats.clear();
    const int width = static_cast<int>(reg->bits);
    std::vector<gu::Register_write> lanes;
    for (dest = 0; dest < width; dest += run) {
      run = width - dest;
      budget = 64;
      const auto w = trace(din, dest);
      if (run < width && width > 1024) {
        return;  // same split bound as split_register_bits
      }
      if (w.enable.is_invalid()) {
        continue;
      }
      const auto guard = combine(reg->conj, w.enable, minimum);
      if (run == width) {
        auto sink = gu::setup_sink_by_name(node, "din");
        sink.del_sink();
        sink.connect_driver(slice(w));
        set_enable(build, node, {guard});
        return;
      }
      if (lanes.empty()) {
        lanes.reserve(width);
        for (int bit = 0; bit < width; ++bit) {
          lanes.push_back({din, bit, enable});
        }
      }
      for (int bit = 0; bit < run; ++bit) {
        lanes[dest + bit] = {w.data, w.offset + bit, guard};
      }
    }
    if (!lanes.empty()) {
      gu::split_register_lanes(graph, node, width, {}, nullptr, lanes);
    }
  }
};

struct Collapse_counts {
  uint64_t collapsed = 0, duplicates = 0, redundant = 0;
};

// One sweep over the plain Clock_cells of `graph`. True when it changed something.
bool collapse_cells(hhds::Graph& graph, Builder& build, Collapse_counts& counts, const Admit& admit, bool& refused) {
  std::vector<Node> cells;
  for (auto n : graph.body().nodes()) {
    if (!admit_(admit, "clock-gate-collapse-scan")) {
      refused = true;
      return false;
    }
    if (plain_cell(n)) {
      cells.push_back(n);
    }
  }
  bool changed = false;
  // Same clock, same enable set: one gate.
  absl::flat_hash_map<std::pair<hhds::Class_index, Pin_sequence>, Pin> seen;
  for (auto n : cells) {
    if (n.is_invalid()) {
      continue;
    }
    const auto out = n.get_driver_pin(0);
    const auto clk = gu::get_driver_of_sink_name(n, "clk_ref");
    const auto en = gu::get_driver_of_sink_name(n, "en");
    const auto conj = conjuncts_of(en);
    if (out.is_invalid() || !conj) {
      continue;
    }
    // An always-on gate is its clock.
    if (conj->empty()) {
      redirect_readers(out, clk);
      gu::drop_drivers(n);
      n.del_node();
      ++counts.collapsed;
      changed = true;
      continue;
    }
    const auto ctx = context_of(clk);
    std::vector<Pin> rest;
    for (const auto& c : *conj) {
      if (!ctx.ids.contains(pin_id(c))) {
        rest.push_back(c);
      }
    }
    if (rest.empty()) {
      redirect_readers(out, clk);  // the gates above already check everything this one does: it is the gate that drives it
      gu::drop_drivers(n);
      n.del_node();
      ++counts.collapsed;
      changed = true;
      continue;
    }
    if (ctx.gated) {
      // A gate in a row with something new to check: one level from the root clock with every check in a row ANDed. The same
      // function, one clock gate instead of a cascade (a cascade adds clock latency and the gate above may then lose its reader).
      std::vector<Pin> all = ctx.conj;
      all.insert(all.end(), rest.begin(), rest.end());
      auto clk_sink = gu::setup_sink_by_name(n, "clk_ref");
      clk_sink.del_sink();
      ctx.root.connect_sink(clk_sink);
      auto sink = gu::setup_sink_by_name(n, "en");
      sink.del_sink();
      sink.connect_driver(build.all_of(all));
      ++counts.collapsed;
      changed = true;
    } else if (rest.size() < conj->size()) {
      auto sink = gu::setup_sink_by_name(n, "en");
      sink.del_sink();
      sink.connect_driver(build.all_of(rest));
      ++counts.collapsed;
      changed = true;
    }
    const auto final_clk = gu::get_driver_of_sink_name(n, "clk_ref");
    const auto final_conj = conjuncts_of(gu::get_driver_of_sink_name(n, "en"));
    auto key = std::pair{final_clk.get_class_index(), operand_ids(final_conj ? *final_conj : rest)};
    if (const auto it = seen.find(key); it != seen.end()) {
      redirect_readers(out, it->second);
      gu::drop_drivers(n);
      n.del_node();
      ++counts.duplicates;
      changed = true;
    } else {
      seen.emplace(std::move(key), out);
    }
  }
  return changed;
}

// A register on a gated clock does not re-check what the gates above it check.
void drop_implied_enables(hhds::Graph& graph, Builder& build, Collapse_counts& counts, const Admit& admit, bool& refused) {
  for (auto node : graph.body().nodes()) {
    if (!admit_(admit, "clock-gate-implied-scan")) {
      refused = true;
      return;
    }
    if (gu::type_op_of(node) != Ntype_op::Flop) {
      continue;
    }
    const auto clk = gu::get_driver_of_sink_name(node, "clock_pin");
    if (clk.is_invalid() || clk.is_const() || !plain_cell(clk.get_master_node())) {
      continue;
    }
    const auto conj = conjuncts_of(gu::get_driver_of_sink_name(node, "enable"));
    if (!conj || conj->empty()) {
      continue;
    }
    const auto ctx = context_of(clk);
    std::vector<Pin> rest;
    for (const auto& c : *conj) {
      if (!ctx.ids.contains(pin_id(c))) {
        rest.push_back(c);
      }
    }
    if (rest.size() < conj->size()) {
      // Exact with or without a reset: the clock only ticks when every gate above is open, and then the dropped conjuncts hold.
      counts.redundant += conj->size() - rest.size();
      set_enable(build, node, rest);
    }
  }
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Step 2: infer
// ---------------------------------------------------------------------------------------------------------------------------------

struct Context {
  Builder& build;
  const Clock_gate_options& options;
  Clock_gate_stats& stats;
  const Admit& admit;
  std::vector<Parent_move>* moves;
  // A known lane through width-preserving logic, or all lanes after mixing.
  absl::flat_hash_map<uint64_t, std::optional<int>> data_ids{};
  bool refused = false;
};

// Nodes that only these registers' data inputs consume, walking back to the next register, memory, instance, port or constant.
// The walk stops past a few thousand nodes: a cone that large is worth gating whatever shares it.
uint32_t exclusive_cone(const std::vector<Reg*>& group) {
  constexpr uint32_t limit = 4096;
  std::set<uint64_t> regs;
  std::map<uint64_t, Node> cone;
  std::vector<Node> stack;
  const auto leaf = [](const Node& n) {
    if (gu::is_graph_input_pin(n.get_driver_pin(0)) || gu::is_type_const(n)) {
      return true;
    }
    switch (gu::type_op_of(n)) {
      case Ntype_op::Flop      :
      case Ntype_op::Latch     :
      case Ntype_op::Memory    :
      case Ntype_op::Sub       :
      case Ntype_op::Clock_cell: return true;
      default                  : return false;
    }
  };
  for (const auto* r : group) {
    regs.insert(static_cast<uint64_t>(r->node.get_debug_nid()));
    const auto din = gu::get_driver_of_sink_name(r->node, "din");
    if (!din.is_invalid() && !din.is_const()) {
      stack.push_back(din.get_master_node());
    }
  }
  while (!stack.empty() && cone.size() < limit) {
    const auto n = stack.back();
    stack.pop_back();
    const auto id = static_cast<uint64_t>(n.get_debug_nid());
    if (leaf(n) || cone.contains(id)) {
      continue;
    }
    cone.emplace(id, n);
    for (auto sink : n.inp_sorted_pins()) {
      for (const auto& d : sink.get_driver_pins()) {
        if (!d.is_invalid() && !d.is_const()) {
          stack.push_back(d.get_master_node());
        }
      }
    }
  }
  // Drop what something outside the cone also reads, and with it everything only that node justified.
  for (bool changed = true; changed;) {
    changed = false;
    for (auto it = cone.begin(); it != cone.end();) {
      bool shared = false;
      for (auto drv : it->second.out_sorted_pins()) {
        for (auto edge : drv.out_edges()) {
          const auto reader = static_cast<uint64_t>(edge.sink.get_master_node().get_debug_nid());
          if (!cone.contains(reader) && !regs.contains(reader)) {
            shared = true;
          }
        }
      }
      if (shared) {
        it = cone.erase(it);
        changed = true;
      } else {
        ++it;
      }
    }
  }
  return static_cast<uint32_t>(cone.size());
}

// `clk` and `reset_active` are COPIES: callers hand in a register's own `clk`, which this function rewrites as it moves registers.
void gate_level(Context& c, std::vector<Reg*> regs, Pin clk, Pin reset_active, uint32_t level) {
  while (!regs.empty() && !c.refused) {
    // The conjunct covering the most bits (lowest pin id on a tie).
    std::map<uint64_t, std::pair<Pin, uint64_t>> weight;
    for (const auto* r : regs) {
      for (const auto& p : r->conj) {
        if (!c.data_ids.empty() && c.data_ids.contains(pin_id(p))) {
          continue;
        }
        auto& slot = weight[pin_id(p)];
        slot.first = p;
        slot.second += r->bits;
      }
    }
    uint64_t best_id = 0, best_bits = 0;
    for (const auto& [id, slot] : weight) {
      if (slot.second > best_bits) {
        best_id = id;
        best_bits = slot.second;
      }
    }
    if (best_bits < c.options.min_bits || best_bits == 0) {
      return;
    }
    std::vector<Reg*> group, rest;
    for (auto* r : regs) {
      const bool has = std::ranges::any_of(r->conj, [&](const Pin& p) { return pin_id(p) == best_id; });
      (has ? group : rest).push_back(r);
    }
    // Only eligible shared terms go into the gate. A data-only term
    // stays in every register's residual, even when all members share it.
    std::vector<Pin> common = group.front()->conj;
    if (!c.data_ids.empty()) {
      std::erase_if(common, [&](const Pin& p) { return c.data_ids.contains(pin_id(p)); });
    }
    for (const auto* r : group) {
      std::erase_if(common, [&](const Pin& p) { return !std::ranges::any_of(r->conj, [&](const Pin& q) { return pin_id(q) == pin_id(p); }); });
    }
    if (c.options.min_cone > 0 && exclusive_cone(group) < c.options.min_cone) {
      regs = std::move(rest);  // nothing worth skipping: leave this group on its plain enables
      continue;
    }
    if (!admit_(c.admit, "clock-gate-create", 8)) {
      c.refused = true;
      return;
    }
    Pin enable = c.build.all_of(common);
    if (!reset_active.is_invalid()) {
      enable = c.build.either(enable, reset_active);
    }
    // An optional decision already lives on this branch. Factor required
    // terms into its E only, preserving the old gate for any other sinks.
    Pin gclk;
    if (!gu::is_graph_input_pin(clk) && gu::type_op_of(clk.get_master_node()) == Ntype_op::Clock_cell
        && !gu::get_driver_of_sink_name(clk.get_master_node(), "clock_gate_optional_enable").is_invalid()) {
      const auto parent = clk.get_master_node();
      const auto required = gu::get_driver_of_sink_name(parent, "en");
      if (!required.is_invalid() && !const_known_true(required)) {
        enable = c.build.all_of({required, enable});
      }
      gclk = c.build.gate(gu::get_driver_of_sink_name(parent, "clk_ref"), enable, gu::get_driver_of_sink_name(parent, "clock_gate_optional_enable"));
      gu::carry_srcid(parent, gclk.get_master_node());
    } else {
      gclk = c.build.gate(clk, enable);
    }
    ++c.stats.gates;
    std::set<uint64_t> shared;
    for (const auto& p : common) {
      shared.insert(pin_id(p));
    }
    for (auto* r : group) {
      std::erase_if(r->conj, [&](const Pin& p) { return shared.contains(pin_id(p)); });
      if (c.moves) {
        c.moves->push_back({r->node, clk, gu::get_driver_of_sink_name(r->node, "enable"), gclk, common, r->conj});
      }
      r->clk = gclk;
      r->moved = true;
    }
    if (level + 1 < c.options.depth) {
      gate_level(c, group, gclk, reset_active, level + 1);
    }
    regs = std::move(rest);
  }
}

// With only one gating level, a popular qualifier (e.g. resetn) can otherwise consume the whole domain,
// leaving the actual write predicates on D. Group complete enables before looking for common factors.
void gate_domain(Context& ctx, std::vector<Reg*>& regs, Pin reset_active) {
  const auto clk = regs.front()->clk;
  if (ctx.options.depth == 1 && ctx.options.min_cone == 0 && regs.size() > 1) {
    struct Bank {
      std::vector<Reg*> regs;
      Pin_sequence terms;
      uint64_t bits = 0;
    };
    // The conjuncts are already sorted and unique. Visit banks in first-register order, independent of hash order.
    absl::flat_hash_map<Pin_sequence, size_t> indices;
    std::vector<Bank> banks;
    for (auto* r : regs) {
      Pin_sequence terms;
      for (const auto& p : r->conj) {
        if (ctx.data_ids.empty() || !ctx.data_ids.contains(pin_id(p))) {
          terms.push_back(p.get_class_index());
        }
      }
      if (terms.empty()) {
        continue;
      }
      const auto [it, fresh] = indices.try_emplace(terms, banks.size());
      if (fresh) {
        banks.emplace_back().terms = std::move(terms);
      }
      auto& bank = banks[it->second];
      bank.regs.push_back(r);
      bank.bits += r->bits;
    }
    // A small a & b & c word can ride an existing gate for a part of its enable, keeping the rest on D.
    // Joining cannot weaken that gate, and avoids a second gate for the part when several such words
    // remain. The part with the most terms stops the clock most often, so a & b goes before a alone.
    // A very wide enable looks at its single terms only.
    constexpr size_t searched_terms = 8;
    for (size_t at = 0; at < banks.size(); ++at) {
      if (banks[at].bits >= ctx.options.min_bits) {
        continue;
      }
      const auto& terms = banks[at].terms;
      size_t target = banks.size(), target_terms = 0;
      const auto consider = [&](const Pin_sequence& part) {
        const auto it = indices.find(part);
        if (it != indices.end() && banks[it->second].bits >= ctx.options.min_bits && part.size() > target_terms) {
          target = it->second;
          target_terms = part.size();
        }
      };
      if (terms.size() <= searched_terms) {
        for (uint32_t mask = 1; mask + 1 < (uint32_t{1} << terms.size()); ++mask) {  // the proper parts
          if (static_cast<size_t>(std::popcount(mask)) <= target_terms) {
            continue;
          }
          Pin_sequence part;
          for (size_t i = 0; i < terms.size(); ++i) {
            if (mask >> i & 1u) {
              part.push_back(terms[i]);
            }
          }
          consider(part);
        }
      } else {
        for (const auto& term : terms) {
          consider(Pin_sequence{term});
        }
      }
      if (target != banks.size()) {
        auto& regs_of = banks[target].regs;
        regs_of.insert(regs_of.end(), banks[at].regs.begin(), banks[at].regs.end());
      }
    }
    for (auto& bank : banks) {
      if (bank.bits >= ctx.options.min_bits) {
        gate_level(ctx, std::move(bank.regs), clk, reset_active, 0);
        if (ctx.refused) {
          return;
        }
      }
    }
    std::erase_if(regs, [](const Reg* r) { return r->moved; });
  }
  // Smaller banks can still share a factor. Multi-level and cone-based inference start with the broadest factor.
  gate_level(ctx, std::move(regs), clk, reset_active, 0);
}

struct Fill_path {
  Pin data;
  Node origin;
  std::vector<std::pair<Pin, bool>> terms;
  std::string_view unmatched;
};

// Recognize one chain of X choices at a storage boundary. The caller may
// use the terms for an optional gate only when they cover the entire flop.
Fill_path match_fill(const Node& state, Pin input, int32_t width, bool trace) {
  // Pyrope may cast the fill arm, Slang the whole mux. A shorter
  // signed value repeats its sign bit, so the high bits are coupled.
  const auto sext_source = [width](const Node& sext) -> Pin {
    const auto count_pin = gu::drv_at(sext, 1);
    if (count_pin.is_invalid() || !count_pin.is_const()) {
      return {};
    }
    const auto& count = gu::const_of(count_pin);
    if (count.has_unknowns() || !count.is_just_i64() || count.to_just_i64() < width) {
      return {};
    }
    return gu::drv_at(sext, 0);
  };
  // Inspect the literal before extension. Masking it up to the word
  // width replicates a signed X and loses the correlation between bits.
  const auto fill = [&](Pin arm) {
    if (!arm.is_const() && !gu::is_graph_input_pin(arm) && gu::type_op_of(arm.get_master_node()) == Ntype_op::Sext) {
      if (gu::bits_of(arm) < width) {
        return false;
      }
      arm = sext_source(arm.get_master_node());
    }
    if (arm.is_invalid() || !arm.is_const()) {
      return false;
    }
    const auto& c = gu::const_of(arm);
    if (!c.is_numeric() || !c.has_unknowns() || width <= 0) {
      return false;
    }
    const auto pattern = c.to_binary();
    return pattern.size() >= static_cast<size_t>(width) && pattern.find_first_not_of('?', pattern.size() - width) == std::string::npos;
  };
  auto data = input;
  Fill_path result;
  auto& path = result.terms;
  absl::flat_hash_set<hhds::Class_index> visited;
  while (!data.is_invalid() && !data.is_const() && !gu::is_graph_input_pin(data)) {
    const auto mux = data.get_master_node();
    if (trace) {
      livehd::diag::info("pass.enableopt", "optional-clock", "progress")
          .msg("{} ({} bits) data from {} ({} bits), {} conditions", gu::debug_name(state), width, gu::debug_name(mux), gu::bits_of(data), path.size())
          .emit();
    }
    const auto op = gu::type_op_of(mux);
    // Only bypass width adapters that preserve every observed bit.
    if (op == Ntype_op::Get_mask || op == Ntype_op::Sext) {
      if (op == Ntype_op::Get_mask) {
        const auto range = gu::bit_range(mux);
        if (!range || range->first != 0 || range->second < width) {
          break;
        }
      }
      const auto src = op == Ntype_op::Sext ? sext_source(mux) : gu::drv_at(mux, 0);
      if (src.is_invalid() || !visited.insert(mux.get_class_index()).second) {
        break;
      }
      data = src;
      continue;
    }
    if ((op != Ntype_op::Mux && op != Ntype_op::Hotmux) || visited.contains(mux.get_class_index())) {
      break;
    }
    const auto inputs = gu::inp_sink_drivers(mux);
    if (inputs.size() != 3) {
      break;
    }
    // Slang can lower a scalar conditional write to one Hotmux arm
    // and an explicit default. Its value and default are in reverse
    // order from Mux. The size check above excludes multi-arm cases.
    const auto sel = gu::drv_at(mux, 0);
    const auto lo = gu::drv_at(mux, op == Ntype_op::Hotmux ? 2 : 1);
    const auto hi = gu::drv_at(mux, op == Ntype_op::Hotmux ? 1 : 2);
    if (!one_bit(sel) || lo.is_invalid() || hi.is_invalid()) {
      break;
    }
    const bool x_low = fill(lo), x_high = fill(hi);
    if (path.empty()) {
      result.origin = mux;
    }
    if (trace) {
      livehd::diag::info("pass.enableopt", "optional-clock", "progress")
          .msg("{} select {} low {} high {} X-low {} X-high {}", gu::debug_name(state), gu::debug_name(sel.get_master_node()),
               lo.is_const() ? std::string(gu::const_of(lo).to_pyrope()) : gu::debug_name(lo.get_master_node()),
               hi.is_const() ? std::string(gu::const_of(hi).to_pyrope()) : gu::debug_name(hi.get_master_node()), x_low, x_high)
          .emit();
    }
    if (x_low == x_high) {
      const auto partial = [](const Pin& p) { return p.is_const() && gu::const_of(p).is_numeric() && gu::const_of(p).has_unknowns(); };
      if (path.empty() && (x_low || partial(lo) || partial(hi))) {
        result.unmatched = x_low ? "both-arms-unknown" : "partial-unknown";
      }
      break;
    }
    visited.insert(mux.get_class_index());
    path.emplace_back(sel, x_low);
    data = x_low ? hi : lo;
    result.data = data;  // Retain any casts on this arm unless we find another choice below them.
  }
  if (!path.empty() && !data.is_const() && !gu::is_graph_input_pin(data) && visited.contains(data.get_master_node().get_class_index())) {
    result.unmatched = "cyclic-data";
    path.clear();
  }
  if (path.empty()) {
    result.data = input;
  }
  return result;
}

void carry_wiring(const Node& from, const Node& to) {
  gu::carry_srcid(from, to);
  if (gu::has_color(from)) {
    gu::set_color(to, gu::color_of(from));
  }
}

// A lane's permission cannot stop the rest of the word. Rebuild only the
// storage copy, retaining the declared spacing and all other users.
Pin resolve_concat_fills(hhds::Graph& graph, const Node& state, Pin data, bool trace) {
  if (data.is_invalid() || data.is_const() || gu::is_graph_input_pin(data)) {
    return data;
  }
  const auto concat = data.get_master_node();
  if (gu::type_op_of(concat) != Ntype_op::Concat) {
    return data;
  }
  auto lanes = gu::concat_lanes(concat);
  bool changed = false;
  for (auto& lane : lanes) {
    const auto match = match_fill(state, lane.value, lane.width, trace);
    if (!match.terms.empty() && gu::lane_value_bits(match.data) <= lane.width) {
      lane.value = match.data;
      changed = true;
    }
  }
  if (!changed) {
    return data;
  }
  auto copy = gu::create_typed_node(graph, Ntype_op::Concat);
  carry_wiring(concat, copy);
  hhds::Port_id pid = 0;
  for (const auto& lane : lanes) {
    gu::setup_sink_pid(copy, pid++).connect_driver(lane.value);
    gu::setup_sink_pid(copy, pid++).connect_driver(gu::create_const(graph, *Dlop::create_integer(lane.width)));
  }
  auto result = copy.create_driver_pin(0);
  gu::set_ubits(result, gu::concat_total_width(lanes));
  return result;
}

// Synthesis can put a guard on the replacement lane. Simulation can
// instead select between the previous word and an update of that same
// word. Rebuild only changed wiring, once per shared base, without
// touching the original mux, its selector, or other readers.
Pin resolve_fill_lanes(hhds::Graph& graph, const Node& state, const Pin& data, bool trace) {
  const auto op_of
      = [](const Pin& pin) { return pin.is_invalid() || pin.is_const() || gu::is_graph_input_pin(pin) ? Ntype_op::IO : gu::type_op_of(pin.get_master_node()); };
  const auto root = op_of(data);
  if (root != Ntype_op::Set_mask && root != Ntype_op::Mux) {
    return resolve_concat_fills(graph, state, data, trace);
  }
  const auto value_pid = Ntype::get_sink_pid(Ntype_op::Set_mask, "value");
  absl::flat_hash_map<hhds::Class_index, Pin> resolved;
  std::vector<std::pair<Pin, bool>> stack{
      {data, false}
  };
  while (!stack.empty()) {
    const auto [current, finish] = stack.back();
    stack.pop_back();
    const auto node = current.get_master_node();
    const auto op = gu::type_op_of(node);
    const auto key = current.get_class_index();
    if (!finish) {
      auto [it, fresh] = resolved.try_emplace(key);
      if (!fresh) {
        if (it->second.is_invalid()) {
          return data;  // A cycle is not a sequence of stores.
        }
        continue;
      }
      if (op == Ntype_op::Concat) {
        it->second = resolve_concat_fills(graph, state, current, trace);
        continue;
      }
      // Follow only update wiring. Never search arbitrary data cones for X.
      const auto lo = gu::drv_at(node, 1);
      const auto hi = gu::drv_at(node, 2);
      const auto update = [&](const Pin& p) { return op_of(p) == Ntype_op::Set_mask || op_of(p) == Ntype_op::Concat; };
      if (op == Ntype_op::Mux && ((!update(lo) && !update(hi)) || gu::inp_sink_drivers(node).size() != 3)) {
        it->second = current;
        continue;
      }
      stack.emplace_back(current, true);
      auto visit = [&](const Pin& p) {
        if (update(p) || op_of(p) == Ntype_op::Mux) {
          stack.emplace_back(p, false);
        }
      };
      if (op == Ntype_op::Set_mask) {
        visit(gu::drv_at(node, 0));
      } else {
        visit(lo);
        visit(hi);
      }
      continue;
    }
    auto inputs = gu::inp_sink_drivers(node);
    bool changed = false;
    for (auto& edge : inputs) {
      const auto pid = edge.sink.get_port_id();
      auto& driver = edge.driver;
      if (op == Ntype_op::Set_mask && pid == value_pid) {
        if (const auto range = gu::bit_range(node)) {
          const auto match = match_fill(state, driver, range->second - range->first, trace);
          changed |= driver != match.data;
          driver = match.data;
        }
      } else if ((op == Ntype_op::Set_mask && pid == 0) || (op == Ntype_op::Mux && (pid == 1 || pid == 2))) {
        if (driver.is_const() || gu::is_graph_input_pin(driver)) {
          continue;
        }
        if (const auto it = resolved.find(driver.get_class_index()); it != resolved.end()) {
          changed |= driver != it->second;
          driver = it->second;
        }
      }
    }
    auto& result = resolved.at(key);
    result = current;
    if (changed && gu::bits_of(current) > 0) {
      auto copy = gu::create_typed_node(graph, op);
      carry_wiring(node, copy);
      for (const auto& edge : inputs) {
        copy.create_sink_pin(edge.sink.get_port_id()).connect_driver(edge.driver);
      }
      result = copy.create_driver_pin(0);
      if (gu::is_unsign(current)) {
        gu::set_ubits(result, gu::bits_of(current));
      } else {
        gu::set_sbits(result, gu::bits_of(current));
      }
    }
  }
  return resolved.at(data.get_class_index());
}

struct Fill_sink {
  Node state;
  hhds::Port_id pid;
  int32_t bits;
};

void collect_memory_writes(const Node& memory, std::vector<Fill_sink>& sinks) {
  const auto number = [&](std::string_view name) -> int64_t {
    const auto p = gu::get_driver_of_sink_name(memory, name);
    if (p.is_invalid() || !p.is_const()) {
      return -1;
    }
    const auto& n = gu::const_of(p);
    return n.is_just_i64() && !n.has_unknowns() ? n.to_just_i64() : -1;
  };
  const auto type = number("type");
  const auto bits = number("bits");
  if ((type != 0 && type != 1) || bits <= 0 || bits > INT32_MAX) {
    return;  // A clockless array (type 2) is combinational data.
  }
  const auto din = Ntype::get_sink_pid(Ntype_op::Memory, "din");
  const auto rdport = Ntype::get_sink_pid(Ntype_op::Memory, "rdport");
  for (auto sink : memory.inp_sorted_pins()) {
    const auto pid = sink.get_port_id();
    if (pid % Ntype::Memory_port_stride == din) {
      const auto read = gu::drv_at(memory, pid - din + rdport);
      if (read.is_invalid() || read.is_known_false()) {
        sinks.push_back({memory, pid, static_cast<int32_t>(bits)});
      }
    }
  }
  const auto update = Ntype::get_sink_pid(Ntype_op::Memory, "update");
  if (!gu::drv_at(memory, update).is_invalid()) {
    const auto size = number("size");
    if (size > 0 && size <= INT32_MAX / bits) {
      sinks.push_back({memory, update, static_cast<int32_t>(size * bits)});
    }
  }
}

void remove_optional(Node gate) {
  gu::setup_sink_by_name(gate, "clock_gate_optional_enable").del_sink();
  if (plain_cell(gate) && gu::get_driver_of_sink_name(gate, "en").is_invalid()) {
    const auto out = gate.get_driver_pin(0);
    if (!out.is_invalid()) {
      redirect_readers(out, gu::get_driver_of_sink_name(gate, "clk_ref"));
    }
    gu::drop_drivers(gate);
    gate.del_node();
  }
}

}  // namespace

bool bypass_optional_group(hhds::Graph& graph, std::span<const std::string_view> registers) {
  const std::set<std::string_view> names(registers.begin(), registers.end());
  if (names.empty() || names.contains("") || names.size() != registers.size()) {
    return false;
  }
  Pin output;
  std::set<std::string> matched;
  for (auto node : graph.body().nodes()) {
    if (gu::type_op_of(node) != Ntype_op::Flop) {
      continue;
    }
    const auto name = gu::wire_name(node.get_driver_pin(0));
    if (!names.contains(name)) {
      continue;
    }
    const auto clock = gu::get_driver_of_sink_name(node, "clock_pin");
    if (!matched.insert(name).second || clock.is_invalid() || clock.is_const() || (!output.is_invalid() && output != clock)) {
      return false;
    }
    output = clock;
  }
  if (matched.size() != names.size()) {
    return false;
  }
  const auto gate = output.get_master_node();
  if (gu::type_op_of(gate) != Ntype_op::Clock_cell || output != gate.get_driver_pin(0)
      || gu::get_driver_of_sink_name(gate, "clock_gate_optional_enable").is_invalid()) {
    return false;
  }
  // Every matched flop accounts for one distinct clock sink. A larger
  // fanout would silently bypass another bank or a derived clock too.
  if (output.out_edges().size() != matched.size()) {
    return false;
  }
  diag::outcome("pass.synth", "optional-clock-map", "progress")
      .at(gu::source_span_of(gate))
      .msg("module={} gate={} words={} action=bypass reason=selected-group", graph.get_name(), gate.get_debug_nid(), matched.size())
      .emit();
  remove_optional(gate);
  return true;
}

void translate_fills(hhds::Graph& graph, Fill_mode mode) {
  if (mode == Fill_mode::Off) {
    return;
  }
  std::vector<Fill_sink> sinks;
  std::vector<Node> bypass;
  std::vector<Node> split_words;
  for (auto node : graph.body().nodes()) {
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Flop || op == Ntype_op::Latch) {
      if (const auto bits = gu::bits_of(node.get_driver_pin(0)); bits > 0) {
        sinks.push_back({node, Ntype::get_sink_pid(op, "din"), bits});
      }
    } else if (op == Ntype_op::Memory) {
      collect_memory_writes(node, sinks);
    } else if (mode == Fill_mode::Bypass && op == Ntype_op::Clock_cell && !gu::get_driver_of_sink_name(node, "clock_gate_optional_enable").is_invalid()) {
      bypass.push_back(node);
    }
  }
  // The compile cache replays decisions even when -d is added to a warm
  // invocation. Record each choice once and keep the traversal trace opt-in.
  uint64_t kept = 0, groups = 0, bypassed = 0, unmatched = 0;
  // An imported lg: may already carry the choice as a clock pin instead
  // of an X arm on D. Drop P only, preserving the parent and required E.
  for (auto gate : bypass) {
    diag::outcome("pass.enableopt", "optional-clock-decision", "progress")
        .at(gu::source_span_of(gate))
        .msg("module={} gate={} action=bypass reason=imported-group", graph.get_name(), gate.get_debug_nid())
        .emit();
    remove_optional(gate);
  }
  Builder build(graph);
  absl::flat_hash_map<std::pair<hhds::Class_index, hhds::Class_index>, Pin> shared;
  const bool trace = livehd::diag::enabled("pass.enableopt", "optional-clock");
  for (const auto& [state, pid, width] : sinks) {
    const auto input = gu::drv_at(state, pid);
    if (input.is_invalid()) {
      continue;
    }
    const auto op = gu::type_op_of(state);
    const auto match = match_fill(state, input, width, trace);
    const auto& path = match.terms;
    const auto decision = [&](std::string_view action, std::string_view reason, Pin gate = {}) {
      auto span = gu::source_span_of(match.origin);
      if (span.file.empty()) {
        span = gu::source_span_of(state);
      }
      auto name = op == Ntype_op::Memory ? gu::debug_name(state) : gu::wire_name(state.get_driver_pin(0));
      if (op == Ntype_op::Memory) {
        name += pid == Ntype::get_sink_pid(op, "update") ? ".update" : ".din[" + std::to_string(pid / Ntype::Memory_port_stride) + "]";
      }
      diag::outcome("pass.enableopt", "optional-clock-decision", "progress")
          .at(std::move(span))
          .msg("module={} register={} bits={} action={} reason={} gate={}", graph.get_name(), name, width, action, reason,
               gate.is_invalid() ? "-" : std::to_string(gate.get_master_node().get_debug_nid()))
          .emit();
    };
    if (!match.unmatched.empty()) {
      ++unmatched;
      decision("unmatched", match.unmatched);
      continue;
    }
    const auto data = resolve_fill_lanes(graph, state, match.data, trace);
    if (data == input) {
      continue;
    }
    // Reconnect this sink only. A shared mux may have observable users.
    auto din = state.try_get_sink_pin(pid);
    din.del_sink(input);
    data.connect_sink(din);
    if (op != Ntype_op::Flop || path.empty() || mode == Fill_mode::Bypass) {
      ++bypassed;
      decision("bypass", op == Ntype_op::Memory ? "memory-write" : op == Ntype_op::Latch ? "latch" : path.empty() ? "partial-word" : "requested");
      continue;
    }
    const auto& flop = state;
    std::string_view reason;
    const auto reg = eligible(flop, &reason);
    if (trace) {
      livehd::diag::info("pass.enableopt", "optional-clock", "progress").msg("{} gate eligible {}", gu::debug_name(flop), reg.has_value()).emit();
    }
    if (!reg) {
      ++bypassed;
      decision("bypass", reason);
      continue;
    }
    auto root = reg->clk;
    Pin required;
    if (!gu::is_graph_input_pin(root)) {
      const auto parent = root.get_master_node();
      if (!plain_cell(parent)) {
        ++bypassed;
        decision("bypass", "unsupported-parent");
        continue;
      }
      required = gu::get_driver_of_sink_name(parent, "en");
      root = gu::get_driver_of_sink_name(parent, "clk_ref");
      if (!gu::is_graph_input_pin(root)) {
        ++bypassed;
        decision("bypass", "nested-parent");
        continue;
      }
    }
    std::vector<Pin> terms;
    for (const auto& [select, positive] : path) {
      terms.push_back(positive ? select : build.negated(select));
    }
    auto optional = build.all_of(terms);
    if (!reg->reset.is_invalid()) {
      optional = build.either(optional, reg->negreset ? build.negated(reg->reset) : reg->reset);
    }
    Pin selected;
    bool created = true;
    if (mode == Fill_mode::Split || mode == Fill_mode::Bits) {
      selected = build.gate(root, required, optional);
    } else {
      const auto key = std::pair{reg->clk.get_class_index(), optional.get_class_index()};
      auto [it, fresh] = shared.try_emplace(key);
      created = fresh;
      if (fresh) {
        it->second = build.gate(root, required, optional);
      }
      selected = it->second;
    }
    auto clock = gu::setup_sink_by_name(flop, "clock_pin");
    clock.del_sink();
    selected.connect_sink(clock);
    if (created) {
      // The group points to the first matched mux. Each member's decision
      // below still carries its own source location.
      const auto cell = selected.get_master_node();
      gu::carry_srcid(flop, cell);
      gu::carry_srcid(match.origin, cell);
    }
    ++kept;
    groups += created;
    if (mode == Fill_mode::Bits && width > 1) {
      split_words.push_back(flop);
    } else {
      decision("keep", mode == Fill_mode::Split || mode == Fill_mode::Bits ? "split" : created ? "new" : "shared", selected);
    }
  }
  // Finish using the builder's cached data cones before replacing any Q.
  // A word may be read by its own guard or another word's guard.
  for (auto flop : split_words) {
    const auto name = gu::wire_name(flop.get_driver_pin(0));
    const auto output = gu::get_driver_of_sink_name(flop, "clock_pin");
    const auto gate = output.get_master_node();
    const auto lanes = gu::split_register_bits(graph, flop);
    if (lanes.empty()) {
      diag::outcome("pass.enableopt", "optional-clock-decision", "progress")
          .at(gu::source_span_of(gate))
          .msg("module={} register={} action=keep reason=unsplit-word gate={}", graph.get_name(), name, gate.get_debug_nid())
          .emit();
      continue;
    }
    const auto root = gu::get_driver_of_sink_name(gate, "clk_ref");
    const auto required = gu::get_driver_of_sink_name(gate, "en");
    const auto optional = gu::get_driver_of_sink_name(gate, "clock_gate_optional_enable");
    for (size_t bit = 0; bit < lanes.size(); ++bit) {
      auto branch = output;
      if (bit) {
        branch = build.gate(root, required, optional);
        gu::carry_srcid(gate, branch.get_master_node());
        auto sink = gu::setup_sink_by_name(lanes[bit].get_master_node(), "clock_pin");
        sink.del_sink(output);
        branch.connect_sink(sink);
        ++groups;
      }
      diag::outcome("pass.enableopt", "optional-clock-decision", "progress")
          .at(gu::source_span_of(gate))
          .msg("module={} register={} bits=1 action=keep reason=split-bit gate={}", graph.get_name(), gu::wire_name(lanes[bit]),
               branch.get_master_node().get_debug_nid())
          .emit();
    }
  }
  if (kept || bypassed || unmatched || !bypass.empty()) {
    diag::outcome("pass.enableopt", "optional-clock-decision", "progress")
        .msg("module={} groups_created={} words_kept={} words_bypassed={} words_unmatched={} imported_groups_bypassed={}", graph.get_name(), groups, kept,
             bypassed, unmatched, bypass.size())
        .emit();
  }
}

std::vector<Pin> inferable_enable_terms(const Node& reg, std::string_view& reason) {
  reason = {};
  if (auto candidate = eligible(reg, &reason)) {
    if (candidate->conj.empty()) {
      reason = "no-write-enable";
    }
    return std::move(candidate->conj);
  }
  return {};
}

std::optional<Clock_gate_stats> collapse_clock_gates(std::span<const std::shared_ptr<hhds::Graph>> definitions, const Admit& admit) {
  Clock_gate_stats stats;
  for (const auto& graph : definitions) {
    if (!graph) {
      continue;
    }
    Builder build(*graph);
    Collapse_counts counts;
    bool refused = false;
    for (int round = 0; round < 4 && collapse_cells(*graph, build, counts, admit, refused) && !refused; ++round) {
    }
    if (!refused) {
      drop_implied_enables(*graph, build, counts, admit, refused);
    }
    if (refused) {
      return std::nullopt;
    }
    stats.collapsed += counts.collapsed;
    stats.duplicates += counts.duplicates;
    stats.redundant += counts.redundant;
  }
  return stats;
}

bool Clock_gate_options::select_data_input(hhds::Graph& graph, std::string_view input) {
  const auto io = graph.get_io();
  if (io->has_input(input) && io->get_bits(input) == 1) {
    data_term = graph.get_input_pin(input);
    data_bit.reset();
    return true;
  }
  const auto open = input.rfind('[');
  if (!input.ends_with(']') || open == std::string_view::npos || open == 0) {
    return false;
  }
  const auto port = input.substr(0, open);
  const auto index = input.substr(open + 1, input.size() - open - 2);
  if (index.empty() || (index.size() > 1 && index.front() == '0') || index.front() == '-') {
    return false;
  }
  int bit = 0;
  const auto [end, error] = std::from_chars(index.data(), index.data() + index.size(), bit);
  if (error != std::errc{} || end != index.data() + index.size() || !io->has_input(port) || io->get_bits(port) <= 1
      || static_cast<uint32_t>(bit) >= io->get_bits(port)) {
    return false;
  }
  data_term = graph.get_input_pin(port);
  data_bit = bit;
  return true;
}

static std::optional<Clock_gate_stats> factor(std::span<const std::shared_ptr<hhds::Graph>> definitions, const Clock_gate_options& options, const Admit& admit,
                                              std::vector<Parent_move>* moves) {
  auto stats = moves ? std::optional<Clock_gate_stats>{Clock_gate_stats{}} : collapse_clock_gates(definitions, admit);
  if (!stats) {
    return std::nullopt;
  }
  if (options.min_bits == 0) {
    return stats;
  }
  for (const auto& graph : definitions) {
    if (!graph) {
      continue;
    }
    // Work on synthesis' private copy, before the domain census. A split
    // can expose scalar words below the threshold which qualify together.
    // Simulation and parent-clock trials retain their original state handles.
    if (!moves && !options.min_cone) {
      std::vector<Node> words;
      for (auto node : graph->body().nodes()) {
        if (gu::type_op_of(node) == Ntype_op::Flop) {
          words.push_back(node);
        }
      }
      Builder guards(*graph);
      Feedback feedback(*graph, guards);
      for (auto node : words) {
        if (!admit_(admit, "clock-gate-feedback")) {
          return std::nullopt;
        }
        feedback.extract(node, options.min_bits);
      }
    }
    std::vector<Reg> regs;
    for (auto node : graph->body().nodes()) {
      if (!admit_(admit, "clock-gate-scan")) {
        return std::nullopt;
      }
      if (auto r = eligible(node); r && !r->conj.empty() && (!moves || gu::is_graph_input_pin(r->clk))) {
        regs.push_back(std::move(*r));
      }
    }
    // One domain: the same clock net and the same synchronous reset behavior.
    using Domain = std::tuple<uint64_t, std::optional<uint64_t>, bool>;
    absl::flat_hash_map<Domain, size_t> domain_indices;
    std::vector<std::pair<std::string, std::vector<Reg*>>> domains;
    for (auto& r : regs) {
      const auto clk = pin_id(r.clk);
      const auto reset = r.reset.is_invalid() ? std::nullopt : std::optional{pin_id(r.reset)};
      const auto [it, added] = domain_indices.try_emplace(Domain{clk, reset, reset && r.negreset}, domains.size());
      if (added) {
        // Gate creation and budget admission follow the original lexical order of domains.
        auto order = std::to_string(clk) + '/' + (reset ? std::to_string(*reset) + (r.negreset ? "n" : "p") : "-");
        domains.emplace_back(std::move(order), std::vector<Reg*>{});
      }
      domains[it->second].second.push_back(&r);
    }
    std::ranges::sort(domains, {}, &decltype(domains)::value_type::first);
    Builder build(*graph);
    Context ctx{build, options, *stats, admit, moves};
    if (!options.data_term.is_invalid() && options.data_term.get_graph() == graph.get()) {
      // This opt-in trial moves complete conjuncts back to D. Follow the
      // selected input through logic once, retaining the original terms
      // (including their polarity) at every level of inference. An enable
      // derived from a register's Q belongs to a different timing path.
      absl::InlinedVector<Pin, 16> pending{options.data_term};
      ctx.data_ids.emplace(pin_id(options.data_term), options.data_bit);
      while (!pending.empty()) {
        const auto pin = pending.back();
        pending.pop_back();
        const auto lane = ctx.data_ids.at(pin_id(pin));
        for (const auto& edge : pin.out_edges()) {
          if (!admit_(admit, "clock-gate-data-input")) {
            return std::nullopt;
          }
          const auto node = edge.sink.get_master_node();
          const auto op = gu::type_op_of(node);
          if (!gu::is_computed_comb_op(op)) {
            continue;
          }
          const auto out = node.get_driver_pin(0);
          if (out.is_invalid()) {
            continue;
          }
          std::optional<int> next;
          if (lane && op == Ntype_op::Get_mask && edge.sink.get_port_id() == 0) {
            if (const auto range = gu::bit_range(node)) {
              if (*lane < range->first || *lane >= range->second) {
                continue;
              }
              next = *lane - range->first;
            }
          } else if (lane && (op == Ntype_op::Not || op == Ntype_op::And || op == Ntype_op::Or || op == Ntype_op::Xor) && gu::bits_of(pin) > 0
                     && gu::bits_of(pin) == gu::bits_of(out)) {
            next = lane;
          }
          // If paths reconverge at different positions or a cell mixes
          // lanes, keep the whole term on D. Each pin widens at most once.
          const auto [it, inserted] = ctx.data_ids.try_emplace(pin_id(out), next);
          if (!inserted) {
            if (!it->second || it->second == next) {
              continue;
            }
            it->second.reset();
          }
          pending.push_back(out);
        }
      }
      for (const auto& r : regs) {
        if (std::ranges::any_of(r.conj, [&](const Pin& p) { return ctx.data_ids.contains(pin_id(p)); })) {
          stats->data_bits += r.bits;
        }
      }
    }
    for (auto& [key, group] : domains) {
      Pin reset_active;
      if (!group.front()->reset.is_invalid()) {
        reset_active = group.front()->negreset ? build.negated(group.front()->reset) : group.front()->reset;
      }
      gate_domain(ctx, group, reset_active);
      if (ctx.refused) {
        return std::nullopt;
      }
    }
    for (auto& r : regs) {
      if (!r.moved) {
        continue;
      }
      auto sink = gu::setup_sink_by_name(r.node, "clock_pin");
      sink.del_sink();
      r.clk.connect_sink(sink);
      if (r.conj.empty()) {
        ++stats->enables;
      }
      set_enable(build, r.node, r.conj);
      ++stats->registers;
      stats->bits += r.bits;
    }
  }
  return stats;
}

std::optional<Clock_gate_stats> infer_clock_gates(std::span<const std::shared_ptr<hhds::Graph>> definitions, const Clock_gate_options& options,
                                                  const Admit& admit) {
  return factor(definitions, options, admit, nullptr);
}

std::optional<std::vector<Parent_move>> factor_input_clocks(const std::shared_ptr<hhds::Graph>& graph, uint32_t min_bits, const Admit& admit,
                                                            std::string_view data_input) {
  std::vector<Parent_move> moves;
  Clock_gate_options options{.min_bits = min_bits, .depth = 1};
  if (!graph || (!data_input.empty() && !options.select_data_input(*graph, data_input))) {
    return std::nullopt;
  }
  if (!factor({&graph, 1}, options, admit, &moves)) {
    return std::nullopt;
  }
  return moves;
}

Leaf_kind classify_leaf(const hhds::Graph& graph) {
  const auto io = graph.get_io();
  if (!io || io->get_output_pin_decls().empty()) {
    return Leaf_kind::none;
  }
  absl::flat_hash_set<Node> state;
  for (const auto node : graph.body().nodes()) {
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Sub || op == Ntype_op::Memory) {
      return Leaf_kind::none;
    }
    if (gu::is_type_register(node)) {
      state.insert(node);
    }
  }
  if (state.empty()) {
    return Leaf_kind::none;
  }
  absl::flat_hash_set<Node> sampled;
  Leaf_kind kind = Leaf_kind::latch;
  for (const auto& port : io->get_output_pin_decls()) {
    const auto drivers = graph.get_output_pin(port.name).get_driver_pins();
    if (drivers.size() != 1 || port.bits > 1) {
      return Leaf_kind::none;
    }
    const auto gate = clock_source(drivers.front());
    if (!one_bit(gate) || gu::type_op_of(gate.get_master_node()) != Ntype_op::And) {
      return Leaf_kind::none;
    }
    Pin clk, q;
    for (const auto& input : gu::inp_sink_drivers(gate.get_master_node())) {
      if (const_known_true(input.driver) && gu::const_of(input.driver).bit_test(0)) {
        continue;
      }
      const auto p = clock_source(input.driver);
      if (!one_bit(p)) {
        return Leaf_kind::none;
      }
      if (gu::is_graph_input_pin(p) && clk.is_invalid()) {
        clk = p;
      } else if (!gu::is_graph_input_pin(p) && q.is_invalid() && p.get_port_id() == 0 && state.contains(p.get_master_node())) {
        q = p;
      } else {
        return Leaf_kind::none;
      }
    }
    if (clk.is_invalid() || q.is_invalid()) {
      return Leaf_kind::none;
    }
    const auto node = q.get_master_node();
    const auto op = gu::type_op_of(node);
    if (op != Ntype_op::Latch && op != Ntype_op::Flop) {
      return Leaf_kind::none;
    }
    if (clock_source(gu::get_driver_of_sink_name(node, op == Ntype_op::Latch ? "enable" : "clock_pin"), true) != clk) {
      return Leaf_kind::none;
    }
    sampled.insert(node);
    if (op == Ntype_op::Flop) {
      kind = Leaf_kind::flop;
    }
  }
  return sampled.size() == state.size() ? kind : Leaf_kind::none;
}

}  // namespace livehd::clock_gate
