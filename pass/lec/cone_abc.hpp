// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// ABC cone prover: discharge ONE of the induction step's per-cut proof
// obligations (a Boolean cvc5 term that must be UNSAT) by bit-blasting the
// term's DAG into an AIG and running ABC's CEC engine on it.
//
// The obligation is taken as a cvc5 TERM, not re-derived from the LGraph. That
// is the whole point: the term already carries encode.cpp's exact semantics
// (flop reset/enable folding, literal width/sign rules, Sub inlining, X
// masking), so a proven cone discharges LITERALLY the same formula the cvc5
// obligation would, and no width/semantics drift can make ABC "prove" a cut
// cvc5 would refute. The term's free-variable support IS the cone boundary:
// shared current-state symbols, shared primary inputs, and memory read douts
// all appear as free constants and become AIG primary inputs.
//
// Terms outside the pure bit-vector fragment (arrays, uninterpreted functions,
// division) are NOT blasted; the cut then stays in the cvc5 obligation. Free
// symbols carrying SMT-level constraints elsewhere (a memory dout tied to
// SELECT(array, addr) by an asserted equality) become unconstrained AIG inputs,
// which only makes the ABC obligation STRICTLY STRONGER than cvc5's -- proving
// it for every value of the free symbol proves it for the tied one -- so a
// Proven verdict is always sound to subtract.

#pragma once

#include <cvc5/cvc5.h>

#include <cstdint>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace livehd::lec {

enum class Cone_verdict {
  Proven,       // the diff is UNSAT: this cut can be subtracted from the obligation
  Refuted,      // the diff is SAT (may be an unreachable step state -- NOT a refutation)
  Unsupported,  // outside the blastable fragment (arrays / UF / division)
  Unknown,      // ABC hit its resource limit
};

struct Cone_stats {
  int ands = 0;     // AIG and-gates built
  int pis = 0;      // boundary inputs (the cone's support)
  std::string why;  // Unsupported: the term kind that stopped the blast
  int64_t units = 0;  // of livehd::work_clock: the work counted for all that was tried
};

// Try to prove `diff` (a Boolean term) UNSAT. `backtrack_limit` caps ABC's SAT
// effort (0 = ABC's own default). Never throws; any internal bail returns
// Unsupported so the caller keeps the cut.
//
// WARNING: this runs ABC in-process and has NO wall-clock bound -- ABC's
// Prove_Params limits only cap SAT conflicts, while the rewriting/fraiging
// phases that dominate a datapath cone are unbounded (an 8-bit multiplier
// reassociation miter of ~1k AIG nodes takes ~40s no matter how low the
// conflict limit is set). Callers on a budget must use abc_prove_unsat_batch.
Cone_verdict abc_prove_unsat(const cvc5::Term& diff, int64_t backtrack_limit, Cone_stats* st = nullptr);

// Prove as many of `diffs` as possible. Deterministic (owner rule 2026-12-02):
// every cone runs, in order, in ONE forked child (an ABC crash cannot take lhd
// down) to its COUNTED limits -- `backtrack_limit` SAT conflicts per call and
// Ivy's total inspection limit -- never to a wall clock, so the same cones are
// proven on any machine and load. The returned vector is index-aligned with
// `diffs`; a cone ABC could not settle comes back Unknown, which callers must
// treat as "not proven" -- i.e. the obligation stays. ABC's work is charged to
// livehd::work_clock per AIG node, and `work_ticks` (0 = no limit) is counted
// the same way: once the cones before it used that much, no other one starts
// and the rest comes back Unknown.
//
// Falls back to reporting everything Unknown if the fork fails: losing the
// optimization is always preferable to losing the bound.
// `st`, when given, is resized to diffs.size() and filled with each cone's size.
//
// `merge` (optional) maps a free symbol onto a representative symbol, so both
// blast to the SAME primary inputs. This is speculative reduction: assuming two
// symbols equal makes the obligation WEAKER, so -- unlike everything else here --
// it is NOT free. Every entry must already have been discharged by its own proof
// (see mergeable_dout_pairs); an undischarged merge would be a false PROVEN.
using Cone_merge_map = std::unordered_map<cvc5::Term, cvc5::Term>;
std::vector<Cone_verdict> abc_prove_unsat_batch(const std::vector<cvc5::Term>& diffs, int64_t backtrack_limit, int64_t work_ticks,
                                                std::vector<Cone_stats>* st = nullptr, const Cone_merge_map* merge = nullptr);

