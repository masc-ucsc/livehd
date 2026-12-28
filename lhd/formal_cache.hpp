// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Verdict cache: --workdir-persistent
// definitive-verdict records + strategy hints for the formal engines.
//
// Soundness (rule F): only DEFINITIVE verdicts are cached — v1 stores PROVEN
// only (a REFUTE is rare and fast to reconfirm; caching it would need witness
// revalidation). An undecided result is NEVER cached. The whole verdict section is keyed
// under the engine-identity salt (kFormalSrcSalt: a build-time content hash of
// pass/lec + pass/semdiff + the proof-prep code (lhd_kernel_formal.cpp, graph,
// pass/single_edge, pass/cprop) + the cvc5 pin — //lhd:formal_salt), so any
// prover change drops every cached verdict on load, with no human in the loop.
//
// Strategy hints are the cache's third record kind:
// which `auto` choice WON per def — keyed by canonical entity NAME, not digest,
// so a hint survives the design edit that misses the verdict cache and the
// next run tries the known-good strategy first. Hints are heuristic-only (they
// order the portfolio, never decide a verdict), so they deliberately survive
// salt changes too.

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"

namespace livehd::formal {

struct Cached_verdict {
  std::string engine;              // winning engine ("ind", "bmc", "casesplit", "semdiff")
  std::string detail;              // original detail line (replayed inside the hit's detail)
  long long   elapsed_ms = 0;      // original solve time
  bool        bounded    = false;  // A finite-depth proof must never replay as unbounded.
  // The checked depth of a BOUNDED proof (Query_result::checked_steps, in the
  // same step unit as the key's bound), so a replay reports PROVEN-bounded(n)
  // with the depth the original run actually covered. A bounded record without
  // it is dropped on load.
  int         depth      = 0;
};

struct Strategy_hint {
  std::string engine;  // winning engine last time
  std::string split;   // winning case-split selector ("" = none)
  long long   elapsed_ms = 0;
};

// Fourth record kind: the KNOWN-TIMEOUT ledger — not a verdict (a skipped def
// still reports TIMEOUT-budget, exactly what the recorded attempt reported), just
// "this exact digest+options already ran out of TIME at this budget", so an
// unchanged re-run skips the re-grind instead of burning the full solver budget
// again. ONLY a TIMEOUT-budget result is ledgered: replaying any other undecided
// cause as a timeout would turn an exit-7 refusal into an exit-0 warning.
// Salt-gated with the verdicts (a prover change justifies a retry) and
// budget-aware (a larger formal.work_budget re-attempts). formal.retry=all forces a full
// re-grind; formal.retry=own (the default) adds a second record ("own:" key) that
// an edit inside a boxed child does not change. On disk each record names its `cause`; a record without one (the
// pre-2026-10-14 "unknowns" ledger, which held every undecided cause) is
// dropped on load.
inline constexpr const char* kBudgetLedgerCause = "timeout-budget";
struct Budget_attempt {
  int       work_budget = 0;  // work units the attempt was given (0 = unbounded); formal.work_budget
  long long spent_work  = 0;  // work ticks it spent (stats)
};

// Fifth record kind (tier-2): state-pair hints — the uncertain flop
// pairs that participated in a PASS, keyed by canonical entity NAME like
// strategy hints (and surviving salt like them), so a warm run injects the
// known-good pairing without re-running semdiff's signature pass. UNLIKE
// strategy hints they alter the obligation set: replayed pairs re-enter the
// verdict-cache key (um=[...]), keep the full uncertain discipline
// (drop-and-retry, no bounded-Proven), and are re-validated at injection
// (lec::validate_uncertain_pairs — flops must still exist and the init-equality
// precondition must still hold, since entity-keyed hints survive edits that
// can change either).
struct Pair_hint {
  std::vector<std::pair<std::string, std::string>> pairs;  // {ref, impl} raw names
};

// What the tier-2 signature pass produced for a def, so a warm run can name the
// verdict key a def was stored under (um=[...]) without running the pass again.
// `key` holds the inputs of the pass; the pairs are only used to look a record
// up, never to prove, so an unsettled def still runs the pass.
struct State_pairing {
  std::string                                      key;
  bool                                             maybe_identical = true;  // the no-solver identity check was not ruled out
  std::vector<std::pair<std::string, std::string>> pairs;      // validated {ref, impl} flops
  std::vector<std::pair<std::string, std::string>> mem_pairs;  // {ref, impl} memories

