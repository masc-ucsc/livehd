// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "lhd_formal_signoff.hpp"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <print>
#include <set>
#include <sstream>
#include <vector>

#include "hash_util.hpp"
#include "lhd_kernel_internal.hpp"
#include "prp2lnast.hpp"

namespace lhd {

namespace {

using livehd::lec::Prop_result;
using livehd::lec::Verdict;
using livehd::lec::Verify_result;

constexpr std::string_view k_wall = "wall.";
constexpr std::string_view k_unit = "__ct_unit";

std::string goal_label(const Prop_result& p) {
  std::string_view s = p.msg;
  if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
    s = s.substr(1, s.size() - 2);
  }
  return std::string(s);
}

bool proven(const Prop_result& p) { return p.verdict == Verdict::Proven && !p.vacuous_guard; }

// The goal a wall takes as a fact: the unit proves what its callers use, and
// each caller proves what the unit assumes.
const Prop_result* counterpart(const Verify_result& r, const Prop_result& p) {
  const auto label = goal_label(p).substr(k_wall.size());
  const auto inside = p.instance.ends_with(k_unit);
  auto at = p.instance;
  if (inside) {
    at.resize(at.size() - std::min(at.size(), k_unit.size() + 1));
  } else {
    at += (at.empty() ? "" : ".") + std::string(k_unit);
  }
  const auto it = std::ranges::find_if(r.props, [&](const Prop_result& q) { return q.kind != "assume" && q.instance == at && goal_label(q) == label; });
  return it == r.props.end() ? nullptr : &*it;
}

// `Lambda.kind.name`, or the place of an assertion with no contract.
std::string full_name(const Prop_result& p) {
  const auto label = goal_label(p);
  const Prp2lnast::Contract_goal* hit = nullptr;
  for (const auto& g : Prp2lnast::contract_goal_list()) {
    if (g.name == label && (hit == nullptr || p.loc.ends_with(std::format("{}:{}", g.file, g.line)))) {
      hit = &g;
    }
  }
  return hit != nullptr ? hit->unit + "." + label : p.loc + (label.empty() ? "" : "." + label);
}

struct Waiver {
  std::string digest;
  std::string reason;
  bool used = false;
};

std::map<std::string, Waiver> read_waivers(const std::string& path) {
  std::map<std::string, Waiver> out;
  if (path.empty()) {
    return out;
  }
  std::ifstream f(path);
  if (!f) {
    throw Lhd_error{"missing_file", std::format("formal.waivers: cannot read '{}'", path), "a waiver file has one `Lambda.kind.name digest reason` per line"};
  }
  std::string line;
  for (int n = 1; std::getline(f, line); ++n) {
    std::istringstream in(line);
    std::string name;
    Waiver w;
    if (!(in >> name) || name.front() == '#') {
      continue;
    }
    in >> w.digest >> std::ws;
    std::getline(in, w.reason);
    if (w.digest.empty() || w.reason.empty()) {
      throw Lhd_error{"config", std::format("{}:{}: a waiver is `goal digest reason`", path, n), "say why the goal is accepted without a proof"};
    }
    if (!out.emplace(name, std::move(w)).second) {
      throw Lhd_error{"config", std::format("{}:{}: `{}` is waived twice", path, n, name), "keep one of them"};
    }
  }
  return out;
}

struct Goal {
  std::vector<const Prop_result*> rows;  // one per instance
  std::string why;                       // open: no row
  std::string text;                      // open: what it says
};

std::string digest_of(const Goal& g) {
  std::set<std::string> parts;
  for (const auto* p : g.rows) {
    parts.insert(p->cone_digest.empty() ? p->msg : p->cone_digest);
  }
  auto h = livehd::hash_util::fnv1a64(g.text);
  for (const auto& p : parts) {
    h = livehd::hash_util::combine64(h, livehd::hash_util::fnv1a64(p));
  }
  return std::format("{:016x}", h);
}

std::string json_list(const std::vector<std::string>& items) {
  std::string out;
  for (const auto& i : items) {
    out += std::format("{}\n    \"{}\"", out.empty() ? "" : ",", json_escape_min(i));
  }
  return "[" + out + (items.empty() ? "" : "\n  ") + "]";
}

}  // namespace

