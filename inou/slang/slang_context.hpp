// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Direct SystemVerilog -> LNAST lowering context.
// One Slang_context per slang Compilation; the per-concern
// visitor code lives in:
//   slang_structure.cpp - modules, ports, processes, instances, generate
//   slang_stmt.cpp      - statements (if/case/loops/blocks)
//   slang_expr.cpp      - rvalue expressions
//   slang_lvalue.cpp    - assignment targets
//   slang_types.cpp     - type mapping + the one materialize-conversion seam
// modeled on CIRCT's ImportVerilog Context split. Every module becomes its
// own Lnast in the extracted unit form (top -> [io, stmts], lambda_kind
// stamped) that upass/func_extract produces for a pyrope lambda, so SSA
// harvests io_meta from it and tolg lowers it with the exact Verilog name.

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/hash/hash.h"
#include "slang_location.hpp"
#include "slang_release.hpp"
#include "synth_policy.hpp"

// clang-format off
#include "slang/ast/Compilation.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/expressions/SelectExpressions.h"
#include "slang/ast/statements/ConditionalStatements.h"
#include "slang/ast/statements/LoopStatements.h"
#include "slang/ast/TimingControl.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/numeric/SVInt.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"

#include "lnast_builder.hpp"
// clang-format on

// A modport signal is a directional view of the interface's original net,
// not independent storage. Use one identity for reads, writes and dependencies.
inline const slang::ast::ValueSymbol& interface_signal(const slang::ast::ValueSymbol& sym) {
  if (const auto* port = sym.as_if<slang::ast::ModportPortSymbol>(); port && port->internalSymbol) {
    if (const auto* value = port->internalSymbol->as_if<slang::ast::ValueSymbol>()) {
      return *value;
    }
  }
  return sym;
}

// Walk an assignment-target spine (`.field` / `[idx]` / `[hi:lo]` / bitcast)
// down to the base symbol it selects part of. Returns nullptr for a
// concatenation (the caller iterates its operands itself) and for any other
// shape. Pointer walk only: nothing is evaluated, declared, or emitted, so it
// is also the cheap pre-test before a full `resolve_packed_lvalue`.
inline const slang::ast::ValueSymbol* lhs_base_symbol(const slang::ast::Expression& lhs) {
  const auto* e = &lhs;
  while (true) {
    switch (e->kind) {
      case slang::ast::ExpressionKind::NamedValue       :
      case slang::ast::ExpressionKind::HierarchicalValue: return &interface_signal(e->as<slang::ast::ValueExpressionBase>().symbol);
      case slang::ast::ExpressionKind::ElementSelect    : e = &e->as<slang::ast::ElementSelectExpression>().value(); break;
      case slang::ast::ExpressionKind::RangeSelect      : e = &e->as<slang::ast::RangeSelectExpression>().value(); break;
      case slang::ast::ExpressionKind::MemberAccess     : e = &e->as<slang::ast::MemberAccessExpression>().value(); break;
      case slang::ast::ExpressionKind::Conversion       : e = &e->as<slang::ast::ConversionExpression>().operand(); break;
      case slang::ast::ExpressionKind::Concatenation    : return nullptr;  // caller iterates operands itself
      default                                           : return nullptr;
    }
  }
}

// POS/NEG edge triggers in an `always` / `always_ff` event control; 0 for any
// other procedural kind and for a block with no `@(...)` at all. `> 0` is
// exactly "edge-sensitive"; the async-reset rung peel needs the count itself,
// one if/else rung per trigger beyond the clock.
inline int edge_trigger_count(const slang::ast::ProceduralBlockSymbol& pbs) {
  if (pbs.procedureKind != slang::ast::ProceduralBlockKind::Always && pbs.procedureKind != slang::ast::ProceduralBlockKind::AlwaysFF) {
    return 0;
  }
  const auto& stmt = pbs.getBody();
  if (stmt.kind != slang::ast::StatementKind::Timed) {
    return 0;
  }
  int n = 0;
  auto scan = [&n](const slang::ast::TimingControl& tc) {
    if (tc.kind == slang::ast::TimingControlKind::SignalEvent) {
      const auto edge = tc.as<slang::ast::SignalEventControl>().edge;
      if (edge == slang::ast::EdgeKind::PosEdge || edge == slang::ast::EdgeKind::NegEdge) {
        ++n;
      }
    }
  };
  const auto& timing = stmt.as<slang::ast::TimedStatement>().timing;
  if (timing.kind == slang::ast::TimingControlKind::EventList) {
    for (const auto* ev : timing.as<slang::ast::EventListControl>().events) {
      scan(*ev);
    }
  } else {
    scan(timing);
  }
  return n;
}

// A static `const` VARIABLE declared in a package, a compilation unit or a
// module body (`const T K = 2'b10;`). It is never written after its
// initializer, so when that initializer folds (Slang_context::const_variable_value)
// every read is that value. slang does not treat it as an elaboration
// constant (tier-1 eval of a read fails), so the reader binds it itself.
inline bool is_scope_const_variable(const slang::ast::Symbol& sym) {
  if (sym.kind != slang::ast::SymbolKind::Variable
      || !sym.as<slang::ast::VariableSymbol>().flags.has(slang::ast::VariableFlags::Const)) {
    return false;
  }
  const auto* scope = sym.getParentScope();
  if (scope == nullptr) {
    return false;
  }
  const auto k = scope->asSymbol().kind;
  return k == slang::ast::SymbolKind::Package || k == slang::ast::SymbolKind::CompilationUnit
         || k == slang::ast::SymbolKind::InstanceBody;
}
// A package / compilation-unit `const` variable: no module drives it, so a
// read the reader cannot fold has no other lowering (it would read as `?`).
inline bool is_package_const_variable(const slang::ast::Symbol& sym) {
  return is_scope_const_variable(sym) && sym.getParentScope()->asSymbol().kind != slang::ast::SymbolKind::InstanceBody;
}

// ── per-module lowering state ─────────────────────────────────────────────
// Everything that describes ONE module body while it lowers: the Lnast under
// construction, its symbol tables, and the role/shape classification of its
// variables. lower_module starts every module from a default-constructed copy
// and, because a submodule definition lowers RECURSIVELY from its first
// instantiation site, swaps the enclosing module's copy out and back in around
// the child (Slang_context::Module_state_scope). A per-module table declared
// anywhere else silently survives that swap -- the bug that once flipped
// is_scalar_struct_var between a var's store and its later reads (Alu_3's
// `io_in` stored flat, then read through never-written leaves).
//
// Slang_context derives from it privately so the visitor code keeps naming the
// members directly.
struct Slang_module_state {
  Lnast_builder                                                       builder_;
  absl::flat_hash_set<const slang::ast::ValueSymbol*>                 interface_signals_;
  std::vector<std::pair<const slang::ast::ValueSymbol*, std::string>> interface_outputs_;
  // Hierarchical read into a child (`c.q`): (child instance, path below it) ->
  // the wire bound from that child's export port (see scan_hier_refs).
  struct Xmr_net {
    std::string name;
    int         bits      = 0;
    bool        is_signed = false;
  };
  absl::flat_hash_map<std::pair<const slang::ast::InstanceSymbol*, std::string>, Xmr_net> xmr_nets_;

  const slang::ast::InstanceBodySymbol*                       body_ = nullptr;
  std::optional<slang::ast::EvalContext>                      eval_ctx_;
  absl::flat_hash_map<const slang::ast::SubroutineSymbol*, bool> initializer_functions_;
  absl::flat_hash_map<const slang::ast::Symbol*, std::string> sym_lname_;
  absl::flat_hash_set<std::string>                            used_names_;
  absl::flat_hash_map<std::string, int> next_suffix_;  // where unique_suffixed goes on
  absl::flat_hash_set<const slang::ast::Symbol*>              input_syms_;
  // Inputs that could be the implicit clock (a 1-bit `clk`/`clock`); more than
  // one makes it ambiguous (user ruling 2026-09-27 (10)).
  int                                                         clock_candidate_inputs_ = 0;
  absl::flat_hash_set<const slang::ast::Symbol*>              output_syms_;
  // Non-bundle OUTPUT ports: the ones the body-top X-default poison-init loop
  // covers (a bundle output gets per-FIELD poison instead). The poison store is
  // the destination-typed `0b?` fill, so no width/signedness is kept here.
  absl::flat_hash_set<const slang::ast::Symbol*>              output_info_;
  absl::flat_hash_set<const slang::ast::Symbol*>              reg_syms_;  // clocked state vars
  // for-header counters with no observable use outside their owning loops.
  absl::flat_hash_set<const slang::ast::Symbol*>              elaboration_counters_;
  absl::flat_hash_map<const slang::ast::Symbol*, std::string> blocking_values_;
  // Latches whose process needs what it wrote so far, for a read or to write a
  // part of it: that is the variable in blocking_values_, and each statement
  // that writes it stores it in the latch too (which decides when the latch is
  // open). Those still to store:
  absl::flat_hash_set<const slang::ast::Symbol*> read_back_latches_;
  absl::flat_hash_set<const slang::ast::Symbol*> latches_due_;
  absl::flat_hash_set<const slang::ast::Symbol*> unread_latches_;       // see drop_unread_latches
  absl::flat_hash_set<const slang::ast::Symbol*> blocking_state_syms_;  // clocked with `=`
  // Bulk commit of a blocking array snapshot requires a single writer process.
  absl::flat_hash_map<const slang::ast::Symbol*, unsigned>    array_writer_count_;
  // The COMBINATIONAL drivers of each variable: continuous assigns, instance and
  // gate outputs, and processes that hold nothing. A clocked variable that is
  // also here is only PARTLY register: see split_state_.
  absl::flat_hash_map<const slang::ast::Symbol*, std::vector<const slang::ast::Symbol*>> comb_writers_;
  absl::flat_hash_set<const slang::ast::Symbol*> constant_entries_;  // those like `assign s[0] = '0;`, see split_mixed_state
  // net_driver_census memo: per parent scope, every net's continuous-assign
  // driver census from ONE scan of that scope (and its instantiated generate
  // scopes). The per-net rescan was O(nets x assigns) -- 36% of the XiangShan
  // Rob front end. Value: {whole-net assign drivers, partially written}.
  absl::flat_hash_map<const slang::ast::Scope*, absl::flat_hash_map<const slang::ast::Symbol*, std::pair<int, bool>>>
      net_census_cache_;
  absl::flat_hash_set<const slang::ast::Symbol*>
      wire_syms_;  // comb-cycle nets: declared `wire` so reads are position-independent
  // A `wire` net that is MULTIPLY written (a case/priority-if or bit-slice
  // pattern) cannot be a single-driver wire directly. It is SPLIT: the writes
  // go to a `mut <name>` accumulator (program-order last-wins), reads through
  // the `wire` see the resolved value, and one bridge `wire = mut` is the wire's
  // sole driver. Maps the net symbol → its mut-accumulator lname. During pass-4
  // emission, a driver that WRITES the net has sym_lname_ swapped to the tmp (so
  // its writes AND its own RMW reads hit the mut); other drivers read the wire.
  absl::flat_hash_map<const slang::ast::Symbol*, std::string>              wire_split_tmp_;
  // While a driver that writes split wires is being emitted: (net, resolved-wire lname) for each net whose
  // sym_lname_ is redirected to its accumulator. lower_instance reads its input connections through the resolved
  // names, because the instance runs only after its inputs are read (see there).
  const std::vector<std::pair<const slang::ast::Symbol*, std::string>>*    split_redirects_ = nullptr;
  // Concurrent packed drivers: one single-assignment wire per physical bit.
  absl::flat_hash_map<const slang::ast::Symbol*, std::vector<std::string>> packed_wire_bits_;
  // Subset of wire_split_tmp_ keys that are FLATTENED-AGGREGATE splits: a
  // wire-classified local whose representation is a single flattened MUT bus
  // (a comb struct/const-indexed array packed by declare_unpacked's flatten
  // branch, pre-declared BEFORE the wire classification runs). The EXISTING
  // mut is the accumulator; readers see a fresh `<name>__wnet` wire bridged
  // once at the end (the inverse naming of the scalar split — the mut cannot
  // be re-declared). Without this, a merge/mux driver sorted before the
  // writers reads the bus's INITIAL value instead of the resolved net
  // (minion_dcache_miss_handler_unit's `writeback_req_o |= mh_wb_req[i]`
  // read mh_wb_req before the child instances wrote it — LEC-refuted).
  absl::flat_hash_set<const slang::ast::Symbol*>                           wire_split_flat_;
  absl::flat_hash_set<const slang::ast::Symbol*>                           edge_control_syms_;
  absl::flat_hash_map<const slang::ast::Symbol*, unsigned>                 latch_writer_count_;
  absl::flat_hash_set<const slang::ast::Symbol*> latch_syms_;  // level-sensitive latch state vars (subset of reg_syms_)
  absl::flat_hash_set<const slang::ast::Symbol*> latch_procs_;  // the processes that write them
  // The unpacked arrays in split_state_. A memory has no combinational entry,
  // so such an array (any number of dimensions, any element with a bit layout)
  // is one flat value in Verilog order, accessed like an unpacked struct.
  // So is a combinational array that a driver reads before another one has
  // written it, where it does not become a flat bus anyway (keeps_array_form).
  static constexpr int64_t kMaxFlatBusBits = 65536;
  static constexpr int64_t kMaxFlatArrayBits = int64_t{1} << 20;
  absl::flat_hash_set<const slang::ast::Symbol*> flat_array_syms_;
  std::vector<const slang::ast::ValueSymbol*> undecided_arrays_;          // still to declare, in one form or the other
  absl::flat_hash_set<const slang::ast::Symbol*>              mem_syms_;  // unpacked arrays lowered as memories
  // Memories on the chunked write-enable model -> their ONE chunk width (the
  // wensize attr is emitted with the first chunked write).
  absl::flat_hash_map<const slang::ast::Symbol*, int64_t>     mem_chunk_bits_;
  absl::flat_hash_set<const slang::ast::Symbol*>              declared_;  // declare stmt already emitted
  absl::flat_hash_map<const slang::ast::Symbol*, Lnast_nid> local_scopes_;  // the stmts that hold the declare of a process local
  std::string                                                 genblk_prefix_;
  bool                                                        module_failed_ = false;

  // ── per-process state ──────────────────────────────────────────────────────
  enum class Proc_kind : uint8_t { none, comb, seq };
  Proc_kind                                            proc_kind_ = Proc_kind::none;
  // Immediate assertions in the current edge-triggered block accumulate
  // failures here, under their original procedural guards.
  absl::flat_hash_map<const slang::ast::ImmediateAssertionStatement*, std::string> edge_assert_fail_;
  // First assignment style seen for a var in the CURRENT process (true =
  // nonblocking). The mixing diagnostic points at the OFFENDING write's own
  // location, so the first write's location is not kept.
  absl::flat_hash_map<const slang::ast::Symbol*, bool> proc_assign_style_;
  absl::flat_hash_set<const slang::ast::Symbol*>       proc_blocking_written_;
  // loop-unroll budget shared across the nested loops of one process/ctx
  int                                                  unroll_budget_ = 0;

