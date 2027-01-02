// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "hhds/graph.hpp"
#include "state_match.hpp"

// pass/semdiff — structural diff/match between two LGraphs: a
// *structural LEC*. It mirrors pass/lec's shape (two designs, a C++ API the
// kernel calls directly), but instead of an SMT proof it establishes a
// structural correspondence and isolates the regions that differ.
//
// structural_match() stamps the `match` attribute (graph/attrs.hpp) on the
// nodes + driver-pins of BOTH graphs: corresponding nodes get a shared id, a
// node with no counterpart gets 0. The mark is greppable end to end:
//   lhd tool grep -v match=0 lg:ref   # what in ref matched
//   lhd tool grep    match=0 lg:impl  # what in impl is unique (the diff)
//
// It is the MATCH step in the LEC plan: a future lec can run semdiff first,
// assume the matched region equal, and hand only the unmatched gaps to the
// solver — shrinking the miter.
namespace livehd::semdiff {

// True for state that persists across evaluations/cycles. A Memory with
// constant type=2 is the combinational-array cell used for `mut`/`const`
// arrays; it is structurally a loop-last boundary but is not a state anchor and
// must not appear in register/memory correspondence statistics.
[[nodiscard]] bool is_persistent_state(const hhds::Node_class& node);

// Diagnostic only. A shared set of inputs says nothing about the function
// computed over those inputs and never discharges a compare-point obligation.
enum class Input_usage_mode { off, changes, all };

struct Cone_inputs {
  std::string a_sink, b_sink;
  std::vector<std::string> a_only, b_only;
  // Only materialized in all mode. A renamed source retains both labels.
  std::vector<std::pair<std::string, std::string>> shared;
};

struct Input_usage {
  uint32_t compared = 0;
  uint32_t changed = 0;
  std::vector<Cone_inputs> cones;
  void print(std::string_view definition) const;
};

struct Semdiff_options {
  bool matching_names = false;  // anchor internal flops/mems by hier name
  // Region-netlist reuse may rename only the enclosing module's boundary. In
  // that mode graph IO is paired by port id/shape; internal state and Sub-cell
  // interfaces retain their normal name-based identity.
  bool matching_io_names = true;
  bool state_pairing = false;  // tier-2: full-match (SRP/ERP signature) pairing
                               // of name-unmatched state cells (LEC consumer)
  // Report correspondence of retained register bits after mapping prunes some
  // bits. A projected pair is never a structural identity proof; LEC must
  // discharge its retained-bit transition relation and all output obligations.
  bool project_state_bits = false;
  // Ask structural_identical to resolve any signature-level false miss with
  // the exact node/edge traversal. Intended for strict artifact validation
  // (compile-cache H5), where completeness matters more than the fast reject.
  bool exact_fallback = false;
  // Treat EVERY Sub as an opaque blackbox cut point (not just is_loop_break ones):
  // its outputs are seeded sources, its inputs still folded as a compare-point
  // obligation. Breaks combinational loops that run THROUGH a submodule and keys
  // the match on the Sub's IO wiring, not its internals. For incremental abc
  // region reuse ONLY -- a child body is a separate cache entry, so a child edit
  // must not invalidate the parent (mirrors the digest path's interface mode).
  // UNSOUND for general LEC, where a comb Sub's input->output relation matters.
  bool blackbox_subs = false;
  // The sign a value is read with is part of the edge: the reader extends the
  // value by it, so `reg [3:0] r` and `reg signed [3:0] r` read into 8 bits are
  // two functions of one structure. A proof needs it (lec's no-solver skip);
  // elsewhere the sign is a hint that rebuilds may restate.
  bool edge_signs = false;
  // When false, structural_match runs the byte-identical analysis and returns the
  // byte-identical Match_result, but writes NO `match` attribute on either graph:
  // the call becomes strictly READ-ONLY on its two inputs. Required by any caller
  // that runs concurrently over graphs it shares with another thread (the
  // top-down hierarchical LEC driver) -- a stamp mints/grows the shared graph's
  // attr_stores_ vector, which is not safe against a concurrent reader.
  // id_granularity=="region" needs the stamps to read ids back, so it is a no-op
  // when this is false.
  bool stamp_matches = true;
  // Explicit cross-side state correspondence supplied by the caller (lec.match):
  // {a_name, b_name} raw hier names. Each resolvable pair becomes a tier-1
  // anchor (a resolved point) exactly like a name match, so the tier-2
  // signatures build on the user's certain pairs. Unresolvable names are
  // ignored (the consumer validates its own inputs).
  std::vector<std::pair<std::string, std::string>> seed_pairs;
  std::string id_granularity = "pair";                   // pair | region
  bool verbose = false;                                  // print per-side statistics
  Input_usage_mode input_usage = Input_usage_mode::off;  // compare one-hop data support at paired state and outputs
  bool dump_state = false;                               // per-state-cell listing (algorithm iteration aid)
  bool list_state = false;                               // fill Match_result::a_cells/b_cells (`lhd tool diff --memory|--register`)
  double name_noise = 0.0;                               // NL2NL-style experiment: destroy this fraction of
                                                         // impl-side state keys before tier-1 (0 = off)
  uint64_t noise_seed = 1;                               // selects WHICH keys are destroyed (deterministic)
  uint32_t synalign_maxiter = 64;                        // tier-2 fixed-point round cap (64 ~ run to
                                                         // convergence; 1 = single pass, no propagation)
  uint32_t explain_noise = 0;                            // deep-dump up to N noised-but-unrecovered cells:
                                                         // ground-truth twin's vs the cell's SRP/ERP with
  // named anchors + distances, set diff, bucket members
};

// State-cell (Flop/Latch/Fflop/Memory) correspondence statistics for ONE def
// pair — the iterate-on-the-matcher instrument: how much state exists, how much
// pairs by name (tier-1), how much more the full-match signature pass recovers
// (tier-2), and what stays unpaired (with the ambiguous subset called out,
// since an ambiguous bucket is matcher headroom while a no-counterpart cell is
// a genuine diff).
struct State_stats {
  uint32_t a_total = 0, b_total = 0;  // state cells per side
  uint32_t a_mems = 0, b_mems = 0;    // Memory subset of the totals
  // Coverage is side-specific: one Memory may correspond to registers, and
  // one logical aggregate may correspond to several physical leaves.
  uint32_t a_paired = 0, b_paired = 0;
  uint32_t a_paired_mems = 0, b_paired_mems = 0;
  uint32_t name_pairs = 0;                          // tier-1: state_key 1:1 across the sides
  uint32_t a_name_grouped = 0, b_name_grouped = 0;  // key on both sides but colliding within one
  uint32_t seed_pairs = 0;                          // caller-supplied seed_pairs that resolved (anchored) a cell pair
  // Tier-1 keys that matched across the sides only because a bus_name
  // reconstruction rewrote one side's key (`x[i]` bits regrouped as `x`, or a
  // lone `x.flop_16` / `x_cgen1.l` renamed `x`). Such a pair is a naming HINT:
  // its compare-point obligation is keyed by the shared seed, so the
  // structural match re-verifies it (see build_sides), never trusts it.
  uint32_t name_reconstructed = 0;
  uint32_t memory_projection_candidates = 0;
  // Memories lowered to registers on the other side that keep their names with some storage bits removed (columns or
  // entries nothing reads): the name relation, not a correspondence (state_match::memory_bank_coverage).
  uint32_t memory_partial_candidates = 0;
  uint64_t memory_partial_kept_bits = 0, memory_partial_removed_bits = 0;
  // Storage bits of the other side that a memory bank (total or partial) accounts for: lowered-memory registers.
  uint64_t a_bank_bits = 0, b_bank_bits = 0;
  // Integrated clock-gate latches synthesis inserted (`<gate>__icg`): state with no source counterpart by design.
  uint32_t a_clock_gates = 0, b_clock_gates = 0;
  // Unpaired memories whose registers the other side holds (a bank above, total or partial).
  uint32_t a_lowered_mems = 0, b_lowered_mems = 0;
  // Unpaired cells none of the above explains: a lost name, or state only this side has.
  uint32_t a_other = 0, b_other = 0;
  uint32_t projection_candidates = 0;  // renamed packed/bit relations needing a solver
  uint32_t projected_name_pairs = 0;   // name-paired registers with eliminated bits
  uint32_t full_pairs = 0;             // tier-2 full-match pairs (state_pairing)
  // Memory subset of the pair counts (a_mems/b_mems are the memory subset of the
  // TOTALS). regs-vs-mems is the split a design health check reports, and only
  // these two make it derivable: paired_regs = name_pairs+full_pairs - these.
  uint32_t name_pairs_mem = 0;                // tier-1 pairs that are Memory
  uint32_t full_pairs_mem = 0;                // tier-2 pairs that are Memory
  uint32_t rounds = 0;                        // fixed-point rounds that added a pair
  uint32_t a_ambiguous = 0, b_ambiguous = 0;  // unpaired: signature shared by >1 candidate
  uint32_t a_unpaired = 0, b_unpaired = 0;    // unpaired at every tier (includes ambiguous)
  // name_noise experiment: ground truth is known (the destroyed key), so tier-2
  // recovery splits into correct (paired with the true counterpart) and wrong.
  uint32_t noised = 0, noised_recovered = 0, noised_correct = 0;
  uint32_t explained = 0;  // explain_noise budget consumed by this def

