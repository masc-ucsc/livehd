// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>

#include "mapper.hpp"
#include "region_import.hpp"
#include "residual.hpp"
#include "xag_balance.hpp"

namespace livehd::bsyn {

// The two graphs share values, not node numbers. Expanding an XOR, structural
// hashing and a complemented representative all break a node-number mapping.
struct Backseed {
  xag::Semantic_region region;
  tmap::Subject subject;
  std::vector<uint32_t> literals;
  uint32_t literal(xag::Xsignal x) const { return literals.at(x.id) ^ uint32_t(x.inverted); }
  std::string structure;
  // Subject node -> XAG signal, also for the interior of expanded XORs.
  std::vector<xag::Xsignal> reverse;
  std::vector<uint32_t> cover, types;
  std::vector<std::vector<uint32_t>> inputs;
  // Cache hits need only the physical binding and literal bounds. The XAG
  // and mapper scratch graph belong to cold construction.
  size_t cached_nodes = 0;
  // The knobs the region was mapped with (synth::Region_form), so that a later round can start from them.
  uint32_t form = 0;
  size_t subject_size() const { return cached_nodes ? cached_nodes : reverse.size(); }
  std::string bindings() const;
  static std::unique_ptr<Backseed> restore(std::string_view data);
  bool bind_cover(const synth::Cell_netlist& net, const tmap::Match_library& lib);
  std::optional<uint32_t> instance(std::string_view name) const;
  xag::Xsignal signal(uint32_t lit) const {
    auto x = reverse.at(lit / 2);
    return lit & 1 ? ~x : x;
  }
  double import_ms = 0, balance_ms = 0, cleanup_ms = 0;
  size_t aig_roots = 0;   // choices of a mixed graph
  size_t aig_merged = 0;  // AND-only nodes found equal to an original node
  size_t aig_alike = 0;   // AND-only nodes with the simulation patterns of an original node
  uint64_t aig_swept = 0, aig_rewrites = 0, aig_resubs = 0;
  size_t word_saved = 0;                // gates that factoring the words of the region saves
  uint64_t chains = 0, chain_taps = 0;  // shared chains given a prefix network, and their stages it serves
};

// Compare all PO and D pins on independent PI/Q assignments. An undecided
// solver run cannot certify a seed.
enum class Seed_proof { proven, different, invalid, undecided };
Seed_proof prove_backseed(const synth::Lnet& source, const synth::Cell_netlist& mapped, const synth::Cell_library& cells);

// `mode`: balanced (balance only), clean (also the residual cleanup) or native (the order of the ordinary mapper).
// A direct seed never copies a gate. `chains` is the network a chain read at every stage gets (a fixed-priority
// grant, a first-free search): it follows the adder architecture of the run. `late` has the logic levels in front
// of each region input (empty: none): the balance puts a late input near the output.
std::unique_ptr<Backseed> build_backseed(const synth::Lnet& net, const synth::Source_state_table& source, bool native_xor, std::string_view mode,
                                         xag::Budget& work, std::string& reason, xag::Chain_prefix chains = xag::Chain_prefix::ripple,
                                         std::span<const uint32_t> late = {}, bool factor = false, bool split_late = false, bool word = false);

// How the AND-only implementation of a region is optimized before the cover sees it. The outputs keep their order.
using And_optimizer = std::function<xag::Residual_result(const xag::Xag&, std::span<const xag::Xsignal>, xag::Budget&)>;
xag::Residual_result optimize_ands(const xag::Xag& graph, std::span<const xag::Xsignal> outputs, xag::Budget& work);

// Optimize an AND-only implementation of the same region and return one graph with both: every PO and D cone of
// the original names its AND-only cone as a mapping choice, so a single cover picks between them cut by cut. A null
// result with work left means keep the original seed.
std::unique_ptr<Backseed> mix_topologies(const Backseed& original, xag::Budget& work, std::string& reason, const And_optimizer& optimize = optimize_ands);
// The AND-only implementation without the original.
std::unique_ptr<Backseed> and_topology(const Backseed& original, xag::Budget& work, std::string& reason, const And_optimizer& optimize);

}  // namespace livehd::bsyn

namespace livehd::synth {
// A region definition can occur on several paths. Its policy must be shared by
// all of them. Names come from the partition, never from a cell-name prefix.
struct Cone_choice {
  bool prefix = false, reverse = false, clean = false;
  // Region input bit -> arrival in inverter delays, for the late ones. Whole units: a small change upstream does not
  // remap the region.
  std::map<std::string, uint32_t, std::less<>> late;
  bool split_late = false;
  // Delay target of the region in ps, from the same clock edge as `late`. Zero keeps the budget of the flow, which
  // starts at the region inputs: with late inputs almost every output would miss it and lose its area recovery.
  float target = 0;
  // Region output bit -> the time the rest of the design needs it, in inverter delays from the same clock edge. An
  // output with time to spare is mapped for area next to a late one. Only read with a target.
  std::map<std::string, int32_t, std::less<>> due;
  // Area worth one ps of the design. Set: the region maps its forms one knob at a time against `late` and `due` and keeps the
  // cheapest. `prefix` and `reverse` then say which knobs it has. Zero: the form named above.
  float price = 0;
  // The form (Region_form) an earlier round chose for the region: map that one only.
  std::optional<uint32_t> form;
  bool operator==(const Cone_choice&) const = default;
};
struct Cone_plan {
  std::map<std::string, Cone_choice, std::less<>> regions;
  std::string cache_directory;
  bool register_file = false;
};
// One collection per candidate hierarchy. No process-global state or
// borrowed handles into the private region writer survive the mapping call.
struct Backsynth_seeds {
  Cone_plan available;
  bool ware_already_fastest = false;
  std::mutex mutex;
  std::string recipe;
  std::map<std::string, std::unique_ptr<const bsyn::Backseed>> regions;
};
}  // namespace livehd::synth