  // Vectors touched by bit-selected edge processes need independent scalar
  // state: clock/reset attributes belong to each bit, never the packed view.
  absl::flat_hash_map<const slang::ast::Symbol*, std::vector<std::string>>       bit_regs_;
  absl::flat_hash_map<const slang::ast::Symbol*, std::map<int64_t, std::string>> clock_bits_;
  absl::flat_hash_set<std::string>                                               proc_bit_reg_writes_;
  // Registers of the current process whose reset arm became attributes, and is that reset synchronous? Such an arm
  // can hold the only write of a register, which has the clock of the process all the same.
  absl::flat_hash_map<const slang::ast::ValueSymbol*, bool> proc_reset_regs_;
  absl::flat_hash_map<std::string, std::pair<std::string, bool>>                 bit_reg_clocks_;

  // One constant reset value assembled from DISJOINT slices of one register.
  // The slices stay SVInt rather than folding into a uint64 accumulator:
  // `SVInt::as<uint64_t>()` returns nullopt both for an x/z-bearing constant
  // and for anything wider than 64 bits, so a `value_or(0)` fold silently
  // reset those bits to ZERO (`if (rst) {a[3:0], b} <= 8'bxxxx_0011;` reset
  // `a` to 0 instead of x), and the >63-bit guard the accumulator needed
  // demoted wide registers to a synchronous reset.
  struct Reset_slices {
    struct Slice {
      int64_t      lo;
      int64_t      width;
      slang::SVInt value;
    };
    std::vector<Slice> slices;
    uint64_t bits = 0;     // the register's declared width
    bool in_loop = false;  // some slice is written by a `for` loop of the reset arm

    // Processes have no mutual priority. Only writes within one arm are ordered.
    bool         add(int64_t lo, int64_t width, const slang::SVInt& value);
    bool         write(int64_t lo, slang::SVInt value);
    // The slices cover [0, bits) exactly once.
    bool         complete() const;
    // The folded whole-register value, `bits` wide and unsigned. Only valid
    // once complete().
    slang::SVInt assemble() const;
  };
  // An elaborated generate commonly spells one packed register as several
  // always_ff processes, each asynchronously resetting a disjoint constant
  // slice. LGraph has one Flop for the flattened packed value, so collect those
  // slices across processes and attach one whole-register reset after every
  // process has lowered. Incomplete/overlapping/mixed-control collections are
  // rejected rather than silently demoted to synchronous data-path muxes.
  struct Pending_async_reset {
    Reset_slices          parts;
    std::string           reset_ref;
    bool                  edge_pos = true;
    bool                  invalid  = false;
    slang::SourceLocation loc;
  };
  // Generated sibling processes can bind disjoint slices to the same selected reset.
  using Reset_selection = std::tuple<const slang::ast::ValueSymbol*, std::vector<const slang::ast::Symbol*>, std::optional<int64_t>>;
  absl::flat_hash_map<Reset_selection, std::string> selected_reset_wires_;
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Pending_async_reset> pending_async_resets_;

  // Bits [lo, hi) of a variable, as disjoint ranges.
  struct Bit_ranges {
    std::map<int64_t, int64_t> at;  // lo -> hi

    bool empty() const { return at.empty(); }
    int64_t count() const;  // how many bits
    void add(int64_t lo, int64_t hi);
    void add(const Bit_ranges& other);
    void remove(const Bit_ranges& other);
    void keep(const Bit_ranges& other);  // only what `other` has too
    bool covers(int64_t lo, int64_t hi) const;
    bool covers(const Bit_ranges& other) const;
    bool overlaps(int64_t lo, int64_t hi) const;
    bool overlaps(const Bit_ranges& other) const;
  };
  // What one driver does to the bits of one variable, found from the source (slang_drive_bits.cpp). Loops with constant
  // bounds count iteration by iteration and arms that never run do not count.
  struct Drive_bits {
    Bit_ranges always;        // written on every path
    Bit_ranges fixed;         // written on some path, at a constant position
    Bit_ranges moving;        // what a write at a runtime position can reach
    Bit_ranges reads;         // read before the driver itself has written them, at a constant position
    Bit_ranges scans;         // what such a read at a runtime position can reach
    bool vague = false;       // written in a statement whose paths are not known, such as a `while` loop
    bool adrift = false;      // written at a runtime position that is not known to be one of `edges`
    bool delayed = false;     // written with `<=`
    bool looks_back = false;  // read where the driver may have written it before, with `=`
    std::set<int64_t> edges;  // where the writes can start and end
    int64_t least = 0;        // the fewest bits that some arm (or the whole driver) is sure to write, of those that write any

    Bit_ranges written() const;
    // Is it known where every write can be, and on which paths? The bits between two edges go together.
    bool placed() const;
    // Do some paths write other bits than others?
    bool uneven() const;
    static constexpr size_t kMaxEdges = 8192;
  };
  using Drive_map = absl::flat_hash_map<const slang::ast::ValueSymbol*, Drive_bits>;
  std::unordered_map<const slang::ast::Symbol*, Drive_map> drive_maps_;  // of each driver (and subroutine) asked about

  // Variables with SEVERAL KINDS OF DRIVER: some bits combinational and the
  // rest clocked, or bits on different clocks. Verilog allows that as long as
  // no bit has two drivers, and it is how bedrock's br_delay and cvfpu's
  // pipelines spell a delay line whose stage 0 IS the input:
  // `assign stages[0] = in;` + `always_ff stages[i] <= stages[i-1];`.
  //
  // One register cannot hold such a variable: it would register the
  // combinational bits (one extra cycle of delay on every one of them,
  // LEC-REFUTED on br_delay) and give every bit one clock. So it is split:
  //   <name>       a COMBINATIONAL composite -- what every READ resolves to,
  //                made of the registers' q and overwritten by the
  //                combinational drivers;
  //   <name>___q   a register -- what a clocked process WRITES. One per event
  //                list (clock and asynchronous resets), and one per latch
  //                process; it has the bits its processes write and no others.
  // Nothing here checks that a combinational and a clocked driver are disjoint
  // (slang does it only in its driver analysis, which this reader does not
  // run): where they are not, the combinational driver wins.
  struct State_part {
    std::string net;
    std::vector<const slang::ast::ProceduralBlockSymbol*> procs;
    int64_t lo = 0;  // the register is the bits [lo, lo + bits) of the variable
    int64_t bits = 0;
    Bit_ranges owned;           // those of them that its processes write
    Pending_async_reset reset;  // slices of the asynchronous reset value, if any
    bool has_reset = false;
    bool latch = false;
  };
  absl::flat_hash_map<const slang::ast::Symbol*, std::vector<State_part>> split_state_;
  // The clocked and latch processes that write each variable.
  absl::flat_hash_map<const slang::ast::Symbol*, std::vector<const slang::ast::ProceduralBlockSymbol*>> state_writers_;
  // Where each name of the module is used: the processes, and null for anything else. Made when first needed.
  std::optional<absl::flat_hash_map<const slang::ast::Symbol*, absl::flat_hash_set<const slang::ast::Symbol*>>> references_;
  // The part of a split variable that each of them writes; -1 when its only writes are in arms that never run.
  absl::flat_hash_map<std::pair<const slang::ast::Symbol*, const slang::ast::ProceduralBlockSymbol*>, int> state_part_of_;
  // A latch process whose paths write different bits of a variable (`if (en) r = d; else r.valid = 0;`): one latch would
  // have to hold some of its bits while it is open. So the bits that are written together have a latch of their own, and
  // these are its parts, after the one in state_part_of_.
  absl::flat_hash_map<std::pair<const slang::ast::Symbol*, const slang::ast::ProceduralBlockSymbol*>, std::vector<int>> latch_lanes_;
  // While such a process is lowered: the values that take every write to the variable next to the one that its reads
  // see. `load` starts from nothing, and `open` has the bits written so far. What `<=` writes no read sees.
  struct Latch_writes {
    std::string load;
    std::string open;
  };
  absl::flat_hash_map<const slang::ast::Symbol*, Latch_writes> latch_writes_;
  // Is `sym` split, and is the process being lowered one of its clocked or latch writers?
  bool writes_state(const slang::ast::Symbol& sym) const { return state_part_of_.contains({&sym, cur_proc_}); }
  State_part* state_part(const slang::ast::Symbol& sym);  // the part it writes, if any
  // What shared_bits() found, for a variable and the first of the processes.
  std::unordered_map<std::pair<const slang::ast::Symbol*, const slang::ast::Symbol*>, Bit_ranges,
                     absl::Hash<std::pair<const slang::ast::Symbol*, const slang::ast::Symbol*>>>
      shared_bits_;
  // The procedural block being lowered.
  const slang::ast::ProceduralBlockSymbol* cur_proc_ = nullptr;
  // Bits that the driver being lowered reads and a driver emitted after it writes: they come from the settled value of
  // the variable, `net`.
  struct Late_bits {
    Bit_ranges bits;
    Bit_ranges own;  // what the driver writes itself
    std::string net;
    bool leaves = false;  // `net` is a bundle with one leaf per field
  };
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Late_bits> late_bits_;

  absl::flat_hash_set<const slang::ast::Symbol*> reg_declared_;
  // Unpacked-array (memory) info per declared array symbol (2s-D).
  struct Mem_info {
    int64_t lower       = 0;  // declared numeric lower bound (memory index bias)
    int64_t upper       = 0;  // flat-array numeric upper bound
    bool    descending  = true;
    int     elem_bits   = 1;
    bool    elem_signed = false;
    int64_t size        = 0;
    // A memory whose element is a packed STRUCT lowers to a TUPLE-typed memory
    // (`reg mem:[N]T`); upass.detuple splits it into per-field scalar memories
    // (`mem.field:[N]w`). The reader decomposes every element access into
    // per-field tuple ops (4-child field `store`, 2-node `tuple_get` read
    // chains) so detuple — which cannot bridge a packed port value — only ever
    // sees field-level ops. `fields` carries each field's name, packed bit
    // offset (slang FieldSymbol.bitOffset, LEC-critical), width and signedness.
    struct Field {
      std::string name;
      int64_t     off       = 0;
      int         bits      = 1;
      bool        is_signed = false;
    };
    bool               is_tuple = false;
    std::string        type_name;  // emitted typedef name (= comp_type_array element ref)
    std::vector<Field> fields;
    // A MULTI-dimensional unpacked array (`T m [A][B]`) linearizes to a 1-D
    // memory of size A*B (row-major, innermost dim contiguous); `dims` keeps
    // each declared dim's lower bound and width, outermost first, so a full
    // `m[i][j]` selector chain folds to one linear index. The memory declare
    // paths fill it for 1-D arrays too (one entry); a flat-PORT Mem_info leaves
    // it empty (single dim implied — ports don't take the linearized path).
    struct Dim {
      int64_t lower = 0;
      int64_t width = 1;
      bool descending = true;
    };
    std::vector<Dim> dims;
    size_t           rank() const { return dims.empty() ? 1 : dims.size(); }
  };
  absl::flat_hash_map<const slang::ast::Symbol*, Mem_info>                        mem_info_;
  // Per-module stable name for each struct element type (keyed by the canonical
  // type pointer so two memories of the same struct share one typedef) and the
  // set of typedef names already emitted into this module's stmts.
  absl::flat_hash_map<const slang::ast::Type*, std::string>                       tuple_type_names_;
  absl::flat_hash_set<std::string>                                                emitted_tuple_types_;
  // Power-on array contents harvested from declaration initializers
  // (`mem [0:3] = '{1, 2, 3, 4}`) and from `initial begin mem[k]=v; … end`
  // blocks (a pre-pass in lower_module, BEFORE the declares emit). Keyed by the
  // array symbol; the inner map is entry→value, the entry being the 0-based
  // one an access addresses (`index - lower`) and the value an SVInt of the
  // element type. Its x/z bits are the ones the source leaves unspecified, like
  // an absent entry; both are emitted as 0. declare_unpacked emits these on
  // a reg array as `initial=<packed contents>` next to `= nil` (power-on only:
  // a declaration initializer would also be a reset value), and on a
  // combinational array as its initializer (scalar broadcast if uniform, else a
  // tuple literal). settle_packed_array_contents turns the contents of a packed
  // array that is not lowered as a memory into one flat value.
  absl::flat_hash_map<const slang::ast::Symbol*, std::map<int64_t, slang::SVInt>> mem_init_vals_;
  // Arrays whose declaration initializer was kept whole, and packed arrays
  // whose contents became one flat value (reg_init_vals_ or undriven_init_).
  absl::flat_hash_set<const slang::ast::Symbol*> array_decl_inits_;
  absl::flat_hash_set<const slang::ast::Symbol*> flat_array_inits_;
  // Arrays an `initial` statement writes that the reader does not evaluate:
  // their contents stay unknown until a later write gives the whole array.
  absl::flat_hash_set<const slang::ast::Symbol*> array_init_unknown_;
  // Every variable an `initial` block of this module writes. Its declaration
  // initializer is not its value once those blocks run (seed_const_net).
  absl::flat_hash_set<const slang::ast::ValueSymbol*> initial_written_;
  // A jump that ends the harvest of the enclosing `for` loop, or of the whole `initial` block.
  enum class Initial_jump { none, loop, block };
  Initial_jump initial_jump_ = Initial_jump::none;
  // Symbols of the module being lowered that something other than an `initial`
  // block drives (module_writes), and which of their outermost entries.
  struct Entry_writes {
    absl::flat_hash_set<int64_t> entries;  // written at a constant index
    bool every = false;                    // written some other way, so possibly all of them
  };
  std::optional<absl::flat_hash_map<const slang::ast::ValueSymbol*, Entry_writes>> body_drives_;
  // File preload commands retain externally writable state, including read-only RTL memories.
  absl::flat_hash_map<const slang::ast::Symbol*, std::string>                     mem_init_images_;
  // What collect_initial_values could not keep from each `initial` block: the
  // first thing it dropped (`ignored`, empty when it kept every statement) and
  // where, plus the variables whose constant ELEMENT writes it recorded, which
  // only a memory consumes (lower_process checks them once the memory
  // classification is known). The `initial-ignored` warning names a real drop.
  struct Initial_harvest {
    std::string                                 ignored;
    slang::SourceRange                          where;
    std::vector<const slang::ast::ValueSymbol*> element_targets;
  };
  absl::flat_hash_map<const slang::ast::ProceduralBlockSymbol*, Initial_harvest>  initial_harvest_;
  Initial_harvest*                                                                initial_harvest_cur_ = nullptr;
  // Plain variables the `initial` block being walked keeps a value in for its
  // own later statements (`pp = 4*k + 1; mem[k] = pp[5:0];`). The value one has
  // at this point is an eval_ctx_ local, absent while it is not known.
  absl::flat_hash_set<const slang::ast::ValueSymbol*> initial_scratch_;
  // Every variable this module names outside its `initial` blocks.
  std::optional<absl::flat_hash_set<const slang::ast::ValueSymbol*>> body_refs_;
  // Loop iterations left for the block, past the unroll_limit of each loop.
  int64_t initial_loop_budget_ = 0;
  absl::flat_hash_set<const slang::ast::ProceduralBlockSymbol*>                   plusarg_blocks_;
  absl::flat_hash_set<const slang::ast::ValueSymbol*>                             plusarg_vars_;
  absl::flat_hash_set<const slang::ast::Expression*>                              readmem_calls_;

