// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "fflop.hpp"

#include <algorithm>
#include <format>
#include <string>
#include <string_view>

#include "absl/container/flat_hash_map.h"
#include "cell.hpp"
#include "diag.hpp"
#include "hhds/attrs/name.hpp"
#include "hlop/dlop.hpp"
#include "node_util.hpp"

namespace livehd::fflop {

namespace gu = livehd::graph_util;

namespace {

bool all_digits(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool all_hex(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  });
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
  return {};
}

std::optional<Def_ports> fluid_flop_def(hhds::GraphIO& io, std::string* why) {
  const auto refuse = [&](std::string r) -> std::optional<Def_ports> {
    if (why != nullptr) {
      *why = std::move(r);
    }
    return std::nullopt;
  };
  if (def_family(io.get_name()).empty()) {
    return refuse("not a fluid flop module name (fflop, fflop_p<N>, ___fstage_*)");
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
  if (d.clk == hhds::Port_invalid || d.din_valid == hhds::Port_invalid || d.q_retry == hhds::Port_invalid
      || d.q_valid == hhds::Port_invalid || d.din_retry == hhds::Port_invalid || d.din.empty() || d.q.empty()) {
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
  for (auto n : body->body().nodes()) {
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Flop) {
      ++flops;
    } else if (op == Ntype_op::Latch || op == Ntype_op::Memory || op == Ntype_op::Fflop || op == Ntype_op::Sub) {
      return refuse(std::format("the body holds a {}", Ntype::get_name(op)));
    }
  }
  if (flops < 2) {
    return refuse("the body holds fewer than two flops");
  }
  return d;
}

int collapse_instances(hhds::Graph& g) {
  absl::flat_hash_map<hhds::Gid, std::optional<Def_ports>> cache;
  std::vector<std::pair<hhds::Node_class, Def_ports>>      todo;  // by value: the cache rehashes
  for (auto n : g.body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    auto io = n.get_subnode_io();
    if (!io || n.subnode_loop()) {
      continue;
    }
    auto [it, fresh] = cache.try_emplace(io->get_gid());
    if (fresh) {
      std::string why;
      it->second = fluid_flop_def(*io, &why);
      if (!it->second && !def_family(io->get_name()).empty()) {
        livehd::diag::warn("graph.fflop", "fflop-not-collapsed", "unsupported")
            .msg("'{}' is named like a fluid flop but is not collapsed into an Fflop cell: {}", io->get_name(), why)
            .emit();
      }
    }
    if (it->second) {
      todo.emplace_back(n, *it->second);
    }
  }
  for (auto& [inst, d] : todo) {
    absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> in;
    for (auto sink : inst.inp_sorted_pins()) {
      in.try_emplace(sink.get_port_id(), sink.get_driver_pin());
    }
    const auto drv_of = [&](hhds::Port_id pid) -> hhds::Pin_class {
      if (pid == hhds::Port_invalid) {
        return {};
      }
      auto it = in.find(pid);
      return it == in.end() ? hhds::Pin_class{} : it->second;
    };
    auto f = gu::create_typed_node(g, Ntype_op::Fflop);
    if (gu::has_name(inst)) {
      // A Pyrope fluid stage's `___fstage_*` call is named
      // `u_<entity>_<stage>_<k>`: the cell takes the stage's name.
      std::string iname{gu::node_name_of(inst)};
      if (auto io = inst.get_subnode_io(); io && def_family(io->get_name()) == "fstage") {
        const auto pre = std::format("u_{}_", entity_of(io->get_name()));
        if (const auto us = iname.rfind('_'); iname.starts_with(pre) && us != std::string::npos && us > pre.size()
                                              && all_digits(std::string_view{iname}.substr(us + 1))) {
          iname = iname.substr(pre.size(), us - pre.size());
        }
      }
      f.attr(hhds::attrs::name).set(iname);
    }
    const auto hook = [&](hhds::Port_id pid, std::string_view pin) {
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
      auto          cat  = gu::create_typed_node(g, Ntype_op::Concat);
      hhds::Port_id lane = 0;
      for (const auto& [pid, b] : d.din) {
        auto dr = drv_of(pid);
        (dr.is_invalid() ? make_const(g, 0) : dr).connect_sink(cat.create_sink_pin(lane));
        make_const(g, b).connect_sink(cat.create_sink_pin(lane + 1));
        lane += 2;
      }
      drv0(cat, static_cast<int32_t>(d.bits)).connect_sink(gu::setup_sink_by_name(f, "din"));
    }
    auto q  = f.create_driver_pin(q_pid);
    auto qv = f.create_driver_pin(qvalid_pid);
    auto dr = f.create_driver_pin(dinretry_pid);
    gu::set_bits(q, static_cast<int32_t>(d.bits));
    gu::set_unsign(q);
    gu::set_bits(qv, 1);
    gu::set_unsign(qv);
    gu::set_bits(dr, 1);
    gu::set_unsign(dr);
    // The q leaves: leaf i (MSB first) is bits [hi-w, hi) of the cell's bus.
    absl::flat_hash_map<hhds::Port_id, std::pair<int, int>> leaf_window;
    {
      int hi = static_cast<int>(d.bits);
      for (const auto& [pid, b] : d.q) {
        leaf_window[pid]  = {hi - static_cast<int>(b), hi};
        hi               -= static_cast<int>(b);
      }
    }
    auto                                                     io = inst.get_subnode_io();
    std::vector<std::pair<hhds::Pin_class, hhds::Pin_class>> rewires;
    for (auto out : inst.out_sorted_pins()) {
      const auto      pid = out.get_port_id();
      hhds::Pin_class src;
      if (pid == d.q_valid) {
        src = qv;
      } else if (pid == d.din_retry) {
        src = dr;
      } else if (auto w = leaf_window.find(pid); w != leaf_window.end()) {
        if (d.q.size() == 1) {
          src = q;
        } else {
          src = gu::create_get_mask(g, q, w->second.first, w->second.second).create_driver_pin(0);
          gu::set_bits(src, w->second.second - w->second.first);
          gu::set_unsign(src);
        }
      }
      if (src.is_invalid()) {
        continue;
      }
      for (const auto& e : out.out_edges()) {
        rewires.emplace_back(src, e.sink);
      }
    }
    (void)io;
    inst.del_node();
    for (const auto& [src, sink] : rewires) {
      src.connect_sink(sink);
    }
  }
  return static_cast<int>(todo.size());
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
    auto v   = pin("valid");
    auto st  = pin("stop");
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

    auto sv  = make_flop(g, n + ".shadowValid", 1);
    auto qv  = make_flop(g, n + ".priv_qValidla2", 1);
    auto sq  = make_flop(g, n + ".shadowq", bits);
    auto q   = make_flop(g, n + ".q", bits);
    auto svq = sv.create_driver_pin(0);
    auto qvq = qv.create_driver_pin(0);
    auto sqq = sq.create_driver_pin(0);
    auto qq  = q.create_driver_pin(0);

    auto            c1 = gate(g, Ntype_op::And, {qvq, st});
    auto            c2 = gate(g, Ntype_op::Or, {v, svq});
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
      const auto      pid = out.get_port_id();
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
