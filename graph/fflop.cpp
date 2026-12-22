// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "fflop.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <format>
#include <functional>
#include <string>
#include <string_view>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attr_carry.hpp"
#include "cell.hpp"
#include "debug_env.hpp"
#include "diag.hpp"
#include "hhds/attrs/name.hpp"
#include "hlop/dlop.hpp"
#include "inline_sub.hpp"
#include "latch_contract.hpp"
#include "node_util.hpp"

namespace livehd::fflop {

namespace gu = livehd::graph_util;

namespace {

bool all_digits(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool all_hex(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); });
}

// "fflop_p3__k030111a6194fca52" -> "fflop_p3"; "file.fflop" -> "fflop".
std::string_view entity_of(std::string_view n) {
  if (const auto k = n.rfind("__k"); k != std::string_view::npos && all_hex(n.substr(k + 3))) {
    n = n.substr(0, k);
  }
  if (const auto d = n.rfind('.'); d != std::string_view::npos) {
    n = n.substr(d + 1);
  }
  return n;
}

bool contains_fluid(std::string_view s) {
  constexpr std::string_view key = "fluid";
  for (size_t i = 0; i + key.size() <= s.size(); ++i) {
    bool hit = true;
    for (size_t j = 0; j < key.size() && hit; ++j) {
      const char c = s[i + j];
      hit = (c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c) == key[j];
    }
    if (hit) {
      return true;
    }
  }
  return false;
}

enum class Role { none, clk, reset, clear, din, din_valid, q_retry, q, q_valid, din_retry };

bool is_leaf_of(std::string_view name, std::string_view base) {
  return name == base || (name.size() > base.size() && name.starts_with(base) && name[base.size()] == '.');
}

Role input_role(std::string_view n) {
  if (n == "clk" || n == "clock") {
    return Role::clk;
  }
  if (n == "reset") {
    return Role::reset;
  }
  if (n == "clear") {
    return Role::clear;
  }
  if (n == "dinValid" || n == "din_valid" || n == "fflop_din_valid") {
    return Role::din_valid;
  }
  if (n == "qRetry" || n == "q_retry" || n == "fflop_q_retry") {
    return Role::q_retry;
  }
  if (is_leaf_of(n, "din") || is_leaf_of(n, "___fsdin") || is_leaf_of(n, "fflop_din")) {
    return Role::din;
  }
  return Role::none;
}

Role output_role(std::string_view n) {
  if (n == "qValid" || n == "q_valid" || n == "fflop_dout_valid") {
    return Role::q_valid;
  }
  if (n == "dinRetry" || n == "din_retry" || n == "fflop_din_retry") {
    return Role::din_retry;
  }
  if (is_leaf_of(n, "q") || is_leaf_of(n, "___fsq") || is_leaf_of(n, "fflop_dout")) {
    return Role::q;
  }
  return Role::none;
}

hhds::Pin_class drv0(const hhds::Node_class& n, int32_t bits) {
  auto p = n.create_driver_pin(0);
  gu::set_bits(p, bits);
  gu::set_unsign(p);
  return p;
}

hhds::Pin_class make_const(hhds::Graph& g, int64_t v) { return gu::create_const(g, *Dlop::create_integer(v)); }

// a == 0, 1 bit.
hhds::Pin_class is_zero(hhds::Graph& g, const hhds::Pin_class& a) {
  auto n = gu::create_typed_node(g, Ntype_op::EQ);
  a.connect_sink(gu::setup_sink_pid(n, 0));
  make_const(g, 0).connect_sink(gu::setup_sink_pid(n, 0));
  return drv0(n, 1);
}

hhds::Pin_class gate(hhds::Graph& g, Ntype_op op, std::initializer_list<hhds::Pin_class> ins) {
  auto n = gu::create_typed_node(g, op);
  for (const auto& p : ins) {
    p.connect_sink(gu::setup_sink_pid(n, 0));
  }
  return drv0(n, 1);
}

hhds::Node_class make_flop(hhds::Graph& g, const std::string& name, int32_t bits) {
  auto f = gu::create_typed_node(g, Ntype_op::Flop);
  f.attr(hhds::attrs::name).set(name);
  drv0(f, bits);
  return f;
}

}  // namespace

std::string def_family(std::string_view def_name) {
  const auto n = entity_of(def_name);
  if (n == "fflop" || (n.starts_with("fflop_p") && all_digits(n.substr(7)))) {
    return "fflop";
  }
  if (def_name.find("___fstage_") != std::string_view::npos) {
    return "fstage";
  }
  if (def_name.find("___fflop_") != std::string_view::npos) {
    return "pfflop";  // a Pyrope fluid stage of a `fflop=true` lambda
  }
  if (contains_fluid(n)) {
    return "fluid";  // a candidate by name: collapsed only after a behaviour check
  }
  return {};
}

namespace {
std::shared_ptr<hhds::Graph> flat_body(hhds::GraphIO& io);
std::function<hhds::Graph*(hhds::Gid)>& cell_resolver() {
  static std::function<hhds::Graph*(hhds::Gid)> r;
  return r;
}
}  // namespace

void set_cell_resolver(std::function<hhds::Graph*(hhds::Gid)> resolver) { cell_resolver() = std::move(resolver); }

std::optional<Def_ports> fluid_flop_def(hhds::GraphIO& io, std::string* why, bool allow_latch) {
  const auto refuse = [&](std::string r) -> std::optional<Def_ports> {
    if (why != nullptr) {
      *why = std::move(r);
    }
    return std::nullopt;
  };
  if (def_family(io.get_name()).empty() && !allow_latch) {
    return refuse("not a fluid flop module name (fflop, fflop_p<N>, ___fstage_*, ___fflop_*, *fluid*)");
  }
  Def_ports d;
  for (const auto& p : io.get_input_pin_decls()) {
    switch (input_role(p.name)) {
      case Role::clk      : d.clk = p.port_id; break;
      case Role::reset    : d.reset = p.port_id; break;
      case Role::clear    : d.clear = p.port_id; break;
      case Role::din_valid: d.din_valid = p.port_id; break;
      case Role::q_retry  : d.q_retry = p.port_id; break;
      case Role::din      : d.din.emplace_back(p.port_id, p.bits); break;
      default             : return refuse(std::format("input '{}' is not a fluid flop port", p.name));
    }
  }
  for (const auto& p : io.get_output_pin_decls()) {
    switch (output_role(p.name)) {
      case Role::q_valid  : d.q_valid = p.port_id; break;
      case Role::din_retry: d.din_retry = p.port_id; break;
      case Role::q        : d.q.emplace_back(p.port_id, p.bits); break;
      default             : return refuse(std::format("output '{}' is not a fluid flop port", p.name));
    }
  }
  if (d.clk == hhds::Port_invalid || d.din_valid == hhds::Port_invalid || d.q_retry == hhds::Port_invalid || d.q_valid == hhds::Port_invalid
      || d.din_retry == hhds::Port_invalid || d.din.empty() || d.q.empty()) {
    return refuse("missing one of clk, din, dinValid, qRetry, q, qValid, dinRetry");
  }
  const auto by_pid = [](const auto& a, const auto& b) { return a.first < b.first; };
  std::sort(d.din.begin(), d.din.end(), by_pid);
  std::sort(d.q.begin(), d.q.end(), by_pid);
  uint32_t din_bits = 0;
  for (const auto& [pid, b] : d.din) {
    if (b == 0) {
      return refuse("a din port has no declared width");
    }
    din_bits += b;
  }
  for (const auto& [pid, b] : d.q) {
    if (b == 0) {
      return refuse("a q port has no declared width");
    }
    d.bits += b;
  }
  if (din_bits != d.bits || d.din.size() != d.q.size()) {
    return refuse("din and q differ in shape");
  }
  auto body = io.get_graph();
  if (!body) {
    return refuse("no body");
  }
  int flops = 0;
  bool subs = false;
  for (auto n : body->body().nodes()) {
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Flop) {
      ++flops;
    } else if (op == Ntype_op::Latch && allow_latch) {
      ++flops;  // a latch-based retry stage: the behaviour check decides
    } else if (op == Ntype_op::Sub && allow_latch) {
      subs = true;  // a netlist body of library cells: counted flattened below
    } else if (op == Ntype_op::Latch || op == Ntype_op::Memory || op == Ntype_op::Fflop || op == Ntype_op::Sub) {
      return refuse(std::format("the body holds a {}", Ntype::get_name(op)));
    }
  }
  if (subs) {
    auto flat = flat_body(io);
    if (!flat) {
      return refuse("the body's instances cannot be flattened");
    }
    flops = 0;
    for (auto n : flat->body().nodes()) {
      const auto op = gu::type_op_of(n);
      if (op == Ntype_op::Flop || op == Ntype_op::Latch) {
        ++flops;
      } else if (op == Ntype_op::Memory || op == Ntype_op::Fflop || op == Ntype_op::Sub) {
        std::string what{Ntype::get_name(op)};
        if (op == Ntype_op::Sub) {
          what += std::format(" (gid {})", n.get_subnode_gid());
          if (auto sio = n.get_subnode_io()) {
            what += std::format(" {}", sio->get_name());
          }
        }
        return refuse(std::format("the flattened body holds a {}", what));
      }
    }
  }
  if (flops < 2) {
    return refuse("the body holds fewer than two state elements");
  }
  return d;
}