  // Constant scalar register initializers, from either `logic q = CONST` or a
  // simple `initial q = CONST`. A declaration carrying one causes tolg to use
  // the module's implicit reset and this value instead of reset-less X state.
  // Keep the applied/reset sets separate so the warning is emitted only after
  // async-reset attributes have had a chance to override the initializer.
  absl::flat_hash_map<const slang::ast::ValueSymbol*, std::string>         reg_init_vals_;
  // Never-driven variables with a constant declaration initializer, and that
  // constant: the variable's value (lower_members fills it, declare_value_symbol reads it).
  absl::flat_hash_map<const slang::ast::ValueSymbol*, std::string>         undriven_init_;
  absl::flat_hash_set<const slang::ast::ValueSymbol*>                      reg_init_applied_;
  absl::flat_hash_set<const slang::ast::ValueSymbol*>                      reset_attr_syms_;
  // Registers already warned for carrying both a declaration initializer and a reset (reg-init-and-reset).
  absl::flat_hash_set<const slang::ast::ValueSymbol*>                      init_reset_warned_;
  // Unpacked-array PORTS are not memories: an `output T arr[N-1:0]` port lowers
  // to a FLAT packed [N*elem_bits-1:0] IO bus (Verilator/yosys flatten unpacked
  // ports the same way, so LEC lines up), and element access `arr[i]` becomes a
  // bit-slice in declaration order: `(i-lower)*elem_bits` for `[left:right]`
  // descending ranges and `(upper-i)*elem_bits` for ascending ranges. Symbols
  // here carry their range in mem_info_ but route through bit-slice get/set
  // instead of store/tuple_get.
  absl::flat_hash_set<const slang::ast::Symbol*>                           flat_port_syms_;
  // Memo of inout_port_driven: a walk of the port's module body, asked once per port.
  absl::flat_hash_map<const slang::ast::PortSymbol*, bool>                 inout_driven_;
  // PACKED 2-D reg arrays (`reg [N-1:0][W-1:0]`, W>1) that are RUNTIME-indexed
  // somewhere — a firtool-style register file. These memory-ize (one `__memory`
  // node) instead of flattening to a single N*W-bit flop, so they LEC against an
  // equivalent Pyrope memory. Populated by the runtime-index pre-pass; the
  // declare + element read/write consult it to route through the memory path.
  absl::flat_hash_set<const slang::ast::Symbol*>                           packed_mem_regs_;
  absl::flat_hash_set<const slang::ast::Symbol*> port_clock_regs_;       // the ones written on several clocks
  absl::flat_hash_map<const slang::ast::Symbol*, bool> several_clocks_;  // memo of written_on_several_clocks
  // Per-ENTRY async-reset values for a packed 2-D reg whose reset arm loads a
  // pattern rather than one repeated value (`spec_table <= '{33,…,1,0}` — how
  // firtool spells an index-initialized rename/free-list table). The reset
  // otherwise reaches the declare as ONE scalar `initial` attribute, which a
  // memory BROADCASTS to every entry, silently losing the pattern. Filled by
  // the reset-arm pre-pass in lower_members (BEFORE the declares emit, like
  // mem_init_vals_); declare_reg emits them as the array's tuple initializer
  // and the async-reset lowering then skips its scalar `initial` for these.
  absl::flat_hash_map<const slang::ast::Symbol*, std::vector<std::string>> array_reset_lanes_;
  // The `nil` initializer leaf of each REGISTER memory declare_unpacked emits
  // as a native Memory with no file preload. An asynchronous reset rung found
  // later, while the process lowers, rewrites this leaf into the memory's
  // reset contents (a scalar or a tuple literal: the declaration initializer
  // IS a register array's reset value). Only memories listed here can take an
  // asynchronous reset from the reader.
  absl::flat_hash_map<const slang::ast::Symbol*, Lnast_nid>                mem_decl_init_;

  // ── scalar packed-struct vars as per-field BUNDLES ─────────────────────────
  // A scalar (non-array, non-reg, non-port) packed-struct variable lowers to one
  // independent LEAF net per field (`io.operation`, `io.inputx`, …) instead of a
  // single flat packed bus + bit-slices. Field reads/writes become plain scalar
  // reads/writes of the dotted leaf — so a struct that mixes input-fed fields and
  // computed fields no longer collapses into ONE LGraph node whose driver reads
  // itself (the false combinational self-loop that made `io.operation[4]` a
  // bit-slice of a self-referential `io` bus and broke LEC encoding). The dotted
  // leaf survives to cgen as the escaped id `\io.operation`. Mirrors the
  // post-SSA tuple-PORT flatten shape (plain scalar stores to dotted leaves).
  struct Struct_info {
    struct Field {
      std::string name;
      int64_t     off       = 0;  // packed bit offset (for whole-struct reconstruct)
      int         bits      = 1;
      bool        is_signed = false;
    };
    std::vector<Field> fields;
    bool               is_wire  = false;  // declared `wire` (position-independent leaf reads)
    // Emitted as a REAL tuple (`wire io:(...)`, field reads/writes via
    // tuple_get/field-store, upass.detuple splits it). Only a cyclic (wire) struct
    // whose fields are ALL scalar — detuple cannot split a NESTED struct field, and
    // a non-cyclic struct keeps its flat-leaf form. Otherwise the per-field flat
    // leaf nets are used (still a bundle in the LGraph, just not a tuple in LNAST).
    bool               is_tuple = false;
  };
  absl::flat_hash_map<const slang::ast::Symbol*, Struct_info> struct_var_info_;
  // How each packed-struct VARIABLE is used across the module body, from the
  // one pre-scan in lower_module (Struct_use_collector + collect_struct_pattern_assigns).
  // is_scalar_struct_var turns these into the bundle-vs-flat-bus decision.
  struct Struct_use {
    // Assigned a whole `'{...}` pattern somewhere (i.e. driven per-field, like
    // the ALU `io`). Only such a struct is emitted as a real tuple — one whose
    // drivers are NOT per-field (an instance-output net, a whole expression
    // copy) cannot be detuple-split, so it keeps the flat-leaf form.
    bool pattern_assigned = false;
    // Read via member-access (`x.field`). A net-initializer struct
    // (`wire struct{...} x = '{...}`) is split into per-field leaves only when x
    // is field-read (else the whole-net assign is kept — splitting a
    // whole-read-only nested struct breaks its reassembly).
    bool field_read       = false;
    // Accessed BELOW top level (`c0.field[i]`, `c0.field.sub`) or WHOLE-COPIED
    // (`a = b` as bare names): a nested/array-field struct in either case is
    // mis-lowered by the per-field bundle path, so it must stay a flat bus.
    // Scoped to those vars (not every nested/array struct) to keep struct-heavy
    // designs fast.
    bool deep_accessed    = false;
    bool whole_copied     = false;
    // Deep-WRITTEN (`io.sub.x = v`): a read-modify-write on a nested field roots
    // at the whole-struct net (resolve_packed_lvalue), which a per-field bundle
    // lacks, so a deep-written struct with a nested field stays a flat bus. Deep
    // READS of a nested-struct field route through the leaf and are safe to
    // bundle (small_todo_working.md Type B).
    bool deep_written     = false;
  };
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Struct_use>   struct_use_;
  // Memo of is_scalar_struct_var, the one per-symbol struct predicate with more
  // than one call site. It is answered from the pre-scan record above plus the
  // port/reg sets, all of which are final before the first body expression
  // lowers. (whole_copied_selfref_pattern needs no memo of its own: its only
  // caller is classify_scalar_struct_var, which this memo already runs at most
  // once per symbol.)
  mutable absl::flat_hash_map<const slang::ast::ValueSymbol*, bool> scalar_struct_var_cache_;

  // ── packed-struct PORTS as tuple bundles (M7) ─────────────────────────────
  // A qualifying packed-struct port is emitted as a TUPLE-typed io entry
  // (store(port, nil, tuple_add(per-field store)) — the exact prp2lnast
  // tuple-port shape upass.ssa flattens into dotted leaf ports). Body accesses
  // use the "hand-flattened twin" LEAF form (2-child store/read + set_mask on
  // the dotted leaf `port.field` — what SSA's port flatten rewrites tuple ops
  // INTO), so they ride the normal scalar SSA: the tuple-op route versions
  // top-level field stores but leaves if-arm stores on the base name and
  // binds reads to the FIRST version, which breaks the always_comb idiom
  // (poison + default + conditional overrides + field RMW). A whole-port read
  // reassembles (shift/or of the leaves in packed order), a whole-port write
  // splits per field. Keyed by the port's internalSymbol; fields in SV
  // declaration order (first-declared = MSB — the LEC leaf↔flat-bus
  // correspondence). A REG-driven bundle output port is re-routed at
  // declare_reg time to a flat shadow reg bridged per-field onto the tuple
  // leaves (the entry is erased here so body accesses go flat).
  absl::flat_hash_map<const slang::ast::Symbol*, Struct_info> bundle_port_info_;
  // COMB bundle OUTPUT ports drive a local per-field SHADOW accumulator
  // (`<port>__bpo.<field>` mut leaves, poison-initialized) and the port leaf
  // gets exactly ONE top-level store — the end-of-module bridge
  // `port.field = <shadow>.field`. Rationale: upass.ssa's port-tuple flatten
  // (on the RECOMPILE of the emitted Pyrope) SSA-versions top-level stores to
  // an output tuple leaf but leaves if-arm stores on the base name; with >=2
  // top-level stores (poison + the SV `'0` default) the final version commit
  // clobbers every arm write (minion_dcache_writeback_unit's l2_req_data_o
  // refuted as constant 0). A local shadow rides the normal, proven scalar
  // SSA; the single-store bridge is safe in both directions. Keyed by the
  // port's internalSymbol; body reads AND writes of the port redirect here.
  absl::flat_hash_map<const slang::ast::Symbol*, std::string> bundle_out_shadow_;

  // Resolved reader-side leaves of bundle outputs. A writing procedure uses
  // its accumulator for blocking read-after-write; other drivers use wires.
  absl::flat_hash_map<const slang::ast::Symbol*, std::string> bundle_out_resolved_;
  absl::flat_hash_set<const slang::ast::Symbol*>              bundle_proc_writes_;

  // Cyclic local structs use the same split as scalar nets, per field.
  absl::flat_hash_map<const slang::ast::Symbol*, std::string> struct_split_tmp_;

  // Provenance: MODULE-LOCAL params (`localparam CNT_MAX = …` at module-body
  // scope) become body-level `comptime const` declarations, and their refs stay
  // symbolic (package_symbol_ref consults this map). Per-module state.
  absl::flat_hash_map<const slang::ast::Symbol*, std::string> local_param_lname_;
  // LiveHD's typechecker kinds comparison/logical results as bool with no
  // implicit bool<->int interop; Verilog comparison results are 1-bit ints.
  // Expression temps may stay bool (if-conds, &&/||) but anything reaching an
  // integer context (stores, arithmetic, concat, ports) materializes to 0/1.
  absl::flat_hash_set<std::string>                            bool_values_;
  int                                                         local_cnt_ = 0;

  // ── high impedance and shared nets (slang_release.hpp) ────────────────────
  const slang_release::Info* rel_ = nullptr;
  // Symbol that can hold a released bit -> its companion, the drive of every bit.
  absl::flat_hash_map<const slang::ast::ValueSymbol*, const slang::ast::VariableSymbol*> drive_sym_;
  // Companion of a combinational module-level symbol -> the accumulator its writers update.
  absl::flat_hash_map<const slang::ast::ValueSymbol*, std::string> drive_acc_;
  // Latch arrays: a memory stores a released bit as unknown and has no companion.
  slang_release::Symbol_set memories_;
  // Shared nets and companions: wires that declare_release_nets declares and resolve_release_nets defines.
  absl::flat_hash_set<const slang::ast::Symbol*> release_wires_;
  // Shared net -> its writers so far.
  absl::flat_hash_map<const slang::ast::ValueSymbol*, std::vector<slang_release::Piece>> net_pieces_;
  absl::flat_hash_map<const slang::ast::ValueSymbol*, std::vector<slang_release::Others>> net_others_;
  // The net behind an inout -> the names of its four ports, as LNAST refs.
  struct Pair_refs {
    std::string out;
    slang_release::Pair_port rest;
  };
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Pair_refs> pair_ports_;
  int pair_owner_ = 0;  // of the pieces being written
  int pair_count_ = 0;
  // Call of a user function -> the drive of the value its last inlining returned.
  absl::flat_hash_map<const slang::ast::Expression*, slang_release::Drive> call_drives_;
  // The value and the drive of an expression are lowered one after the other. What has an effect or is costly in both, the
  // condition of a ?: and a function call, is lowered once while an Eval_once lives.
  struct Eval_memo {
    absl::flat_hash_map<const slang::ast::Expression*, std::string> conditions;
    absl::flat_hash_map<const slang::ast::Expression*, std::string> calls;
  };
  Eval_memo* memo_ = nullptr;
  class Eval_once {
  public:
    explicit Eval_once(Slang_module_state& c) : ctx(c), owner(c.memo_ == nullptr && c.rel_ != nullptr && c.rel_->any_z) {
      if (owner) {
        ctx.memo_ = &memo;
      }
    }
    ~Eval_once() {
      if (owner) {
        ctx.memo_ = nullptr;
      }
    }
    Eval_once(const Eval_once&) = delete;
    Eval_once& operator=(const Eval_once&) = delete;

  private:
    Slang_module_state& ctx;
    bool owner;
    Eval_memo memo;
  };
};

// Stable cross-file ordering for sym_emit_less (slang_structure.cpp).
void set_emit_source_manager(const slang::SourceManager* sm);
bool sym_emit_less(const slang::ast::Symbol* a, const slang::ast::Symbol* b);

// The body that defines what an instance lowers to (slang_structure.cpp).
const slang::ast::InstanceBodySymbol* lowering_body(const slang::ast::InstanceSymbol& symbol);
bool is_liberty_interface_definition(const slang::SourceManager* sm, const slang::ast::DefinitionSymbol& def);
const slang::ast::Expression* unknown_conn_expr(const slang::ast::AssertionExpr* conn);

