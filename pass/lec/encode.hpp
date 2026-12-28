// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cvc5/cvc5.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attrs.hpp"
#include "cell.hpp"
#include "hhds/graph.hpp"
#include "phase_sched.hpp"
#include "work_clock.hpp"

namespace livehd::lec {
// Counted work (livehd::work_clock units) per node the encoder's combinational
// fixpoint visits: the deterministic stand-in for the encode wall time the
// retired formal.work_budget charged. A node visit (a few cvc5 term builds, ~10-20
// us) is charged like that much cvc5 work at kUnitsPerTick = 250 per ~ms.
inline constexpr int64_t kEncodeUnitsPerNode = 4;

// Shared with the CLI preflight: graph-only shortcuts must obey the same
// unsupported memory schedule and explicit exclusion policy as the encoder.
bool memory_is_ignored(const hhds::Occurrence_node& node, const std::vector<std::string>& ignored);
std::string mixed_memory_edge_error(const hhds::Occurrence_node& node, const std::vector<std::string>& ignored);

// Port/signal names are matched case-sensitively (LiveHD/Pyrope name policy):
// the ref/impl IO pairing requires identical spelling, so a port `Clk` on one
// side does NOT pair with `clk` on the other.
template <typename V>
using Io_name_map = absl::flat_hash_map<std::string, V>;

// L0 encoder: turns one *combinational* LiveHD LGraph (hhds::Graph) into cvc5
// bit-vector terms, mirroring inou/cgen's process_simple_node semantics. It is
// deterministic and side-effect free on the graph.
//
// A signal value is a bit-vector `term` of literal `width` bits, plus the
// `is_signed` flag that drives width-extension and signed/unsigned comparison
// and shift.
struct Val {
  cvc5::Term term;
  int width = 0;
  bool is_signed = false;
  // Optional X/don't-care bit-plane (same width as `term`; bit i = 1 means the
  // value's bit i is unknown/don't-care). A NULL term means fully known — the
  // common case pays nothing. Only populated when the encoder runs with
  // x_dontcare (the REFERENCE side under lec.gold_x=ignore): sourced at
  // constants with '?' bits, propagated positionally through slices, inserts,
  // concatenation and bitwise operations (and through selected Mux arms).
  // Other operations conservatively smear unknowns across the result. Consumed by
  // the query-side miters, which exclude ref-unknown bits from the compare —
  // the cvc5 analogue of yosys `miter -ignore_gold_x`.
  cvc5::Term x_mask{};  // ('undef' avoided: C-preprocessor collision risk)
};

// The value range the source declares for input `name`, narrower than its bits.
[[nodiscard]] inline std::optional<std::pair<int64_t, int64_t>> declared_input_range(const hhds::Pin_class& pin) {
  if (pin.is_invalid() || !pin.attr(livehd::attrs::declared_port_range).has()) {
    return std::nullopt;
  }
  const auto range = pin.attr(livehd::attrs::declared_port_range).get();
  return std::pair{range.min, range.max};
}

// `t`, or the range's lower bound where `t` is not a declared value: the term
// takes every declared value and no other.
[[nodiscard]] inline cvc5::Term hold_declared_range(cvc5::TermManager& tm, const cvc5::Term& t, int w,
                                                    const std::optional<std::pair<int64_t, int64_t>>& range) {
  if (!range || w <= 0 || w > 63) {
    return t;
  }
  const auto width = static_cast<uint32_t>(w);
  const auto mask = (uint64_t{1} << width) - 1;
  const auto lo = tm.mkBitVector(width, static_cast<uint64_t>(range->first) & mask);
  const auto hi = tm.mkBitVector(width, static_cast<uint64_t>(range->second) & mask);
  const auto le = range->first < 0 ? cvc5::Kind::BITVECTOR_SLE : cvc5::Kind::BITVECTOR_ULE;
  const auto in = tm.mkTerm(cvc5::Kind::AND, {tm.mkTerm(le, {lo, t}), tm.mkTerm(le, {t, hi})});
  return tm.mkTerm(cvc5::Kind::ITE, {in, t, lo});
}

// Reference-side memory knowledge threaded by BMC; see mem_x_fresh below.
inline constexpr uint32_t kMem_x_epoch_bits = 32;
// Memories of at most this many entries keep one bit-vector per entry
// (`words`) instead of the epoch array: no array theory at all.
inline constexpr int kMem_x_word_entries = 64;
struct Mem_x_state {
  cvc5::Term plane;               // array: bv(kMem_x_epoch_bits + addr_w) -> bv(bits); null = every bit known
  cvc5::Term epoch;               // bv(kMem_x_epoch_bits)
  cvc5::Term fill;                // bv(bits)
  std::vector<cvc5::Term> words;  // small memories: entry i's unknown bits (plane/epoch/fill unused)
  [[nodiscard]] bool is_null() const { return plane.isNull() && words.empty(); }
};

struct Encoded {
  bool ok = true;
  std::string error;  // first unsupported-op / structural error, when !ok

  // REFUSAL vs GIVE-UP. `ok == false` covers two very different
  // outcomes that used to be indistinguishable downstream:
  //   * unsupported == true  — the encoder REFUSES: a cell/shape it does not
  //     model (a Latch, a non-constant Get_mask, an unknown op). Re-running with
  //     a bigger budget cannot help; the query decided NOTHING and every gate
  //     built on it is VACUOUS. The CLI hard-fails these unconditionally, because a silent exit-0 here reads as "verified".
  //   * unsupported == false — the encoder ran out of BUDGET (formal.work_budget).
  //     That is the ordinary inconclusive: a bigger budget may decide it, and
  //     the CLI reports UNKNOWN and exits non-zero.
  bool unsupported = false;
  bool budget_exhausted = false;

  // Graph IO, by declared port name (case-sensitive ref/impl pairing).
  Io_name_map<Val> inputs;
  Io_name_map<Val> outputs;

  // Occurrence metadata for the synthetic \x04prop:<occ> outputs. Kept outside
  // the encoded output name so the existing fork/cache protocol and arbitrary
  // user messages remain unambiguous. `prop_instance` is the occurrence path of
  // a property reached through a child occurrence (none for one authored in the
  // selected top), used by diagnostics and intentionally available for a future
  // modular hierarchical-verify scheduler.
  absl::flat_hash_map<int, std::string> prop_instance;
  // Assume occurrences pass.formal ACCEPTED as active hypotheses (it stamped the
  // `proven` attr: assume_nocheck, a proven assume, or every assume under
  // formal.assume_check=false). An assume it left as a runtime check —
  // checked but never discharged — is NOT here, and neither is any assume in a
  // library pass.formal never ran on (a `lg:` input, or an O0 side). Asserting
  // one of those as a LEC hypothesis restricts the compared input space on no
  // proof at all, which turns a real difference into a PROVEN verdict.
  absl::flat_hash_set<int> prop_active_assume;

