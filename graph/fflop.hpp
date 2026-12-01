// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "hhds/graph.hpp"

// The fluid flop (`Ntype_op::Fflop`, graph/cell.hpp): ONE cell is one
// fflop.v (ware/fluid/fflop.v, USE_SELF_W2R1). Two entries, the main `q`
// and the `shadowq`, a valid for each, all on the posedge:
//
//   c1 = qValid & stop                  (resend: the token out is retried)
//   c2 = valid | shadowValid            (a token is pending)
//   shadowValid' = !(reset|flush) & c1 & c2
//   qValid'      = !(reset|flush) & (c1 | c2)
//   shadowq'     = shadowValid ? shadowq : din
//   q'           = c1 ? q : (shadowValid ? shadowq : din)
//   dinRetry     = shadowValid | reset  (combinational in reset, as fflop.v)
//
// Sinks: valid (dinValid), clock_pin, din, flush (fflop.v's clear: empties
// both entries, never retries the producer), stop (qRetry), reset_pin.
// Drivers: q (pid 0), qValid (pid 1), dinRetry (pid 2). Latch-based and
// negedge implementations of the retry-stage library (mascrtl
// stage_flop_retry / stage_latch_retry) are legal implementations of the same
// behaviour (owner ruling 2026-11-30) when the inputs change after the posedge.
//
// Producers: collapse_instances() turns an instance of a fluid-flop module
// (the Verilog `fflop` of ware/fluid and its parameter specializations, the
// Pyrope translation of it, and the generated `___fstage_*` lambda of a
// Pyrope `fluid stage[1]`) into one cell. Consumers that do not model the
// cell call expand(), which rebuilds the fflop.v decomposition above in plain
// Flops named `<cell>.q`, `<cell>.shadowq`, `<cell>.shadowValid` and
// `<cell>.priv_qValidla2` (fflop.v's register names).
namespace livehd::fflop {

inline constexpr hhds::Port_id q_pid        = 0;
inline constexpr hhds::Port_id qvalid_pid   = 1;
inline constexpr hhds::Port_id dinretry_pid = 2;

// The ports of a module definition that is one fluid flop. A payload port may
// be one bus or a tuple held in leaves (`din.a`, `din.b`, ...): `din`/`q`
// list the leaves most-significant first (declaration order), so the cell's
// bus is their Verilog-style concatenation.
struct Def_ports {
  hhds::Port_id                                   clk       = hhds::Port_invalid;
  hhds::Port_id                                   reset     = hhds::Port_invalid;
  hhds::Port_id                                   clear     = hhds::Port_invalid;
  hhds::Port_id                                   din_valid = hhds::Port_invalid;
  hhds::Port_id                                   q_retry   = hhds::Port_invalid;
  hhds::Port_id                                   q_valid   = hhds::Port_invalid;
  hhds::Port_id                                   din_retry = hhds::Port_invalid;
  std::vector<std::pair<hhds::Port_id, uint32_t>> din;  // (port, bits), MSB leaf first
  std::vector<std::pair<hhds::Port_id, uint32_t>> q;
  uint32_t                                        bits = 0;
  // Behaviour-check mode, set by collapse_instances for a body with a latch or
  // a negedge flop (a mascrtl retry stage): such a stage is a fluid flop only
  // when its inputs change right after the posedge (owner ruling 2026-11-30),
  // which holds when every input comes from a posedge flop or a fluid flop. The
  // check then registers every input and output with a posedge flop on both
  // sides.
  bool registered_io = false;
};

// True when `io`'s body holds a latch or a negedge flop.
[[nodiscard]] bool has_phase_state(hhds::GraphIO& io);

// The family a def name belongs to: "fflop" (Verilog `fflop`, `fflop_p<N>`,
// with or without a `__k<hash>` specialization suffix), "fstage" (a Pyrope
// `___fstage_*` lambda), "pfflop" (the `___fflop_*` mod of a fluid stage in a
// `fluid f::[fflop=true]` body), "fluid" (any other module whose name contains
// "fluid", case-insensitive: a candidate only, collapsed after a behaviour
// check), or empty.
[[nodiscard]] std::string def_family(std::string_view def_name);

// The fluid-flop ports of `io` when its name is in a family above, its ports
// are the fluid flop's and its body holds exactly the fluid flop's state
// (four Flops, or two when the shadow was folded away; no other state, no
// instance). `why` gets the reason of a refusal.
// allow_latch: the body may hold latches too (a latch-based retry stage), and any
// name is accepted; only meaningful when a behaviour check decides afterwards.
[[nodiscard]] std::optional<Def_ports> fluid_flop_def(hhds::GraphIO& io, std::string* why = nullptr, bool allow_latch = false);

// Bodies for instances whose def has none (a netlist's library cells): lhd lec
// sets this from its --lib cell models (gids are name-hash stable, so an
// instance's subnode gid is its model's) around the collapse; an empty function
// clears it. Used when a candidate is flattened for its behaviour check.
void set_cell_resolver(std::function<hhds::Graph*(hhds::Gid)> resolver);

// A behaviour check: true when the def behaves as fflop.v (pass/lec/fflop_verify
// proves it against reference_graph). `why` gets the reason of a refusal.
using Verifier = std::function<bool(hhds::GraphIO&, const Def_ports&, std::string*)>;

// Replace every Sub instance in `g` whose def is a fluid flop by one Fflop
// cell named like the instance. Returns how many were replaced.
int collapse_instances(hhds::Graph& g);

// The checked form: a candidate is an instance whose def is in a family above
// or whose def or instance name contains "fluid"; it is collapsed only when its
// ports are a fluid flop's and `verify` accepts the def (latch bodies allowed).
// Each def is checked once per call.
int collapse_instances(hhds::Graph& g, const Verifier& verify);

// The same, where `keep(key)` decides each accepted instance: key is
// "<graph entity>/<cell name>"; false leaves the instance as it is. A keep
// that records keys and returns false is a probe; `warn` false silences the
// refusal warnings (for a probe pass). lhd lec probes both sides and collapses
// only the keys both accept: a fluid flop implemented differently (a negedge
// stage vs fflop.v) is renamed only where its counterpart is too.
int collapse_instances(hhds::Graph& g, const Verifier& verify, const std::function<bool(const std::string&)>& keep, bool warn);

// A new graph in `lib` with `model`'s ports whose body is one fluid flop (the
// fflop.v decomposition of an Fflop cell named `u`) wired to those ports: the
// reference a behaviour check proves a candidate def against. With
// d.registered_io every fluid input (din, dinValid, qRetry, clear) reaches the
// cell through a posedge flop `__rin_<port>` and every output leaves through one
// `__rout_<port>`: inputs that change right after the posedge, outputs sampled at
// the next one.
[[nodiscard]] std::shared_ptr<hhds::Graph> reference_graph(hhds::GraphLibrary& lib, hhds::GraphIO& model, const Def_ports& d);

// The candidate side of the same check: a new graph in `lib` with `model`'s
// ports whose body is `def` (the candidate's own body) inlined as instance `u`,
// with the same posedge registers as reference_graph when d.registered_io.
// Null when the body cannot be inlined.
// With d.registered_io the candidate's negedge flops are then retimed to posedge
// (sound because every input is registered: see retime_negedge_to_posedge); a
// latch body, or a cone the retiming cannot split, gives null with `why` set.
[[nodiscard]] std::shared_ptr<hhds::Graph> candidate_graph(hhds::GraphLibrary& lib, hhds::GraphIO& model, const Def_ports& d,
                                                         hhds::Graph* def, std::string* why = nullptr);

// Replace every Fflop cell of `g` by its fflop.v decomposition. Returns how
// many cells were expanded.
int expand(hhds::Graph& g);

[[nodiscard]] bool has_fflop(hhds::Graph& g);

}  // namespace livehd::fflop