  State_stats& operator+=(const State_stats& o) {
    a_total += o.a_total;
    b_total += o.b_total;
    a_mems += o.a_mems;
    b_mems += o.b_mems;
    a_paired += o.a_paired;
    b_paired += o.b_paired;
    a_paired_mems += o.a_paired_mems;
    b_paired_mems += o.b_paired_mems;
    name_pairs += o.name_pairs;
    a_name_grouped += o.a_name_grouped;
    b_name_grouped += o.b_name_grouped;
    seed_pairs += o.seed_pairs;
    name_reconstructed += o.name_reconstructed;
    projected_name_pairs += o.projected_name_pairs;
    projection_candidates += o.projection_candidates;
    memory_projection_candidates += o.memory_projection_candidates;
    memory_partial_candidates += o.memory_partial_candidates;
    memory_partial_kept_bits += o.memory_partial_kept_bits;
    memory_partial_removed_bits += o.memory_partial_removed_bits;
    a_bank_bits += o.a_bank_bits;
    b_bank_bits += o.b_bank_bits;
    a_clock_gates += o.a_clock_gates;
    b_clock_gates += o.b_clock_gates;
    a_lowered_mems += o.a_lowered_mems;
    b_lowered_mems += o.b_lowered_mems;
    a_other += o.a_other;
    b_other += o.b_other;
    full_pairs += o.full_pairs;
    name_pairs_mem += o.name_pairs_mem;
    full_pairs_mem += o.full_pairs_mem;
    rounds += o.rounds;
    a_ambiguous += o.a_ambiguous;
    b_ambiguous += o.b_ambiguous;
    a_unpaired += o.a_unpaired;
    b_unpaired += o.b_unpaired;
    noised += o.noised;
    noised_recovered += o.noised_recovered;
    noised_correct += o.noised_correct;
    explained += o.explained;
    return *this;
  }
};

// One tier-2 full-match state pair, exported for the LEC consumer.
// Names are the raw hier names (Node_class::get_hier_name) of the SAME graph
// objects lec will encode, so they drop directly into lec's uncertain-pair
// feed ({ref,impl} raw names, canon_flop_name applied at consumption). Tier-1
// name pairs are not exported — their names already agree, so an alias entry
// would be a no-op.
struct State_pair {
  std::string a_name;   // ref-side state-cell hier name
  std::string b_name;   // impl-side state-cell hier name
  bool is_mem = false;  // Memory pair: lec's name_alias covers flops only (v1)
  uint32_t round = 0;   // fixed-point round that decided it (diagnostics)
};

// One state cell and what the match decided about it (list_state only). Cells
// of the two sides that correspond share a non-zero `pair`; a reconstructed
// aggregate shares one id among all its leaves, so an id can name several cells
// of one side.
struct State_decision {
  enum class Match : uint8_t {
    name,        // tier 1: the same name
    structure,   // tier 2: the same full signature under another name
    seeded,      // a caller-supplied pair (seed_pairs), or a bridged physical name
    ambiguous,   // unpaired: several candidates share its signature
    kind,        // unpaired: the same connections, but another width, init or cell kind
    none,        // unpaired: no counterpart
    bank_bit,    // unpaired: a storage bit of a memory the other side keeps
    lowered,     // unpaired: a memory the other side keeps as registers
    clock_gate,  // unpaired: a clock-gate latch synthesis inserted
  };
  std::string name;  // raw hier name inside its definition
  bool is_mem = false;
  uint64_t pair = 0;
  Match match = Match::none;