namespace {

// The Fflop cell of `d` in `g`, its sinks driven by drv_of(port) (an unbound
// port stays open), named `name` when not empty. `out` maps each output port of
// the def to the pin carrying it: qValid, dinRetry, and each q leaf (MSB leaf
// first), a slice of the cell's bus when q is a tuple held in leaves.
struct Cell_outs {
  hhds::Node_class node;
  absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> out;
};

Cell_outs make_cell(hhds::Graph& g, const Def_ports& d, const std::function<hhds::Pin_class(hhds::Port_id)>& drv_of, const std::string& name) {
  auto f = gu::create_typed_node(g, Ntype_op::Fflop);
  if (!name.empty()) {
    f.attr(hhds::attrs::name).set(name);
  }
  const auto hook = [&](hhds::Port_id pid, std::string_view pin) {
    if (pid == hhds::Port_invalid) {
      return;
    }
    if (auto dr = drv_of(pid); !dr.is_invalid()) {
      dr.connect_sink(gu::setup_sink_by_name(f, pin));
    }
  };
  hook(d.clk, "clock_pin");
  hook(d.reset, "reset_pin");
  hook(d.clear, "flush");
  hook(d.din_valid, "valid");
  hook(d.q_retry, "stop");
  if (d.din.size() == 1) {
    hook(d.din.front().first, "din");
  } else {
    auto cat = gu::create_typed_node(g, Ntype_op::Concat);
    hhds::Port_id lane = 0;
    for (const auto& [pid, b] : d.din) {
      auto dr = drv_of(pid);
      (dr.is_invalid() ? make_const(g, 0) : dr).connect_sink(cat.create_sink_pin(lane));
      make_const(g, b).connect_sink(cat.create_sink_pin(lane + 1));
      lane += 2;
    }
    drv0(cat, static_cast<int32_t>(d.bits)).connect_sink(gu::setup_sink_by_name(f, "din"));
  }
  auto q = f.create_driver_pin(q_pid);
  auto qv = f.create_driver_pin(qvalid_pid);
  auto dr = f.create_driver_pin(dinretry_pid);
  gu::set_bits(q, static_cast<int32_t>(d.bits));
  gu::set_unsign(q);
  gu::set_bits(qv, 1);
  gu::set_unsign(qv);
  gu::set_bits(dr, 1);
  gu::set_unsign(dr);
  Cell_outs c{f, {}};
  c.out[d.q_valid] = qv;
  c.out[d.din_retry] = dr;
  int hi = static_cast<int>(d.bits);
  for (const auto& [pid, b] : d.q) {
    const int lo = hi - static_cast<int>(b);
    if (d.q.size() == 1) {
      c.out[pid] = q;
    } else {
      auto s = gu::create_get_mask(g, q, lo, hi).create_driver_pin(0);
      gu::set_bits(s, hi - lo);
      gu::set_unsign(s);
      c.out[pid] = s;
    }
    hi = lo;
  }
  return c;
}

// collapse_instances, plain (`verify` null: the name families, flop bodies) or
// checked (also "fluid" in the def or instance name, latch bodies, and the def
// must pass `verify`).
// A flattened scratch copy of `io`'s body (candidate_graph without registers:
// the def's ports as graph inputs/outputs, every instance with a body inlined),
// so the analyses below see through library cells and nested modules (a netlist
// stage of DFF cells with an inverter on the clock). Memoized per def for one
// collapse call (flat_body_reset); null when it cannot be built.
absl::flat_hash_map<hhds::Gid, std::shared_ptr<hhds::Graph>>& flat_memo() {
  static absl::flat_hash_map<hhds::Gid, std::shared_ptr<hhds::Graph>> m;
  return m;
}
void flat_body_reset() { flat_memo().clear(); }
std::shared_ptr<hhds::Graph> flat_body(hhds::GraphIO& io) {
  static hhds::GraphLibrary scratch;
  auto [it, fresh] = flat_memo().try_emplace(io.get_gid());
  if (fresh) {
    if (auto body = io.get_graph()) {
      it->second = candidate_graph(scratch, io, Def_ports{}, body.get());
    } else if (cell_resolver()) {
      if (auto* cell_body = cell_resolver()(io.get_gid())) {
        it->second = candidate_graph(scratch, io, Def_ports{}, cell_body);  // a library cell: its --lib model
      }
    }
  }
  return it->second;
}

// The edge a flop or latch commits on: 1 the rise (a posedge flop, a
// low-transparent latch), 0 the fall (a negedge flop, an inverted-clock flop, a
// high-transparent latch), -1 a data-gated or unresolved one. `clk`, when
// valid, must be the root.
int commit_edge(const hhds::Node_class& n, const hhds::Pin_class& clk = {}) {
  const auto cc = livehd::latch_contract::commit_class_of(n);
  if (!cc || cc->implicit_clock || cc->role != livehd::latch_contract::Net_role::Clock) {
    if (cc && cc->implicit_clock && gu::type_op_of(n) == Ntype_op::Flop) {
      return 1;  // a flop on the module's implicit clock
    }
    return -1;
  }
  if (!clk.is_invalid() && cc->net.get_class_index() != clk.get_class_index()) {
    return -1;
  }
  return cc->rising ? 1 : 0;
}

// A high-transparent latch fed straight by a low-transparent latch: the pair is
// a master-slave posedge flop (its output changes right after the rise).
bool latch_pair_slave(const hhds::Node_class& n) {
  if (gu::type_op_of(n) != Ntype_op::Latch || commit_edge(n) != 0) {
    return false;
  }
  const auto d = gu::get_driver_of_sink_name(n, "din");
  return !d.is_invalid() && gu::type_op_of(d.get_master_node()) == Ntype_op::Latch && commit_edge(d.get_master_node()) == 1;
}

// The inputs of `io`'s body whose value reaches a negedge flop or a latch
// combinationally (through no posedge flop): the inputs a latch / negedge stage
// samples away from the posedge.
absl::flat_hash_set<hhds::Port_id> phase_read_inputs(hhds::GraphIO& io) {
  absl::flat_hash_set<hhds::Port_id> out;
  auto body = flat_body(io);
  if (!body) {
    return out;
  }
  const auto clock_pid = Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin");
  for (const auto& decl : io.get_input_pin_decls()) {
    auto in = body->get_input_pin(decl.name);
    std::vector<hhds::Pin_class> work;
    absl::flat_hash_set<hhds::Class_index> seen;
    bool hit = false;
    for (const auto& e : in.out_edges()) {
      work.push_back(e.sink);
    }
    while (!work.empty() && !hit) {
      auto s = work.back();
      work.pop_back();
      if (gu::is_graph_output_pin(s)) {
        continue;
      }
      auto n = s.get_master_node();
      const auto op = gu::type_op_of(n);
      if (op == Ntype_op::Flop) {
        hit = s.get_port_id() != clock_pid && commit_edge(n) != 1;
        continue;
      }
      if (op == Ntype_op::Latch) {
        hit = commit_edge(n) != 1;  // a low-transparent latch samples at the rise, like a posedge flop
        continue;
      }
      if (op == Ntype_op::Sub || op == Ntype_op::Memory) {
        hit = true;
        continue;
      }
      if (!seen.insert(n.get_class_index()).second) {
        continue;
      }
      for (const auto& e : n.out_edges()) {
        work.push_back(e.sink);
      }
    }
    if (hit) {
      out.insert(decl.port_id);
    }
  }
  return out;
}

// Whether pin `p` changes only right after the posedge: a constant, the reset
// net (assumed synchronous), a posedge flop, an Fflop cell, logic over such
// pins, or an instance output whose driver inside the instance's body is such a
// pin (a body input continues at the instance's driver of that port). A graph
// input, a negedge flop, a latch or a memory is not.
// A flop inside instance bodies (`stack`, innermost last) commits on the rise of
// its clock root; that root is a body input, so follow it out through each
// instance: the net it reaches must be a graph input of the top (the clock), not
// an inverter or other logic. A clock tree buffer on the way is a wire: the
// realized netlist reaches its flops through them.
hhds::Pin_class before_buffers(hhds::Pin_class p) {
  for (int hops = 0; hops < 64 && !p.is_invalid() && !p.is_const() && !gu::is_graph_input_pin(p); ++hops) {
    auto n = p.get_master_node();
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      break;
    }
    auto io = n.get_subnode_io();
    auto body = io ? flat_body(*io) : nullptr;
    if (!body) {
      break;
    }
    hhds::Pin_class inner;
    for (const auto& decl : io->get_output_pin_decls()) {
      if (decl.port_id == p.get_port_id()) {
        inner = body->get_output_pin(decl.name).get_driver_pin();
      }
    }
    // The cell model declares one unsigned bit: the window of bit 0 is that wire.
    while (!inner.is_invalid() && !inner.is_const() && !gu::is_graph_input_pin(inner)) {
      const auto m = inner.get_master_node();
      if (gu::type_op_of(m) != Ntype_op::Get_mask) {
        break;
      }
      const auto lo = gu::get_driver_of_sink_name(m, "lo");
      if (lo.is_invalid() || !lo.is_const() || !gu::const_of(lo).is_known_zero()) {
        break;
      }
      inner = gu::get_driver_of_sink_name(m, "a");
    }
    if (inner.is_invalid() || inner.is_const() || !gu::is_graph_input_pin(inner)) {
      break;  // the cell computes its output
    }
    hhds::Pin_class outside;
    for (auto s : n.inp_sorted_pins()) {
      if (s.get_port_id() == inner.get_port_id()) {
        outside = s.get_driver_pin();
      }
    }
    if (outside.is_invalid()) {
      break;
    }
    p = outside;
  }
  return p;
}

