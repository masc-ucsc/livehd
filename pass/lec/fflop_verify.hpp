// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <functional>
#include <string>

#include "fflop.hpp"
#include "hhds/graph.hpp"

// The behaviour check of a fluid-flop candidate (graph/fflop.hpp): a def whose
// ports are a fluid flop's is collapsed into an Fflop cell only when lhd lec
// proves it equivalent to fflop.v of the same width (the reference_graph of its
// ports), unbounded, with q compared only while qValid is set (the payload of an
// empty fluid flop is don't-care, owner ruling 2026-11-30). The name alone
// (fflop, ___fstage_*, ___fflop_*, "fluid") only makes a def a candidate.
namespace livehd::lec {

struct Query_result;
struct Lec_options;
using Fluid_prover = std::function<Query_result(hhds::Graph*, hhds::Graph*, const Lec_options&)>;

// True when `io` behaves as fflop.v. Each def is proven once per process
// (keyed by its library and graph id); `why` gets the verdict of a refusal.
bool verify_fluid_flop(hhds::GraphIO& io, const livehd::fflop::Def_ports& d, std::string* why);

// The checked collapse: fflop::collapse_instances(g, verify_fluid_flop).
int collapse_verified_fluid_flops(hhds::Graph& g);

// With a keep filter (see livehd::fflop::collapse_instances): `keep(key)` gets
// "<graph entity>/<cell name>" of each verified instance.
int collapse_verified_fluid_flops(hhds::Graph& g, const std::function<bool(const std::string&)>& keep, bool warn,
                                  const Fluid_prover& prove = {});

}  // namespace livehd::lec