  // Cone of influence per property occ: design nodes reachable backward from
  // its cond, and how many of those are state (Flop/Latch/Memory).
  struct Cone_stats {
    int nodes = 0;
    int state = 0;
  };
  absl::flat_hash_map<int, Cone_stats> prop_cone;
  // Graph-input names each property's cone reaches. For a monitor graph these
  // are the bind idents, so the caller can continue the walk in the design.
  absl::flat_hash_map<int, std::vector<std::string>> prop_cone_inputs;
  // Structural digest of each property's cone (see cone_digest_of). Internal
  // names and source lines are left out, so renames and comment edits keep it.
  absl::flat_hash_map<int, std::string> prop_cone_digest;
  // What a digest knows of a module with no body here, or of a state element
  // (box_node_key -> text): the assumes that read it. For a module with no body
  // that is its contract as this instance states it; for a register, which
  // assumes bound it, so a goal over two alike registers says which one an
  // assume constrains.
  absl::flat_hash_map<std::string, std::string> box_context;
  // The footprint of each property's cone, for the cone cache's key
  // (prove_properties): what the property's truth can depend on.
  //   nodes          every occurrence node of the cone and every graph input
  //                  it reaches (footprint_id), sorted: two cones meet when they
  //                  share one. The clock and reset inputs of a register are not
  //                  in it (the run drives them); `reset_inputs` names the
  //                  latter.
  //   unreset_state  the cone holds state whose value when reset ends depends
  //                  on how long reset lasts: a latch, a memory, or a flop that
  //                  no input resets to a constant.
  //   inputs         the graph inputs it reaches, by name (for their ranges).
  struct Footprint {
    std::vector<uint64_t>    nodes;
    bool                     unreset_state = false;
    std::vector<std::string> reset_inputs;
    std::vector<std::string> inputs;
  };
  absl::flat_hash_map<int, Footprint> prop_footprint;
  // Signal name (port or flop state key) -> the pin that drives it, so a
  // caller can seed a COI walk from a name.
  absl::flat_hash_map<std::string, hhds::Occurrence_pin> cone_seed;

  // M4 memory state. Each Memory cell is cut like a Flop: its current contents
  // are an SMT array symbol (shared across the two designs by mem_state_key, so
  // corresponding memories "collapse"), and its post-cycle contents are the
  // next-state array. Read douts are ordinary BV terms in `outputs`/pin2val.
  Io_name_map<cvc5::Term> next_mem;     // key -> next-state array
  Io_name_map<cvc5::Term> cur_mem;      // key -> the contents this cycle starts from (a counterexample's start state)
  Io_name_map<Mem_x_state> next_mem_x;  // reference-side unknown bits, threaded by BMC
  // Alternative full STORE chain with a concrete witness for literal X
  // writes. Only valid for reads of committed state in the induction step.
  Io_name_map<cvc5::Term> filled_next_mem;

  // M4 SYNC-read latency. A type==1 (registered / latency-1) read port's dout is
  // a 1-cycle REGISTERED value: the dout this cycle is a CURRENT-STATE symbol
  // (seeded from `shared_reads`), and its next-state = select(read-source, addr).
  // Keyed "<mem_state_key>:rd<N>" (per read port). Threaded across cycles by the
  // caller EXACTLY like next_mem, so the read lands one cycle after the address —
  // matching a front-end that models the same sync read as a comb array feeding an
  // external flop. type==0 (async) and type==2 (comb) reads stay latency-0 and do
  // NOT appear here (they tie their dout within the cycle via `equalities`).
  //
  // Carried as a Val (not a bare Term) so an ordering="none" read port's X
  // bit-plane threads across the cycle boundary with its value — exactly how
  // the flop state map does it. A bare Term had no plane slot, so the encoder
  // had to skip the plane for sync reads entirely and REFUTED a legitimate
  // forwarding implementation inside a window the reference left undefined.
  Io_name_map<Val> next_read;  // "<key>:rd<N>" -> next-state read value (+ X plane)

  // Per-port memory obligations (lec.cones). The next-state array is a chain
  //   a[k+1] = store(a[k], addr[k], (~wmask[k] & select(a[k],addr[k])) | (wmask[k] & din[k]))
  // starting from the SHARED current-contents symbol. So if every write port's
  // (addr, wmask, din) agrees across the designs, the two chains are the same
  // function of the same array by induction -- WITHOUT comparing arrays. That
  // turns one array-theory query (the single most expensive obligation in a
  // register-file design) into a handful of bit-vector cones a bit-level engine
  // settles instantly. Exported in PORT ORDER; the consumer pairs the ports
  // (positionally, or by matching cone digests when a front-end reordered them).
  struct Mem_wr_port {
    cvc5::Term addr;   // fitted to addr_w
    cvc5::Term wmask;  // per-bit write mask (enable already folded in)
    cvc5::Term din;    // fitted to bits
  };
  struct Mem_rd_port {
    cvc5::Term dout;  // the fresh symbol downstream logic consumes
    cvc5::Term addr;  // fitted to addr_w
    // Exact latency-0 value (select(read_source, addr)). Null for a registered
    // latency-1 read, whose current dout belongs to the previous cycle.
    cvc5::Term value;
    // The dout reads the SHARED committed contents (fwd==0, not comb/ROM), so
    // two read ports with equal addresses MUST hold equal values -- the
    // precondition for merging the two sides' dout symbols. A forwarding or
    // combinational read sources a per-design array instead: not mergeable.
    bool from_shared_cur = false;
  };
  Io_name_map<std::vector<Mem_wr_port>> mem_wr;  // mem key -> write ports, in port order
  Io_name_map<std::vector<Mem_rd_port>> mem_rd;  // mem key -> read ports, in port order