bool clock_uninverted(const hhds::Node_class& n, const std::vector<hhds::Node_class>& stack) {
  if (stack.empty()) {
    return true;
  }
  const auto cc = livehd::latch_contract::commit_class_of(n);
  if (!cc || cc->implicit_clock || !gu::is_graph_input_pin(cc->net)) {
    return false;
  }
  auto pid = cc->net.get_port_id();
  for (size_t k = stack.size(); k-- > 0;) {
    hhds::Pin_class drv;
    for (auto s : stack[k].inp_sorted_pins()) {
      if (s.get_port_id() == pid) {
        drv = before_buffers(s.get_driver_pin());
      }
    }
    if (drv.is_invalid() || !gu::is_graph_input_pin(drv)) {
      return false;
    }
    pid = drv.get_port_id();
  }
  return true;
}

struct Stable_walk {
  absl::flat_hash_set<hhds::Class_index> reset_pins;  // top-level reset nets
  absl::flat_hash_map<hhds::Class_index, bool> memo;  // top-level pins only
  int budget = 50000;

  bool pin(const hhds::Pin_class& p, std::vector<hhds::Node_class>& stack) {
    if (--budget < 0) {
      return false;
    }
    if (p.is_invalid() || p.is_const()) {
      return true;
    }
    const bool top = stack.empty();
    if (top) {
      if (reset_pins.contains(p.get_class_index())) {
        return true;
      }
      if (auto it = memo.find(p.get_class_index()); it != memo.end()) {
        return it->second;
      }
    }
    bool ok = false;
    if (gu::is_graph_input_pin(p)) {
      if (!top) {
        auto inst = stack.back();
        stack.pop_back();
        ok = true;
        for (auto s : inst.inp_sorted_pins()) {
          if (s.get_port_id() == p.get_port_id()) {
            ok = pin(s.get_driver_pin(), stack);
          }
        }
        stack.push_back(inst);
      }
    } else {
      auto n = p.get_master_node();
      const auto op = gu::type_op_of(n);
      if (op == Ntype_op::Flop) {
        ok = commit_edge(n) == 1 && clock_uninverted(n, stack);
      } else if (op == Ntype_op::Latch) {
        ok = latch_pair_slave(n) && stack.empty();
      } else if (op == Ntype_op::Fflop) {
        ok = true;
      } else if (op == Ntype_op::Sub) {
        auto io = n.get_subnode_io();
        auto body = io ? flat_body(*io) : nullptr;
        if (body && stack.size() < 4) {
          for (const auto& decl : io->get_output_pin_decls()) {
            if (decl.port_id == p.get_port_id()) {
              stack.push_back(n);
              ok = pin(body->get_output_pin(decl.name).get_driver_pin(), stack);
              stack.pop_back();
            }
          }
        }
      } else if (op != Ntype_op::Memory) {
        ok = true;
        for (auto sink : n.inp_sorted_pins()) {
          for (const auto& drv : sink.get_driver_pins()) {
            ok = ok && pin(drv, stack);
          }
        }
      }
    }
    if (top) {
      memo[p.get_class_index()] = ok;
    }
    return ok;
  }
};

// Instance `inst` of a latch / negedge stage gets every input it samples away
// from the posedge from a posedge-stable source (see Stable_walk), which is what
// its registered-io behaviour check assumes.
bool posedge_sourced(const hhds::Node_class& inst, const Def_ports& d, Stable_walk& walk) {
  auto io = inst.get_subnode_io();
  if (!io) {
    return false;
  }
  const auto reads = phase_read_inputs(*io);
  for (auto sink : inst.inp_sorted_pins()) {
    const auto pid = sink.get_port_id();
    if (pid == d.reset || pid == d.clk || !reads.contains(pid)) {
      continue;
    }
    std::vector<hhds::Node_class> stack;
    if (!walk.pin(sink.get_driver_pin(), stack)) {
      return false;
    }
  }
  return true;
}

