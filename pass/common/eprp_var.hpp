// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <strings.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "hhds/graph.hpp"
#include "lnast.hpp"
#include "str_tools.hpp"

namespace livehd::opentimer {
class Physical_session;
}
namespace livehd::physical {
struct Parasitics;
struct Unplaced_wire;
}
namespace livehd::synth {
struct Depth_feedback;
struct Backsynth_seeds;
struct Aig_mapper;
struct Cone_plan;
class Preparation_memo;
class Io_store;
}

struct uPass_detuple_registry;

struct eprp_casecmp_str {
  struct nocase_compare {
    bool operator()(const unsigned char& c1, const unsigned char& c2) const { return std::tolower(c1) < std::tolower(c2); }
  };
  bool operator()(const std::string& s1, const std::string& s2) const {
    return std::lexicographical_compare(s1.begin(), s1.end(), s2.begin(), s2.end(), nocase_compare());
  }
};

class Eprp_var {
public:
  using Eprp_dict = absl::flat_hash_map<std::string, std::string>;
  using Eprp_graphs = std::vector<std::shared_ptr<hhds::Graph>>;
  using Eprp_lnasts = std::vector<std::shared_ptr<Lnast>>;

  struct Emitted_file {
    std::string name;
    std::string relative_path;
  };

  Eprp_dict dict;
  Eprp_dict stage_dict;
  Eprp_graphs graphs;
  Eprp_lnasts lnasts;
  // Files reported by the most recent file-emitting pass.
  std::vector<Emitted_file> emitted_files;
  // Typed in-memory placement RC, consumed by pass.opentimer. No file round trip.
  std::shared_ptr<const livehd::physical::Parasitics> physical_rc;
  // Ephemeral final-report handoff; consumed by pass.opentimer, never persisted.
  std::shared_ptr<livehd::opentimer::Physical_session> physical_timing_session;
  // Physical net launch cuts (e.g. reset distribution), shared with placement STA.
  std::set<std::string> physical_timing_cuts;
  std::shared_ptr<livehd::synth::Io_store> synthesis_feedback;
  // A synthesis driver may price two private candidate libraries before USYN
  // publishes either. The callback must leave both input libraries unchanged.
  std::function<bool(hhds::GraphLibrary&, hhds::GraphLibrary&, std::string&)> prefer_mapping;
  // The driver owns timing. USYN owns both logical and mapped candidates
  // until the synchronous comparison returns. Only the winner is published.
  using Try_multiplier = std::function<hhds::GraphLibrary*(const std::string&)>;
  std::function<bool(hhds::GraphLibrary&, const std::vector<std::string>&, const Try_multiplier&)> choose_multiplier;
  std::shared_ptr<const livehd::synth::Depth_feedback> depth_feedback;

  // Share the resolved unplaced Liberty wire model across BSYN ware trials.
  std::shared_ptr<const livehd::physical::Unplaced_wire> ware_wire;
  std::shared_ptr<livehd::synth::Backsynth_seeds> backsynth_seeds;
  std::shared_ptr<const livehd::synth::Aig_mapper> aig_mapper;
  std::shared_ptr<const livehd::synth::Cone_plan> cone_plan;
  // The source prepared once for every mapping of one command. Never shared with a concurrent worker.
  std::shared_ptr<livehd::synth::Preparation_memo> preparation;
  // Engaged only on the private copy used to price an optional cover.
  // A refused mapping returns its reason here instead of failing the selected design.
  std::optional<std::string> cover_refusal;

  // Optional stable ordering for a mixed forest reconstructed from persisted
  // and freshly parsed units. pass.upass applies it after lambda extraction,
  // when every named tree exists again. Empty means preserve insertion order.
  std::vector<std::string> lnast_order_hint;

  // File-scoped record layouts and import aliases shared across elaboration rounds.
  std::shared_ptr<uPass_detuple_registry> pyrope_type_layouts;

  // Unresolved live imports surfaced by pass.upass when invoked
  // with import_defer:1 (the kernel's iterate-until-converged loop consumes
  // them): (unit that hit the import, import string as written). Empty after
  // a fully-resolved run.
  std::vector<std::pair<std::string, std::string>> unresolved_imports;

  Eprp_var() {
    dict.clear();
    stage_dict.clear();
    graphs.clear();
    lnasts.clear();
    physical_rc.reset();
    physical_timing_session.reset();
    lnast_order_hint.clear();
  }

  Eprp_var(const Eprp_dict& _dict) : dict(_dict) {}

  void add(const std::shared_ptr<hhds::Graph>& graph);
  void add(const std::shared_ptr<Lnast>& lnast);
  void add(std::string_view name, std::string_view value);
  void set_stage_labels(const Eprp_dict& _dict) { stage_dict = _dict; }
  [[nodiscard]] std::string_view get_stage(std::string_view name, std::string_view default_value = "") const;

  [[nodiscard]] bool has_label(std::string_view name) const { return dict.find(name) != dict.end(); };

  [[nodiscard]] std::string_view get(std::string_view name, std::string_view default_value = "") const;

  void clear() {
    aig_mapper.reset();
    cone_plan.reset();
    preparation.reset();
    cover_refusal.reset();
    pyrope_type_layouts.reset();
    physical_timing_session.reset();
    dict.clear();
    stage_dict.clear();
    graphs.clear();
    lnasts.clear();
    emitted_files.clear();
  }

  [[nodiscard]] bool empty() const { return dict.empty() && graphs.empty(); }
};