  // Whole-array BULK UPDATE (`is_whole`). The per-port chain above starts from
  // the SHARED a_cur; a whole-array memory does not -- its base is the update
  // bus scattered over the array, optionally held under an enable / gated-clock
  // commit and overridden by a reset arm:
  //   a_next = reset ? from_bus(init) : (cond ? from_bus(update) : a_cur)
  // Recording it makes two things possible. (a) A register file written as one
  // `q <= d` (minion's `ex_mask_rf_q`) has NO write ports at all, so the port
  // decomposition had nothing to offer and the array cut went to cvc5 whole --
  // the single obligation that kept `vpu_mask` UNKNOWN after ABC had discharged
  // all 44 of its other cuts. (b) It keeps the port route HONEST when a
  // whole-array ALSO has ports: equal ports alone do not imply equal next-state
  // once the base differs, so the consumer must discharge this entry too.
  // `exact=false` means the encode could not model an arm -- do not decompose.
  struct Mem_whole {
    cvc5::Term cond;    // Bool: the bulk update applies this step (mkTrue = unconditional)
    cvc5::Term bus;     // size*bits update bus
    cvc5::Term reset;   // Bool reset-arm predicate; null when there is no reset arm
    cvc5::Term init;    // size*bits init bus (meaningful only with `reset`)
    bool exact = true;  // false => an arm was not modeled; the array cut must stand
  };
  Io_name_map<Mem_whole> mem_whole;  // mem key -> bulk-update obligation

  // The free values of an implementation's undefined bits (set_undef_const_free), in use order.
  std::vector<cvc5::Term> free_undef;

  // Side constraints the caller must assert (EQUAL lhs rhs). Used to tie an
  // async read dout (a fresh symbol seeded before the combinational loop so
  // downstream logic can consume it) to its select(array, addr) once the read
  // address has been computed — the same fresh-var deferral the BMC loop uses
  // for flop state, applied inside one encode() for memory reads.
  std::vector<std::pair<cvc5::Term, cvc5::Term>> equalities;

  // Asynchronously reset registers, by state key: the reset level of this step, and what the register shows once that reset has
  // acted. The encode itself reads the state it is given, so it is exact for a reset that starts with this step only when the
  // caller hands it `shown` (formal.lec.second_reset does).
  struct Async_reset {
    cvc5::Term active;
    Val shown;
  };
  Io_name_map<Async_reset> async_resets;