  // Unpaired without being accounted for: a possible difference.
  [[nodiscard]] bool open() const { return pair == 0 && match != Match::bank_bit && match != Match::lowered && match != Match::clock_gate; }
};

struct Match_result {
  uint32_t regions = 0;  // distinct match ids assigned (> 0)
  uint32_t a_matched = 0, a_unmatched = 0;
  uint32_t b_matched = 0, b_unmatched = 0;
  double similarity = 0;  // matched / total (both sides)
  // COMPARE-POINT OBLIGATIONS. `a_unmatched == 0 && b_unmatched == 0` establishes a
  // node-set BIJECTION, not an edge-preserving isomorphism: a state cell's fsig is a
  // hash of its NAME and the pass short-circuits before folding its din, so swapping
  // two same-named flops' dins (or two graph outputs) leaves every signature intact.
  // The backward pass does see it, but class_of is forward-authoritative and never
  // consults bsig. Callers that read a full match as a PROOF (pass/lec's no-solver
  // skip) MUST additionally require cut_violated == 0 && cut_unknown == 0.
  //
  // A compare point is a seeded state cell, a graph output, or (matching_names)
  // a name-paired cut Sub. Its inputs are folded with the forward pass's own operand
  // rule and compared pairwise across the sides. A state cell's obligation is keyed
  // by the SEED its signatures were built on (a name, a bus_name-reconstructed name,
  // a physical-name bridge, a tier-2 or a caller-seeded pair), never by its raw
  // name: the two must agree, or a pair the node set matched through the shared
  // seed would have two one-sided obligations and neither would be checked.
  uint32_t cut_obligations = 0;             // compare points checked
  uint32_t cut_discharged = 0;              // ... proven equal
  uint32_t cut_violated = 0;                // ... proven DIFFERENT (a real diff the node set hides)
  uint32_t cut_unknown = 0;                 // ... undecidable: an operand had no forward signature
  std::vector<std::string> cut_violations;  // the violated compare points, for diagnostics
  State_stats state;                        // filled when matching_names or state_pairing is set
  // state_pairing only: the concrete tier-2 pairs, and the still-unpaired state
  // cells as "name (reason)" lines — reason is one of `ambiguous` (signature
  // shared by >1 same-kind candidate), `kind/init mismatch` (a cross-side cell
  // has the same SRP/ERP but a different op/bits/init fold — the pair
  // precondition refuses), or `no full match` (no cross-side counterpart).
  std::vector<State_pair> state_pairs;
  Input_usage input_usage;
  // Shape candidates for retained bits of renamed registers; never identity proofs.
  std::vector<livehd::state_match::Register_projection> state_projections;
  std::vector<livehd::state_match::Memory_projection> memory_projections;
  // Partial banks (Memory_projection::removed_bits > 0): kept apart, a proof must not consume them as they stand.
  std::vector<livehd::state_match::Memory_projection> memory_partial_projections;
  std::vector<std::string> a_state_unpaired, b_state_unpaired;
  // list_state only: every state cell of each side, in node order.
  std::vector<State_decision> a_cells, b_cells;
  // Memories whose correspondence GENUINELY diverges — unpaired with a kind/init
  // mismatch or no counterpart, NOT mere symmetric `ambiguous` (which is
  // occurrence-safe). Raw hier names, for lec's diverged-use collapse guard
  //: a memory here must NOT be force-collapsed by shape×occurrence.
  std::vector<std::string> a_mem_diverged, b_mem_diverged;
};

// THE canonical "structurally identical" predicate over a Match_result -- the
// single source of truth that both structural_identical() and lec's no-solver
// skip read, so the two can never drift (a hand-rolled copy that dropped one of
// these clauses is exactly how a false-PROVEN slips in). True iff:
//   * the node sets are in bijection (a_unmatched == 0 && b_unmatched == 0),
//   * every compare-point obligation is discharged (cut_violated == 0 &&
//     cut_unknown == 0) -- a node-set bijection is NOT an edge isomorphism, so a
//     rewiring between same-named compare points must be ruled out here, and
//   * the correspondence is CERTAIN -- no speculative tier-2 full-match pair and
//     no caller-seeded pair carried the match (full_pairs == 0 && seed_pairs == 0);
//     the spec self-certifies only the unbounded inductive proof, never these. A
//     bus_name-reconstructed name pair (name_reconstructed) is NOT excluded: the
//     naming standard fixes that correspondence (lec's bit-blast bridge ties the
//     same two cells), and its obligation, keyed by the shared seed, is checked
//     above like any name pair's, so a wrong hint is a cut_violated, and
//   * something was actually matched (a_matched > 0). Every clause above is an
//     `== 0` test, so TWO EMPTY GRAPHS satisfied all of them and came back
//     "identical" -- which let lec's no-solver skip report PROVEN, cached as
//     definitive, for a match of literally zero nodes. An empty match is not an
//     identity proof, it is the absence of one; every caller here is asking "may
//     I skip real work because these are provably the same?", and for empty
//     graphs the honest answer is no.
[[nodiscard]] inline bool is_structural_identity(const Match_result& m) {
  return m.a_matched > 0 && m.a_unmatched == 0 && m.b_unmatched == 0 && m.cut_violated == 0 && m.cut_unknown == 0 && m.state.full_pairs == 0
         && m.state.seed_pairs == 0 && m.state.projected_name_pairs == 0 && m.state_projections.empty() && m.memory_projections.empty()
         && m.memory_partial_projections.empty();
}

// Stamp the `match` attribute on nodes + driver pins of BOTH graphs: a shared id
// for corresponding nodes, 0 for nodes with no counterpart. Mirrors
// lec::prove_equal's signature so lec can pre-match before building its miter.
//
// This is the RICH path: it stamps every node (the greppable diff), builds the
// tier-2 state pairs, and fills the diverged-memory lists that lec's solver path
// consumes when the match is NOT full. Use it when you need the correspondence,
// not just the verdict. `opts.stamp_matches = false` keeps the analysis and the
// Match_result byte-identical while suppressing only the two graph writes, for a
// caller that shares its inputs with another thread.
Match_result structural_match(hhds::Graph* a, hhds::Graph* b, const Semdiff_options& opts = {});

// FAST boolean: are `a` and `b` structurally identical? Same analysis and same
// compare-point obligations as structural_match, but it stamps nothing, builds
// no stats, and early-exits on the first divergence -- the reuse/skip gate for
// abc region reuse (verify-on-hit after a digest hit) and lec's no-solver skip.
//
// Returns true iff the node sets are in bijection (every node on both sides has a
// cross-side class), EVERY compare-point obligation is discharged (cut_violated
// == 0 && cut_unknown == 0 -- a bijection is not an isomorphism), AND the
// correspondence is CERTAIN (no speculative tier-2 or seeded state pair carried
// the match). When a combinational feedback cone makes the signature result
// cut_unknown, the function discharges that inconclusive case with the exact
// parallel-traversal bijection. `exact_fallback` extends that exact decision to
// other signature ambiguities (including exact zero-node wiring) for artifact
// validators. That is exactly the predicate lec's skip already required,
// computed without stamping or similarity work.
[[nodiscard]] bool structural_identical(hhds::Graph* a, hhds::Graph* b, const Semdiff_options& opts = {});

// Exact mixed-representation proof for one compact Subnode_loop against a
// source-unrolled flat graph. The compact side is read through HHDS occurrence
// traversal; neither graph is copied, expanded, or structurally mutated. v1 is
// deliberately narrow: one combinational loop, one unsigned additive carry,
// one index use per lane, no activation/nesting, and a chain/single-reduction
// composition. Every output cone and every live node must canonicalize under
// the descriptor's virtual occurrences; unsupported shapes return false.
[[nodiscard]] bool folded_loop_identical(hhds::Graph* compact, hhds::Graph* unrolled, bool stamp_matches = true);

// EXACT structural-equivalence proof by anchored parallel traversal -- the
// verify-on-inconclusive fallback for abc incremental region reuse. Where
// structural_identical()'s forward signing STALLS on a genuine combinational
// loop (mux feedback) and reports `cut_unknown`, forcing a conservative miss on
// two regions that are in fact identical, this decides them: it builds a real
// node bijection by walking a and b in lockstep from their named sources (graph
// inputs, cut-point outputs, constants), then verifies every edge maps
// consistently under it. A traversal bijection is exact -- unlike a hash it
// cannot false-positive, and a visited set makes the cycle a non-issue -- so a
// `true` is a genuine isomorphism, sound to reuse. Same cut model and name/
// width/value anchors as structural_identical (opts.blackbox_subs applies), so
// call it only when structural_identical() returns false: it rescues cyclic
// regions without ever admitting one that differs.
// An optional read-only check extends the exact proof to caller-owned node/pin
// annotations. It is checked on every paired node, including graph IO nodes.
using Node_pair_check = std::function<bool(const hhds::Node_class&, const hhds::Node_class&)>;
[[nodiscard]] bool structural_equivalent_traversal(hhds::Graph* a, hhds::Graph* b, const Semdiff_options& opts = {}, const Node_pair_check& node_check = {});

// A process-independent 128-bit structural digest of a module def: op kinds,
// pin widths, connectivity (commutative-normalized within each sink port,
// operand hashes sorted — the pass/submatch canonical form), constant values,
// IO names/widths/signs/port-bindings and output drivers, and state-cell
// hierarchical names plus each state cell's operands (its compare-point
// obligation: din, enable, reset, the reset/initial constant) — the same
// name-based correspondence basis lec proofs rest on, so a digest-equal pair
// soundly transfers a verdict. A state operand or an output driver with no
// forward signature leaves the def undigestable (valid=false).
//
// HIERARCHICAL (Merkle): a Sub whose body `resolve` can produce folds the
// CHILD'S digest, recursively (bottom-up over the instance DAG) — an edited
// child that the encoder flattens into a parent proof must change the parent's
// digest, or a cached verdict would go stale. A Sub with no body (a true
// blackbox, abstracted as UF in proofs) folds only its def-name identity.
//
// This one-sided canonical form exists for comparing against a STORED digest
// (the formal verdict cache, import module dedup). When both graphs are in
// hand, structural_match's joint traversal compares them directly — no
// canonicalization pass needed.
//
// valid=false — not digestable, callers must skip the cache: the def (or a
// resolved child) holds an ANONYMOUS state cell (its only key would be the
// per-run debug nid, and any constant fallback would fold two genuinely
// different graphs — swap the fan-outs of two anonymous flops — to one digest),
// or the instance graph is cyclic.
struct Canonical_digest {
  uint64_t h0 = 0;
  uint64_t h1 = 0;  // two independent chains: a 64-bit collision is a wrong verdict
  bool valid = false;
  bool operator==(const Canonical_digest&) const = default;
};

// How a Sub instance folds into the digest.
//   merkle    (default): recurse into a resolvable child body and fold its
//             digest, so an edited child changes every ancestor's digest. A lec
//             verdict cache REQUIRES this -- the encoder flattens the child into
//             the parent proof, so a stale child would silently reuse a wrong
//             verdict. A child without a body folds its declared ports, and every
//             edge the sign its reader extends the value by. A loop through
//             instances that nothing canonical can name is not digestable.
//   interface: fold only the Sub's def identity (its gid = FNV-1a of the def
//             name, already in node_kind_key) and its boundary connectivity, NOT
//             the child body. abc region reuse wants this: abc maps a Sub as a
//             port-shaped blackbox, so a child-body edit must NOT invalidate the
//             parent region's already-mapped netlist.
// A memo must not mix modes -- one memo per (side, mode).
enum class Sub_fold { merkle, interface };

// Resolve a Sub's def gid to its body graph on THIS side's library (nullptr /
// empty function = blackbox). Digests are memoized per call across the
// instance DAG, so shared children are computed once.
using Digest_resolver = std::function<hhds::Graph*(hhds::Gid)>;

Canonical_digest canonical_digest(hhds::Graph* g, const Digest_resolver& resolve = {}, Sub_fold sub_fold = Sub_fold::merkle, bool matching_io_names = true);

// Batch form: `memo` (keyed by def gid) persists ACROSS calls, so a driver
// digesting every def of one library (the hier-LEC loop) computes each subtree
// once — the per-call form above re-walks shared children per root, which is
// O(defs x subtree) on a deep hierarchy. One memo per side (a gid must resolve
// to one body), and one memo per Sub_fold mode. A matching_io_names=false root
// deliberately bypasses the memo in BOTH directions (the key has no room for the
// mode, and only a root is ever port-id-keyed); its children still share it.
Canonical_digest canonical_digest(hhds::Graph* g, const Digest_resolver& resolve, absl::flat_hash_map<hhds::Gid, Canonical_digest>& memo,
                                  Sub_fold sub_fold = Sub_fold::merkle, bool matching_io_names = true);

// Integrity of one serialized definition. Can key feedback by its persisted
// node indices. The caller must validate every other definition in the same
// library independently. Never use this digest to transfer a formal verdict.
Canonical_digest snapshot_digest(hhds::Graph* g);

}  // namespace livehd::semdiff