int collapse_impl(hhds::Graph& g, const Verifier* verify, const std::function<bool(const std::string&)>* keep = nullptr, bool warn = true) {
  flat_body_reset();
  absl::flat_hash_map<hhds::Gid, std::optional<Def_ports>> cache;
  absl::flat_hash_map<hhds::Gid, Def_ports> fresh_ports;                        // ports of every candidate def, verified or not
  absl::flat_hash_map<hhds::Gid, std::pair<std::string, std::string>> refused;  // def -> (name, why)
  absl::flat_hash_set<hhds::Gid> accepted;                                      // refused with clear honored, accepted with it tied off
  absl::flat_hash_set<hhds::Gid> phase_defs;                                    // latch / negedge bodies: checked per instance
  std::vector<std::pair<hhds::Node_class, Def_ports>> phase_pending;
  std::vector<std::pair<std::string, std::string>> phase_refused;  // instance -> why
  std::vector<std::pair<hhds::Node_class, Def_ports>> todo;        // by value: the cache rehashes
  for (auto n : g.body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    auto io = n.get_subnode_io();
    if (!io || n.subnode_loop()) {
      continue;
    }
    const auto family = def_family(io->get_name());
    const bool named = verify != nullptr && gu::has_name(n) && contains_fluid(gu::node_name_of(n));
    if (family.empty() && !named) {
      continue;
    }
    auto [it, fresh] = cache.try_emplace(io->get_gid());
    if (fresh) {
      std::string why;
      it->second = fluid_flop_def(*io, &why, verify != nullptr);
      const bool ports = it->second.has_value();
      if (!ports && livehd::debug::env<"LHD_FFLOP_VERIFY_LOG">() != nullptr) {
        std::fprintf(stderr, "fflop candidate %s: %s\n", std::string(io->get_name()).c_str(), why.c_str());
      }
      if (ports) {
        fresh_ports.emplace(io->get_gid(), *it->second);
      }
      const bool phase = ports && verify != nullptr && has_phase_state(*io);
      if (phase) {
        // A latch / negedge retry stage: checked per instance below, with its
        // inputs and outputs registered, when its inputs come from posedge flops.
        phase_defs.insert(io->get_gid());
        it->second.reset();
        why = "a latch or negedge body is a fluid flop only when its inputs come from posedge flops or fluid flops";
      } else if (ports && verify != nullptr && !(*verify)(*io, *it->second, &why)) {
        it->second.reset();
      }
      // A Pyrope/Verilog fluid-flop family always says why it stays an instance;
      // a module that is only NAMED fluid says so when its ports were a fluid
      // flop's but its behaviour was not (a plain fluid lambda stays silent).
      const bool strong = family == "fflop" || family == "fstage" || family == "pfflop";
      if (!it->second && (strong || ports) && !phase_defs.contains(io->get_gid())) {
        refused.emplace(io->get_gid(), std::pair{std::string{io->get_name()}, why});  // reported below unless an instance is accepted
      }
    }
    if (it->second) {
      todo.emplace_back(n, *it->second);
    } else if (verify != nullptr && phase_defs.contains(io->get_gid())) {
      auto d = fresh_ports.at(io->get_gid());
      d.registered_io = true;
      phase_pending.emplace_back(n, d);
    } else if (verify != nullptr && fresh_ports.contains(io->get_gid())) {
      // A def that ignores its clear port (a constant-specialized copy of an
      // instance that ties clear off, `fflop__k<hash>`) is a fluid flop with clear
      // tied off: accepted for an instance whose clear is constant 0 or open.
      auto d = fresh_ports.at(io->get_gid());
      bool tied = true;
      for (auto sink : n.inp_sorted_pins()) {
        if (sink.get_port_id() == d.clear) {
          const auto dr = sink.get_driver_pin();
          tied = dr.is_invalid() || (dr.is_const() && gu::const_of(dr).is_known_zero());
        }
      }
      if (tied && d.clear != hhds::Port_invalid) {
        auto noclear = d;
        noclear.clear = hhds::Port_invalid;
        std::string why2;
        if ((*verify)(*io, noclear, &why2)) {
          todo.emplace_back(n, noclear);
          accepted.insert(io->get_gid());
        }
      }
    }
  }
  // Latch / negedge stages, per instance: checked against fflop.v with
  // registered inputs and outputs once every input the stage samples away from
  // the posedge is posedge-stable.
  if (!phase_pending.empty()) {
    Stable_walk walk;
    for (const auto& [inst, d] : phase_pending) {
      for (auto sink : inst.inp_sorted_pins()) {
        if (sink.get_port_id() == d.reset) {
          if (auto r = sink.get_driver_pin(); !r.is_invalid()) {
            walk.reset_pins.insert(r.get_class_index());
          }
        }
      }
    }
    for (const auto& [inst, d] : phase_pending) {
      auto io = inst.get_subnode_io();
      const auto who = gu::has_name(inst) ? std::string{gu::node_name_of(inst)} : std::string{io->get_name()};
      std::string why2;
      if (!posedge_sourced(inst, d, walk)) {
        why2 = "a latch or negedge retry stage with an input sampled away from the posedge that does not come from a posedge flop or a fluid flop";
      } else if ((*verify)(*io, d, &why2)) {
        todo.emplace_back(inst, d);
        continue;
      }
      if (livehd::debug::env<"LHD_FFLOP_VERIFY_LOG">() != nullptr) {
        std::fprintf(stderr, "fflop candidate %s in %s: %s\n", who.c_str(), std::string(g.get_name()).c_str(), why2.c_str());
      }
      phase_refused.emplace_back(who, why2);
    }
  }
  for (const auto& [who, why] : warn ? phase_refused : decltype(phase_refused){}) {
    livehd::diag::warn("graph.fflop", "fflop-not-collapsed", "unsupported")
        .msg("'{}' is named like a fluid flop but is not collapsed into an Fflop cell: {}", who, why)
        .emit();
  }
  for (const auto& [gid, nw] : refused) {
    if (warn && !accepted.contains(gid)) {
      livehd::diag::warn("graph.fflop", "fflop-not-collapsed", "unsupported")
          .msg("'{}' is named like a fluid flop but is not collapsed into an Fflop cell: {}", nw.first, nw.second)
          .emit();
    }
  }
  int collapsed = 0;
  for (auto& [inst, d] : todo) {
    absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> in;
    for (auto sink : inst.inp_sorted_pins()) {
      in.try_emplace(sink.get_port_id(), sink.get_driver_pin());
    }
    const auto drv_of = [&](hhds::Port_id pid) -> hhds::Pin_class {
      auto it = in.find(pid);
      return it == in.end() ? hhds::Pin_class{} : it->second;
    };
    std::string iname;
    if (gu::has_name(inst)) {
      // A Pyrope fluid stage's `___fstage_*` call is named
      // `u_<entity>_<stage>_<k>`: the cell takes the stage's name.
      iname = std::string{gu::node_name_of(inst)};
      if (auto io = inst.get_subnode_io(); io && def_family(io->get_name()) == "fstage") {
        const auto pre = std::format("u_{}_", entity_of(io->get_name()));
        if (const auto us = iname.rfind('_');
            iname.starts_with(pre) && us != std::string::npos && us > pre.size() && all_digits(std::string_view{iname}.substr(us + 1))) {
          iname = iname.substr(pre.size(), us - pre.size());
        }
      }
    }
    if (keep != nullptr && !(*keep)(std::format("{}/{}", entity_of(g.get_name()), iname))) {
      continue;
    }
    ++collapsed;
    auto cell = make_cell(g, d, drv_of, iname);
    std::vector<std::pair<hhds::Pin_class, hhds::Pin_class>> rewires;
    for (auto out : inst.out_sorted_pins()) {
      auto src = cell.out.find(out.get_port_id());
      if (src == cell.out.end()) {
        continue;
      }
      for (const auto& e : out.out_edges()) {
        rewires.emplace_back(src->second, e.sink);
      }
    }
    inst.del_node();
    for (const auto& [src, sink] : rewires) {
      src.connect_sink(sink);
    }
  }
  return collapsed;
}

}  // namespace

int collapse_instances(hhds::Graph& g) { return collapse_impl(g, nullptr); }

int collapse_instances(hhds::Graph& g, const Verifier& verify) { return collapse_impl(g, &verify); }

int collapse_instances(hhds::Graph& g, const Verifier& verify, const std::function<bool(const std::string&)>& keep, bool warn) {
  return collapse_impl(g, &verify, &keep, warn);
}

bool has_phase_state(hhds::GraphIO& io) {
  auto body = flat_body(io);
  if (!body) {
    return false;
  }
  for (auto n : body->body().nodes()) {
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Latch) {
      return true;
    }
    if (op == Ntype_op::Flop && commit_edge(n) == 0) {
      return true;
    }
  }
  return false;
}