// Canonical structural digest of a cone obligation (32 hex chars / 128 bits).
//
// This is a COMPLETE cache key, which is what makes a cone cache simpler than
// the def-pair one: the obligation is self-contained -- "is this term UNSAT,
// with every free symbol unconstrained" -- so nothing about the run needs to
// enter the key. Everything that could change the answer is already IN the
// term: the widths, the flop reset/enable folding, the X-mask, the inlined cell
// bodies, and the names of the boundary symbols. Two cones with the same digest
// are the same formula, so a PROVEN transfers.
//
// Hashes the DAG directly (memoized, one visit per node) rather than the
// printed form: toString() is safe on a shared DAG (cvc5 let-binds, so it does
// not blow up) but it would couple a PERSISTED key to cvc5's printer and its
// _let_N numbering, and the walk is cheaper than materializing the string.
//
// Stable across runs and processes: only kinds, sorts, operator indices,
// constant values and symbol NAMES feed the hash -- never term ids or pointers.
// Returns "" for a term that has no such stable identity (an unnamed symbol
// prints as var_<allocation-id>); an empty digest means DO NOT CACHE, never
// "cache under the empty key".
std::string cone_digest(const cvc5::Term& t);

// The digests of many cones. Logic they share is hashed once for all of them. Every cone must be part of `roots`.
//
// Symbols that share a name, such as a read of the same memory in both designs, are told apart by a number. `per_cone` counts them
// anew in each cone: the strings of cone_digest(), equal for two cones that read one such symbol each. That walks everything that
// reads such a symbol once per cone. `shared` counts them once over all `roots`, so a whole design costs one walk.
class Cone_digests {
public:
  enum class Numbers : uint8_t { per_cone, shared };
  explicit Cone_digests(std::span<const cvc5::Term> roots, Numbers numbers = Numbers::per_cone);
  std::string operator()(const cvc5::Term& t);

private:
  struct Lanes {  // two independent ones
    uint64_t a = 0;
    uint64_t b = 0;
  };
  struct Entry {
    Lanes hash;          // `local`: of the term itself without its children
    bool stable = true;  // false: no digest for anything that reads it
    bool local = false;  // reads a symbol whose name others have too, so the hash depends on the cone
  };
  struct Symbol {
    std::string name;
    uint32_t number = 0;  // among those with its name, in the order of `roots`
  };
  Entry entry_of(const cvc5::Term& t) const;

  Numbers numbers_;
  std::unordered_map<cvc5::Term, Symbol> symbols_;   // named ones
  std::unordered_map<std::string, uint32_t> names_;  // symbols that have the name
  std::unordered_map<cvc5::Term, Entry> seen_;
};

std::string_view cone_verdict_name(Cone_verdict v);

// What a term reads. A multiplier: cvc5 rarely settles such a cone, and slicing it only repeats the product. (A product that is one
// adder at most, an index scaled by a power of two, or a table of a few bits, is none.) A long sum: three operands or more.
struct Cone_arithmetic {
  bool multiplier = false;
  bool long_sum = false;
};

// Cones share most of their logic: every term is looked at once for all the cones asked about.
class Cone_scan {
public:
  Cone_arithmetic operator()(const cvc5::Term& root);

private:
  std::unordered_map<cvc5::Term, Cone_arithmetic> seen_;
};

inline bool has_multiply(const cvc5::Term& root) { return Cone_scan{}(root).multiplier; }