class Slang_context : private Slang_module_state {
public:
  struct Options {
    // Typed opaque RAM interfaces from the selected Liberty. Their bodies
    // and collision semantics are deliberately not synthesized or invented.
    absl::flat_hash_set<std::string> liberty_memories;
    std::string                      liberty_declarations;
    // compile.slang.liberty_macro_precedence (default true): a synth.liberty RAM macro
    // WINS over a same-named module in the design sources, as in the Yosys/ORFS
    // flow where `read_liberty -overwrite` replaces the Verilog definition with
    // the macro blackbox; a `liberty-macro-shadows-module` note names each shadowed
    // module. false refuses such a collision (`liberty-memory-name-collision`).
    bool                             liberty_macro_precedence  = true;
    // Opt-in (compile.slang.liberty_allow_truncation): connecting a wider actual
    // to a narrower synth.liberty RAM input keeps the low bits, as Verilog and
    // Yosys do, with a `liberty-memory-port-truncation` WARNING instead of the
    // default error (which refuses to discard address/data bits).
    bool                             liberty_allow_truncation  = false;
    // compile.slang.liberty_cells (default true): a module instantiated by name that no source defines but the selected
    // Liberty does is bound as a typed, opaque cell with the pins and directions the Liberty states, exactly like a RAM
    // macro. `liberty_files` is the selected library list.
    bool                             liberty_cells = true;
    std::string                      liberty_files;
    // Opt-in (compile.slang.blackbox_attribute): a module carrying the Yosys attribute `(* blackbox *)` is
    // an interface only (a hard-macro or vendor-primitive stub whose body is the LEF/Liberty macro).
    // Its ports are declared, no body is built and every instance stays an opaque Sub. Without it the
    // module lowers as written: an empty body whose outputs read as unknown.
    bool                             blackbox_attribute = false;
    // Opt-in (compile.slang.flatten_state_arrays): a one-dimensional unpacked state array without power-on
    // contents is one packed register vector (constant selectors are element offsets, a runtime selector a
    // shift/mask), not a Memory with one port per access site. The default keeps the aggregate identity
    // (read_all/update, Pyrope state correspondence); a design that touches an array through hundreds of
    // constant-index sites (NyuziProcessor's pending_stores: 375 read and 360 write ports) otherwise spends
    // hours bit-blasting that Memory.
    bool                             flatten_state_arrays = false;
    // Opt-in (compile.slang.unconnected_input = zero|one): an input port left unconnected
    // on an instance reads that constant instead of the default unknown 'x. Verilog leaves
    // such a port floating (z, read as x); a synthesis tool is free to pick any value, and
    // Yosys picks whichever simplifies the logic. A vendor primitive stub whose control
    // inputs are left open (BUFG_GT's CE/CLR) keeps its whole enable cone as logic on a
    // clock net when the value stays unknown; a constant folds it away. 'x stays the default.
    char                             unconnected_input = 'x';  // 'x', '0' or '1'
    int                              unroll_limit              = 4000;  // slang-side loop unroll cap (yosys-slang default)
    // Emit a canonical procedural `for` as an LNAST/Pyrope LOOP instead of
    // unrolling it here. LNAST already owns loops with `break`/`continue`
    // (uPass lowers func_break/func_continue to loop_exec/loop_next_active, the
    // semantics the slang-side `broken`-flag unroll can only approximate), and
    // Pyrope forbids shadowing — which is fine, because lname_of already
    // uniquifies per SYMBOL (`c`, `c_s1`, …), so an inner declaration that
    // shadows an outer one comes out under its own name.
    //
    // OFF by default: the rolled body keeps the index as a RUNTIME ref instead
    // of const-folding it, so uPass (not slang) decides the final shape. A loop
    // whose shape is not canonical still unrolls here.
    bool roll_loops                = false;
    bool keep_timecheck            = false;
    // The USER passed --ignore-unknown-modules (inou_slang always injects it
    // at the slang level so the reader owns the policy): lower unknown-module
    // instances as blackbox sub-instances instead of a clean error.
    bool blackbox_unknown          = false;
    // The USER passed --ignore-assertions: assertions are neither lowered nor
    // refused (synthesis only).
    bool ignore_assertions         = false;
    // Keep a package parameter reference as a symbolic `pkg.PARAM` (emitting a
    // `pub comptime const` package unit) instead of folding it to its literal —
    // for readable, provenance-preserving Pyrope emission. OFF by default: it
    // requires the constprop preserve-mode + prp_writer package-import synthesis
    // (WIP), so a normal compile keeps folding as before.
    bool preserve_param_provenance = false;
    // Emit a qualifying packed-struct PORT (struct_port_bundle_ok) as a Pyrope
    // tuple/bundle port — a tuple-typed io entry plus tuple_get/field-store
    // body accesses — instead of one flat bus. Defaulted ON by the CLI exactly
    // when preserve_param_provenance defaults ON (pyrope-emitting, no-graphs
    // compile); a graphs flow keeps flat ports (that flat lgraph is the LEC
    // reference).
    bool struct_port_bundles       = false;
    // Pack the TOP module's IO into flat buses even while every internal
    // module keeps bundles. Verilog-vs-Verilog equivalence (lgcheck/yosys
    // `miter`) needs the emitted TOP interface to match the source module's
    // port list, and only the top's: submodule interfaces are internal to each
    // netlist. Off by default — LiveHD's own representation is the bundle.
    bool flat_top_io               = false;
    // Opt-in `inout` lowering (compile.slang.inout_as_driven). LiveHD has no
    // tri-state cell, so an `inout` port is lowered as the direction its module
    // actually uses: OUTPUT when the module (or a child instance wired to the
    // port) drives it, INPUT otherwise. A `1'bz` drive is a don't-care, so the
    // driven value wins, and reads of the port see that driven value: the
    // external value of a genuinely bidirectional pad is NOT modeled, which is
    // what ASIC synthesis flows do to a pad cell. Off by default: the reader
    // refuses `inout` with `unsupported-inout-port`.
    bool inout_as_driven           = false;
    // Opt-in (compile.slang.inout_pair): an inout becomes an output with its drive mask and an input with its own, and
    // every module sees what the other writers of the net do. Wins over inout_as_driven.
    bool inout_pair = false;
  };

  Slang_context() = default;

  void           set_source_manager(const slang::SourceManager* sm) {
    sm_ = sm;
    set_emit_source_manager(sm);  // sym_emit_less orders symbols by file, not by load-order buffer id
  }
  void           set_options(const Options& o) { options_ = o; }
  const Options& get_options() const { return options_; }

  void process_root(const slang::ast::RootSymbol& root);

  std::vector<std::shared_ptr<Lnast>> pick_lnast();

private:
  // ── shared state ───────────────────────────────────────────────────────────
  const slang::SourceManager* sm_ = nullptr;
  Options                     options_;

  // module-definition body -> finished Lnast (nullptr while in flight).
  absl::flat_hash_map<const slang::ast::InstanceBodySymbol*, std::shared_ptr<Lnast>> lowered_;
  // Signals a parent reads through a hierarchical reference, per child body:
  // each becomes an extra output port, keyed by its path below the body.
  absl::flat_hash_map<const slang::ast::InstanceBodySymbol*, std::vector<std::string>> xmr_exports_;
  absl::flat_hash_map<const slang::ast::InstanceBodySymbol*, absl::flat_hash_map<std::string, const slang::ast::ValueSymbol*>>
      xmr_index_;
  absl::flat_hash_map<const slang::ast::InstanceBodySymbol*, std::string>            module_names_;
  absl::flat_hash_set<std::string>                                                   module_names_used_;
  std::vector<std::shared_ptr<Lnast>>                                                ordered_lnasts_;
  absl::flat_hash_set<const slang::ast::ValueSymbol*>                                simulation_only_vars_;

  // --ignore-unknown-modules: ONE typed, body-less stub per missing module.
  // The interface is the UNION over every instance of its connected ports
  // (an unconnected `.p()` in one instance is not a different module) at the
  // widest connected width; only a port inferred both input and output is a
  // conflict. pick_lnast writes the merged ports into each stub's io.
  struct Unknown_port {
    bool is_out    = false;
    int  bits      = 0;
    bool is_signed = false;
  };
  struct Unknown_interface {
    std::shared_ptr<Lnast>                         stub;
    std::vector<std::string>                       order;  // first-seen port order
    absl::flat_hash_map<std::string, Unknown_port> ports;
    bool                                           single_out_bound = false;  // some call bound its lone output directly
  };
  absl::flat_hash_map<std::string, Unknown_interface> unknown_interfaces_;
  void                                                fill_unknown_stubs();

  // ── per-module state ───────────────────────────────────────────────────────
  // Lives in Slang_module_state (the private base) so lower_module can swap it
  // as ONE unit around a recursive submodule lowering.
  Slang_module_state& module_state() { return *this; }
  class Module_state_scope {
  public:
    explicit Module_state_scope(Slang_context* self)
        : self_(self), saved_(std::exchange(self->module_state(), Slang_module_state{})) {}
    Module_state_scope(const Module_state_scope&)            = delete;
    Module_state_scope& operator=(const Module_state_scope&) = delete;
    ~Module_state_scope() { self_->module_state() = std::move(saved_); }

  private:
    Slang_context*     self_;
    Slang_module_state saved_;
  };
  // Stack of `broken` flag lnames, innermost unrolled loop last. A loop whose
  // body contains a `break` guards each iteration on its flag and the break
  // raises it. A loop that owns no flag pushes the EMPTY SENTINEL rather than
  // nothing: a `break` inside it must NOT reach into an outer loop's flag and
  // terminate the wrong loop, so the sentinel makes own_brk_flag() answer "no
  // flag of mine" and the break is refused instead.
  std::vector<std::string>         break_flags_;
  // The counters of the loops being unrolled. A body can change the one of its loop, but only for certain: it has a
  // compile-time value.
  struct Loop_counter {
    const slang::ast::ValueSymbol* sym;
    const slang::ast::Expression* kept;  // the variable that takes its value too, when it outlives the loop
    size_t depth;                        // of the scope of the iteration
  };
  std::vector<Loop_counter> loop_counters_;
  // One entry per enclosing loop currently being lowered: true when that loop
  // became an LNAST `for` (rolled), false when it is being unrolled here. Only
  // the NEAREST enclosing loop matters — a `break` binds to it — so this must be
  // pushed by every loop lowering, not only the ones that own a break flag.
  std::vector<bool>                loop_rolled_;
  // Does the text being lowered run more than once? Then a later statement of it can have written before an earlier one.
  [[nodiscard]] bool in_rolled_loop() const { return std::find(loop_rolled_.begin(), loop_rolled_.end(), true) != loop_rolled_.end(); }
  // The `broken` flag of the NEAREST enclosing loop, or nullptr when that loop
  // has none of its own (a rolled LNAST `for`, whose break is a marker uPass
  // lowers, or a while/repeat/foreach that pushed the sentinel).
  [[nodiscard]] const std::string* own_brk_flag() const {
    if (!loop_rolled_.empty() && loop_rolled_.back()) {
      return nullptr;  // rolled: func_break owns the semantics
    }
    if (break_flags_.empty() || break_flags_.back().empty()) {
      return nullptr;
    }
    return &break_flags_.back();
  }
  // RAII push/pop for a loop lowering that owns NO break flag (while, do-while,
  // repeat, foreach). Both stacks must be balanced on every exit path, and
  // those loops have many.
  class Unflagged_loop_scope {
  public:
    explicit Unflagged_loop_scope(Slang_context* self) : self_(self) {
      self_->loop_rolled_.push_back(false);
      self_->break_flags_.emplace_back();  // sentinel: this loop owns no flag
    }
    Unflagged_loop_scope(const Unflagged_loop_scope&)            = delete;
    Unflagged_loop_scope& operator=(const Unflagged_loop_scope&) = delete;
    ~Unflagged_loop_scope() {
      self_->break_flags_.pop_back();
      self_->loop_rolled_.pop_back();
    }

  private:
    Slang_context* self_;
  };

  // ── structure (slang_structure.cpp) ───────────────────────────────────────
  void                       prepare_plusargs(const slang::ast::InstanceBodySymbol& body);
  void                       hoist_plusargs(const slang::ast::RootSymbol& root);
  bool                       lower_module(const slang::ast::InstanceSymbol& symbol);
  std::string                module_name_of(const slang::ast::InstanceSymbol& symbol);
  livehd::synth_attr::Policy synth_attributes(std::span<const slang::ast::AttributeSymbol* const> attrs, int rank);
  void                       emit_synth_marker(const livehd::synth_attr::Policy& policy, std::string_view target = "");
  void emit_module_io(const slang::ast::InstanceSymbol& symbol, const Lnast_nid& in_tup, const Lnast_nid& out_tup);
  void collect_state_vars(const slang::ast::Scope& body);
  void note_latch_writer(const slang::ast::ValueSymbol& sym, const slang::ast::ProceduralBlockSymbol& pbs, bool is_new);
  std::vector<std::pair<const slang::ast::ValueSymbol*, const slang::ast::ProceduralBlockSymbol*>> roaming_writers_;
  void settle_roaming_writers();
  std::string start_own_writes(const slang::ast::ValueSymbol& sym);
  void drop_unread_latches();
  // Module bodies emit DRIVERS (continuous assigns, processes, instances) in
  // dataflow dependency order, not source order: LNAST/tolg resolve reads
  // sequentially, while verilog wires are order-free nets. Combinational
  // cycles fall back to source order + settled reads (LNAST-tier only).
  void lower_members(const slang::ast::Scope& scope);
  void lower_process(const slang::ast::ProceduralBlockSymbol& pbs);
  bool lower_latch_process(const slang::ast::Statement& body);
  void store_latch(const slang::ast::Symbol& sym);
  void store_due_latches();
  // One statement: at its end, the latches that it wrote are stored.
  struct Latch_stores {
    Slang_context& ctx;
    absl::flat_hash_set<const slang::ast::Symbol*> before;
    explicit Latch_stores(Slang_context& c) : ctx(c), before(std::exchange(c.latches_due_, {})) {}
    ~Latch_stores() {
      ctx.store_due_latches();
      ctx.latches_due_ = std::move(before);
    }
    Latch_stores(const Latch_stores&) = delete;
    Latch_stores& operator=(const Latch_stores&) = delete;
  };
  void lower_latch_data(const slang::ast::Statement& body);
  const slang::ast::Statement& open_statement(const slang::ast::Statement& body);
  const slang::ast::ConditionalStatement* latch_gate(const slang::ast::Statement& stmt);
  void lower_comb_process(const slang::ast::Statement& body);
  void lower_ff_process(const slang::ast::SignalEventControl& clock, const slang::ast::Statement& body,
                        std::vector<const slang::ast::Statement*>& prologue, const std::vector<std::string>& inactive_async_guards);
  // Constant register values collected from one reset arm. `stores` are
  // whole-register writes, `partials` accumulate constant SLICES of one
  // register, and `loads` are runtime values an ASYNC arm may drive.
  // `mems` holds constant ENTRY writes to a register memory (mem_decl_init_),
  // entry index -> unsigned element value; only an asynchronous rung collects
  // them (`allow_mems`).
  struct Reset_arm {
    struct Bit_store {
      const slang::ast::ValueSymbol* sym;
      int64_t                        bit;
      std::string                    value;
    };

