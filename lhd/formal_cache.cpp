// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "formal_cache.hpp"

#include <algorithm>
#include <cstdio>
#include <format>
#include <fstream>
#include <sstream>
#include <string_view>
#include <vector>

#include "file_utils.hpp"
#include "json_util.hpp"
#include "rapidjson/document.h"

namespace livehd::formal {

namespace {

constexpr int kSchema = 1;

std::string esc(std::string_view text) { return json_util::escape(text); }

using Name_pairs = std::vector<std::pair<std::string, std::string>>;

Name_pairs load_pairs(const rapidjson::Value& list) {
  Name_pairs pairs;
  for (const auto& p : list.GetArray()) {
    if (p.IsArray() && p.Size() == 2 && p[0].IsString() && p[1].IsString()) {
      pairs.emplace_back(p[0].GetString(), p[1].GetString());
    }
  }
  return pairs;
}

std::string save_pairs(const Name_pairs& pairs) {
  std::string text;
  for (const auto& [a, b] : pairs) {
    text += std::format("{}[\"{}\", \"{}\"]", text.empty() ? "" : ", ", esc(a), esc(b));
  }
  return text;
}

}  // namespace

Verdict_cache::Verdict_cache(std::string workdir, uint64_t salt, Hints policy) : workdir_(std::move(workdir)), salt_(salt), hint_policy_(policy) {
  const auto content = livehd::file_utils::read_file(workdir_ + "/formal_cache.json");
  if (!content) {
    return;
  }
  rapidjson::Document doc;
  doc.Parse(content->c_str());
  if (doc.HasParseError() || !doc.IsObject()) {
    return;  // corrupt cache: start empty (it is only ever a speedup)
  }
  if (!doc.HasMember("schema") || !doc["schema"].IsInt() || doc["schema"].GetInt() != kSchema) {
    return;
  }
  // Hints first: they survive a salt mismatch by design (heuristic-only).
  if (doc.HasMember("hints") && doc["hints"].IsObject()) {
    for (auto it = doc["hints"].MemberBegin(); it != doc["hints"].MemberEnd(); ++it) {
      if (!it->value.IsObject()) {
        continue;
      }
      Strategy_hint h;
      if (it->value.HasMember("engine") && it->value["engine"].IsString()) {
        h.engine = it->value["engine"].GetString();
      }
      if (it->value.HasMember("split") && it->value["split"].IsString()) {
        h.split = it->value["split"].GetString();
      }
      if (it->value.HasMember("ms") && it->value["ms"].IsInt64()) {
        h.elapsed_ms = it->value["ms"].GetInt64();
      }
      hints_.emplace(it->name.GetString(), std::move(h));
    }
  }
  // Pair hints travel with the strategy hints: they survive a salt mismatch
  // (they are re-validated at injection and keep the uncertain discipline, so
  // a prover change never makes them unsound — just possibly stale).
  if (doc.HasMember("pair_hints") && doc["pair_hints"].IsObject()) {
    for (auto it = doc["pair_hints"].MemberBegin(); it != doc["pair_hints"].MemberEnd(); ++it) {
      if (!it->value.IsObject() || !it->value.HasMember("pairs") || !it->value["pairs"].IsArray()) {
        continue;
      }
      Pair_hint h;
      h.pairs = load_pairs(it->value["pairs"]);
      if (!h.pairs.empty()) {
        pair_hints_.emplace(it->name.GetString(), std::move(h));
      }
    }
  }
  // Verdicts only under the exact engine-identity salt (rule F).
  const std::string want_salt = std::format("{:016x}", salt_);
  if (!doc.HasMember("salt") || !doc["salt"].IsString() || want_salt != doc["salt"].GetString()) {
    return;  // prover changed: every cached verdict is stale
  }
  // The known-timeout ledger. A record must NAME its cause and that cause must
  // be a time limit: the legacy "unknowns" section (no cause field) ledgered
  // every undecided cause -- an encoder refusal, an unpaired correspondence --
  // and replaying one of those as "known timeout" would turn an exit-7 refusal
  // into an exit-0 warning. Such records are dropped, never trusted.
  // Key "budget_exhausted" (work units, owner rule 2026-12-02); the retired wall-clock "timeouts" ledger held
  // seconds and is ignored, so an old record never skips a re-attempt measured in work units.
  if (doc.HasMember("budget_exhausted") && doc["budget_exhausted"].IsObject()) {
    for (auto it = doc["budget_exhausted"].MemberBegin(); it != doc["budget_exhausted"].MemberEnd(); ++it) {
      if (!it->value.IsObject() || !it->value.HasMember("cause") || !it->value["cause"].IsString()
          || std::string_view{it->value["cause"].GetString()} != kBudgetLedgerCause) {
        continue;
      }
      Budget_attempt a;
      if (it->value.HasMember("work_budget") && it->value["work_budget"].IsInt()) {
        a.work_budget = it->value["work_budget"].GetInt();
      }
      if (it->value.HasMember("spent_work_ticks") && it->value["spent_work_ticks"].IsInt64()) {
        a.spent_work = it->value["spent_work_ticks"].GetInt64();
      }
      budget_ledger_.emplace(it->name.GetString(), a);
    }
  }
  if (doc.HasMember("state_pairings") && doc["state_pairings"].IsObject()) {
    for (auto it = doc["state_pairings"].MemberBegin(); it != doc["state_pairings"].MemberEnd(); ++it) {
      const auto& v = it->value;
      if (v.IsObject() && v.HasMember("key") && v["key"].IsString() && v.HasMember("pairs") && v["pairs"].IsArray() && v.HasMember("mem_pairs")
          && v["mem_pairs"].IsArray() && v.HasMember("maybe_identical") && v["maybe_identical"].IsBool()) {
        pairings_.emplace(it->name.GetString(),
                          State_pairing{v["key"].GetString(), v["maybe_identical"].GetBool(), load_pairs(v["pairs"]), load_pairs(v["mem_pairs"])});
      }
    }
  }
  // Cone verdicts: a bare digest list (the digest IS the whole claim), inside
  // the salt gate like the def-pair verdicts.
  if (doc.HasMember("cones") && doc["cones"].IsArray()) {
    for (const auto& d : doc["cones"].GetArray()) {
      if (d.IsString()) {
        cones_.insert(d.GetString());
      }
    }
    cone_hits_ = static_cast<int>(cones_.size());
  }
  if (doc.HasMember("verdicts") && doc["verdicts"].IsObject()) {
    for (auto it = doc["verdicts"].MemberBegin(); it != doc["verdicts"].MemberEnd(); ++it) {
      if (!it->value.IsObject()) {
        continue;
      }
      // Older records omitted proof scope and cannot safely be replayed.
      if (!it->value.HasMember("bounded") || !it->value["bounded"].IsBool()) {
        continue;
      }
      Cached_verdict v;
      v.bounded = it->value["bounded"].GetBool();
      // A bounded proof replays as PROVEN-bounded(n): without its depth the
      // replay cannot say how deep the original run checked, so drop it.
      if (v.bounded) {
        if (!it->value.HasMember("depth") || !it->value["depth"].IsInt() || it->value["depth"].GetInt() <= 0) {
          continue;
        }
        v.depth = it->value["depth"].GetInt();
      }
      if (it->value.HasMember("engine") && it->value["engine"].IsString()) {
        v.engine = it->value["engine"].GetString();
      }
      if (it->value.HasMember("detail") && it->value["detail"].IsString()) {
        v.detail = it->value["detail"].GetString();
      }
      if (it->value.HasMember("ms") && it->value["ms"].IsInt64()) {
        v.elapsed_ms = it->value["ms"].GetInt64();
      }
      verdicts_.emplace(it->name.GetString(), std::move(v));
    }
  }
}

std::optional<Cached_verdict> Verdict_cache::lookup(const std::string& key) {
  std::lock_guard lock(mutex_);
  auto it = verdicts_.find(key);
  if (it == verdicts_.end()) {
    return std::nullopt;
  }
  ++hits_;
  return it->second;
}

void Verdict_cache::insert(const std::string& key, Cached_verdict v) {
  std::lock_guard lock(mutex_);
  verdicts_[key] = std::move(v);
  dirty_ = true;
  ++stores_;
}

std::optional<Strategy_hint> Verdict_cache::hint(const std::string& entity) const {
  if (hint_policy_ != Hints::reuse) {
    return std::nullopt;
  }
  std::lock_guard lock(mutex_);
  auto it = hints_.find(entity);
  if (it == hints_.end()) {
    return std::nullopt;
  }
  return it->second;
}

void Verdict_cache::set_hint(const std::string& entity, Strategy_hint h) {
  if (hint_policy_ == Hints::off) {
    return;
  }
  std::lock_guard lock(mutex_);
  hints_[entity] = std::move(h);
  dirty_ = true;
}

std::optional<Pair_hint> Verdict_cache::pair_hint(const std::string& entity) const {
  if (hint_policy_ != Hints::reuse) {
    return std::nullopt;
  }
  std::lock_guard lock(mutex_);
  auto it = pair_hints_.find(entity);
  if (it == pair_hints_.end()) {
    return std::nullopt;
  }
  return it->second;
}

void Verdict_cache::set_pair_hint(const std::string& entity, Pair_hint h) {
  if (hint_policy_ == Hints::off) {
    return;
  }
  std::lock_guard lock(mutex_);
  pair_hints_[entity] = std::move(h);
  dirty_ = true;
}

void Verdict_cache::clear_pair_hint(const std::string& entity) {
  if (hint_policy_ == Hints::off) {
    return;
  }
  std::lock_guard lock(mutex_);
  if (pair_hints_.erase(entity) > 0) {
    dirty_ = true;
  }
}

std::optional<State_pairing> Verdict_cache::state_pairing(const std::string& entity, const std::string& key) const {
  std::lock_guard lock(mutex_);
  const auto it = pairings_.find(entity);
  return it == pairings_.end() || it->second.key != key ? std::nullopt : std::optional{it->second};
}

void Verdict_cache::set_state_pairing(const std::string& entity, State_pairing p) {
  std::lock_guard lock(mutex_);
  auto& record = pairings_[entity];
  if (record.key == p.key) {
    p.maybe_identical = p.maybe_identical && record.maybe_identical;  // one run ruling it out is enough
  }
  if (record != p) {
    record = std::move(p);
    dirty_ = true;
  }
}

bool Verdict_cache::skip_budget_exhausted(const std::string& key, int budget_units) const {
  std::lock_guard lock(mutex_);
  auto it = budget_ledger_.find(key);
  if (it == budget_ledger_.end()) {
    return false;
  }
  // A re-attempt only makes sense with MORE budget than the recorded attempt
  // had: 0 = unbounded dominates everything; otherwise skip when the current
  // budget is no larger.
  const bool skip = it->second.work_budget == 0 || (budget_units != 0 && budget_units <= it->second.work_budget);
  if (skip) {
    ++skips_;
  }
  return skip;
}

void Verdict_cache::note_budget_exhausted(const std::string& key, Budget_attempt a) {
  std::lock_guard lock(mutex_);
  auto [it, inserted] = budget_ledger_.try_emplace(key, a);
  if (!inserted) {
    // Keep the LARGEST budget that was exhausted (0 = unbounded wins).
    // NOTE: operator[] would default-construct work_budget=0 == "unbounded" and
    // wrongly suppress future bigger-budget retries — hence try_emplace.
    auto& rec = it->second;
    if (rec.work_budget != 0 && (a.work_budget == 0 || a.work_budget >= rec.work_budget)) {
      rec = a;
    }
  }
  dirty_ = true;
}

void Verdict_cache::forget_budget_exhausted(const std::string& key) {
  std::lock_guard lock(mutex_);
  if (budget_ledger_.erase(key) != 0) {
    dirty_ = true;
  }
}

void Verdict_cache::note_cone_proven(const std::string& digest) {
  std::lock_guard lock(mutex_);
  if (digest.empty()) {
    return;
  }
  if (cones_.insert(digest).second) {
    dirty_ = true;
  }
}

void Verdict_cache::save() const {
  std::lock_guard lock(mutex_);
  if (!dirty_) {
    return;
  }
  // Deterministic emission (sorted keys) so re-runs produce byte-identical
  // files and the cache diffs cleanly.
  std::vector<std::string> vkeys, hkeys;
  vkeys.reserve(verdicts_.size());
  hkeys.reserve(hints_.size());
  for (const auto& [k, _] : verdicts_) {
    vkeys.push_back(k);
  }
  for (const auto& [k, _] : hints_) {
    hkeys.push_back(k);
  }
  std::sort(vkeys.begin(), vkeys.end());
  std::sort(hkeys.begin(), hkeys.end());

  std::string out;
  out += "{\n";
  out += std::format("  \"schema\": {},\n", kSchema);
  out += std::format("  \"salt\": \"{:016x}\",\n", salt_);
  out += "  \"verdicts\": {\n";
  for (size_t i = 0; i < vkeys.size(); ++i) {
    const auto& v = verdicts_.at(vkeys[i]);
    out += std::format("    \"{}\": {{\"engine\": \"{}\", \"detail\": \"{}\", \"ms\": {}, \"bounded\": {}{}}}{}\n", esc(vkeys[i]), esc(v.engine), esc(v.detail),
                       v.elapsed_ms, v.bounded, v.bounded ? std::format(", \"depth\": {}", v.depth) : std::string{}, i + 1 < vkeys.size() ? "," : "");
  }
  out += "  },\n";
  out += "  \"budget_exhausted\": {\n";
  {
    std::vector<std::string> tkeys;
    tkeys.reserve(budget_ledger_.size());
    for (const auto& [k, _] : budget_ledger_) {
      tkeys.push_back(k);
    }
    std::sort(tkeys.begin(), tkeys.end());
    for (size_t i = 0; i < tkeys.size(); ++i) {
      const auto& a = budget_ledger_.at(tkeys[i]);
      out += std::format("    \"{}\": {{\"cause\": \"{}\", \"work_budget\": {}, \"spent_work_ticks\": {}}}{}\n", esc(tkeys[i]), kBudgetLedgerCause,
                         a.work_budget, a.spent_work, i + 1 < tkeys.size() ? "," : "");
    }
  }
  out += "  },\n";
  out += "  \"hints\": {\n";
  for (size_t i = 0; i < hkeys.size(); ++i) {
    const auto& h = hints_.at(hkeys[i]);
    out += std::format("    \"{}\": {{\"engine\": \"{}\", \"split\": \"{}\", \"ms\": {}}}{}\n", esc(hkeys[i]), esc(h.engine), esc(h.split), h.elapsed_ms,
                       i + 1 < hkeys.size() ? "," : "");
  }
  out += "  },\n";
  out += "  \"pair_hints\": {\n";
  {
    std::vector<std::string> pkeys;
    pkeys.reserve(pair_hints_.size());
    for (const auto& [k, _] : pair_hints_) {
      pkeys.push_back(k);
    }
    std::sort(pkeys.begin(), pkeys.end());
    for (size_t i = 0; i < pkeys.size(); ++i) {
      // The producer's pair order follows hash-map iteration — sort here so
      // re-runs emit byte-identical files (the section's stated contract).
      auto pairs = pair_hints_.at(pkeys[i]).pairs;
      std::sort(pairs.begin(), pairs.end());
      out += std::format("    \"{}\": {{\"pairs\": [{}]}}{}\n", esc(pkeys[i]), save_pairs(pairs), i + 1 < pkeys.size() ? "," : "");
    }
  }
  out += "  },\n";
  out += "  \"state_pairings\": {\n";
  {
    std::vector<std::string> pkeys;
    pkeys.reserve(pairings_.size());
    for (const auto& [k, _] : pairings_) {
      pkeys.push_back(k);
    }
    std::sort(pkeys.begin(), pkeys.end());
    for (size_t i = 0; i < pkeys.size(); ++i) {
      const auto& p = pairings_.at(pkeys[i]);
      out += std::format("    \"{}\": {{\"key\": \"{}\", \"maybe_identical\": {}, \"pairs\": [{}], \"mem_pairs\": [{}]}}{}\n", esc(pkeys[i]), esc(p.key),
                         p.maybe_identical, save_pairs(p.pairs), save_pairs(p.mem_pairs), i + 1 < pkeys.size() ? "," : "");
    }
  }
  out += "  },\n";
  out += "  \"cones\": [\n";
  {
    std::vector<std::string> ckeys(cones_.begin(), cones_.end());
    std::sort(ckeys.begin(), ckeys.end());
    for (size_t i = 0; i < ckeys.size(); ++i) {
      out += std::format("    \"{}\"{}\n", esc(ckeys[i]), i + 1 < ckeys.size() ? "," : "");
    }
  }
  out += "  ]\n}\n";

  const std::string path = workdir_ + "/formal_cache.json";
  // Unwritable workdirs disable cache reuse without affecting the proof.
  (void)file_utils::write_file_atomic(path, out);
}

}  // namespace livehd::formal