namespace {

// The shell both sides of the behaviour check share: `model`'s ports, posedge
// registers on the fluid inputs and outputs when d.registered_io, and the core
// `core(g, drv_of)` builds, which returns the pin of each output port.
std::shared_ptr<hhds::Graph> shell_graph(
    hhds::GraphLibrary& lib, hhds::GraphIO& model, const Def_ports& d, std::string_view tag,
    const std::function<absl::flat_hash_map<hhds::Port_id, hhds::Pin_class>(hhds::Graph&, const std::function<hhds::Pin_class(hhds::Port_id)>&)>& core) {
  static std::atomic<uint64_t> seq{0};
  auto io = lib.create_io(std::format("__fflop_{}_{}_{}", tag, entity_of(model.get_name()), seq.fetch_add(1)));
  for (const auto& p : model.get_input_pin_decls()) {
    io->add_input(p.name, p.port_id);
    if (p.bits != 0) {
      io->set_bits(p.name, p.bits);
    }
    io->set_unsign(p.name, p.unsign);
  }
  for (const auto& p : model.get_output_pin_decls()) {
    io->add_output(p.name, p.port_id);
    if (p.bits != 0) {
      io->set_bits(p.name, p.bits);
    }
    io->set_unsign(p.name, p.unsign);
  }
  auto g = io->create_graph();
  absl::flat_hash_map<hhds::Port_id, std::string> in_name;
  absl::flat_hash_map<hhds::Port_id, uint32_t> in_bits;
  for (const auto& p : model.get_input_pin_decls()) {
    in_name[p.port_id] = p.name;
    in_bits[p.port_id] = p.bits;
  }
  hhds::Pin_class clk;
  if (auto it = in_name.find(d.clk); it != in_name.end()) {
    clk = g->get_input_pin(it->second);
  }
  const auto reg = [&](const hhds::Pin_class& src, const std::string& name, int32_t bits) {
    auto f = make_flop(*g, name, std::max<int32_t>(1, bits));
    if (!clk.is_invalid()) {
      clk.connect_sink(gu::setup_sink_by_name(f, "clock_pin"));
    }
    src.connect_sink(gu::setup_sink_by_name(f, "din"));
    return f.get_driver_pin(0);
  };
  const auto fluid_input = [&](hhds::Port_id pid) {
    return pid == d.din_valid || pid == d.q_retry || pid == d.clear || pid == d.reset
           || std::ranges::any_of(d.din, [&](const auto& p) { return p.first == pid; });
  };
  absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> regd;
  const auto drv_of = [&](hhds::Port_id pid) -> hhds::Pin_class {
    auto it = in_name.find(pid);
    if (it == in_name.end()) {
      return {};
    }
    auto pin = g->get_input_pin(it->second);
    if (!d.registered_io || !fluid_input(pid)) {
      return pin;
    }
    auto [r, fresh] = regd.try_emplace(pid);
    if (fresh) {
      r->second = reg(pin, "__rin_" + it->second, static_cast<int32_t>(in_bits[pid]));
    }
    return r->second;
  };
  auto outs = core(*g, drv_of);
  for (const auto& p : model.get_output_pin_decls()) {
    auto it = outs.find(p.port_id);
    if (it == outs.end() || it->second.is_invalid()) {
      continue;
    }
    auto src = d.registered_io ? reg(it->second, "__rout_" + p.name, static_cast<int32_t>(p.bits)) : it->second;
    src.connect_sink(g->get_output_pin(p.name));
  }
  return g;
}

// In a registered shell (d.registered_io) every input of the candidate, reset
// included, comes from a posedge register, so within one clock period only the
// clock moves. A negedge flop N then becomes a posedge flop holding, after edge
// t+1, the value N takes at the fall that follows it: its controls are N's own
// with every posedge register P read as P's NEXT value `reset ? RV : (E ? D :
// P)` (what P holds when N samples at the fall) and every negedge flop read as
// is (its value from the previous fall, which is what N samples). Readers keep
// reading N: a posedge reader at edge t+1 and an output sampled there see the
// value of the fall before it, which is what N now holds. A latch body, or any
// asynchronous reset, is refused (`why` set; the graph is then unusable).
// Rebind state element `n` to a plain posedge flop on `clk`: no window
// enable (a latch's `enable` is its window, a Flop's would be a data enable),
// no polarity, the clock straight from `clk`.
void make_posedge_flop(const hhds::Node_class& n, const hhds::Pin_class& clk, bool was_latch) {
  const auto posclk_pid = Ntype::get_sink_pid(Ntype_op::Flop, "posclk");
  const auto clock_pid = Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin");
  const auto enable_pid = Ntype::get_sink_pid(Ntype_op::Flop, "enable");
  for (auto sink : n.inp_pins_snapshot()) {
    const auto pid = sink.get_port_id();
    if (pid == posclk_pid || pid == clock_pid || (was_latch && pid == enable_pid)) {
      sink.del_sink();
    }
  }
  if (was_latch) {
    gu::set_type_op(n, Ntype_op::Flop);
  }
  clk.connect_sink(gu::setup_sink_by_name(n, "clock_pin"));
}

bool retime_negedge_to_posedge(hhds::Graph& g, const hhds::Pin_class& clk, std::string* why) {
  // Latches first. A high-transparent latch fed only by a low-transparent one
  // is a master-slave posedge flop: the pair becomes one flop whose D is the
  // master's open value. A lone low-transparent latch read only by negedge
  // flops holds, whenever they sample, its D from the end of the low phase:
  // a posedge flop. Anything else (a data-gated latch, an unpaired
  // high-transparent one, a low one a posedge reader sees open) is refused.
  {
    std::vector<hhds::Node_class> highs, lows;
    for (auto n : g.body().nodes()) {
      if (gu::type_op_of(n) != Ntype_op::Latch) {
        continue;
      }
      if (gu::get_driver_of_sink_name(n, "async").is_known_true()) {
        *why = std::format("latch `{}` has an asynchronous reset", gu::debug_name(n));
        return false;
      }
      const int e = commit_edge(n, clk);
      if (e < 0) {
        *why = std::format("latch `{}` is not windowed by the stage clock", gu::debug_name(n));
        return false;
      }
      (e == 1 ? lows : highs).push_back(n);
    }
    absl::flat_hash_set<hhds::Class_index> low_set, paired;
    for (const auto& l : lows) {
      low_set.insert(l.get_class_index());
    }
    const auto open_value = [&](const hhds::Node_class& l) {
      hhds::Pin_class v = gu::get_driver_of_sink_name(l, "din");
      if (const auto rst = gu::get_driver_of_sink_name(l, "reset_pin"); !rst.is_invalid() && !v.is_invalid()) {
        auto rv = gu::get_driver_of_sink_name(l, "initial");
        if (rv.is_invalid()) {
          rv = make_const(g, 0);
        }
        auto m = gu::create_typed_node(g, Ntype_op::Mux);
        rst.connect_sink(gu::setup_sink_pid(m, 0));
        const auto negr = gu::get_driver_of_sink_name(l, "negreset");
        const bool low = negr.is_const() && !negr.is_known_false();
        (low ? rv : v).connect_sink(gu::setup_sink_pid(m, 1));
        (low ? v : rv).connect_sink(gu::setup_sink_pid(m, 2));
        auto o = m.create_driver_pin(0);
        gu::set_bits(o, gu::bits_of(l.get_driver_pin(0)));
        v = o;
      }
      return v;
    };
    for (const auto& h : highs) {
      const auto d = gu::get_driver_of_sink_name(h, "din");
      const bool ok = !d.is_invalid() && low_set.contains(d.get_master_node().get_class_index());
      int readers = 0;
      if (ok) {
        for (const auto& e : d.out_edges()) {
          (void)e;
          ++readers;
        }
      }
      if (!ok || readers != 1) {
        *why = std::format("high-transparent latch `{}` is not the slave of a master latch it alone reads", gu::debug_name(h));
        return false;
      }
      const auto master = d.get_master_node();
      const auto v = open_value(master);
      for (auto sink : h.inp_pins_snapshot()) {
        if (sink.get_port_id() == Ntype::get_sink_pid(Ntype_op::Flop, "din")) {
          sink.del_sink();
        }
      }
      make_posedge_flop(h, clk, true);
      v.connect_sink(gu::setup_sink_by_name(h, "din"));
      paired.insert(master.get_class_index());
    }
    const auto clock_pid = Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin");
    for (const auto& l : lows) {
      if (paired.contains(l.get_class_index())) {
        continue;
      }
      // Every reader, through logic, must be a negedge flop's data pin.
      std::vector<hhds::Pin_class> work;
      absl::flat_hash_set<hhds::Class_index> seen;
      bool ok = true;
      for (const auto& e : l.get_driver_pin(0).out_edges()) {
        work.push_back(e.sink);
      }
      while (!work.empty() && ok) {
        auto s = work.back();
        work.pop_back();
        if (gu::is_graph_output_pin(s)) {
          ok = false;
          break;
        }
        auto n = s.get_master_node();
        const auto op = gu::type_op_of(n);
        if (op == Ntype_op::Flop) {
          ok = s.get_port_id() != clock_pid && commit_edge(n, clk) == 0;
          continue;
        }
        if (op == Ntype_op::Latch || op == Ntype_op::Sub || op == Ntype_op::Memory || op == Ntype_op::Fflop) {
          ok = false;
          break;
        }
        if (!seen.insert(n.get_class_index()).second) {
          continue;
        }
        for (const auto& e : n.out_edges()) {
          work.push_back(e.sink);
        }
      }
      if (!ok) {
        *why = std::format("low-transparent latch `{}` is read while open (not only by negedge flops)", gu::debug_name(l));
        return false;
      }
      make_posedge_flop(l, clk, true);
    }
    for (auto n : g.body().nodes()) {
      if (gu::type_op_of(n) == Ntype_op::Latch && paired.contains(n.get_class_index())) {
        n.del_node();  // a master whose slave now reads its open value directly
      }
    }
  }
  std::vector<hhds::Node_class> neg;
  absl::flat_hash_map<hhds::Class_index, hhds::Node_class> pos_of_q;  // posedge flop Q pin -> flop
  for (auto n : g.body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Flop) {
      continue;
    }
    if (gu::get_driver_of_sink_name(n, "async").is_known_true()) {
      *why = std::format("flop `{}` has an asynchronous reset", gu::debug_name(n));
      return false;
    }
    const int e = commit_edge(n, clk);
    if (e < 0) {
      *why = std::format("flop `{}` is not clocked by the stage clock", gu::debug_name(n));
      return false;
    }
    if (e == 0) {
      neg.push_back(n);
    } else {
      pos_of_q.emplace(n.get_driver_pin(0).get_class_index(), n);
    }
  }
  if (neg.empty()) {
    return true;
  }
  const auto mux = [&](const hhds::Pin_class& like, const hhds::Pin_class& sel, const hhds::Pin_class& if0, const hhds::Pin_class& if1) {
    auto m = gu::create_typed_node(g, Ntype_op::Mux);
    sel.connect_sink(gu::setup_sink_pid(m, 0));
    if0.connect_sink(gu::setup_sink_pid(m, 1));
    if1.connect_sink(gu::setup_sink_pid(m, 2));
    auto o = m.create_driver_pin(0);
    gu::set_bits(o, gu::bits_of(like));
    if (gu::is_unsign(like)) {
      gu::set_unsign(o);
    } else {
      gu::set_sign(o);
    }
    return o;
  };
  // A flop's next value from its own controls (current-state terms).
  const auto next_of = [&](const hhds::Node_class& f) {
    const auto q = f.get_driver_pin(0);
    hhds::Pin_class v = gu::get_driver_of_sink_name(f, "din");
    if (v.is_invalid()) {
      v = q;
    }
    if (const auto en = gu::get_driver_of_sink_name(f, "enable"); !en.is_invalid()) {
      v = mux(q, en, q, v);
    }
    if (const auto rst = gu::get_driver_of_sink_name(f, "reset_pin"); !rst.is_invalid()) {
      auto rv = gu::get_driver_of_sink_name(f, "initial");
      if (rv.is_invalid()) {
        rv = make_const(g, 0);
      }
      const auto negr = gu::get_driver_of_sink_name(f, "negreset");
      v = (negr.is_const() && !negr.is_known_false()) ? mux(q, rst, rv, v) : mux(q, rst, v, rv);
    }
    return v;
  };
  // A PURE negedge flop -- no enable, controls that read no negedge flop -- holds
  // during a period exactly `reset ? RV : D` evaluated on the period's posedge
  // state: it is that expression, not a register. Every reader (and the rebuild
  // below) reads the expression, so the check has no candidate-only state.
  absl::flat_hash_set<hhds::Class_index> neg_q;
  for (const auto& n : neg) {
    neg_q.insert(n.get_driver_pin(0).get_class_index());
  }
  const auto reads_negedge = [&](const hhds::Pin_class& root) {
    std::vector<hhds::Pin_class> work{root};
    absl::flat_hash_set<hhds::Class_index> seen;
    while (!work.empty()) {
      auto p = work.back();
      work.pop_back();
      if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p)) {
        continue;
      }
      if (neg_q.contains(p.get_class_index())) {
        return true;
      }
      auto n = p.get_master_node();
      if (gu::is_type_register(n) || !seen.insert(n.get_class_index()).second) {
        continue;
      }
      for (auto sink : n.inp_sorted_pins()) {
        for (const auto& drv : sink.get_driver_pins()) {
          work.push_back(drv);
        }
      }
    }
    return false;
  };
  absl::flat_hash_map<hhds::Class_index, hhds::Pin_class> pure_value;  // pure negedge Q pin -> its expression
  std::vector<hhds::Node_class> kept;
  for (const auto& n : neg) {
    const auto en = gu::get_driver_of_sink_name(n, "enable");
    bool pure = en.is_invalid() || (en.is_const() && en.is_known_true());
    for (const char* pin : {"din", "reset_pin", "initial"}) {
      if (pure) {
        if (auto drv = gu::get_driver_of_sink_name(n, pin); !drv.is_invalid() && reads_negedge(drv)) {
          pure = false;
        }
      }
    }
    if (!pure || gu::get_driver_of_sink_name(n, "din").is_invalid()) {
      kept.push_back(n);
      continue;
    }
    const auto q = n.get_driver_pin(0);
    hhds::Pin_class v = gu::get_driver_of_sink_name(n, "din");
    if (const auto rst = gu::get_driver_of_sink_name(n, "reset_pin"); !rst.is_invalid()) {
      auto rv = gu::get_driver_of_sink_name(n, "initial");
      if (rv.is_invalid()) {
        rv = make_const(g, 0);
      }
      const auto negr = gu::get_driver_of_sink_name(n, "negreset");
      v = (negr.is_const() && !negr.is_known_false()) ? mux(q, rst, rv, v) : mux(q, rst, v, rv);
    }
    pure_value.emplace(q.get_class_index(), v);
  }
  absl::flat_hash_map<hhds::Class_index, hhds::Pin_class> next_q;
  absl::flat_hash_map<hhds::Class_index, bool> dep;
  std::function<bool(const hhds::Pin_class&)> depends = [&](const hhds::Pin_class& p) -> bool {
    if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p)) {
      return false;
    }
    if (pos_of_q.contains(p.get_class_index())) {
      return true;
    }
    const auto n = p.get_master_node();
    if (gu::is_type_register(n) || gu::type_op_of(n) == Ntype_op::Sub) {
      return false;
    }
    if (auto it = dep.find(n.get_class_index()); it != dep.end()) {
      return it->second;
    }
    dep[n.get_class_index()] = false;
    bool d = false;
    for (auto sink : n.inp_sorted_pins()) {
      for (const auto& drv : sink.get_driver_pins()) {
        d = depends(drv) || d;
      }
    }
    dep[n.get_class_index()] = d;
    return d;
  };
  absl::flat_hash_map<hhds::Class_index, hhds::Node_class> clone_of;
  std::function<hhds::Pin_class(const hhds::Pin_class&)> rebuild = [&](const hhds::Pin_class& p) -> hhds::Pin_class {
    if (auto it = pure_value.find(p.get_class_index()); it != pure_value.end()) {
      return it->second;  // the value from the previous fall: current-state terms
    }
    if (auto it = pos_of_q.find(p.get_class_index()); it != pos_of_q.end()) {
      auto [nx, fresh] = next_q.try_emplace(p.get_class_index());
      if (fresh) {
        nx->second = next_of(it->second);
      }
      return nx->second;
    }
    if (!depends(p)) {
      return p;
    }
    const auto n = p.get_master_node();
    hhds::Node_class neo;
    if (auto c = clone_of.find(n.get_class_index()); c != clone_of.end()) {
      neo = c->second;
    } else {
      neo = gu::create_typed_node(g, gu::type_op_of(n));
      gu::carry_attr<livehd::attrs::lut_t>(n, neo);
      clone_of.emplace(n.get_class_index(), neo);
      for (auto sink : n.inp_pins_snapshot()) {
        const auto pid = static_cast<int>(sink.get_port_id());
        for (const auto& drv : sink.get_driver_pins()) {
          rebuild(drv).connect_sink(gu::setup_sink_pid(neo, pid));
        }
      }
      for (auto dp : n.out_pins_snapshot()) {
        auto o = neo.create_driver_pin(dp.get_port_id());
        gu::set_bits(o, gu::bits_of(dp));
        if (gu::is_unsign(dp)) {
          gu::set_unsign(o);
        } else {
          gu::set_sign(o);
        }
      }
    }
    return neo.create_driver_pin(p.get_port_id());
  };
  // Rebuild every negedge control first (from the untouched graph), then swap.
  struct Swap {
    hhds::Node_class n;
    std::string pin;
    hhds::Pin_class drv;
  };
  std::vector<Swap> swaps;
  for (const auto& n : kept) {
    for (const char* pin : {"din", "enable", "reset_pin", "initial"}) {
      const auto drv = gu::get_driver_of_sink_name(n, pin);
      if (drv.is_invalid() || !depends(drv)) {
        continue;
      }
      swaps.push_back({n, pin, rebuild(drv)});
    }
  }
  for (const auto& s : swaps) {
    const auto pid = Ntype::get_sink_pid(Ntype_op::Flop, s.pin);
    for (auto sink : s.n.inp_pins_snapshot()) {
      if (sink.get_port_id() == pid) {
        sink.del_sink();
      }
    }
    s.drv.connect_sink(gu::setup_sink_by_name(s.n, s.pin));
  }
  for (const auto& n : kept) {
    make_posedge_flop(n, clk, false);  // no polarity, no inverted clock
  }
  // Pure flops: every remaining reader moves to the expression; the flop is
  // left without readers (unobservable, skipped by the encoder).
  for (const auto& n : neg) {
    const auto q = n.get_driver_pin(0);
    auto it = pure_value.find(q.get_class_index());
    if (it == pure_value.end()) {
      continue;
    }
    std::vector<hhds::Pin_class> readers;
    for (const auto& e : q.out_edges()) {
      readers.push_back(e.sink);
    }
    for (const auto& s : readers) {
      s.del_sink(q);
      it->second.connect_sink(s);
    }
  }
  for (const auto& n : neg) {
    if (pure_value.contains(n.get_driver_pin(0).get_class_index())) {
      n.del_node();  // read by nothing now; its clock may be one the encoder cannot model (an inverter cell)
    }
  }
  return true;
}

}  // namespace