  // F7 witness source-map: flop correspondence key (the same key used for the
  // `\x01nxt:` next-state outputs and the wit_state cuts) -> "file:line" of the
  // flop's declaration, resolved from the node's attrs::srcid via the graph's
  // Source_locator. Populated only when the node carries a source id (a Verilog
  // node resolves back through the cgen ECMA-426 sourcemap). Lets the BMC witness
  // render the first diverging state cut as `s (cpu.prp:554)` and stamp the same
  // location into the generated simfail testbench. Empty entry = unknown.
  Io_name_map<std::string> src_of_key;
};

// State-aware black-box for a SEQUENTIAL collapse (lec.html "sequential
// black-box"). A combinational box models outputs as a pure function of inputs —
// sound only for a stateless leaf. To collapse a STATEFUL proven leaf (a register
// file, a pipeline-stage register) soundly, the box becomes state-aware:
//   outputs    = UF_out(state)            (MOORE — see below)
//   next_state = UF_next(inputs, state)
// with ONE state cut per leaf instance corresponding on both designs (shared UF
// symbols + a shared state symbol) and a matched-reset shared init. Then equal
// corresponding state => equal outputs, and equal inputs + state => equal
// next-state, by congruence — sound in the inductive (assume-equal-state) frame
// directly, and under BMC-from-reset the threaded state makes the leaf output VARY
// per cycle (a constant combinational box would false-prove a timing difference).
//
// The OUTPUT is MOORE (state ONLY, NOT the current inputs): a Mealy output adds a
// combinational input->output path that closes a FALSE combinational cycle when a
// collapsed stage register's output feeds glue back to its own stall/enable input.
// Output-from-state matches a registered output and stays sound — divergent leaf
// inputs are still mitered via the bbin compare points. (The encoder also emits the
// outputs BEFORE resolving the inputs, so that feedback cannot deadlock its fixpoint.)
//
// The state SYMBOL is not stored here: it threads through the ordinary flop-cut
// machinery under the key "\x01leafstate:<defname>#<tag>" (a shared current-state
// in query.cpp's `shared`, next-state emitted with the "\x01nxt:" prefix), so the
// inductive miter corresponds it and the BMC unroll threads it. Only the shared
// UF symbols + domain widths live here; built once in query.cpp, applied by both
// encodes. Keyed "<defname>#<tag>" — the box correspondence key from query.cpp's
// builder (name-first instance pairing, occurrence fallback; see set_box_keys).
struct State_box {
  int in_w = 0;     // concatenated input width (UF domain)
  int state_w = 0;  // state width (UF domain + next codomain)
  // NAME-SORTED (port, width) input concat layout, unioned across the two
  // designs (max declared width per port). The encoder MUST build the UF_next
  // input concat from this layout — NOT from its own side's decl order: two
  // front-ends can declare the same ports in different orders (slang keeps the
  // .v port list, Pyrope appends implicit clock/reset), and a permuted concat
  // feeds the shared UF structurally different values for EQUAL inputs, so the
  // threaded states spuriously diverge. A port a side does not connect (or
  // does not even declare) contributes 0.
  std::vector<std::pair<std::string, int>> in_ports;
  cvc5::Term next_fn;                                   // UF (inputs, state) -> state
  absl::flat_hash_map<std::string, cvc5::Term> out_fn;  // output port -> UF (state) -> out  [Moore]
  absl::flat_hash_map<std::string, int> out_w;          // output port -> width
};

// PAIRING-FREE collapse of a STATELESS proven leaf. The legacy stateless box
// (one free output symbol SHARED between the two designs' corresponding
// instances, plus the bbin input compare obligations) needs a bijective
// instance pairing — and with several interchangeable instances of the same
// def, occurrence-order pairing can associate physically different instances
// and falsely refute an equivalent pair (tests/equiv/instance_collapse_order).
// Instead, each output of a stateless collapsed leaf becomes
//   out = UF_<def>_<port>(concatenated inputs)
// with ONE uninterpreted function per (def, output port) shared across BOTH
// designs and ALL instances. The solver's congruence closure then pairs
// instances dynamically: any two applications over equal inputs yield equal
// outputs, regardless of declaration order, instance count, or names — so no
// correspondence key exists to get wrong, and no bbin obligations are emitted.
// Sound: a Proven verdict holds for ALL interpretations of the UF, in
// particular the real (already-proven-equivalent) leaf function.
//
// The encoder still emits each instance's outputs as per-instance FRESH
// symbols on the FIRST visit (before the inputs resolve) and ties them with
// `out_sym == UF(inputs)` equalities once the inputs land (Encoded::equalities)
// — the same two-phase trick the Moore box uses, so a collapsed leaf whose
// output feeds glue back to its own input cannot deadlock the fixpoint.
// NOTE the fresh symbols are NOT shared across the designs (sharing without
// the bbin obligations would be an unjustified equality assumption).
//
// The input layout is NAME-SORTED (not decl-order) so both front-ends build
// the identical concat; a port unconnected on an instance contributes 0.
// in_w == 0 (a no-input leaf = a constant): cvc5 UFs need a non-empty domain,
// so the outputs are instead ONE shared free symbol per (def, port) in
// `out_const` — same def + no inputs => same outputs, trivially congruent.
struct Comb_box {
  int in_w = 0;                                         // concatenated input width (UF domain)
  std::vector<std::pair<std::string, int>> in_ports;    // NAME-SORTED (port, width) concat layout
  absl::flat_hash_map<std::string, cvc5::Term> out_fn;  // port -> UF (inputs) -> out (in_w > 0)
  absl::flat_hash_map<std::string, Val> out_const;      // port -> shared symbol (in_w == 0)
  absl::flat_hash_map<std::string, int> out_w;          // port -> width (max across designs)
  absl::flat_hash_map<std::string, bool> out_sgn;       // port -> signedness (of the widest side)
};

// Structural identity of a node inside one design's hierarchical walk
// (graph id : hierarchy position : debug nid). Stable across repeated walks of
// the same in-memory design, so query.cpp's box-correspondence builder and the
// encoder agree on which instance is which without sharing traversal order.
std::string box_node_key(const hhds::Node_class& n);
std::string box_node_key(const hhds::Occurrence_node& n);

// Reader-invariant signature of a Memory cell (the same RTL array read through
// two front-ends yields the same signature). Drives both the shared-array sort
// in query.cpp and the cut key here.
struct Mem_sig {
  int size = 0;    // entries
  int bits = 0;    // element width
  int addr_w = 1;  // index width = clog2(size)
  int n_rd = 0;    // read ports
  int n_wr = 0;    // write ports
};

// Decode the size/bits/port-count signature of a Memory node from its config
// pins (mirrors inou/cgen's port decode).
Mem_sig read_mem_sig(const hhds::Node_class& node);
inline Mem_sig read_mem_sig(const hhds::Occurrence_node& node) { return read_mem_sig(node.base_node()); }
// The cross-design key of a Memory cut: its shape plus either its
// correspondence NAME (unique in the shape bucket on both sides) or an
// occurrence ordinal among the memories a name cannot pair. query.cpp builds
// the per-design map once (Encoder::set_mem_keys); a bare Encoder user keys
// every memory by its occurrence among same-shape memories in walk order.
std::string mem_state_key(const Mem_sig& sig, int occ);
std::string mem_state_key(const Mem_sig& sig, std::string_view name);

// Reference-side memory KNOWLEDGE (Mem_x_state, BMC under
// formal.lec.gold_x=ignore): bit i of entry e is 1 when that stored bit is
// unknown.
// A memory of at most kMem_x_word_entries entries holds one bit-vector per
// entry: a write is an address-compare ITE per entry and a read an ITE chain,
// which the bit-vector solver settles directly. The epoch array below made a
// two-lane 4x8 design (unknown write addresses on both lanes) take 22 s at
// bound 2 and time out at bound 3; per-entry words prove it in well under a
// second. Larger memories keep the array:
//   unknown(e) = select(plane, epoch ++ e) ^ fill
// `fill` is the plane of every entry not written in the current epoch; a
// whole-array event (a reset, or a write whose address is unknown, which may
// touch any entry) starts a new epoch instead of replacing the array, so the
// older entries simply stop being addressed.
// The encoding exists because cvc5's array solver throws "write-chains
// connecting two different constant arrays" whenever an ITE, an equality or a
// congruence may merge array terms rooted at two DIFFERENT constant arrays --
// e.g. the all-known and the all-unknown plane, or a constant store chain the
// rewriter folds into a new constant. Here the all-zero array is the ONLY
// constant, there is no array-sorted ITE, and every index carries the epoch,
// which starts as a fresh symbol, so no store chain is ever a constant.
// Epochs are kMem_x_epoch_bits wide: they never wrap within a bounded run.

// A new knowledge state: every bit known (or unknown). `name` names the
// fresh epoch symbol (cvc5 does not intern by name; it is for dumps only).
// The representation is chosen from sig.size (see kMem_x_word_entries).
Mem_x_state mem_x_fresh(cvc5::TermManager& tm, const Mem_sig& sig, bool unknown, const std::string& name);
// Unknown bits of entry `addr` (an addr_w-bit term).
cvc5::Term mem_x_read(cvc5::TermManager& tm, const Mem_x_state& s, const cvc5::Term& addr);
// Entry `addr`'s unknown bits become `x`.
Mem_x_state mem_x_write(cvc5::TermManager& tm, const Mem_x_state& s, const cvc5::Term& addr, const cvc5::Term& x);
// When `cond` holds, every entry's unknown bits become `fill`; with a
// size*bits `entries` bus (entry 0 in the low bits), entry i's become that
// slice instead. Otherwise `s` is unchanged.
Mem_x_state mem_x_restart(cvc5::TermManager& tm, const Mem_x_state& s, const Mem_sig& sig, const cvc5::Term& cond, const cvc5::Term& fill,
                          const cvc5::Term& entries = cvc5::Term{});

// Stable cross-design / cross-front-end correspondence key for a Flop state
// cell (source span preferred, then pin name). Used by both the encoder (to
// emit current/next state under one key) and prove_equal (to share the
// current-state symbol across the two designs). See M2 in lec.md.
std::string flop_state_key(const hhds::Graph& g, const hhds::Node_class& node);

// COI over a set of seed pins: one shared walk, so logic common to two seeds
// is counted once.
Encoded::Cone_stats cone_over(const std::vector<hhds::Occurrence_pin>& seeds);
// Structural digest of the cone behind `starts` (names ignored, see encode.cpp).
// `box_context` (Encoded::box_context) tells apart modules with no body that
// the same contract does not bind, and registers that different assumes bind.
std::string cone_digest_over(const std::vector<hhds::Occurrence_pin>& starts, const absl::flat_hash_map<std::string, std::string>* box_context = nullptr);
// The footprint of the cone behind `starts` (Encoded::Footprint).
Encoded::Footprint cone_footprint_over(const std::vector<hhds::Occurrence_pin>& starts);
// The id a footprint gives a node key or an input ("in:<name>").
uint64_t footprint_id(std::string_view text);

// Canonicalize a flop's hierarchical name so a HIERARCHICAL stage register on
// one side pairs with a FLATTENED reimplementation on the other. CIRCT/firtool
// emits each single-field pipeline register as instance "<inst>.reg_<field>";
// a hand-flattened design names the same state "<inst>_<field>". This collapses
// ".reg_" → "_" and then flattens any remaining instance separator "." → "_", so
// both converge to one key. Pyrope identifier-quoting backticks are stripped as
// syntax, so a quoted dotted state name pairs with the same direct RTL name.
// Deterministic and applied identically to both designs (names that already
// agree stay equal), so it never breaks an existing match.
// Used by the encoder (current/next-state keys) and prove_equal (shared symbols).
std::string canon_flop_name(std::string_view hier_name);

// Concrete reset value of a flop (its constant `initial` pin), as a width-bit
// BV; nullopt for a reset-less flop. Used by the BMC engine to seed the
// reachable-from-reset initial state. See M2/BMC in lec.md.
std::optional<Val> flop_initial(cvc5::TermManager& tm, const hhds::Node_class& node, int width, bool x_as_undefined = false);
std::optional<Val> flop_initial(cvc5::TermManager& tm, const hhds::Occurrence_node& node, int width, bool x_as_undefined = false);

// Name of the graph clock INPUT driving a state cell's clock_pin, seen through
// width wrappers or as the clk_ref of a recognized Clock_cell; nullopt for a
// derived, constant or absent clock. The encoder counts distinct names from
// this walk to decide multi-clock edge gating, and prove_equal uses the same
// count for its reset-prologue power-on policy.
std::optional<std::string> flop_clock_input(const hhds::Occurrence_node& node);

// The BIT of a clock INPUT that `driver` carries, peeled through the same width
// wrappers (Get_mask range, Sext, mask-shaped And / zero-pad Or) the encoder's
// Clk_root keys a clock by. Returns the input's name and the bit, or nullopt
// when the walk does not land on a graph input (a Not, a mux, a gate -- the
// caller then cannot tell which bit it is and must not assume bit 0).
// pass/lec/phase_sched keys its clock ROOTS with this so `clks[0]` and
// `clks[1]` are two roots there exactly as they are two clocks here.
std::optional<std::pair<std::string, int>> clock_input_bit(const hhds::Occurrence_pin& driver);
// The same walk over a def body's (non-occurrence) pins: the design-wide CLOCK
// FOREST (lhd_kernel_formal.cpp build_forest) keys an instance's clock port by
// the bus BIT its parent drives, so `.a(clks[0]), .b(clks[1])` are two roots.
std::optional<std::pair<std::string, int>> clock_input_bit(const hhds::Pin_class& driver);

// The clock INPUT lanes of a Memory cell (an input through width wrappers, or
// the clk_ref of a recognized Clock_cell on one). `lanes` is keyed by port
// index; with `single` (one clock sink) the one lane clocks every port, else
// port p is clocked by its own sink. `unresolved` = some non-constant clock lane
// is none of the above (a derived clock, a mapped clock-buffer Sub): the
// multi-clock encoder REFUSES such a memory rather than let it commit on every
// step. `comb` = a type==2 array (no state, no clock). The memory clocks join
// the flop clocks in design_clock_inputs and in the encoder's own census.
// `tied_off` = the port blocks whose clock sink is driven ONLY by constants (a
// yosys async read's `RD_CLK=x`, a `posedge 1'b0` write): such a port never
// ticks. A port with NO clock sink at all is neither in `lanes` nor here; it
// takes the memory's base clock (cgen's rule: the first port carrying one).
// `sinks` = every port block with a DRIVEN clock sink (live, unresolved or tied
// off): a port in `sinks` but in neither `lanes` nor `tied_off` has a live,
// unresolved clock, which is NOT evidence that it never ticks.
struct Memory_clocks {
  struct Lane {
    std::string name;          // the input name, `name[bit]` for a bit past 0
    hhds::Occurrence_pin pin;  // the clock input pin itself
    int bit = 0;               // which bit of `pin` is the clock
  };
  std::map<int, Lane> lanes;
  std::set<int> tied_off;
  std::set<int> sinks;
  bool single = true;
  bool unresolved = false;
  bool comb = false;
};
Memory_clocks memory_clocks(const hhds::Occurrence_node& node);

// Distinct clock INPUT names (flop_clock_input / memory_clocks) over every
// flop and non-combinational memory of `g`'s instance tree, not descending a
// def in `collapse_defs` (a proven box models its own state). The cross-design
// clock-identity check in prove_equal compares these sets: see
// Encoder::set_force_multi_clock.
absl::flat_hash_set<std::string> design_clock_inputs(hhds::Graph* g, const absl::flat_hash_map<std::string, bool>* collapse_defs);

// Extend (sign/zero per v.is_signed) or truncate `v` to exactly `width` bits.
cvc5::Term fit_to(cvc5::TermManager& tm, const Val& v, int width);
cvc5::Term vals_equal(cvc5::TermManager& tm, const Val& a, const Val& b);
Val encode_fold(cvc5::TermManager& tm, Ntype_op op, const std::vector<Val>& operands, int width, bool result_signed, bool unsized);
cvc5::Term encode_comparison(cvc5::TermManager& tm, Ntype_op op, const std::vector<Val>& lhs, const std::vector<Val>& rhs);
cvc5::Term encode_count(cvc5::TermManager& tm, Ntype_op op, const std::vector<Val>& inputs, int count, int width);
cvc5::Term encode_shift(cvc5::TermManager& tm, const Val& data, const Val& amount, int width, bool left);
struct Div_result {
  cvc5::Term value;
  cvc5::Term by_zero;
};
Div_result encode_div(cvc5::TermManager& tm, const Val& a, const Val& b, int width, bool remainder = false, const cvc5::Term& undefined = {});

class Encoder {
public:
  explicit Encoder(cvc5::TermManager& tm) : tm_(tm) {}