    std::vector<std::pair<const slang::ast::ValueSymbol*, std::string>>                     stores;
    std::vector<std::pair<const slang::ast::ValueSymbol*, const slang::ast::Expression*>>   loads;
    std::vector<std::pair<const slang::ast::ValueSymbol*, Reset_slices>>                    partials;
    std::vector<Bit_store>                                                                  bit_stores;
    std::vector<std::pair<const slang::ast::ValueSymbol*, std::map<int64_t, slang::SVInt>>> mems;
  };
  // `allow_mems` (the asynchronous rung only) also accepts constant writes to
  // register-memory entries, spelled directly or through constant-bounded
  // `for` loops whose counters nothing else observes.
  bool harvest_reset_arm(const slang::ast::Statement& arm, Reset_arm& out, bool allow_loads, bool allow_mems = false);
  // The asynchronous reset of a register memory whose rung reset every entry
  // to a constant: its declaration initializer becomes the reset contents and
  // it takes the rung's reset_pin, polarity and async flavour.
  void emit_mem_async_reset(const slang::ast::ValueSymbol& sym, const std::map<int64_t, slang::SVInt>& entries,
                            std::string_view reset_ref, bool edge_pos);
  // `async` picks the reset FLAVOUR: an edge-triggered rung (the default) emits
  // `sync=false`, a recognized synchronous `if (rst)` guard emits `sync=true`.
  void emit_reg_reset_attrs(const slang::ast::ValueSymbol& sym, std::string_view initial, std::string_view reset_ref, bool edge_pos,
                            bool initial_is_ref = false, bool async = true, int64_t bit = -1);
  void finalize_pending_async_resets();
  void clock_unwritten_bits();
  void emit_reg_clock(const std::string& name, const std::string& clock, bool negedge);
  struct Interface_leaf {
    const slang::ast::ValueSymbol* signal;
    std::string                    field;
    bool                           output;
  };
  std::vector<Interface_leaf> interface_port_leaves(const slang::ast::InterfacePortSymbol&     port,
                                                    slang::ast::InterfacePortSymbol::IfaceConn connection);
  bool                        check_passive_interface(const slang::ast::InstanceSymbol& instance);
  void                        prepare_interfaces(const slang::ast::Scope& scope);
  void emit_interface_io(const slang::ast::InterfacePortSymbol& port, const Lnast_nid& inputs, const Lnast_nid& outputs);
  void bind_interface_outputs();
  // Hierarchical references into child instances (slang_structure.cpp).
  void scan_hier_refs(const slang::ast::RootSymbol& root);
  std::optional<std::vector<const slang::ast::InstanceSymbol*>> xmr_hops(const slang::ast::ValueSymbol&        sym,
                                                                         const slang::ast::InstanceBodySymbol& from) const;
  const slang::ast::ValueSymbol* xmr_resolve(const slang::ast::InstanceBodySymbol& body, const std::string& rel);
  void                           declare_xmr_nets(const slang::ast::InstanceBodySymbol& body);
  void                           bind_xmr_exports(const slang::ast::InstanceBodySymbol& body);
  std::optional<std::string>     read_xmr(const slang::ast::ValueSymbol& sym, slang::SourceRange range);
  struct Xmr_element {
    const slang::ast::ValueSymbol* sym = nullptr;
    std::vector<int64_t> idx;
    const slang::ast::Type* type = nullptr;
    std::string suffix() const;
  };
  static std::optional<Xmr_element> xmr_element_of(const slang::ast::Expression& expr, const slang::ast::Symbol& scope);
  std::optional<Xmr_element> xmr_resolve_leaf(const slang::ast::InstanceBodySymbol& body, const std::string& rel);
  std::optional<std::string> read_xmr_element(const slang::ast::Expression& expr);
  std::string read_xmr_element(const Xmr_element& el, slang::SourceRange range);
  std::string read_own_element(const Xmr_element& el, slang::SourceRange range);
  void lower_instance(const slang::ast::InstanceSymbol& inst);
  // Blackbox instance (slang UninstantiatedDef, i.e. --ignore-unknown-modules):
  // no definition, so port directions come from the collect-pass inference
  // (`conn_is_out`, aligned with getPortConnections()). Lowered as a func_call
  // to the definition name; the callee is recorded as an external module on
  // the unit's Lnast so the pyrope emission writes its `import` + call.
  void lower_unknown_instance(const slang::ast::UninstantiatedDefSymbol& inst, const std::vector<bool>& conn_is_out);
  // Unknown-module definition names already diagnosed (one warning per name,
  // not per instance — XS-scale designs instantiate one SRAM macro x100s).
  absl::flat_hash_set<std::string> unknown_warned_;
  void        lower_continuous_assign(const slang::ast::ContinuousAssignSymbol& ca, const std::string* precomputed_rhs = nullptr);
  // Bit `bit` (0 = LSB) of a clock BUS expression, resolved at compile time to the
  // clock it picks; "" when the bus is not a plain concat/replication/AND shape.
  std::string lower_clock_bus_lane(const slang::ast::Expression& expr, int64_t bit, int depth);
  void        declare_value_symbol(const slang::ast::ValueSymbol& sym, bool force_reg);
  void        declare_reg(const slang::ast::ValueSymbol& sym);

  std::string tuple_type_name(const slang::ast::Type& elem);
  // Emit a `type T=(...)` region (once per type per module) in the no-default
  // form upass.detuple resolves: declare(T,prim_type_none,'type') + per-field
  // type_spec + tuple_add(Ttemp, field…) + store(T,Ttemp).
  void        emit_tuple_typedef(const Mem_info& mi);
  // Per-field tuple-memory primitives (PRE-detuple shapes).
  void emit_field_store(const std::string& mem_name, const std::string& idx, const std::string& field_name, const std::string& val);
  std::string            emit_field_read_chain(const std::string& mem_name, const std::string& idx, const std::string& field_name);
  const Mem_info::Field* find_tuple_field(const Mem_info& mi, std::string_view name) const;
  void set_reg_init(const slang::ast::ValueSymbol& sym, std::string value);
  void set_entry_init(const slang::ast::ValueSymbol& sym, int64_t entry, const slang::SVInt& value);
  void forget_inits(const absl::flat_hash_set<const slang::ast::ValueSymbol*>& syms);
  static bool is_entry_array(const slang::ast::Type& type);
  bool keeps_power_on_contents(const slang::ast::ValueSymbol& sym);
  const Entry_writes* module_writes(const slang::ast::ValueSymbol& sym);
  bool is_initial_scratch(const slang::ast::ValueSymbol& sym);
  // What a constant gave an array: nothing at all when it has another shape,
  // and otherwise whether some and whether all of its bits are known.
  struct Harvested {
    bool shaped = true;
    bool some = false;
    bool all = true;
  };
  void harvest_array_contents(const slang::ast::ValueSymbol& sym, const slang::ast::Type& type, const slang::ConstantValue& cv, int64_t first, Harvested& got);
  static bool carries_contents(const slang::ast::Type& type);
  bool keeps_unknown_bits(const slang::ast::ValueSymbol& sym) const;
  static bool contents_agree(const std::map<int64_t, slang::SVInt>& vals, std::string_view image, int64_t size, int bits, bool reversed = false);
  Harvested harvest_whole_array(const slang::ast::ValueSymbol& sym, const slang::ConstantValue& cv);
  void harvest_initial_store(const slang::ast::Expression& lhs, const std::optional<slang::ConstantValue>& value, slang::SourceRange where);
  void settle_packed_array_contents();
  // Walk an `initial` block body collecting constant register values into
  // reg_init_vals_ and constant array contents into mem_init_vals_.
  // What it drops goes to initial_harvest_cur_ (note_initial_dropped).
  void                   collect_initial_values(const slang::ast::Statement& stmt);
  void                   note_initial_dropped(slang::SourceRange where, std::string what) {
    if (initial_harvest_cur_ != nullptr && initial_harvest_cur_->ignored.empty()) {
      initial_harvest_cur_->ignored = std::move(what);
      initial_harvest_cur_->where   = where;
    }
  }
  // Emit the comp_type_array declare for an unpacked array (reg or mut).
  // Returns false (with a diagnostic) for shapes the reader cannot lower.
  bool                   declare_unpacked(const slang::ast::ValueSymbol& sym, bool is_reg);
  bool keeps_array_form(const slang::ast::ValueSymbol& sym) const;

  // True iff `sym`'s canonical type is a packed 2-D array of an integral element
  // wider than 1 bit (a true `reg [N-1:0][W-1:0]`, W>1 — NOT a 1-D packed vector
  // whose element is a single bit). Fills N (size), W (elem_bits), the element
  // signedness and the outer range lower bound when it returns true.
  static bool is_packed_2d_array(const slang::ast::Type& type, int64_t& size, int& elem_bits, bool& elem_signed, int64_t& lower);
  // Flat bit-slice read/write of an unpacked-array port element (reuses the
  // packed set_mask / shift+mask machinery).
  std::string flat_port_read(const slang::ast::ElementSelectExpression& es, const Mem_info& mi);
  void        flat_port_write(const slang::ast::ElementSelectExpression& es, const Mem_info& mi, const std::string& rhs);

  // ── scalar packed-struct vars as per-field BUNDLES ─────────────────────────
  void       collect_struct_pattern_assigns(const slang::ast::Scope& scope);
  // The pre-scan record of `sym` (all-false for a var no collector touched).
  Struct_use struct_use_of(const slang::ast::ValueSymbol& sym) const {
    auto it = struct_use_.find(&sym);
    return it == struct_use_.end() ? Struct_use{} : it->second;
  }
  // True for a scalar packed-struct VARIABLE we lower per-field (excludes ports,
  // clocked regs, and arrays — those keep their existing lowering). Memoized;
  // classify_scalar_struct_var holds the rule.
  bool is_scalar_struct_var(const slang::ast::ValueSymbol& sym) const;
  bool classify_scalar_struct_var(const slang::ast::ValueSymbol& sym) const;
  // A PLAIN SCALAR NET: a packed integral value with no fields and no
  // representation of its own — not a struct/union (bundle or flat bus), not a
  // memory-ized array (mem_syms_ also holds the memory-ized PACKED 2-D regs,
  // which are integral), not a flattened unpacked-array port. The wire
  // classification, the split-wire device and the lazy-declare hoists all key
  // on exactly this class; site-specific extras (module level, port/reg
  // exclusions, bundle ports) stay at the site.
  bool is_plain_scalar_net(const slang::ast::ValueSymbol& sym) const;
  // Declared directly in the module body, or in an INSTANTIATED generate block
  // under it — i.e. a symbol with a stable module-level driver. A
  // procedural-block-local (or otherwise nested) symbol has none, so the wire
  // classification, the split-wire device and the async-reset source check all
  // refuse it.
  bool is_module_level(const slang::ast::Symbol& sym) const {
    if (const auto* value = sym.as_if<slang::ast::ValueSymbol>(); value && interface_signals_.contains(value)) {
      return true;  // passive interface members have the owning module's lifetime
    }
    const auto* sc = sym.getParentScope();
    return sc != nullptr && (&sc->asSymbol() == body_ || sc->asSymbol().kind == slang::ast::SymbolKind::GenerateBlock);
  }
  // Whole-copied struct whose single whole-net driver is a SELF-REFERENCING
  // '{...}' pattern with one element per top field (CIRCT's `_out_output`
  // idiom): the flat bus would be a false combinational loop, so it stays a
  // bundle (per-field leaves) instead. Pure over the AST; called only from
  // classify_scalar_struct_var, i.e. once per symbol behind that memo.
  bool                      whole_copied_selfref_pattern(const slang::ast::ValueSymbol& sym) const;
  const Struct_info::Field* find_struct_field(const Struct_info& si, std::string_view name) const;
  // Declare the per-field leaf nets (called from declare_value_symbol).
  void                      declare_struct_leaves(const slang::ast::ValueSymbol& sym);
  // Raw (non-splitting) scalar store / read of a dotted leaf net. `create_*_stmts`
  // split a dotted name on '.' into tuple_get/tuple_set ops (the LNAST bundle-path
  // split); these build the store node directly so the dotted name stays ONE flat
  // ref that tolg resolves as a wire net (the same shape the SSA port-flatten and
  // the tuple-memory path emit).
  void                      emit_leaf_store(const std::string& leaf, const std::string& value);
  std::string               read_leaf(const std::string& leaf);
  // Wire-tuple (cyclic) struct field write / read via tuple_get + field-store ops
  // (detuple splits them to leaf nets). A non-cyclic (mut) struct uses the flat
  // emit_leaf_store / read_leaf forms instead.
  void                      emit_struct_field_set(const std::string& base, const std::string& field, const std::string& value);
  std::string               read_struct_field_get(const std::string& base, const std::string& field);
  // `io = '{...}` / `io = other_struct` whole-struct write → one leaf write per
  // field (each leaf gets its OWN driver value, NOT a re-slice of the
  // concatenated whole — that would reintroduce the field↔field self-loop).
  // Returns false for an unhandled RHS shape (caller falls back to the bus path).
  bool                      assign_struct_whole(const slang::ast::ValueSymbol& sym, const slang::ast::Expression& rhs);
  // Same split for an ALREADY-LOWERED whole value (an instance-output binding,
  // a concat part, …): slice `value` onto the leaves. Returns false when `sym`
  // has no leaves (not a bundle var) — caller stores flat.
  bool        assign_struct_whole_value(const slang::ast::ValueSymbol& sym, const std::string& value, slang::SourceLocation loc);
  // Reconstruct the packed value of a whole-struct read from its leaves.
  std::string read_struct_whole(const slang::ast::ValueSymbol& sym);

  // ── packed-struct PORTS as tuple bundles (M7) ─────────────────────────────
  // TYPE-ONLY qualification, shared by the child def and every parent
  // instantiation site (that determinism keeps the two consistent): the
  // canonical port type is a packed STRUCT (not union/enum, not an array of
  // structs), and every field is an integral scalar/packed vector/enum — no
  // struct/union/multi-dim-array-typed fields (those keep today's flat port).
  static bool                            struct_port_bundle_ok(const slang::ast::Type& t);
  // Field list (SV declaration order, first = MSB) of a qualifying struct
  // port type — the shared shape between emit_module_io and lower_instance.
  static std::vector<Struct_info::Field> struct_port_fields(const slang::ast::Type& t);
  // Full qualification of a port at def AND call sites (option + plain name +
  // type rule). Deterministic: consults no body uses.
  bool                             bundle_port_qualifies(const slang::ast::PortSymbol& port, std::string_view owner_def = {}) const;
  // Direction after the opt-in inout lowering: an `inout` port is an output
  // when its own module body drives it (see Options::inout_as_driven), an input
  // otherwise. Def and call sites ask the same question of the same body, so
  // they agree. Without the option it is just `direction == Out`.
  bool                             port_is_output(const slang::ast::PortSymbol& port);
  bool                             inout_port_driven(const slang::ast::PortSymbol& port);
  // True for a direction the reader can lower: in/out, plus inout under the option.
  bool                             port_direction_supported(const slang::ast::PortSymbol& port) const;
  // Definition names of the elaboration roots (slang's root.topInstances).
  // `flat_top_io` packs the IO of exactly these.
  absl::flat_hash_set<std::string> top_defs_;
  // Profitable internal packed-vector ports selected by a per-module prepass.
  // Keys are `<specialized-unit-name>\x1f<port-name>` so definition emission
  // and every instance call make the same decision without expanding top IO.
  absl::flat_hash_set<std::string> vector_bundle_ports_;
  const Struct_info*               bundle_port_of(const slang::ast::Symbol& sym) const;
  // Body-access base name of a bundle port: the shadow for a comb output,
  // the port name itself for inputs (and reg-bridged outputs, which are
  // erased from bundle_port_info_ before any body access).
  std::string                      bundle_port_body_base(const slang::ast::Symbol& sym);
  std::string                      bundle_port_read_base(const slang::ast::Symbol& sym);
  // Whole-port value from per-field tuple_gets (mirror read_struct_whole).
  std::string                      read_bundle_port_whole(const slang::ast::ValueSymbol& sym);
  // Whole-port write: slice an already-lowered flat value onto the fields
  // (mirror assign_struct_whole_value). false when sym is not a bundle port.
  bool assign_bundle_port_whole_value(const slang::ast::ValueSymbol& sym, const std::string& value, slang::SourceLocation loc);