std::shared_ptr<hhds::Graph> reference_graph(hhds::GraphLibrary& lib, hhds::GraphIO& model, const Def_ports& d) {
  auto g = shell_graph(lib, model, d, "ref",
                       [&](hhds::Graph& gg, const std::function<hhds::Pin_class(hhds::Port_id)>& drv_of) { return make_cell(gg, d, drv_of, "u").out; });
  expand(*g);
  return g;
}

std::shared_ptr<hhds::Graph> candidate_graph(hhds::GraphLibrary& lib, hhds::GraphIO& model, const Def_ports& d, hhds::Graph* def, std::string* why) {
  // A body that holds instances (a netlist of library cells, a nested module)
  // is flattened in its OWN library first: an instance cloned into another
  // library loses its def. The flat copy (no instances left) is then the def.
  std::shared_ptr<hhds::Graph> own;
  hhds::GraphLibrary* dlib = model.get_library();
  if (dlib != nullptr && dlib != &lib) {
    bool has_sub = false;
    for (auto n : def->body().nodes()) {
      has_sub = has_sub || gu::type_op_of(n) == Ntype_op::Sub;
    }
    if (has_sub) {
      own = candidate_graph(*dlib, model, Def_ports{}, def, why);
      if (!own) {
        return nullptr;
      }
      def = own.get();
    }
  }
  struct Drop_own {
    hhds::GraphLibrary* dlib;
    std::shared_ptr<hhds::Graph>* own;
    ~Drop_own() {
      if (*own) {
        if (auto oio = (*own)->get_io()) {
          dlib->delete_graph(oio->get_gid());  // a temporary in the design's library
        }
      }
    }
  } drop_own{dlib, &own};
  if (own) {
    // A bodyless cell without a model (or the flattening depth limit)
    // can leave instances in the design-library copy. Their graph IDs
    // cannot be used in the scratch library. Leave the stage uncollapsed.
    for (auto n : own->body().nodes()) {
      if (gu::type_op_of(n) == Ntype_op::Sub) {
        if (why != nullptr) {
          *why = "its body still contains an unresolved instance";
        }
        return nullptr;
      }
    }
  }
  // A port-only stand-in for the candidate def in `lib`: the instance points at
  // it, and the inline splices `def`'s own body in its place.
  static std::atomic<uint64_t> seq{0};
  auto stand = lib.create_io(std::format("__fflop_stand_{}_{}", entity_of(model.get_name()), seq.fetch_add(1)));
  for (const auto& p : model.get_input_pin_decls()) {
    stand->add_input(p.name, p.port_id);
    if (p.bits != 0) {
      stand->set_bits(p.name, p.bits);
    }
    stand->set_unsign(p.name, p.unsign);
  }
  for (const auto& p : model.get_output_pin_decls()) {
    stand->add_output(p.name, p.port_id);
    if (p.bits != 0) {
      stand->set_bits(p.name, p.bits);
    }
    stand->set_unsign(p.name, p.unsign);
  }
  hhds::Node_class inst;
  auto g = shell_graph(lib, model, d, "cand", [&](hhds::Graph& gg, const std::function<hhds::Pin_class(hhds::Port_id)>& drv_of) {
    inst = gu::create_typed_node(gg, Ntype_op::Sub);
    inst.set_subnode(stand);
    inst.attr(hhds::attrs::name).set("u");
    for (const auto& p : model.get_input_pin_decls()) {
      if (auto dr = drv_of(p.port_id); !dr.is_invalid()) {
        dr.connect_sink(inst.create_sink_pin(p.port_id));
      }
    }
    absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> outs;
    for (const auto& p : model.get_output_pin_decls()) {
      auto o = inst.create_driver_pin(p.port_id);
      if (p.bits != 0) {
        gu::set_bits(o, static_cast<int32_t>(p.bits));
      }
      outs[p.port_id] = o;
    }
    return outs;
  });
  // The own-library flattening pass (dlib == &lib) splices without the
  // instance prefix: the outer pass adds `u.` once.
  const bool spliced = gu::inline_sub_instance(g.get(), inst, "graph.fflop", def, false, dlib != &lib);
  lib.delete_graph(stand->get_gid());  // only the spliced instance referenced it
  if (!spliced) {
    if (why != nullptr) {
      *why = "its body cannot be inlined for the check";
    }
    return nullptr;
  }
  // Flatten every instance with a body (a netlist's library cells, a nested
  // module): the checks below read flops, latches and clock inversions.
  for (int round = 0; round < 64; ++round) {
    // The copy lives in `lib`, so a cloned instance's def is looked up by gid:
    // in the design def's own library (a nested module), else as a cell model.
    std::vector<std::pair<hhds::Node_class, hhds::Graph*>> subs;
    std::vector<bool> cells;
    for (auto n : g->body().nodes()) {
      if (gu::type_op_of(n) != Ntype_op::Sub) {
        continue;  // a state-holding cell (subnode_loop) is inlined too: its flop is what the check reads
      }
      const auto sgid = n.get_subnode_gid();
      hhds::Graph* body = nullptr;
      if (auto sio = n.get_subnode_io(); sio && sio->get_graph()) {
        body = sio->get_graph().get();
      } else if (dlib != nullptr) {
        if (auto dio = dlib->find_io(sgid); dio && dio->get_graph()) {
          body = dio->get_graph().get();
        }
      }
      bool cell = false;
      if (body == nullptr && cell_resolver()) {
        body = cell_resolver()(sgid);
        cell = body != nullptr;
      }
      if (body != nullptr) {
        subs.emplace_back(n, body);
        cells.push_back(cell);
      }
    }
    if (subs.empty()) {
      break;
    }
    for (size_t k = 0; k < subs.size(); ++k) {
      const auto& [s, body] = subs[k];
      // A library cell's one state element takes the instance's name (a DFF
      // cell named `q[3]` holds bit 3 of q), as lec's own --lib splice does, so
      // the bits regroup into the register they came from.
      const bool ok = cells[k] ? gu::inline_sub_instance(g.get(), s, "graph.fflop", body, true, true, false, std::string{})
                               : gu::inline_sub_instance(g.get(), s, "graph.fflop", body);
      if (!ok) {
        if (why != nullptr) {
          *why = "a sub-instance of its body cannot be inlined for the check";
        }
        return nullptr;
      }
    }
  }
  if (d.registered_io) {
    std::string w;
    hhds::Pin_class clk;
    for (const auto& p : model.get_input_pin_decls()) {
      if (p.port_id == d.clk) {
        clk = g->get_input_pin(p.name);
      }
    }
    if (clk.is_invalid()) {
      if (why != nullptr) {
        *why = "no clock port";
      }
      return nullptr;
    }
    if (!retime_negedge_to_posedge(*g, clk, &w)) {
      if (why != nullptr) {
        *why = std::move(w);
      }
      return nullptr;
    }
  }
  return g;
}