  // Resolution library for Sub (instance) flattening (M5): maps a sub-graph's
  // name-hash Gid to its definition graph. When set, a `Sub` node whose
  // `get_subnode_gid()` resolves to a *combinational* def is flattened inline
  // (the def is encoded with its inputs bound to the instance's input Vals and
  // its outputs wired to the instance's output pins). Unset, or a def that is
  // missing / contains state / nests too deep, keeps the sound `Sub -> fail`.
  // Typically the gensim cell-model library behind an ABC standard-cell netlist.
  void set_sub_lib(const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* lib) { sub_lib_ = lib; }

  // Shared output symbols for BLACKBOX Sub instances (missing/unresolved defs —
  // e.g. the XiangShan SRAM macros `array_*_ext`, or any module read with its
  // children left empty). A blackbox is "collapsed": each of its outputs becomes
  // a fresh symbol SHARED across the two designs (keyed "<defname>#<tag>:<port>"
  // here), and each of its inputs is emitted as a miter comparison output
  // ("\x02bbin:<defname>#<tag>:<port>"). Sound when BOTH designs instantiate the
  // corresponding blackbox — matched by module name + the box correspondence key
  // (name-first instance pairing, occurrence fallback; see set_box_keys) — the
  // surrounding logic must drive identical inputs, and identical inputs yield the
  // identical (shared) outputs. Built once in query.cpp and reused by both encodes.
  void set_shared_bbox(const Io_name_map<Val>* bb) { shared_bbox_ = bb; }

