// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "pass_semdiff.hpp"

#include <cstdlib>
#include <string>
#include <string_view>

#include "diag.hpp"
#include "semdiff.hpp"

using namespace livehd;

static Pass_plugin plugin("pass_semdiff", Pass_semdiff::setup);

Pass_semdiff::Pass_semdiff(const Eprp_var& var) : Pass("pass.semdiff", var) {}

namespace {
bool parse_bool(std::string_view v) { return v != "false" && v != "0" && !v.empty(); }
}  // namespace

void Pass_semdiff::setup() {
  Eprp_method m("pass.semdiff", "Structural diff/match: mark corresponding nodes of ref=graph0 and impl=graph1 with a shared `match` id",
                &Pass_semdiff::semdiff);

  m.add_label_optional("matching_names", "anchor internal flops/mems by hierarchical name", "false");
  m.add_label_optional("state_pairing", "tier-2: full-match (SRP/ERP signature) pairing of name-unmatched state cells", "false");
  m.add_label_optional("id_granularity", "id per matched node-pair (pair) or per connected region (region)", "pair");

  m.add_label_optional("stats",
                       "design health check: aggregate node/register/memory match report. A PRESET — implies "
                       "matching_names and state_pairing (an explicit --set of any of those still wins), since "
                       "whole-design correspondence is what the report answers. A memory one side lowered to registers "
                       "pairs as a storage bank (`<mem>._mem[i][b]`, or the cgen wrapper's `data` spellings); one that "
                       "lost unread bits is a partial bank, a name relation only. Unpaired impl state is explained as "
                       "lowered-memory bits, inserted clock gates, or other",
                       "false");
  m.add_label_optional("input_usage",
                       "compare data and control sources at matched state and outputs (off, changes or all). Implies --stats. "
                       "Changes lists ref-only and impl-only inputs. All includes shared source pairs. Clock and reset pins are not "
                       "compared. Diagnostic only",
                       "off");
  m.add_label_optional("dump_state", "print per-state-cell pairing outcome (matcher iteration aid)", "false");
  m.add_label_optional("hier", "sweep every def pair (entity-paired; --top scopes to its subtree) and aggregate state stats (false = one top pair)", "true");
  m.add_label_optional("save", "save both lg: libraries back (default: on; off under stats iteration sweeps)", "");
  m.add_label_optional("match",
                       "explicit state pairs 'ref=impl' (comma/newline-separated) or @FILE, the formal.lec.match "
                       "spelling: tier-1 anchors like a name match",
                       "");
  m.add_label_optional("fflop",
                       "collapse every fluid flop into one Fflop cell on both sides first (graph/fflop.hpp): an instance "
                       "of a fluid-flop module (Verilog fflop of tech/rtl/fluid, a Pyrope fluid stage's ___fstage_*/___fflop_* "
                       "lambda, or \"fluid\" in the def or instance name) whose def lhd lec proves equivalent to fflop.v. "
                       "Default: on when the run does not save the libraries back (save=0, the --stats default)",
                       "");
  m.add_label_optional("inline_absent",
                       "dissolve each instance whose def the other side lacks (a cgen memory wrapper, a synthesis "
                       "region) into its caller first, as lec[hier] does (default: on under stats; needs save off)",
                       "");
  m.add_label_optional("name_noise", "experiment: destroy this fraction of impl-side state keys before tier-1 (0..1)", "0");
  m.add_label_optional("noise_seed", "selects which keys name_noise destroys (deterministic)", "1");
  m.add_label_optional("synalign_maxiter", "tier-2 fixed-point round cap (default 64 = converge; 1 = no propagation)", "64");
  m.add_label_optional("explain_noise", "deep-dump up to N noised-but-unrecovered cells (twin signature diff + bucket)", "0");
  register_pass(m);
}

void Pass_semdiff::semdiff(Eprp_var& var) {
  if (var.graphs.size() < 2) {
    livehd::diag::err("pass.semdiff", "semdiff-needs-pair", "internal")
        .msg("pass.semdiff needs two designs (ref, impl); got {} graph(s)", var.graphs.size())
        .fatal();
    return;
  }

  semdiff::Semdiff_options o;
  o.matching_names = parse_bool(var.get("matching_names", "false"));
  o.state_pairing = parse_bool(var.get("state_pairing", "false"));
  auto usage = var.get("input_usage", "off");
  if (usage != "off" && parse_bool(usage)) {
    if (usage != "all" && usage != "changes" && usage != "true" && usage != "1") {
      livehd::diag::err("pass.semdiff", "semdiff-bad-input-usage", "usage")
          .msg("pass.semdiff input_usage expects off|changes|all, got '{}'", usage)
          .fatal();
      return;
    }
    o.input_usage = usage == "all" ? semdiff::Input_usage_mode::all : semdiff::Input_usage_mode::changes;
    o.matching_names = o.state_pairing = true;
  }
  o.dump_state = parse_bool(var.get("dump_state", "false"));
  o.id_granularity = std::string{var.get("id_granularity", "pair")};
  o.name_noise = std::strtod(std::string{var.get("name_noise", "0")}.c_str(), nullptr);
  o.noise_seed = std::strtoull(std::string{var.get("noise_seed", "1")}.c_str(), nullptr, 10);
  o.synalign_maxiter = static_cast<uint32_t>(std::strtoul(std::string{var.get("synalign_maxiter", "64")}.c_str(), nullptr, 10));

  auto result = semdiff::structural_match(var.graphs[0].get(), var.graphs[1].get(), o);
  if (o.input_usage != semdiff::Input_usage_mode::off) {
    result.input_usage.print(var.graphs[0]->get_name());
  }
}