  // ── high impedance and shared nets (slang_release.cpp) ─────────────────────
  struct Release_scan;
  absl::flat_hash_map<const slang::ast::InstanceBodySymbol*, std::unique_ptr<slang_release::Info>> release_infos_;
  absl::flat_hash_map<const slang::ast::InstanceBodySymbol*, std::unique_ptr<slang_release::Through_map>> release_throughs_;
  absl::flat_hash_map<const slang::ast::InstanceBodySymbol*, std::shared_ptr<Release_scan>> release_scans_;
  // Ports whose symbol has a companion or several writers, as `<unit>\x1f<port>`: never a per-field bundle.
  absl::flat_hash_set<std::string> release_flat_ports_;
  std::vector<std::unique_ptr<slang::ast::VariableSymbol>> drive_symbols_;
  std::deque<std::string> drive_names_;
  const slang_release::Info& release_info(const slang::ast::InstanceBodySymbol& body);
  const slang_release::Through_map& release_through(const slang::ast::InstanceBodySymbol& body);
  Release_scan& release_scan(const slang::ast::InstanceBodySymbol& body);
  bool is_tracked(const slang::ast::ValueSymbol& sym) const { return rel_ != nullptr && rel_->tracked.contains(&sym) && !memories_.contains(&sym); }
  bool is_shared_net(const slang::ast::ValueSymbol& sym) const { return rel_ != nullptr && rel_->shared.contains(&sym); }

  // The drive of a value, and what combines it.
  static slang_release::Drive uniform_drive(int bits, std::string cond, const slang::ast::Expression* enable = nullptr, bool active_low = false);
  static slang_release::Drive mask_drive(int bits, std::string mask);
  static slang_release::Drive digit_drive(const slang::SVInt& value);
  static slang::SVInt drive_digits(const slang::SVInt& value);
  std::string drive_bits(const slang_release::Drive& d);  // one bit per value bit, unsigned
  slang_release::Drive drive_and(const slang_release::Drive& a, const slang_release::Drive& b);
  slang_release::Drive drive_or(const slang_release::Drive& a, const slang_release::Drive& b);
  slang_release::Drive drive_not(const slang_release::Drive& d);
  slang_release::Drive drive_slice(const slang_release::Drive& d, int64_t lo, int bits);
  slang_release::Drive drive_concat(const std::vector<slang_release::Drive>& lsb_first);
  slang_release::Drive drive_resize(const slang_release::Drive& d, bool from_signed, int bits);
  static std::string unknown_text(int bits);
  std::string unknown_where_released(const std::string& v, const slang_release::Drive& d);

  // Companions: their declaration follows the symbol they belong to.
  const slang::ast::ValueSymbol& drive_symbol(const slang::ast::ValueSymbol& sym);
  void note_release_ports();
  void emit_drive_port(const slang::ast::PortSymbol& port, const Lnast_nid& tuple, const Lnast_nid& entry, const std::string& var_name);
  void prepare_drive_state();
  void mirror_drive_writes(absl::flat_hash_set<const slang::ast::ValueSymbol*>& syms);
  void declare_local_drive(const slang::ast::ValueSymbol& sym);
  void declare_release_nets(const slang::ast::Scope& scope);
  void flat_net_info(const slang::ast::ValueSymbol& sym);
  void redirect_drive_writes(const absl::flat_hash_set<const slang::ast::ValueSymbol*>& writes,
                             std::vector<std::pair<const slang::ast::Symbol*, std::string>>& restore);

  slang_release::Drive lower_drive(const slang::ast::Expression& e);
  slang_release::Drive selected_drive(const slang::ast::Expression& e);
  void lower_released(const slang::ast::Expression& e, std::string& v, slang_release::Drive& d);

  bool is_release_target(const slang::ast::Expression& lhs) const;
  void store_drive(const slang::ast::Expression& lhs, const slang_release::Drive& d);
  void write_structural(const slang::ast::Expression& lhs, const std::string& v, const slang_release::Drive& d, slang_release::Strength strength,
                        slang::SourceRange where);
  void write_released(const slang::ast::Expression& lhs, const slang::ast::Expression& rhs, slang_release::Strength strength, slang::SourceRange where,
                      const std::string* precomputed);
  // False when the writer needs nothing special: the caller lowers it as any other.
  bool write_released_assign(const slang::ast::ContinuousAssignSymbol& ca, const slang::ast::AssignmentExpression& assign, const std::string* precomputed);
  bool write_released_init(const slang::ast::NetSymbol& net);
  bool lower_release_gate(const slang::ast::PrimitiveInstanceSymbol& gate);
  void write_gate(const slang::ast::PrimitiveInstanceSymbol& gate, const slang::ast::Expression& conn, const std::string& value);

  std::pair<std::string, slang_release::Drive> resolve_writers(slang_release::Net_kind kind, int bits, const std::vector<slang_release::Piece>& writers);
  void resolve_release_nets();

  struct Tinfo;
  enum class Pattern_kind;
  std::string released_match(const std::string& lhs, const Tinfo& li, const slang_release::Drive& l, const std::string& rhs, const Tinfo& ri,
                             const slang_release::Drive& r, Pattern_kind kind);
  std::optional<std::string> lower_released_equality(const slang::ast::BinaryExpression& expr, const std::string& lhs, const std::string& rhs);
  // compile.slang.inout_pair.
  bool is_pair_port(const slang::ast::PortSymbol& port) const;
  // Whether a child only reads its inout `port`, and `target`, what is connected to it, is an input of the module around.
  static bool reads_input_pin(const slang_release::Info& child, const slang::ast::PortSymbol& port, const slang::ast::Expression& target);
  void emit_inout_pair(const slang::ast::PortSymbol& port, const Lnast_nid& in_tup, const Lnast_nid& out_tup);
  void read_others(const slang::ast::Expression& target, int owner, std::string& value, slang_release::Drive& drive);
  void resolve_others(const slang::ast::ValueSymbol& sym, const slang_release::Shared_net& net, const std::vector<slang_release::Piece>& pieces);
  std::vector<slang_release::Piece> pieces_in(const std::vector<slang_release::Piece>& pieces, int64_t lo, int bits);
  std::pair<std::string, slang_release::Drive> pulled_value(const std::string& v, const Tinfo& ti, const slang_release::Drive& d, std::string_view digits);
  void write_child_pull(const slang::ast::Expression& actual, std::string_view digits);
  std::string two_state_value(const slang::ast::Expression& from, const slang::ast::Type& to, const std::string& v);

  // ── statements (slang_stmt.cpp) ────────────────────────────────────────────
  void lower_statement(const slang::ast::Statement& stmt);
  void lower_conditional(const slang::ast::ConditionalStatement& stmt);
  // SystemVerilog immediate assert/assume -> the same LNAST `cassert` node a
  // Pyrope `assert` emits (tolg makes it an `fproperty` Sub). Dropping these,
  // as the reader used to, makes a design whose properties are all immediate
  // asserts verify as "no obligations found" — proving nothing at exit 0.
  // `$past(x, n)` history chain: sym -> the per-depth register names, index 0
  // being one cycle back. Declared before the body (they are read inside it)
  // and updated after it (the update must see the value x settles to).
  absl::flat_hash_map<const slang::ast::ValueSymbol*, std::vector<std::string>> past_chain_;
  void                                                                          declare_past_chains(const slang::ast::Symbol& body);
  void                                                                          emit_past_chain_updates();
  std::string past_ref(const slang::ast::ValueSymbol& sym, int n, slang::SourceRange where);

  void lower_immediate_assertion(const slang::ast::ImmediateAssertionStatement& stmt);
  // A CONCURRENT `assert/assume/restrict/cover property(...)`. Returns false
  // when the property carries real temporal structure this reader cannot prove;
  // the caller then refuses LOUDLY rather than dropping it.
  bool lower_concurrent_assertion(const slang::ast::ConcurrentAssertionStatement& stmt);
  void lower_case(const slang::ast::CaseStatement& stmt);
  bool case_is_exhaustive(const slang::ast::CaseStatement& stmt);
  // `(* full_case *)`: the arms are DECLARED exhaustive, so an uncovered
  // selector value is a DON'T CARE, not "hold the previous value". Unhonored,
  // an incompletely-assigned `always @*` infers a latch whose Q feeds its own D
  // (picorv32's `case (mem_wordsize)` covers 0/1/2 of a 2-bit selector), which
  // the latch contract then rejects. emit_full_case_else synthesizes the else
  // arm the attribute implies: every variable the arms write gets `0ub???`.
  bool has_full_case_attr(const slang::ast::Statement& stmt) const;
  void emit_full_case_else(const slang::ast::CaseStatement& stmt, const Lnast_nid& if_nid);
  // How a constant pattern reads its x and z digits. `plain` (case, ===) compares them literally, `casez`
  // ignores z, and `casex` and `inside` (also ==? and !=?) ignore both.
  enum class Pattern_kind { plain, casez, casex, inside };
  static Pattern_kind pattern_kind(slang::ast::CaseStatementCondition cond);
  // A constant pattern of any width as a cube over the compared bits, 64 per word, LSB first. A bit in `care`
  // must equal `val`, a bit in `released` (a z digit compared literally, an x digit of casez) matches only a released selector bit,
  // any other bit matches everything. `never` = no selector value matches (an x digit compared literally, or a
  // released bit against a two-state selector).
  struct Bit_pattern {
    int bits = 0;
    std::vector<uint64_t> care, val, released;
    bool never = false;
  };
  // Bits above a narrower pattern are zero-extended, so they must be clear to match.
  static Bit_pattern bit_pattern(const slang::SVInt& sv, int sel_bits, Pattern_kind kind, bool two_state_sel = true);
  static std::string words_text(const std::vector<uint64_t>& words);  // the cube words as one literal
  // The Bool `sel matches p`. `drive` ("" = the selector is two-state) is the selector's drive mask: one bit per
  // selector bit, 0 where it is released.
  std::string match_pattern(const std::string& sel, const Tinfo& si, const Bit_pattern& p, Pattern_kind kind, const std::string& drive = {});
  std::string case_item_match(const std::string& sel, const Tinfo& si, const slang::ast::Expression& item, slang::ast::CaseStatementCondition cond_kind,
                              const std::string& drive = {});
  // A condition that never holds (an x digit in a case item): a Bool
  // (`0 == 1`, folded by constprop), since an arm condition is never an integer.
  std::string case_never_match() { return mark_bool(builder_.create_eq_stmts("0", "1")); }
  // Can a digit of the pattern `item` be one that `kind` cannot compare with a plain `==`? Follows the operators
  // that move digits (concatenation, replication, conversion, `?:`), literals and constant names.
  bool has_wildcard_digit(const slang::ast::Expression& item, Pattern_kind kind);
  // Both sides constant: the match the language reference defines on four-state digits.
  static bool const_pattern_match(const slang::SVInt& sel, const slang::SVInt& item, Pattern_kind kind);
  // The value of a package / compilation-unit / module scope `const` VARIABLE
  // (is_scope_const_variable) whose initializer folds to an integral constant
  // (`package p; const T K = 2'b10;`), converted to the variable's type. An
  // initializer reading other such constants (`const T B = {A, 2'b01};`)
  // binds them first, recursively (memoized, cycle-guarded). nullopt for
  // anything else (non-integral types such as unpacked tables, initializers
  // that do not fold).
  std::optional<slang::SVInt> const_variable_value(const slang::ast::Symbol& sym);
  absl::flat_hash_map<const slang::ast::Symbol*, std::optional<slang::SVInt>> const_var_cache_;
  absl::flat_hash_set<const slang::ast::Symbol*>                              const_var_visiting_;
  // Binds, as eval_ctx_ locals for the whole module, every scope `const`
  // variable the body reads (also inside the functions it calls) whose value
  // folds, so tier-1 try_eval folds expressions that read them (a casez item
  // `{2'b10, FP_ROUND_ZERO}`). A package/unit one that does not fold is an
  // `package-const-not-folded` error (it would silently read as `?`).
  void bind_const_variables(const slang::ast::InstanceBodySymbol& body);
  void        lower_for_loop(const slang::ast::ForLoopStatement& stmt);
  // Give a counter that outlives its loop the value it has now.
  void store_loop_counter(const Loop_counter& counter);
  // `write` is a statement that changes `target`: if that is the counter of the loop, step it.
  bool step_loop_counter(const slang::ast::Expression& target, const slang::ast::Expression& write);
  // When slang cannot yet prove the upper bound of a canonical increasing
  // C-style loop, preserve it as an LNAST range loop. uPass then sees the
  // function/config bindings and either unrolls the now-constant range or
  // diagnoses the still-runtime domain. Returns false for every other shape.
  bool        lower_deferred_for(const slang::ast::ForLoopStatement& stmt);
  // Does `body` hold a `return` of the function that is being inlined?
  [[nodiscard]] bool returns_early(const slang::ast::Statement& body) const;
  // Put what follows under `if (flag == 0)`: one stmts block to pop.
  int open_flag_guard(const std::string& flag);
  // The declaration of a variable inside a process or function. A statement that is lowered several times (the body of an unrolled
  // loop, each time under its exit guard) declares it again where the scope of the last declaration is closed.
  void declare_local(const slang::ast::VariableSymbol& sym);
  // One iteration of a loop: nothing of it runs after a `return` in an earlier one.
  void lower_iteration(const slang::ast::Statement& body);
  // A bare loop-control marker (`break` / `continue`) inside a rolled loop.
  void        emit_loop_marker(Lnast_ntype::Lnast_ntype_int head);
  bool        lower_bounded_while(const slang::ast::WhileLoopStatement& stmt, const slang::ast::Statement& initializer);
  void        lower_while_loop(const slang::ast::Statement& stmt);  // While/DoWhile/Repeat
  void        lower_foreach(const slang::ast::ForeachLoopStatement& stmt);
  bool        unroll_tick(const slang::ast::Statement& stmt);  // false = budget exhausted (diag emitted)