bool has_fflop(hhds::Graph& g) {
  for (auto n : g.body().nodes()) {
    if (gu::type_op_of(n) == Ntype_op::Fflop) {
      return true;
    }
  }
  return false;
}

int expand(hhds::Graph& g) {
  std::vector<hhds::Node_class> cells;
  for (auto n : g.body().nodes()) {
    if (gu::type_op_of(n) == Ntype_op::Fflop) {
      cells.push_back(n);
    }
  }
  for (auto& f : cells) {
    absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> in;
    for (auto sink : f.inp_sorted_pins()) {
      in.try_emplace(sink.get_port_id(), sink.get_driver_pin());
    }
    const auto pin = [&](std::string_view name) -> hhds::Pin_class {
      auto it = in.find(Ntype::get_sink_pid(Ntype_op::Fflop, name));
      return it == in.end() ? hhds::Pin_class{} : it->second;
    };
    auto din = pin("din");
    auto clk = pin("clock_pin");
    auto rst = pin("reset_pin");
    auto clr = pin("flush");
    auto v = pin("valid");
    auto st = pin("stop");
    if (v.is_invalid()) {
      v = make_const(g, 0);
    }
    if (st.is_invalid()) {
      st = make_const(g, 0);
    }
    int32_t bits = 0;
    for (auto out : f.out_sorted_pins()) {
      if (out.get_port_id() == q_pid) {
        bits = gu::bits_of(out);
      }
    }
    if (bits <= 0 && !din.is_invalid()) {
      bits = gu::bits_of(din);
    }
    if (bits <= 0) {
      bits = 1;
    }
    const std::string n = gu::has_name(f) ? std::string{gu::node_name_of(f)} : std::format("fflop{}", f.get_debug_nid());

    auto sv = make_flop(g, n + ".shadowValid", 1);
    auto qv = make_flop(g, n + ".priv_qValidla2", 1);
    auto sq = make_flop(g, n + ".shadowq", bits);
    auto q = make_flop(g, n + ".q", bits);
    auto svq = sv.create_driver_pin(0);
    auto qvq = qv.create_driver_pin(0);
    auto sqq = sq.create_driver_pin(0);
    auto qq = q.create_driver_pin(0);

    auto c1 = gate(g, Ntype_op::And, {qvq, st});
    auto c2 = gate(g, Ntype_op::Or, {v, svq});
    // !(reset | flush): the valids empty under either (no reset pin, as the
    // Verilog fflop compiles).
    hhds::Pin_class keep;
    if (!rst.is_invalid() && !clr.is_invalid()) {
      keep = is_zero(g, gate(g, Ntype_op::Or, {rst, clr}));
    } else if (!rst.is_invalid()) {
      keep = is_zero(g, rst);
    } else if (!clr.is_invalid()) {
      keep = is_zero(g, clr);
    }
    auto svd = keep.is_invalid() ? gate(g, Ntype_op::And, {c1, c2}) : gate(g, Ntype_op::And, {keep, c1, c2});
    auto any = gate(g, Ntype_op::Or, {c1, c2});
    auto qvd = keep.is_invalid() ? any : gate(g, Ntype_op::And, {keep, any});

    auto mux = gu::create_typed_node(g, Ntype_op::Mux);
    svq.connect_sink(mux.create_sink_pin(0));
    if (!din.is_invalid()) {
      din.connect_sink(mux.create_sink_pin(1));
    }
    sqq.connect_sink(mux.create_sink_pin(2));
    auto muxo = drv0(mux, bits);

    svd.connect_sink(gu::setup_sink_by_name(sv, "din"));
    qvd.connect_sink(gu::setup_sink_by_name(qv, "din"));
    if (!din.is_invalid()) {
      din.connect_sink(gu::setup_sink_by_name(sq, "din"));
    }
    is_zero(g, svq).connect_sink(gu::setup_sink_by_name(sq, "enable"));
    muxo.connect_sink(gu::setup_sink_by_name(q, "din"));
    is_zero(g, c1).connect_sink(gu::setup_sink_by_name(q, "enable"));
    if (!clk.is_invalid()) {
      for (auto* fl : {&sv, &qv, &sq, &q}) {
        clk.connect_sink(gu::setup_sink_by_name(*fl, "clock_pin"));
      }
    }
    auto dinretry = rst.is_invalid() ? svq : gate(g, Ntype_op::Or, {svq, rst});

    std::vector<std::pair<hhds::Pin_class, hhds::Pin_class>> rewires;
    for (auto out : f.out_sorted_pins()) {
      const auto pid = out.get_port_id();
      hhds::Pin_class src = pid == q_pid ? qq : pid == qvalid_pid ? qvq : pid == dinretry_pid ? dinretry : hhds::Pin_class{};
      if (src.is_invalid()) {
        continue;
      }
      for (const auto& e : out.out_edges()) {
        rewires.emplace_back(src, e.sink);
      }
    }
    f.del_node();
    for (const auto& [src, sink] : rewires) {
      src.connect_sink(sink);
    }
  }
  return static_cast<int>(cells.size());
}

}  // namespace livehd::fflop