  // Explicit state-correspondence alias (lec.match): maps a CANONICALIZED flop
  // name (canon_flop_name of this design's hier name) to the shared cut key it
  // collapses onto. Applied to both the current-state lookup and the next-state
  // output key, so a flop the user paired with a differently-named flop on the
  // other design shares one symbol. Unset / key-absent ⇒ the canon name is used.
  void set_name_alias(const Io_name_map<std::string>* a) { name_alias_ = a; }

  // Proven-module black-box collapse set (lec.collapse): def-NAMES (case-sensitive)
  // that must be FORCED to the blackbox path even when sub_lib_ has a combinational
  // def that could be flattened inline. A def the driver already proved equivalent
  // becomes a sound UF(inputs) box, so the parent stops re-solving its internals.
  // query.cpp's shared-bbox builder must apply the SAME predicate so the forced
  // box's output symbols are pre-built and shared across the two designs.
  void set_collapse_defs(const Io_name_map<bool>* c) { collapse_defs_ = c; }

  // formal.ignore_memory: memory names (hier or leaf, either side) the user has
  // EXCLUDED from the comparison. An ignored memory is BLACKBOXED — every read
  // dout becomes one SHARED free symbol per (memory, port, cycle) across the two
  // designs and no next-state array is built — so the proof says nothing about
  // what it stores. It is the escape hatch for a memory this encoder refuses to
  // model (today: PER-PORT clock edge polarity), and it is a disclosed
  // ASSUMPTION in exactly the sense formal.lec.trust is for a def.
  void set_ignore_memory(const std::vector<std::string>* names) { ignore_memory_ = names; }
  // Output ports of the encoded top that no instance of it reads in any parent
  // (Lec_options::unobserved_outputs): emitted as one constant on every side, so
  // a miter never compares them.
  void set_unobserved_outputs(const std::vector<std::string>* names) { unobserved_outputs_ = names; }
  // The reference's released port bits are unknown (Lec_options::release_unknown).
  void set_release_unknown(bool on) { release_unknown_ = on; }
  // Valid-qualified outputs of the encoded top (Lec_options::valid_outputs):
  // each (payload, valid) pair emits the payload as `valid != 0 ? payload : 0`,
  // so a miter compares it only where the valid is set.
  void set_valid_outputs(const std::vector<std::pair<std::string, std::string>>* pairs) { valid_outputs_ = pairs; }

  // Shared state-aware boxes for STATEFUL collapsed leaves (keyed by the box
  // correspondence key from set_box_keys). When a collapsed leaf has an entry
  // here, its outputs/next-state are encoded as UF(inputs, state) instead of
  // the stateless shared-symbol box — see State_box. Built once in query.cpp
  // so both designs share the UF symbols.
  void set_state_boxes(const absl::flat_hash_map<std::string, State_box>* s) { state_boxes_ = s; }

  // Pairing-free boxes for STATELESS collapsed leaves, keyed by module DEF
  // name (no instance key needed — see Comb_box). Built once in query.cpp so
  // both designs and all instances share the per-(def,port) UF symbols.
  void set_comb_boxes(const absl::flat_hash_map<std::string, Comb_box>* c) { comb_boxes_ = c; }

  // Box-instance correspondence: box_node_key(node) -> the cross-design
  // correspondence key ("<defname>#<tag>") computed ONCE by query.cpp's
  // builder for THIS design (name-first pairing, occurrence fallback — set
  // separately before encoding each side). Replaces the encoder-local
  // traversal-order occurrence counters, whose order could disagree both with
  // the other design's encode and with query.cpp's own builders (the latter
  // silently degraded a stateful box to a stateless one — a false-PASS
  // hazard). Once this map is set, a box node ABSENT from it is a hard encode
  // error (ok=false -> INCONCLUSIVE), not a degraded key: the builder walks the
  // same hierarchy with the same predicate, so a miss means the two walks
  // drifted apart and any key invented here could alias a different instance.
  // Unset (a bare Encoder user) keeps the legacy per-encode occurrence counter.
  void set_box_keys(const Io_name_map<std::string>* k) { box_keys_ = k; }

  // Box inputs owed NO `bbin:` obligation, as "<defkey>:<port>" (defkey = the
  // correspondence key's def part, before '#'): an input port of a proven
  // (collapsed, untrusted) child that the child's body never lets reach an
  // output, on either design. query.cpp builds it once from both designs'
  // bodies, so both encodes drop the same points. Only the default
  // shared-symbol box honours it (a UF box consumes its inputs).
  void set_box_dead_inputs(const absl::flat_hash_set<std::string>* d) { box_dead_inputs_ = d; }

  // Memory correspondence: box_node_key(memory node) -> its cross-design key
  // (mem_state_key), built ONCE by query.cpp over both designs (name-first,
  // occurrence fallback) and set separately before encoding each side. Once
  // set, a Memory absent from it is a hard encode error (walk drift), exactly
  // like set_box_keys. Unset keeps the legacy per-encode occurrence counter.
  void set_mem_keys(const Io_name_map<std::string>* k) { mem_keys_ = k; }