  // ── expressions (slang_expr.cpp) ───────────────────────────────────────────
  // The result of expression lowering is an lname or pyrope const literal;
  // its (bits, signed) always match the slang expr.type so conversions stay
  // at the materialize seam.
  std::string                                    lower_rvalue(const slang::ast::Expression& expr);
  std::string                                    lower_binary(const slang::ast::BinaryExpression& expr);
  std::string                                    lower_unary(const slang::ast::UnaryExpression& expr);
  // A reference to a PACKAGE parameter/localparam (`vpu_defs_pkg::PARAM`)
  // resolves, instead of folding to its literal value, to a symbolic dotted ref
  // `pkg.PARAM` — preserving the source's named constant in the emitted Pyrope
  // (upass.constprop keeps it symbolic in the pyrope-emit flow, folds it for
  // the netlist). Returns the `pkg.PARAM` ref and records the (pkg, param,
  // value) for the package-unit emission + the per-module package import;
  // nullopt for anything that is not an integral package-parameter reference.
  std::optional<std::string>                     package_param_ref(const slang::ast::Expression& expr);
  // Symbol-level core of package_param_ref: an integral package Parameter OR
  // package enum member becomes `pkg.NAME` (recorded for the package unit).
  // Also the defensive hook for read_symbol's Parameter/EnumValue fallbacks.
  std::optional<std::string>                     package_symbol_ref(const slang::ast::Symbol& sym);
  // The package a symbol is (transitively) declared in, or nullptr.
  static const slang::ast::PackageSymbol*        owning_package(const slang::ast::Symbol& sym);
  // The compile-time value of a Parameter / enum member symbol, else nullptr.
  static const slang::ConstantValue*             package_const_value(const slang::ast::Symbol& sym);
  // Renders a package-const initializer as READABLE pyrope text (`TXFMA_B19 -
  // TXFMA_B24`, `pkg2.X + 1`) while re-evaluating it in plain int64 arithmetic
  // bottom-up; callers compare the returned value against slang's folded value
  // so any width-wrap/semantics divergence falls back to the literal. Same-
  // package refs render bare; cross-package refs dot-qualify and land in
  // imports_out; every referenced (package, param) lands in refs_out (for the
  // package-unit closure). Only value-faithful ops render (+ - * << >>, unary
  // -, value-preserving conversions); anything else returns nullopt.
  std::optional<std::pair<std::string, int64_t>> render_const_expr(
      const slang::ast::Expression& e, const slang::ast::PackageSymbol* home, std::set<std::string>& imports_out,
      std::vector<std::pair<const slang::ast::PackageSymbol*, std::string>>& refs_out);
  // Any leaf of `expr` is a package Parameter / package enum member.
  bool                                                      contains_package_param(const slang::ast::Expression& expr);
  // The structural lowering of `expr` can preserve pkg.PARAM leaves: every
  // sub-lowering it dispatches to is supported (no unsupported-op hard error a
  // tier-1 fold would otherwise have absorbed). Kinds outside this set keep the
  // tier-1 fold even when they contain a package param ($clog2/$bits system
  // calls, non-constant-capable ops like `**`, assignment patterns, …).
  static bool                                               structural_preserve_ok(const slang::ast::Expression& expr);
  // pkg name → (param name → pyrope value text). Accumulated across ALL modules;
  // one `pub comptime const` package unit is emitted per pkg at the end.
  std::map<std::string, std::map<std::string, std::string>> referenced_pkg_params_;
  // pkg name → its PackageSymbol (for source-order member iteration + the
  // defining-expression closure at emit_package_units time).
  std::map<std::string, const slang::ast::PackageSymbol*>   referenced_pkg_syms_;
  // pkg name → (alias name → {face "MAX|MIN", print text "uN"}): scalar type
  // aliases minted from param-named port dims (`[VPU_FCMD_SZ-1:0]` →
  // `pub type VPU_FCMD_SZ_T = u7`), exported by the package unit.
  std::map<std::string, std::map<std::string, std::pair<std::string, std::string>>> referenced_pkg_types_;
  // Provenance: a port whose SV packed dim is `[P-1:0]` with P a package param
  // of value == the port width mints/returns the imported alias text
  // (`pkg.P_T`); nullopt when the dim carries no (recoverable) param name.
  std::optional<std::string> port_dim_alias(const slang::ast::PortSymbol& port, int bits, bool is_signed);
  void                       emit_local_param_consts(const slang::ast::Scope& body);
  void                       emit_package_units();                              // one namespace .prp per referenced package
  std::string                lower_select(const slang::ast::Expression& expr);  // Element/Range select rvalue
  std::string                lower_concat(const slang::ast::ConcatenationExpression& expr);
  // A constant bit WINDOW of a named root: `x`, `x[7:4]`, `io.f[3]`, `p[2][5:0]`
  // normalized to (root expression, 0-based low bit from the root's LSB, width).
  // `key` is a semantic identity for the root — two windows with the same key
  // read the SAME storage, even though they are distinct AST nodes. Only
  // CONSTANT selects over integral fixed-range bases resolve; anything else
  // (dynamic index, unpacked base, arithmetic root, …) returns nullopt.
  struct Bit_window {
    std::string key;
    int64_t     lo   = 0;
    int64_t     bits = 0;
  };
  std::optional<Bit_window> const_bit_window(const slang::ast::Expression& e);
  // `{{N{v[msb]}}, v…}` is how firtool (and hand-written RTL) spells a sign
  // extension. Recognize it as one and return the `sext` lowering, so the
  // replicated sign bit never becomes a mask/broadcast + shift + or tower.
  // Returns "" when `expr` is not that idiom.
  std::string               lower_concat_sext(const slang::ast::ConcatenationExpression& expr);
  // Packed `'{...}` assignment pattern (simple/structured/replicated): elements
  // are already resolved positionally MSB-first, so concatenate them like a
  // concat. `type` must be integral (packed struct/array); unpacked targets are
  // diagnosed by the caller.
  std::string lower_assignment_pattern(const slang::ast::Expression& expr, std::span<const slang::ast::Expression* const> elems);
  std::string lower_conditional_expr(const slang::ast::ConditionalExpression& expr);
  // The arm an elaboration-time condition selects (true = the left one).
  std::optional<bool> const_condition(const slang::ast::ConditionalExpression& expr);
  std::string lower_condition(const slang::ast::ConditionalExpression& expr);
  // `cond ? a : b` for operands that already fit the type.
  std::string emit_mux(const std::string& cond, const std::string& a, const std::string& b, int bits, bool is_signed);
  // `{<<N{x}}` — slice into N-bit blocks and reverse their order (a byte swap
  // for N=8, how CVA6's load/store units do big-endian). Fixed-size,
  // whole-block, single-operand only; anything else is refused.
  std::string lower_streaming(const slang::ast::StreamingConcatenationExpression& expr);
  std::string lower_call(const slang::ast::CallExpression& expr);
  // Inline a (synthesizable, input-only) user function: bind args, lower the
  // body, capture the return value. Returns the result temp.
  std::string inline_call(const slang::ast::CallExpression& expr, const slang::ast::SubroutineSymbol& sub);
  // function-inlining context (consumed by the Return statement handler)
  bool        in_function_call_                   = false;
  const slang::ast::VariableSymbol* func_ret_sym_ = nullptr;
  // Runtime flag for an inlined function's early-return control flow. A return
  // raises it and statement-list lowering guards the remaining statements.
  // This is saved/restored across nested function calls, like func_ret_sym_.
  std::string                       func_returned_flag_;
  int                               inline_depth_ = 0;
  std::string                       read_symbol(const slang::ast::ValueSymbol& sym, slang::SourceRange range);
  // The whole value of a memory-lowered array holds entry 0 in its low bits;
  // the Verilog value holds the LEFTMOST element in its high bits.
  bool entry_order_differs(const slang::ast::ValueSymbol& sym) const;
  std::string exchange_entry_order(const Mem_info& mi, const std::string& whole);
  std::string                       booleanize(std::string v);
  std::string                       lower_unpacked_read(const slang::ast::Expression& expr);  // memory/array element read
  std::string read_mem_entry(const Mem_info& mi, const std::string& mem_name, const std::string& index);

  // ── bool/int kind discipline ───────────────────────────────────────────────
  bool        is_bool_value(const std::string& v) const { return v == "true" || v == "false" || bool_values_.contains(v); }
  std::string mark_bool(std::string v) {
    bool_values_.insert(v);
    return v;
  }
  std::string to_int_value(const std::string& v);
  // A unique non-`___` local (the `___` namespace is single-write SSA; a
  // multi-written mux temp must not use it).
  std::string fresh_local(std::string_view stem);
  // `<base><suffix>`, made unique against used_names_ (`<base><suffix>0`,
  // `<base><suffix>1`, … on collision) and reserved there.
  std::string unique_suffixed(std::string_view base, std::string_view suffix);
  // A fresh LNAST ref derived from an EXISTING lname (`__wtmp`, `__wnet`,
  // `[<bit>]` per-bit pieces, …). The escape introducer is stripped first and the uniquing
  // runs on the RAW spelling: `used_names_` holds pre-quote names (lname_of
  // inserts before quote_if_needed), so uniquing on the quoted form would
  // neither see a real collision nor be visible to a later lname_of. Only the
  // name that actually goes out as a ref is quoted.
  std::string suffixed_ref_of(std::string_view lname, std::string_view suffix);

  // In-flight assignment target value for compound assigns (`a += b` lowers
  // the RHS with LValueReference reading this) - CIRCT's lvalue stack, depth 1.
  std::string compound_read_;

  // ── lvalues (slang_lvalue.cpp) ─────────────────────────────────────────────
  void lower_assign(const slang::ast::AssignmentExpression& expr);
  void lower_assign_value(const slang::ast::AssignmentExpression& expr, bool release);
  void assign_to(const slang::ast::Expression& lhs, const std::string& rhs);
  void write_old_value(const slang::ast::ValueSymbol& sym);
  // An unpacked aggregate cannot travel through lower_rvalue's scalar string.
  // Recognize the SV zero-fill assignment pattern and emit element/field stores
  // directly (the LNAST/Pyrope `reg array:[N]T = 0` broadcast semantics).
  bool is_zero_fill_pattern(const slang::ast::Expression& rhs);
  bool lower_unpacked_zero_fill(const slang::ast::Expression& lhs);
  // Whole assignment involving an unpacked struct array. Two tuple memories
  // split into matching whole-field copies (`d.f = q.f`); a flat packed source
  // assigned into a stateful tuple memory is decomposed into matching lanes.
  bool lower_unpacked_whole_copy(const slang::ast::Expression& lhs, const slang::ast::Expression& rhs);
  void assign_to_pattern(const slang::ast::Expression& lhs, std::span<const slang::ast::Expression* const> elems,
                         const std::string& rhs);
  void note_write(const slang::ast::Symbol& sym, bool nonblocking, slang::SourceLocation loc);
  // The bits [lo, hi) of a variable that a chain of selects of it can touch.
  struct Bit_reach {
    const slang::ast::ValueSymbol* sym = nullptr;
    int64_t lo = 0;
    int64_t hi = 0;
    bool exact = false;   // it touches all of them
    bool placed = false;  // bit 0 of the selection is at first..last of the variable, and it has `width` bits
    int64_t first = 0;
    int64_t last = 0;
    int64_t width = 0;
    int64_t step = 0;  // from one of those positions to the next, when there are several
  };
  std::optional<Bit_reach> reach_of(const slang::ast::Expression& chain);
  bool keeps_value(const slang::ast::AssignmentExpression& e);
  std::optional<bool> known_condition(const slang::ast::Expression& cond);
  struct Bit_walk;
  const Drive_map& drive_map(const slang::ast::Symbol& driver);
  const Drive_bits& drive_bits(const slang::ast::Symbol& driver, const slang::ast::ValueSymbol& sym);
  Drive_map statement_bits(const slang::ast::Statement& stmt);
  // Those of `syms` that a level-sensitive process writes in full each time it runs, although one path does not show it:
  // no input decides what is written, or only a few bits do and each value of them leads to the same bits.
  struct Cause_scan;
  absl::flat_hash_set<const slang::ast::ValueSymbol*> stateless_writes(const slang::ast::ProceduralBlockSymbol& pbs,
                                                                       const std::vector<const slang::ast::ValueSymbol*>& syms);
  std::string read_late(const slang::ast::Expression& expr, const Bit_reach& reach);
  // Copy the bits this clocked process writes from its private value to its register.
  void commit_written_bits(const slang::ast::ValueSymbol& sym, const std::string& value);
  const Bit_ranges& shared_bits(const slang::ast::ValueSymbol& sym, const std::vector<const slang::ast::ProceduralBlockSymbol*>& procs);
  // Bits [lo, hi) of a value being put together, as an unsigned pattern.
  struct Placed_bits {
    int64_t lo;
    int64_t hi;
    std::string text;
  };
  std::string join_bits(std::vector<Placed_bits> pieces, int64_t total, const std::function<std::string(int64_t, int64_t)>& rest);
  std::vector<std::string> event_list(const slang::ast::ProceduralBlockSymbol& pbs);
  bool written_on_several_clocks(const slang::ast::Symbol& sym);
  void split_mixed_state();
  bool state_is_read(const slang::ast::ValueSymbol& sym);
  bool is_latch_only(const slang::ast::Symbol& sym) const;
  void settle_flat_contents(const slang::ast::ValueSymbol& sym);
  void emit_split_inits(const slang::ast::ValueSymbol& sym);
  static std::optional<std::string> part_reset_value(const State_part& part, const Reset_slices& slices);
  std::string state_value(const slang::ast::ValueSymbol& sym);
  const slang::ast::ValueSymbol*       resolve_base_symbol(const slang::ast::Expression& base);
  void                                 lower_unpacked_write(const slang::ast::Expression& lhs, const std::string& rhs);
  // Walk a (possibly nested) element-select chain on an unpacked array down to
  // the expression below the last unpacked dim, collecting the selectors
  // OUTERMOST dim first (`m[i][j]` -> {i, j}). Also accepts the memory-ized
  // packed 2-D reg base (single select on a packed base).
  static const slang::ast::Expression* peel_unpacked_chain(const slang::ast::Expression&               expr,
                                                           std::vector<const slang::ast::Expression*>& sels);
  // The element address of a selector prefix (row-major linear, 0-based,
  // folding constants) with Verilog's out-of-range rule spelled out:
  //  * in_range: the declared-bounds check of every selector that can cross
  //    one ("" = provably in range, "false" = a constant out of range). A
  //    write is emitted under it (emit_if_in_range);
  //  * index: never negative. Out of range it is the offset's low log2(span)
  //    bits, the entry the memory's own address decode (and yosys'
  //    memory_map) reads, which is how a read refines Verilog's X;
  //  * past_span: `index` may land in [span, 2^k) (a span that is not a power
  //    of two); emit_guarded_read returns 0 there.
  struct Unpacked_address {
    std::string        index;
    std::string        in_range;
    int64_t            span      = 1;
    bool               past_span = false;
    bool               constant  = false;  // `index` is a literal
    slang::SourceRange range;              // the selectors, for the sim.warn_undefined marker
  };
  Unpacked_address build_unpacked_address(const Mem_info& mi, const std::vector<const slang::ast::Expression*>& sels);
  void             note_out_of_range(const Unpacked_address& addr, std::string_view what);
  void             emit_if_in_range(const Unpacked_address& addr, const std::function<void()>& emit);
  std::string emit_guarded_read(const Unpacked_address& addr, int bits, bool is_signed, const std::function<std::string(const std::string&)>& read);
  bool        current_assign_nonblocking_ = false;