// Sequential BMC on ABC (bmc3), a pre-pass for formal verify. One design cycle
// is given as cvc5 terms: each register's free `cur` symbol and its `next`
// term, plus Boolean property and environment terms over the same frame. ABC
// unrolls it. The result is only used to SKIP cvc5 work: a property that cannot
// fail in any of `frames` cycles is proven; one that first fails at cycle c
// cannot fail before c. Free symbols other than `cur` and pinned inputs become
// fresh inputs every cycle, and abstracted subterms only add behaviors, so both
// answers stay sound.
struct Seq_reg {
  cvc5::Term cur;              // the frame's free state symbol
  cvc5::Term next;             // next-state term over the frame
  cvc5::Term init;             // cycle-0 value: a bit-vector constant, or null = free
  bool hold_in_reset = false;  // keeps its value during the reset prologue
};
struct Seq_pin {  // an input driven by the reset prologue
  cvc5::Term sym;
  cvc5::Term in_reset;     // constant while reset is held
  cvc5::Term after_reset;  // constant afterwards
};
struct Seq_prop {
  cvc5::Term holds;       // Boolean
  std::vector<int> envs;  // indices into Seq_model::envs in force for it
  bool always = false;    // also checked during the reset prologue
  // 0: first cycle where `holds` can fail (env held so far).
  // 1: is there a trace whose envs hold in EVERY cycle (assume consistency)?
  // 2: is there a trace failing `holds` at cycle `at` whose envs hold in every
  //    cycle? If so it is returned as a witness.
  int mode = 0;
  int at = -1;
  // Cross-version reuse (mode 0; mode 2 saves the trace). `store` is this
  // property's directory, kept from run to run; "" = none.
  std::string store;
  unsigned reuse = 0;  // kReuseEquiv | kReuseCex | kReuseInv
  bool pdr = false;    // also try an all-cycles proof (PDR)
  std::string name;    // the property's label (debug replay)
};
constexpr unsigned kReuseEquiv = 1;  // old model sequentially equivalent: keep its answer
constexpr unsigned kReuseCex = 2;    // old counterexample still fails: refuted
constexpr unsigned kReuseInv = 4;    // old PDR invariant, still inductive: proven / seeds PDR
struct Seq_mem {                     // a small memory, blasted into one register per entry bit
  cvc5::Term cur;                    // the frame's array symbol (free initial contents)
  cvc5::Term next;                   // next-state array term over the frame
};
struct Seq_model {
  std::vector<Seq_reg> regs;
  std::vector<Seq_mem> mems;
  std::vector<std::pair<cvc5::Term, cvc5::Term>> binds;  // symbol := term (asynchronous memory reads)
  std::vector<Seq_pin> pins;
  std::vector<cvc5::Term> envs;  // Boolean, assumed every cycle
  std::set<int> after_reset;     // indices into envs: not assumed during the reset prologue
  std::vector<Seq_prop> props;
  std::vector<cvc5::Term> watch;  // input symbols reported in a mode-2 witness
  int reset_hold = 0;
  int frames = 0;
  bool inexact = false;           // some state is left free (memories): traces are not real
  std::string run_id;             // answers stored by this same run are not reused
  int pdr_conflicts = 1'000'000;  // per-property PDR total SAT conflicts (formal.pdr_conflicts)
  int sec_conflicts = 150'000;    // per-property dsec global conflicts (formal.sec_conflicts)
};
struct Seq_answer {
  int frame = -2;      // kSeqUnknown; mode 0: first failing cycle or kSeqClean; modes 1/2: >= 0 found, kSeqClean none
  bool exact = false;  // no abstracted subterm: a found trace is a real one
  // mode 2: per cycle 0..at, per watch symbol, its value as MSB-first binary
  std::vector<std::vector<std::string>> values;
  // mode 2: per register (Seq_model::regs), its free start value as MSB-first
  // binary; "" for a register whose start is a constant
  std::vector<std::string> init;
  bool unbounded = false;  // mode 0 clean for every cycle (PDR, or reused)
  std::string how;         // "" | equiv | cex | inv | pdr: what settled it
};
constexpr int kSeqClean = -1;    // no failure in any of the frames
constexpr int kSeqUnknown = -2;  // unsupported term or an ABC conflict limit
// One answer per property (see Seq_prop::mode).
// Runs in a forked child; each bmc3 SAT call is capped at `conflicts`
// (formal.abc_conflicts; 0 = ABC's own default). No wall clock.
std::vector<Seq_answer> abc_seq_bmc(const Seq_model& m, int64_t conflicts);

}  // namespace livehd::lec