  // Encode the combinational logic of `g`.
  //
  // `shared_inputs` (optional): a map from input-port name to an already-built
  // bit-vector term. Inputs whose name is present reuse that term (this is how
  // a miter across two designs shares one symbol per primary input); inputs not
  // present get a fresh `mkConst` named "<prefix><name>".
  //
  // On any unsupported op or sequential element (Flop/Memory/Sub), the returned
  // Encoded has ok=false and a populated `error` (the encoder never silently
  // produces a wrong term).
  // `shared_mems` (optional): a map from mem_state_key to an already-built SMT
  // array term for the memory's CURRENT contents. Memories whose key is present
  // reuse that array (this is how corresponding memories collapse across two
  // designs); memories not present get a fresh array `mkConst`.
  // `shared_reads` (optional): a map from "<mem_state_key>:rd<N>" to an already-
  // built Val for a type==1 (sync) read port's CURRENT registered dout — its
  // value AND its X bit-plane. Read ports whose key is present reuse both (the
  // sync-read latency-1 state cut, threaded across cycles like shared_mems);
  // absent keys get a fresh symbol and no plane.
  Encoded encode(hhds::Graph* g, const Io_name_map<Val>* shared_inputs = nullptr, std::string_view prefix = "",
                 const Io_name_map<cvc5::Term>* shared_mems = nullptr, const Io_name_map<Val>* shared_reads = nullptr);

  // lec.gold_x=ignore: while true, constants with unknown ('?') bits source an
  // undef bit-plane on every Val (see Val::undef) instead of being silently
  // masked to 0. Toggled ON only while encoding the REFERENCE design.
  void set_x_dontcare(bool on) { x_dontcare_ = on; }

  // BMC power-on policy for a threaded synchronous-read output that has not
  // read yet. Keep induction's arbitrary current-state cuts symbolic. A value
  // already carried in shared_reads always wins over this initial policy.
  enum class Initial_read { symbolic, unknown, zero };
  void set_initial_read(Initial_read policy) { initial_read_ = policy; }
  void set_memory_x_state(const Io_name_map<Mem_x_state>* state) { memory_x_state_ = state; }
  // LEC IMPLEMENTATION side: a read the memory leaves undefined (an
  // ordering="none" collision with a write) returns an UNCONSTRAINED value --
  // a fresh symbol per encode, so per cycle -- in the colliding bits instead
  // of the stored word. The reference side marks the same bits don't-care
  // (x_dontcare); the implementation's own X must not be resolved to the
  // "old" value it happens to hold, or ordering="none" would refine "old".
  // Such a read is not exported as a mergeable read port (Encoded::mem_rd):
  // its value is not a function of the array and the address.
  void set_undef_read_free(bool on) { undef_read_free_ = on; }
  // formal.lec.impl_x=free: wherever set_undef_read_free holds, every use of a
  // constant '?' bit (an undriven net and an open input are such constants, and
  // so is a flop's reset value) and every division by zero reads a fresh value
  // of its own too, listed in Encoded::free_undef. Two uses of one '?' are two
  // values, as in Verilog, where `n ^ n` is X for an undriven `n`.
  void set_undef_const_free(bool on) { undef_const_free_ = on; }

  // While true, each `fproperty` Sub (a user assert/assume/
  // assert_always materialized by tolg — see graph_util::fproperty_module_name)
  // emits its resolved cond as a synthetic output keyed
  //   "\x04prop:<occ>\x1f<kind>\x1f<loc>\x1f<msg>"
  // (occ = deterministic walk-order counter, so the SAME property carries the
  // SAME key on every per-cycle encode of one design). Default OFF: the
  // equivalence miters never see property outputs (an fproperty has no data
  // output, and a one-sided \x04 output would gate lec to Unknown).
  void set_emit_props(bool on) { emit_props_ = on; }

  // CLOCK IDENTITY ACROSS THE MITER (suggestions6 1.1). The encoder decides
  // "multi-clock" (each flop commits on a detected edge of its own clock input)
  // from THIS design's flops alone, so two single-clock designs whose flops sit
  // on DIFFERENT clock inputs both encoded "one step = one commit" and a flop
  // moved from `dst_clk` to `src_clk` was PROVEN. prove_equal sets this when the
  // union of both sides' clock inputs -- restricted to names that are inputs on
  // BOTH designs, so a renamed single clock (`clk` vs Pyrope's minted `clock`)
  // stays one clock -- holds two or more names.
  void set_force_multi_clock(bool on) { force_multi_clock_ = on; }

  // The 4-microstep FORMAL PHASE SCHEDULE. `plan` is
  // read-only metadata built once per design by plan_phases(); `microstep`
  // selects which batch COMMITS in this encode (0 close_low, 1 rise,
  // 2 close_high, 3 fall). Every other state endpoint HOLDS, so one source
  // period is four encodes and a later batch observes what an earlier one
  // committed.
  //
  // nullptr (the default) keeps the legacy one-step-is-one-period encoding
  // byte-for-byte, including its detected-edge multi-clock branch and its
  // refusal of Latch cells. That is the blast-radius argument: a plain posedge
  // single-clock design never enters this path.
  // `microstep < 0` means the schedule is used WITHOUT sub-period resolution:
  // one encode step is one source period, every endpoint commits, and a clock
  // guard folds combinationally (M9's P=1 semantics -- "en is sampled at the
  // reference active edge, and one step IS that edge"). That mode exists so a
  // plain posedge design with a GATE CHAIN still benefits from the schedule's
  // canonicalization (`gate(gate(clk,en0),en1)` -> `en0 & en1`) without paying
  // four encodes per period for a sub-period distinction it does not have.
  void set_phase_plan(const Phase_plan* plan, int microstep) {
    phase_plan_ = plan;
    microstep_ = microstep;
  }

  // Submodule port taps: for every Sub instance whose HIER name is in
  // `insts`, emit each resolvable input/output port value as a synthetic output
  //   "\x05tap:<inst_hier>.<port>"
  // so a formal-block monitor can bind a SUBMODULE port exactly like a top-level
  // output (Monitor::Bind::Src::output with the tap key). Values are fitted to
  // the port DECLARATION's width (the same width the CLI types the monitor input
  // with). Default nullptr: no taps, zero cost. The set must outlive the encoder.
  void set_port_taps(const absl::flat_hash_set<std::string>* insts) { port_taps_ = insts; }