  // A packed assignment target resolved to a single contiguous bit-slice of a
  // root variable: nested chains of `.field` / `[idx]` / `[hi:lo]` / conversion
  // on a packed (integral) root collapse to (base, low-bit offset, width).
  // Verilog writes only the part of a select that lies inside the value it
  // selects from, and nothing through an out-of-range element index. Flattening
  // the chain onto one bus loses those bounds, so a dynamic select records them
  // here and the writer spells them out (an out-of-range position never spills
  // into the neighboring bits).
  struct Packed_window {
    int64_t                                    cont_const = 0;    // the container's low bit in the root (constant part)
    std::string                                cont_dyn;          // ... and its dynamic part ("" = none)
    int64_t                                    cont_bits = 0;     // the container's width
    bool                                       clip_top  = true;  // false: the container is the root itself
    std::string                                lo;                // the select's low bit, relative to the container
    std::optional<std::pair<int64_t, int64_t>> lo_bounds;         // static range of `lo` (nullopt = unknown)
  };
  struct Packed_lv {
    const slang::ast::ValueSymbol* base      = nullptr;
    int64_t                        const_off = 0;      // accumulated constant low-bit offset
    std::string                    dyn_off;            // accumulated dynamic low-bit offset ("" = none)
    int64_t                        width     = 0;      // selected slice width in bits
    bool                           is_signed = false;  // signedness of the selected slice
    // Every dynamic element index on the path is in range ("" = statically
    // always): the write lands only when this holds.
    std::string                    in_range;
    // The top select is a dynamic part select that may leave its container
    // (`arr[j][c +: 4]` past the element, `w[b -: 4]` below bit 0): the writer
    // clips the window to the container.
    std::optional<Packed_window>   window;
    // The root bits [reach_lo, reach_hi] the write can land on: the root,
    // narrowed by every member or select on the path whose position is
    // constant (a runtime select stays inside what it selects from).
    int64_t                        reach_lo = 0;
    int64_t                        reach_hi = -1;
  };
  // Returns false when the path touches an unpacked array or a non-resolvable
  // base (caller then falls back to the unpacked/memory path or a diagnostic).
  // static_only performs a side-effect-free query (no declarations or IR).
  bool resolve_packed_lvalue(const slang::ast::Expression& lhs, Packed_lv& out, bool static_only = false);
  void emit_packed_rmw(const Packed_lv& lv, const std::string& rhs, slang::SourceRange sr);
  // The static value range of a runtime selector (nullopt when it does not fit
  // an int64): its type's range, narrowed through the operators whose result
  // provably does not wrap.
  std::optional<std::pair<int64_t, int64_t>> selector_bounds(const slang::ast::Expression& e);
  // The mask of the runtime window [lo, hi]: a `range` temp (upass.tolg lowers
  // a window whose `hi` is `lo` plus a constant with a constant-width mask).
  // `base#[lo..=hi] = value` with runtime endpoints, in place.
  void emit_dynamic_slice_write(const std::string& base, const std::string& lo, const std::string& hi, const std::string& value);
  // `src` with bits [lo, hi] (runtime endpoints) replaced by `piece`, as a new
  // temp: the copy-temp set_mask shape (`src` itself is not rebound).
  std::string splice_range(const std::string& src, const std::string& lo, const std::string& hi, const std::string& piece);
  // The same with a constant or prebuilt `mask`.
  // A runtime window `[lo, lo + width - 1]` of a `cont_bits`-bit container,
  // clipped to it the way Verilog writes a part select: `meets` is the
  // condition that the window touches the container ("" = always), and
  // `lo`/`hi`/`piece` are the clipped in-container bounds (non-negative by
  // construction) and the bits of `val` that land there. `lo_bounds` is the
  // static range of `lo` (nullopt = unknown); a window it keeps inside the
  // container comes back unchanged. Without `clip_top` the bits past the top
  // are left to the destination's own width (the container is the root).
  struct Clipped_window {
    std::string meets, lo, hi, piece;
  };
  Clipped_window clip_window(const std::string& lo, int width, int64_t cont_bits, const std::string& val,
                             const std::optional<std::pair<int64_t, int64_t>>& lo_bounds, bool clip_top = true);
  // The runtime range a dynamic packed write lands on: bits [lo, hi] of the
  // root, the bits of `val` written there (`val` clipped by the window), and
  // the condition it lands under ("" = always).
  struct Dynamic_range {
    std::string lo, hi, piece, in_range;
  };
  Dynamic_range dynamic_write_range(const Packed_lv& lv, const std::string& val);
  // `idx` (an element ordinal whose static range is `bounds`) must name one of
  // `count` elements: returns `idx` narrowed to the ordinal width and ANDs the
  // range check into `in_range` when the bounds do not already prove it. An
  // index into the ROOT itself that cannot be negative needs no check: past
  // the last element, the write already stops at the root's declared width.
  std::string   guard_element_index(const std::string& idx, const std::optional<std::pair<int64_t, int64_t>>& bounds, int64_t count,
                                    bool at_root, std::string& in_range);
  // Partial (bit-slice) write whose resolved root is stored as per-field
  // LEAVES, a BUNDLE port or a per-field struct var: const offsets split per
  // overlapped field (full cover = plain field store, partial = field-local
  // splice); a dynamic offset splices a copy of the fields it can reach
  // (Packed_lv::reach_lo/hi) and writes those fields back.
  void          emit_leaf_split_rmw(const Packed_lv& lv, const std::string& rhs, slang::SourceRange sr);

  // Resolve the BASE of a sub-word unpacked-array lvalue (`mem[i]`, and — for a
  // multi-dimensional array — `mem[i][j]…`) to the memory symbol it selects one
  // element of. `sels` receives the FULL outermost-first selector chain so the
  // caller can call build_unpacked_address() once it has committed to lowering
  // (that call emits LNAST, so it must not run on a path that still returns
  // false). Returns nullptr unless the chain selects exactly one element of a
  // memory-represented (NOT flat-port) unpacked array or of a memory-ized
  // packed 2-D reg. `mi_out` gets a COPY of the descriptor, not a reference into
  // mem_info_: lowering a runtime selector can declare another array and rehash
  // that flat_hash_map, dangling any reference held across the call.
  const slang::ast::ValueSymbol* resolve_mem_element_base(const slang::ast::Expression&               base,
                                                          std::vector<const slang::ast::Expression*>& sels, Mem_info& mi_out);

  // Is this packed array accessed by entry here? A process that writes it with
  // `=` works on a copy, which is a plain vector.
  bool packed_by_entry(const slang::ast::ValueSymbol& sym) const { return packed_mem_regs_.contains(&sym) && !blocking_values_.contains(&sym); }

  // True when tolg keeps this linearized array as a MEMORY cell rather than
  // scalar-replacing it into a packed bus: a clocked array, or a combinational
  // one carrying `initial` power-on contents (declare_unpacked emits those as
  // the declare's initializer, which is what routes tolg to lower_mem_declare).
  // Only a memory can carry a per-chunk write enable; only a packed bus composes
  // a read-modify-write in program order.
  bool lowers_as_memory(const slang::ast::ValueSymbol& sym) const {
    if (blocking_values_.contains(&sym)) {
      return false;  // process-local combinational snapshot
    }
    if (reg_syms_.contains(&sym)) {
      return true;
    }
    auto it = mem_init_vals_.find(&sym);
    return it != mem_init_vals_.end() && !it->second.empty();
  }

  // `mem[addr][const-chunk] <= data`: a chunked masked memory write (the XS SRAM
  // models' byte/chunk write-enable idiom). Lowers to a memory write port whose
  // store carries the chunk index, so tolg sets the memory's `wensize` and a
  // per-chunk write-enable (LEC-matching the yosys-slang $memwr WR_EN model).
  // Returns false when lhs is not a constant-aligned bit-slice of a
  // memory-represented scalar-element array (the caller then falls through to
  // the read-modify-write splice below).
  bool lower_mem_element_bitslice_write(const slang::ast::Expression& lhs, const std::string& rhs);

  // `mem[addr][bit/slice] <= data` for every sub-word element write the chunked
  // wensize model above cannot express: a COMBINATIONAL array (tolg keeps one
  // as a packed bus, so a chunk-tagged store has no meaning there), a dynamic
  // in-word position, and a struct-element (tuple) memory. Read the addressed
  // element, splice the new bits in, write the whole element back — per FIELD
  // for a tuple memory. Returns false when lhs is not a bit/slice select of a
  // memory element it can lower.
  bool lower_mem_element_splice_write(const slang::ast::Expression& lhs, const std::string& rhs);

  // ── types + conversions (slang_types.cpp) ─────────────────────────────────
  struct Tinfo {
    int  bits      = 0;
    bool is_signed = false;
  };
  static bool        bit_layout_type(const slang::ast::Type& t);
  // An aggregate that is not a packed type but is kept as one flat value: its selects are bit positions in it.
  bool held_as_bits(const slang::ast::ValueSymbol& sym) const;
  // An unpacked array with one entry per element, not a flat value.
  bool is_memory_array(const slang::ast::ValueSymbol& sym) const;
  static int64_t     field_bit_offset(const slang::ast::Type& t, const slang::ast::FieldSymbol& field);
  // Width/sign of a type. A fixed hardware aggregate (unpacked array/struct of
  // integral leaves) reports its FLAT bitstream width, unsigned -- the packed
  // bus an unpacked-array port or unpacked struct lowers to.
  static Tinfo       tinfo(const slang::ast::Type& t);
  void               emit_prim_type_int(const Lnast_nid& parent, int bits, bool is_signed);
  // Pyrope literals for the max/min value of a `bits`-wide integer of the given
  // sign: 2^(bits-1)-1 / -2^(bits-1) signed, 2^bits-1 / 0 unsigned.
  std::string        int_max_str(int bits, bool is_signed) const;
  std::string        int_min_str(int bits, bool is_signed) const;
  // The single conversion boundary: adjust an integer-semantics value from
  // (from_bits, from_signed) to (to_bits, to_signed). Truncate first, then
  // reinterpret; widening is a no-op in LNAST integer semantics.
  std::string        materialize_conversion(const std::string& v, int from_bits, bool from_signed, int to_bits, bool to_signed,
                                            std::optional<int> effective_bits = std::nullopt);
  // Bit-pattern view: a signed value's two's-complement pattern as an
  // unsigned value of `bits` (used by concat / shifts-right / select bases).
  std::string        to_pattern(const std::string& v, int bits, bool is_signed);
  // Wrap a mathematically-exact op result to its declared Verilog type
  // (truncate to bits, then sign-reinterpret) - the overflow boundary of
  // arithmetic/shift results.
  std::string        fit_wrap(const std::string& v, int bits, bool is_signed);
  // slang's effective (value-)width of a subexpression: the minimum bits needed
  // to represent its value (sign-aware, transparent through implicit context
  // conversions). nullopt when slang can't bound it (treat as "may overflow").
  // Used to skip fit_wrap when an arithmetic result provably fits its type.
  std::optional<int> value_width(const slang::ast::Expression& e);
  std::string        mask_text(int bits) const;  // (1<<bits)-1 as a pyrope literal
  // Keep the low `bits` of a value as an UNSIGNED 0..2^bits-1 result. Never
  // uses a single-bit get_mask: Dlop's `x#[i]` contract makes those signed
  // -1/0 booleans, which is not the Verilog bit-extract value.
  std::string        trunc_to(const std::string& v, int bits);
  // Extract `bits` starting at constant bit offset `lo` (shift down + trunc).
  std::string        extract_field(const std::string& v, int64_t lo, int bits);

  // ── constant evaluation ────────────────────────────────────────────────────
  std::optional<slang::ConstantValue> try_eval(const slang::ast::Expression& expr);
  // An `if` guard already decided at elaboration time (see lower_conditional):
  // true/false when every `&&&` condition folds without x/z, else nullopt.
  std::optional<bool>                 const_cond_value(const slang::ast::ConditionalStatement& stmt);
  std::optional<const slang::ast::Statement*> known_case_arm(const slang::ast::CaseStatement& stmt);
  std::optional<int64_t>              try_eval_int(const slang::ast::Expression& expr);
  // Like try_eval, but folds references to constant nets/vars by chasing their
  // single constant driver (a `wire x = <const>` initializer or an
  // `assign x = <const>`), recursively. firtool factors async-reset *values*
  // into named constant wires (e.g. `enqPtr <= enqPtr_ptr;` where
  // `enqPtr_ptr = '{...:0}`), which plain expr.eval() cannot fold.
  std::optional<slang::ConstantValue> try_eval_const_net(const slang::ast::Expression& expr, int depth = 0);
  // True iff sym is a packed struct whose every field is scalar (no nested struct
  // field) — the case where a per-field leaf split round-trips cleanly even for a
  // whole-struct read.
  bool                                struct_is_all_scalar(const slang::ast::ValueSymbol& sym) const;
  static std::string                  const_text(const slang::SVInt& svint);

  // ── naming + reads ─────────────────────────────────────────────────────────
  std::string        lname_of(const slang::ast::Symbol& sym);
  // The net that HOLDS `sym`'s flop state: `lname_of` unless the symbol is a
  // partially-registered split, where the symbol's own name is the
  // combinational composite and the flop lives on the shadow. Declares and
  // every reg attribute (clock_pin / reset_pin / initial / …) name this.
  std::string        reg_net_of(const slang::ast::Symbol& sym);
  // The net a WRITE to `sym` targets: the shadow flop for a split symbol
  // written from an EDGE process, the symbol's own net everywhere else (a
  // continuous assign and a comb process both drive the composite).
  std::string        write_target_of(const slang::ast::Symbol& sym);
  // One raw SV identifier -> the LNAST ref spelling: whitespace folded away and
  // the result backtick-quoted when it is not a plain identifier. NO uniquing —
  // for a name that is already unique in its own namespace (an INSTANCE name,
  // which lname_of's signal namespace must not renumber). An ordinary name
  // comes back unchanged, so only escaped identifiers see any effect.
  static std::string ref_name_of_raw(std::string_view raw);

  // ── provenance + diagnostics (all through the slang_loc seam) ─────────────
  hhds::SourceId                  mint_loc(slang::SourceRange range);
  // Files already ingested by mint_loc in THIS read. Lives on the context (one
  // per compilation) rather than on a locator, because the reader builds one
  // Lnast -- and so one Source_locator -- per module: without a shared cache
  // every module re-copies the whole source buffer. The cached shared_ptrs are
  // what keep the bytes alive, so the Lnasts that outlive this context (they
  // are handed to the caller by pick_lnast) stay valid; nothing points BACK at
  // the context, which is why this is a cache and not a Source_locator base.
  livehd::slang_loc::Ingest_cache src_ingest_;
  hhds::SourceId                  mint_loc(slang::SourceLocation loc) { return mint_loc(slang::SourceRange(loc, loc)); }
  void                            set_pending_loc(slang::SourceRange range);
  void                            set_pending_loc(slang::SourceLocation loc) { set_pending_loc(slang::SourceRange(loc, loc)); }
  void                            clear_pending_loc();
  // Located `category=unsupported` error: an SV construct the direct reader
  // does not lower. Nothing falls through silently (CIRCT's default-visit
  // policy); expression-level callers return "0" afterwards to keep lowering
  // so one run reports every unsupported site.
  void emit_unsupported(slang::SourceRange range, std::string_view code, std::string message, std::string_view hint = {});
  void emit_unsupported(slang::SourceLocation loc, std::string_view code, std::string message, std::string_view hint = {}) {
    emit_unsupported(slang::SourceRange(loc, loc), code, std::move(message), hint);
  }
  void emit_error(slang::SourceRange range, std::string_view code, std::string_view category, std::string message,
                  std::string_view hint = {});
  void emit_warning(slang::SourceRange range, std::string_view code, std::string_view category, std::string message,
                    std::string_view hint = {});
  void emit_note(slang::SourceRange range, std::string_view code, std::string_view category, std::string message,
                 std::string_view hint = {});
  // Design-source modules a synth.liberty macro shadowed (liberty_macro_precedence): one note per name.
  absl::flat_hash_set<std::string> liberty_shadow_noted_;
};