  bool operator==(const State_pairing&) const = default;
};

// Sixth record kind (lec.cones): PROVEN cone obligations, keyed by the cone's
// canonical structural digest (lec::cone_digest). Unlike every other record
// here the key needs NOTHING else — a cone obligation is self-contained ("is
// this term UNSAT with every free symbol unconstrained"), so the digest IS the
// claim; there are no options, no entity name and no def-pair to qualify it.
// That is what makes it incremental at a much finer grain than the def-pair
// verdicts: editing one pipeline stage only changes the digests of the cones
// whose logic actually moved, and every other cone still hits. Salt-gated with
// the verdicts (rule F) — a prover change drops them all.

class Verdict_cache {
public:
  // Loads <workdir>/formal_cache.json when present. A salt mismatch drops the
  // verdict records (stale prover) but keeps the hints.
  // Controls only the two entity-keyed hints. A refresh still accepts
  // exact verdicts and derives fresh hints when a proof is needed.
  enum class Hints { reuse, refresh, off };
  Verdict_cache(std::string workdir, uint64_t salt, Hints policy = Hints::reuse);

  std::optional<Cached_verdict> lookup(const std::string& key);
  void                          insert(const std::string& key, Cached_verdict v);

  std::optional<Strategy_hint> hint(const std::string& entity) const;
  void                         set_hint(const std::string& entity, Strategy_hint h);

  std::optional<Pair_hint> pair_hint(const std::string& entity) const;
  void                     set_pair_hint(const std::string& entity, Pair_hint h);
  // Self-heal: a replayed hint whose solve did NOT end Proven is stale (e.g.
  // the design changed under the same entity name) — drop it so the next run
  // re-derives the pairing fresh instead of re-suppressing the signature pass.
  void                     clear_pair_hint(const std::string& entity);

  // The pairing recorded for `entity`, only when it came from the same `key`.
  std::optional<State_pairing> state_pairing(const std::string& entity, const std::string& key) const;
  void                         set_state_pairing(const std::string& entity, State_pairing p);

  // Known-timeout ledger: skip_budget_exhausted() is true when a re-attempt at
  // `budget_units` cannot outspend the recorded attempt (records with timeout 0 =
  // unbounded dominate everything). note_budget_exhausted() must only be called for a
  // TIMEOUT-budget result.
  bool skip_budget_exhausted(const std::string& key, int budget_units) const;
  void note_budget_exhausted(const std::string& key, Budget_attempt a);
  // An attempt of this key ended with a verdict.
  void forget_budget_exhausted(const std::string& key);

  // The driver snapshots proven cones before dispatch. Workers share that
  // immutable snapshot and return new proofs in Query_result::cone_proven.
  // Only the driver updates the live set and persists changes.
  const absl::flat_hash_set<std::string>& cone_digests() const { return cones_; }
  void                                    note_cone_proven(const std::string& digest);

  int cone_hits() const { return cone_hits_; }
  int hits() const { return hits_; }
  int stores() const { return stores_; }
  int skips() const { return skips_; }

  // Atomic persist (tmp + rename). No-op when nothing changed.
  void save() const;

private:
  std::string                                       workdir_;
  uint64_t                                          salt_;
  Hints hint_policy_;
  bool                                              dirty_  = false;
  int                                               hits_   = 0;
  int                                               stores_ = 0;
  mutable int                                       skips_  = 0;
  mutable std::mutex                                mutex_;
  absl::flat_hash_map<std::string, Cached_verdict>  verdicts_;
  absl::flat_hash_map<std::string, Strategy_hint>   hints_;
  absl::flat_hash_map<std::string, Pair_hint>       pair_hints_;
  absl::flat_hash_map<std::string, State_pairing>   pairings_;
  absl::flat_hash_map<std::string, Budget_attempt>  budget_ledger_;
  absl::flat_hash_set<std::string>                  cones_;
  int                                               cone_hits_ = 0;  // digests loaded from disk
};

}  // namespace livehd::formal