  // Count encoder work separately from the solver. A deep hierarchy can
  // spend its allowance flattening the design before the first solver call.
  // Recursive Sub-flatten re-entry inherits the parent deadline. An overrun
  // reports budget_exhausted to the caller and cannot yield a proof.
  // Work allowance of one top-level encode() in work units (livehd::work_clock
  // seconds); 0 = none. The node walk charges kEncodeUnitsPerNode per node.
  void set_encode_budget(int work_units) {
    budget_work_ = work_units;
    deadline_ = {};
  }
  // An absolute allowance shared across frames and both sides of a miter.
  void set_encode_deadline(livehd::work_clock::time_point deadline) {
    budget_work_ = 0;
    deadline_ = deadline;
  }

private:
  // Forward occurrence order of `g` under an opaque scope, cached for this
  // Encoder's lifetime (see encode()). A deque: references to its entries stay
  // valid as views are added, and none is ever erased.
  struct Fwd_view {
    hhds::Graph* g = nullptr;
    std::unique_ptr<ankerl::unordered_dense::set<hhds::Gid>> opaque;
    hhds::OccurrenceNodeRange range;
  };
  const hhds::OccurrenceNodeRange& forward_nodes(hhds::Graph* g, const ankerl::unordered_dense::set<hhds::Gid>& opaque);
  std::deque<Fwd_view> fwd_cache_;
  // Cone digest per (graph, property occ): the same in every cycle's encode.
  absl::flat_hash_map<std::string, std::string> digest_memo_;
  // Encoded::box_context per graph: the same in every cycle's encode.
  absl::flat_hash_map<std::string, absl::flat_hash_map<std::string, std::string>> box_context_memo_;
  // Encoded::prop_footprint per (graph, property occ), like digest_memo_.
  absl::flat_hash_map<std::string, Encoded::Footprint> footprint_memo_;
  // Same key: a property's cone stats and reached inputs (the cone is per graph, not per cycle).
  absl::flat_hash_map<std::string, std::pair<Encoded::Cone_stats, std::vector<std::string>>> cone_memo_;

  // Fit `v` to exactly `width` bits: sign/zero-extend (per v.is_signed) when
  // widening, low-bit Extract when narrowing.
  cvc5::Term fit(const Val& v, int width);

  // Bit-vector sort of `width` bits (clamped to >= 1).
  cvc5::Sort bv(int width);

  // canon_flop_name(hier) then the lec.match alias collapse: the shared cut key
  // for a flop. Used for both its current-state lookup and its next-state output.
  std::string flop_key(std::string_view hier) const;

  // Clock-edge state. A commit CLASS that is NOT "the one clock,
  // every step" carries a 1-bit previous-level element so its commit can be a
  // real EDGE. It is an artifact of the ENCODING, not a design register, so it
  // must be IDENTICAL on both sides of the miter: seeded per side, the solver
  // starts ref at 1 and impl at 0, sees a rise on one side only, and REFUTES
  // two equivalent designs (measured — that was the first of three root causes).
  //
  // Keyed by FRAME + class: the caller's prefix is "r<cyc>_" / "i<cyc>_" for the
  // two sides of a per-cycle miter and "" for the single-shot inductive one, so
  // dropping a leading 'r'/'i' yields a tag shared between SIDES but distinct
  // across CYCLES — exactly the sharing this needs.
  mutable absl::flat_hash_map<std::string, Val> clk_prev_;
  [[nodiscard]] static std::string frame_tag(std::string_view prefix);

  cvc5::TermManager& tm_;
  const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib_ = nullptr;
  const Io_name_map<Val>* shared_bbox_ = nullptr;
  const Io_name_map<std::string>* name_alias_ = nullptr;
  const Io_name_map<bool>* collapse_defs_ = nullptr;
  const std::vector<std::string>* ignore_memory_ = nullptr;
  const std::vector<std::string>* unobserved_outputs_ = nullptr;
  const std::vector<std::pair<std::string, std::string>>* valid_outputs_ = nullptr;
  const absl::flat_hash_map<std::string, State_box>* state_boxes_ = nullptr;
  const absl::flat_hash_map<std::string, Comb_box>* comb_boxes_ = nullptr;
  const Io_name_map<std::string>* box_keys_ = nullptr;
  const absl::flat_hash_set<std::string>* box_dead_inputs_ = nullptr;
  const Io_name_map<std::string>* mem_keys_ = nullptr;
  int sub_depth_ = 0;  // Sub flattening recursion guard
  const Io_name_map<Mem_x_state>* memory_x_state_ = nullptr;
  bool x_dontcare_ = false;        // ref-side X = don't-care (lec.gold_x=ignore)
  bool release_unknown_ = false;   // ... and so are its released port bits
  bool undef_read_free_ = false;   // impl-side undefined read = free value
  bool undef_const_free_ = false;  // ... and so are its '?' bits and divisions by zero
  int undef_free_count_ = 0;       // names Encoded::free_undef
  Initial_read initial_read_ = Initial_read::symbolic;
  bool emit_props_ = false;                                      // emit fproperty conds as \x04prop: outputs
  bool force_multi_clock_ = false;                               // see set_force_multi_clock
  const absl::flat_hash_set<std::string>* port_taps_ = nullptr;  // sub instances whose ports get \x05tap: outputs
  const Phase_plan* phase_plan_ = nullptr;                       // 4-microstep schedule (M10); null = legacy
  int microstep_ = -1;                                           // which batch commits; <0 = single-step (see set_phase_plan)
  [[nodiscard]] bool single_step() const { return microstep_ < 0; }
  int budget_work_ = 0;                        // per-encode work allowance in work units; 0 = none
  livehd::work_clock::time_point deadline_{};  // zero is unlimited
};

// Fit an undef bit-plane to `width` alongside its value: NULL stays NULL;
// narrowing extracts; widening follows the VALUE's extension rule — a
// sign-extension duplicates the (possibly unknown) top bit, a zero-extension
// appends known-0 bits.
cvc5::Term fit_x_mask_to(cvc5::TermManager& tm, const Val& v, int width);
// `v` with its unknown bits (0 in the term, 1 in the plane) taken from `fresh`.
cvc5::Term free_x_bits(cvc5::TermManager& tm, const Val& v, const cvc5::Term& fresh);

}  // namespace livehd::lec