Wall_fact wall_fact(const Verify_result& r, const Prop_result& p) {
  if (p.kind != "assume" || !goal_label(p).starts_with(k_wall)) {
    return Wall_fact::none;
  }
  const auto* q = counterpart(r, p);
  return q == nullptr ? Wall_fact::missing : proven(*q) ? Wall_fact::proven : Wall_fact::open;
}

void print_conditional(const Verify_result& r) {
  std::set<std::string> said;
  for (const auto& p : r.props) {
    const auto fact = wall_fact(r, p);
    if (fact != Wall_fact::open && fact != Wall_fact::missing) {
      continue;
    }
    const auto label = goal_label(p).substr(k_wall.size());
    const auto unit = p.instance.ends_with(k_unit) ? "its callers" : "the unit";
    if (said.insert(label + p.instance).second) {
      std::print("  CONDITIONAL on `{}` of [{}], which {} did not prove{}\n", label, p.instance, unit,
                 fact == Wall_fact::missing ? " (not a goal of this run)" : "");
    }
  }
}

std::string sign_off(const Verify_result& r, std::string_view top, const std::string& waiver_path, const std::string& json_path, const Lean_proofs& lean,
                     const std::vector<std::string>* consistency, const std::string& consistency_run) {
  auto waivers = read_waivers(waiver_path);
  std::map<std::string, Goal> goals;
  std::vector<std::string> trusted;
  std::set<std::string> bounded;
  std::set<std::string> once;
  const auto trust = [&](const std::string& what) {
    if (once.insert(what).second) {
      trusted.push_back(what);
    }
  };
  std::vector<std::string> failed;
  int depth = -1;
  for (const auto& p : r.props) {
    if (p.kind == "cover") {
      continue;
    }
    if (p.kind != "assume") {
      goals[full_name(p)].rows.push_back(&p);
      if (const auto l = lean.find(&p); l != lean.end()) {
        for (const auto& axiom : l->second) {
          trust(std::format("compiled code in the Lean proof of {}: {}", full_name(p), axiom));
        }
      } else if (proven(p) && !p.unbounded) {
        bounded.insert(full_name(p));
        depth = depth < 0 ? p.proven_to : std::min(depth, p.proven_to);
      }
      continue;
    }
    if (!livehd::lec::is_unchecked_assume_class(p.aclass)) {
      if (!proven(p)) {
        goals[full_name(p)].rows.push_back(&p);  // a helper nobody could prove
      }
      continue;
    }
    if (wall_fact(r, p) == Wall_fact::missing) {
      failed.push_back(std::format("{} is used at [{}], and no goal of this run proves it", goal_label(p).substr(k_wall.size()), p.instance));
    } else if (wall_fact(r, p) == Wall_fact::none) {
      trust(std::format("{} {}", goal_label(p).starts_with("requires") ? "a condition on the inputs of the top:" : "assumed, not checked:", full_name(p)));
    }
  }
  for (const auto& g : Prp2lnast::contract_goal_list()) {
    if (g.open) {
      auto& goal = goals[g.unit + "." + g.name];
      goal.why = g.why;
      goal.text = g.text;
    }
  }
  // A goal that never reached the solver. In a unit that is part of the design it
  // is left; a unit with no instance there says nothing about the design.
  {
    std::set<std::string> here{std::string(top.substr(top.rfind('.') + 1))};
    std::set<std::string> absent;
    for (const auto& g : Prp2lnast::contract_goal_list()) {
      if (goals.contains(g.unit + "." + g.name)) {
        here.insert(g.unit);
      }
    }
    for (const auto& g : Prp2lnast::contract_goal_list()) {
      const auto name = g.unit + "." + g.name;
      if (goals.contains(name)) {
        continue;
      }
      if (here.contains(g.unit)) {
        goals[name].why = "it did not reach the solver";
      } else {
        absent.insert(name);
      }
    }
    for (const auto& name : absent) {
      trust(std::format("not checked, as no output of the design reads an instance of it: {}", name));
    }
  }
  int n_proven = 0;
  int n_waived = 0;
  std::vector<std::string> hints;
  for (const auto& [name, g] : goals) {
    const bool refuted = std::ranges::any_of(g.rows, [](const Prop_result* p) { return p->verdict == Verdict::Refuted; });
    if (g.why.empty()
        && std::ranges::all_of(g.rows, [&](const Prop_result* p) { return proven(*p) || (lean.contains(p) && p->verdict != Verdict::Refuted); })) {
      ++n_proven;
      continue;
    }
    const auto digest = digest_of(g);
    const auto w = waivers.find(name);
    if (w != waivers.end()) {
      w->second.used = true;
      if (refuted) {
        failed.push_back(std::format("{} is refuted: a waiver does not cover a counterexample", name));
        continue;
      }
      if (w->second.digest != digest) {
        failed.push_back(std::format("{}: its waiver is for {}, and the logic under the goal is now {}", name, w->second.digest, digest));
        continue;
      }
      ++n_waived;
      trust(std::format("waived: {} ({})", name, w->second.reason));
      continue;
    }
    failed.push_back(std::format("{} is {}", name, refuted ? "refuted" : g.why.empty() ? "not decided" : "open: " + g.why));
    if (!refuted) {
      hints.push_back(std::format("{} {} <reason>", name, digest));
    }
  }
  for (const auto& [name, w] : waivers) {
    if (!w.used) {
      trust(std::format("a waiver with no goal: {} (it can go)", name));
    }
  }
  if (!bounded.empty()) {
    std::string names;
    for (const auto& b : bounded) {
      names += (names.empty() ? "" : ", ") + b;
    }
    trust(std::format("checked to cycle {} only: {}", depth, names));
  }
  for (const auto& u : Prp2lnast::contract_opt_outs()) {
    trust(u);
  }
  if (r.cex_free_box && std::ranges::none_of(r.props, [&](const Prop_result& p) { return wall_fact(r, p) != Wall_fact::none; })) {
    trust("a module with no source: its outputs are any value");
  }
  if (r.vacuous || !r.vacuous_scopes.empty()) {
    failed.emplace_back("an assume set contradicts itself, so what it proves means nothing");
  }
  if (livehd::diag::sink().has_errors()) {
    failed.emplace_back("the run reported an error");
  }
  if (goals.empty()) {
    failed.emplace_back("there is no goal");
  }
  if (consistency != nullptr) {
    for (const auto& d : *consistency) {
      failed.push_back(std::format("the routes of the exported unit differ: {}", d));
    }
  }
  const auto claim = Prp2lnast::contract_claim_digest();
  std::print("\nsign-off: '{}' {}\n", top, failed.empty() ? "PASS" : "FAIL");
  std::print("  claim    {}\n", claim.empty() ? "none: the top has no contract" : claim);
  std::print("  goals    {}: {} proven, {} waived, {} left\n", goals.size(), n_proven, n_waived, static_cast<int>(goals.size()) - n_proven - n_waived);
  for (const auto& f : failed) {
    std::print("  LEFT     {}\n", f);
  }
  for (const auto& h : hints) {
    std::print("  waive with  {}\n", h);
  }
  for (const auto& t : trusted) {
    std::print("  trusts   {}\n", t);
  }
  if (consistency != nullptr) {
    std::print("  model    {}: {}\n", consistency_run, consistency->empty() ? "the same outputs" : std::format("{} difference(s)", consistency->size()));
  }
  std::ofstream(json_path) << std::format(
      "{{\n  \"schema_version\": 1,\n  \"kind\": \"formal_signoff\",\n  \"top\": \"{}\",\n  \"pass\": {},\n  \"claim\": \"{}\",\n"
      "  \"proven\": {},\n  \"waived\": {},\n  \"left\": {},\n  \"trusted\": {}{}\n}}\n",
      json_escape_min(top), failed.empty(), claim, n_proven, n_waived, json_list(failed), json_list(trusted),
      consistency == nullptr ? std::string{}
                             : std::format(",\n  \"consistency\": {{\n    \"run\": \"{}\",\n    \"differences\": {}\n  }}", json_escape_min(consistency_run),
                                           json_list(*consistency)));
  return failed.empty() ? std::string{} : std::format("{} ({} in all)", failed.front(), failed.size());
}

}  // namespace lhd
