// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "fflop_verify.hpp"

#include <chrono>
#include <format>
#include <mutex>
#include <utility>

#include <cstdio>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "node_util.hpp"
#include "debug_env.hpp"
#include "query.hpp"

namespace livehd::lec {

namespace {

struct Verdict_memo {
  bool        ok = false;
  std::string why;
};

// The state element (flop or latch) behind output port `name` of `g`, through
// wires and slices, and through one OR when `through_or` (dinRetry = shadowValid
// | reset): its node name, or empty.
std::string state_behind(hhds::Graph& g, std::string_view name, bool through_or) {
  auto sink = g.get_output_pin(name);
  if (sink.is_invalid()) {
    return {};
  }
  std::vector<hhds::Pin_class> work{sink.get_driver_pin()};
  for (int hop = 0; hop < 8 && !work.empty(); ++hop) {
    auto drv = work.back();
    work.pop_back();
    if (drv.is_invalid()) {
      continue;
    }
    auto       n  = drv.get_master_node();
    const auto op = livehd::graph_util::type_op_of(n);
    if (op == Ntype_op::Flop || op == Ntype_op::Latch) {
      return std::string{livehd::graph_util::node_name_of(n)};
    }
    if (op == Ntype_op::Get_mask || op == Ntype_op::Sext || (through_or && op == Ntype_op::Or)) {
      for (auto in : n.inp_sorted_pins()) {
        work.push_back(in.get_driver_pin());
      }
    }
  }
  return {};
}

// Explicit state pairs (reference register = candidate state element) found by
// structure, so the inductive step relates the four registers whatever the
// candidate names them: the one behind q is q, behind qValid priv_qValidla2,
// behind dinRetry shadowValid, and the one remaining payload-wide one shadowq.
std::vector<std::pair<std::string, std::string>> structural_pairs(hhds::Graph& impl, const hhds::GraphIO& io,
                                                                  const livehd::fflop::Def_ports& d,
                                                                  std::string_view cell) {
  std::vector<std::pair<std::string, std::string>> pairs;
  const auto out_name = [&](hhds::Port_id pid) {
    for (const auto& p : io.get_output_pin_decls()) {
      if (p.port_id == pid) {
        return p.name;
      }
    }
    return std::string{};
  };
  absl::flat_hash_set<std::string> used;
  const auto add = [&](std::string_view reg, const std::string& state) {
    if (!state.empty() && used.insert(state).second) {
      pairs.emplace_back(std::format("{}.{}", cell, reg), std::format("{}.{}", cell, state));
    }
  };
  if (d.q.size() == 1) {
    add("q", state_behind(impl, out_name(d.q.front().first), false));
  }
  add("priv_qValidla2", state_behind(impl, out_name(d.q_valid), false));
  add("shadowValid", state_behind(impl, out_name(d.din_retry), true));
  std::string shadow;
  int         wide = 0;
  for (auto n : impl.body().nodes()) {
    const auto op = livehd::graph_util::type_op_of(n);
    if ((op != Ntype_op::Flop && op != Ntype_op::Latch) || !livehd::graph_util::has_name(n)) {
      continue;
    }
    const std::string nm{livehd::graph_util::node_name_of(n)};
    if (used.contains(nm) || livehd::graph_util::bits_of(n.get_driver_pin(0)) != static_cast<int32_t>(d.bits)) {
      continue;
    }
    shadow = nm;
    ++wide;
  }
  if (wide == 1) {
    add("shadowq", shadow);
  }
  return pairs;
}

std::string port_name(const hhds::GraphIO& io, hhds::Port_id pid, bool output) {
  for (const auto& p : output ? io.get_output_pin_decls() : io.get_input_pin_decls()) {
    if (p.port_id == pid) {
      return p.name;
    }
  }
  return {};
}

bool clear_is_unused(hhds::Graph& impl, const hhds::GraphIO& io, const livehd::fflop::Def_ports& d) {
  if (d.clear == hhds::Port_invalid || d.registered_io) {
    return false;
  }
  const auto clear = impl.get_input_pin(port_name(io, d.clear, false));
  return !clear.is_invalid() && clear.out_edges().empty();
}

bool verify_with(hhds::GraphIO& io, const livehd::fflop::Def_ports& d, std::string* why, const Fluid_prover& prove) {
  static std::mutex                                     mu;
  static absl::flat_hash_map<std::string, Verdict_memo> memo;
  // The reference graphs live in their own library: they never join the
  // design's, and one library is enough for the whole process.
  static hhds::GraphLibrary scratch;
  // A def is checked with its clear honored, or (an instance that ties clear
  // off: d.clear unset by the caller) with the reference ignoring it.
  const auto key = std::format("{}:{}:{}:{}", static_cast<const void*>(io.get_library()), io.get_gid(), d.clear == hhds::Port_invalid ? 0 : 1,
                               d.registered_io ? 1 : 0);
  std::lock_guard           lock(mu);
  if (auto it = memo.find(key); it != memo.end()) {
    if (!it->second.ok && why != nullptr) {
      *why = it->second.why;
    }
    return it->second.ok;
  }
  Verdict_memo v;
  auto         impl = io.get_graph();
  if (!impl) {
    v.why = "no body";
  } else if (clear_is_unused(*impl, io, d)) {
    // The reference clears qValid on flush. A body with no reader of clear cannot implement
    // that obligation. The caller separately proves the no-clear model for tied-off instances.
    v.why = "the declared clear input is unused";
  } else {
    // Both sides share one shell (the def's ports, posedge registers around the
    // fluid ports for a latch / negedge body): the reference fluid flop and the
    // candidate's own body, each as instance `u`.
    auto ref  = livehd::fflop::reference_graph(scratch, io, d);
    std::string cand_why;
    auto        cand = livehd::fflop::candidate_graph(scratch, io, d, impl.get(), &cand_why);
    Lec_options o;
    o.engine          = "auto";
    o.effort          = Effort::Legacy;  // a proof, not a sample
    o.work_budget     = 10;
    o.min_work        = 5;
    o._work_end       = livehd::work_clock::now() + std::chrono::seconds(o.work_budget);
    o.valid_qualified = true;
    o.match           = structural_pairs(*impl, io, d, "u");
    // The payload of an empty fluid flop is don't-care: every q leaf is compared
    // only while qValid is set.
    const auto qvalid = port_name(io, d.q_valid, true);
    for (const auto& [pid, bits] : d.q) {
      (void)bits;
      if (auto q = port_name(io, pid, true); !q.empty() && !qvalid.empty()) {
        o.valid_outputs.emplace_back(q, qvalid);
      }
    }
    if (!cand) {
      v.why = cand_why.empty() ? "its body cannot be inlined for the check" : cand_why;
      memo.emplace(key, v);
      if (why != nullptr) {
        *why = v.why;
      }
      return false;
    }
    const auto r = prove ? prove(ref.get(), cand.get(), o) : prove_equal(ref.get(), cand.get(), o);
    v.ok         = r.verdict == Verdict::Proven && !r.bounded && !r.unsupported && !r.nothing_compared;
    if (!v.ok && livehd::debug::env<"LHD_FFLOP_VERIFY_LOG">() != nullptr) {
      std::fprintf(stderr, "fflop_verify %s: %s\n  witness: %s\n", std::string(io.get_name()).c_str(), r.detail.c_str(), r.witness.c_str());
    }
    if (!v.ok) {
      const char* word = r.verdict == Verdict::Refuted ? "refuted" : (r.verdict == Verdict::Proven ? "only bounded" : "undecided");
      v.why            = std::format("not equivalent to fflop.v ({}): {}", word, r.detail.substr(0, 240));
    }
  }
  if (!v.ok && why != nullptr) {
    *why = v.why;
  }
  const bool ok = v.ok;
  memo.emplace(key, std::move(v));
  return ok;
}

}  // namespace

bool verify_fluid_flop(hhds::GraphIO& io, const livehd::fflop::Def_ports& d, std::string* why) {
  return verify_with(io, d, why, {});
}

int collapse_verified_fluid_flops(hhds::Graph& g) {
  return livehd::fflop::collapse_instances(g, [](hhds::GraphIO& io, const livehd::fflop::Def_ports& d, std::string* why) {
    return verify_fluid_flop(io, d, why);
  });
}

int collapse_verified_fluid_flops(hhds::Graph& g, const std::function<bool(const std::string&)>& keep, bool warn,
                                  const Fluid_prover& prove) {
  return livehd::fflop::collapse_instances(
      g,
      [&](hhds::GraphIO& io, const livehd::fflop::Def_ports& d, std::string* why) { return verify_with(io, d, why, prove); },
      keep,
      warn);
}

}  // namespace livehd::lec
