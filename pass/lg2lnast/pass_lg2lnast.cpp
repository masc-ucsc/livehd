// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "pass_lg2lnast.hpp"

#include <format>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "debug_env.hpp"
#include "diag.hpp"
#include "hhds/attrs/srcid.hpp"
#include "hhds/graph.hpp"
#include "inline_sub.hpp"
#include "lnast.hpp"
#include "lnast_builder.hpp"
#include "lnast_stream.hpp"
#include "memory_ports.hpp"
#include "memory_view.hpp"
#include "node_util.hpp"
#include "release_pair.hpp"
#include "sim_names.hpp"

static Pass_plugin sample("pass_lg2lnast", Pass_lg2lnast::setup);

namespace {

using livehd::graph_util::bits_of;
using livehd::graph_util::const_of;
using livehd::graph_util::is_unsign;
using livehd::graph_util::type_op_of;

// One graph -> one LNAST. Anything outside the supported subset sets `why`
// and the graph is skipped (never a partial, silently-wrong LNAST).
class Lowering {
public:
  explicit Lowering(hhds::Graph& g) : graph_(g), b_(own_b_) {}
  // A compact-loop body lowered inline: it emits into the parent's builder (the `for` body scope).
  Lowering(hhds::Graph& g, Lowering& parent) : graph_(g), b_(parent.b_), parent_(&parent), root_(parent.root_) {}

  // `stream` (optional) receives the function as it is built: begin() once the io is complete, then
  // each top-level statement as soon as it is finished (see lnast/lnast_stream.hpp).
  std::shared_ptr<Lnast> run(livehd::lnast_stream::Sink* stream = nullptr);
  std::string why;
  // `lhd sim` only (Pass_lg2lnast::lower sim_markers): an `lgundef` marker (the slang reader's
  // out-of-range memory access, a sim.warn_undefined site) is kept as `fcall(<marker name>, lgundef,
  // store(cond, c))`, which pass/lnast_llvm reports. An assertion of the design (`fproperty`)
  // becomes the same marker. An `lgassert` is always dropped, the others otherwise: tolg has no such module.
  bool sim_markers = false;
  // `lhd sim` only: a cell whose every use is one data arm of one Mux (directly, or through other
  // cells of that arm) is emitted inside that arm's `if` block instead of before the `if`, so a mux
  // tree becomes nested ifs. pass/lnast_llvm computes the same values either way; the LNAST tree
  // aegraph that runs before it scopes its sharing to an arm, so it no longer merges values across
  // exclusive arms -- the cones cgen_llvm's conditional regions skip when the arm is not taken.
  bool nest_arms = false;

private:
  hhds::Graph& graph_;
  // nest_arms: (Mux, data sink port id) -> the cells emitted inside that arm, in dependency order.
  absl::flat_hash_map<std::pair<hhds::Class_index, int>, std::vector<hhds::Node_class>> arm_cells_;
  bool emit_arm(const hhds::Node_class& mux, int port);
  Lnast_builder own_b_;
  Lnast_builder& b_;
  Lowering* parent_ = nullptr;  // set for a loop body
  Lowering* root_ = this;       // the outermost lowering: owns the unique-name counters
  // An instance on a ring of instances (a call needs an output of a call that needs one of its own)
  // has no statement order in which every argument exists before the call. The argument that does
  // not exist yet is passed as the SETTLED value of a net variable (`delay_assign tmp net 1`, what
  // Pyrope spells `net.[defer]`), and the net is assigned once its driver is lowered. The module
  // stays one self-contained function: nothing is copied into it from its callees.
  struct Late {
    hhds::Pin_class driver;
    std::string net;
  };
  std::vector<Late> late_;
  size_t late_count_ = 0;
  // constant pin -> its literal. Per GRAPH (this lowering, not the root's): a loop body is another
  // graph, and its pins carry the same indices as the caller's.
  absl::flat_hash_map<hhds::Class_index, std::string> const_text_;
  int loop_cnt_ = 0;
  // driver pin -> name of the memory whose whole contents it carries (a read-all bus nothing needs
  // as a value): a loop body reads such a memory in place instead of through a packed copy
  struct View_alias {
    std::string mem;  // the memory whose contents the bus carries
    bool ov = false;  // ... with entry `a` replaced by `d` while `c` holds (this cycle's write)
    std::string c, a, d;
  };
  absl::flat_hash_map<hhds::Class_index, View_alias> view_alias_;
  // `mem[a] = d` seen by a loop in the same cycle is a whole-array bus built from bit operations; when
  // the shape is exactly that, none of its cells is emitted and the loop body applies the overlay itself.
  struct Overlay_pins {
    std::string mem;
    hhds::Pin_class c, a, d;
  };
  absl::flat_hash_map<hhds::Nid, Overlay_pins> overlay_at_;  // the mux cell -> its operands
  absl::flat_hash_set<hhds::Nid> skip_;                      // cone cells of a recognized overlay
  void find_overlays();
  livehd::lnast_stream::Sink* sink_ = nullptr;
  Lnast_nid last_sent_;
  bool any_sent_ = false;

  // Hand every top-level statement finished since the last call to the stream.
  void flush() {
    if (sink_ == nullptr) {
      return;
    }
    Lnast_nid next = any_sent_ ? b_.lnast->get_sibling_next(last_sent_) : b_.lnast->get_first_child(b_.idx_stmts);
    while (!next.is_invalid()) {
      sink_->stmt(b_.lnast, next);
      last_sent_ = next;
      any_sent_ = true;
      next = b_.lnast->get_sibling_next(next);
    }
  }
  absl::flat_hash_map<hhds::Class_index, std::string> name_of_;  // driver pin -> LNAST operand text
  struct Flop_rec {
    std::string name;
    hhds::Node_class node;
    bool latch = false;
    int depth = 1;  // `pipe_min`: one Flop cell models a depth-d shift register (d chained registers)
  };
  std::vector<Flop_rec> flop_next_;

  // Memory: declared up front, read ports are worklist items (async) or registers (sync),
  // write ports and sync-read loads are emitted after every combinational cell, like a flop.
  struct Mem_port {
    int kind = 0;   // Ntype::Memory_rdport_*
    int block = 0;  // the cell's port number
    hhds::Pin_class addr;
    hhds::Pin_class en;
    hhds::Pin_class din;
    hhds::Pin_class out;  // read-data driver pin (reads only)
    std::string rd_reg;   // sync read: the register holding the data
    hhds::Pin_class clock;
  };
  // A program-order read of lane 1 after a write to lane 0 cannot
  // depend on that write's data. An artificial dependency here creates
  // a cycle if the read feeds the write. Use the same test when
  // scheduling the read and when building its forwarding mux.
  static bool may_forward(const Mem_port& read, const Mem_port& write) {
    if (!write.en.is_invalid() && write.en.is_const() && const_of(write.en).is_known_false()) {
      return false;
    }
    if (!read.addr.is_const() || !write.addr.is_const()) {
      return true;
    }
    const auto& r = const_of(read.addr);
    const auto& w = const_of(write.addr);
    return !r.is_just_i64() || !w.is_just_i64() || r.to_just_i64() == w.to_just_i64();
  }

  struct Mem_rec {
    std::string name;
    hhds::Node_class node;
    std::vector<Mem_port> ports;
    hhds::Pin_class clock;  // the clock driver, invalid = default
    bool negedge = false;
    int bits = 0;
    bool uns = true;
    int64_t size = 0;
    hhds::Pin_class read_all;  // async whole-array read bus (size*bits, entry 0 low)
    hhds::Pin_class update;    // whole-array next-state bus (size*bits, entry 0 low)
    hhds::Pin_class update_en;
    bool has_zero_image = false;
    std::string image_text;  // a non-zero constant image (size*bits packed, entry 0 low); empty: none
    std::string image_file;  // a `std.readmemh/b` file preload: the startup command (hlop::memory_image); empty: none
    hhds::Pin_class reset;   // the (active-high) reset driver, invalid = none
    bool async_reset = false;
    int wensize = 1;  // write-enable lanes of `bits/wensize` bits each
    // A combinational array (memory type 2, the front end's `mut a:[N]T`): no storage and no clock. Its
    // contents are ONE packed bus value (entry 0 low): `base` (the `update` bus, else the image, else 0)
    // with the write ports applied in port (program) order; read port r sees the first `rd_prefix[r]`
    // writes (the `fwd` matrix row), the whole-array read all of them. `chain[k]` names the bus after k
    // writes, built when first needed (its operands exist by then: lower_cells waits for them).
    // A REGISTERED memory's `fwd` matrix row for read port i (index into `ports`): that read sees the NEW data
    // of the first fwd_prefix[i] write ports on a same-cycle same-address collision (program / fwd
    // ordering). Empty or 0: it reads the committed contents (old ordering; a `none` row is a don't-care
    // and is read the same way).
    std::vector<int> fwd_prefix;
    // The `undef` matrix: (read, write) pairs of ports (indices into `ports`) that the declaration promises
    // never meet at one address. `lhd sim` checks it (mark_collisions).
    std::vector<std::pair<size_t, size_t>> never_meet;
    bool array = false;
    std::vector<int> rd_prefix;  // per port index (reads only): writes that precede it
    int n_wr = 0;
    mutable std::vector<std::string> chain;
    bool view = false;    // loop-body array view of an `update` bus (no storage)
    hhds::Pin_class bus;  // view: the packed contents it indexes
    View_alias alias;     // view of a real memory (alias.mem non-empty)
  };
  std::vector<Mem_rec> mems_;
  int mem_cnt_ = 0;
  int wlane_cnt_ = 0;
  // Per-port sink name: pid = port * stride + the pin's base offset, spelled "<pid><base>" past port 0.
  static std::string mem_sink(int port, std::string_view base) {
    if (port == 0) {
      return std::string(base);
    }
    const auto off = Ntype::get_sink_pid(Ntype_op::Memory, base);
    return std::format("{}{}", port * Ntype::Memory_port_stride + off, base);
  }
  bool declare_memory(const hhds::Node_class& node);
  bool decode_array_rows(const hhds::Node_class& node, Mem_rec& m);
  bool decode_fwd_rows(const Dlop& mat, const std::vector<Mem_port>& ports, int n_wr, std::vector<int>& prefix, std::string_view not_prefix);
  bool declare_view(const hhds::Node_class& node);
  // A compact loop whose outputs have independent support can run as several `for` loops (a "port split"): each
  // group is the outputs that share carried state, the external input ports their cones read, the carries they
  // run and the body cells in their cone. Splitting is what lets a ring that is a cycle only while the loop is one
  // atomic cell (`w -> loop -> pv -> loop2 -> w`) be ordered: nothing in `pv`'s cone reads `w`.
  struct Loop_group {
    std::vector<hhds::Port_id> outs;
    absl::flat_hash_set<hhds::Port_id> ins;
    absl::flat_hash_set<hhds::Port_id> carry_outs;
    absl::flat_hash_set<hhds::Class_index> cone;
  };
  const std::vector<Loop_group>& loop_groups(const hhds::Node_class& node);
  absl::flat_hash_map<hhds::Class_index, std::vector<Loop_group>> loop_split_cache_;
  bool cone_only_ = false;  // a loop-part body: cells outside the part's cone (skip_) are not lowered at all
  bool lower_loop(const hhds::Node_class& node, const Loop_group* part = nullptr);
  bool view_only(const hhds::Pin_class& readall);
  bool lower_async_read(const Mem_rec& m, size_t port);
  bool lower_read_all(const Mem_rec& m);
  std::string typed_tmp(Lnast_ntype::Lnast_ntype_int op, const std::vector<std::string>& ops, int64_t bits);
  std::optional<std::string> forward_writes(const Mem_rec& m, size_t port, const std::string& committed, const std::string& addr);
  std::optional<std::string> bus_after_write(const Mem_rec& m, const std::string& cur, const Mem_port& pt);
  std::optional<std::string> array_bus(const Mem_rec& m, int writes);
  bool lower_memory_tail(const Mem_rec& m);
  std::optional<std::string> port_clock(const Mem_rec& m, const Mem_port& pt);
  bool mark_collisions(const Mem_rec& m, std::string store_clock);

  static std::string max_str(int bits, bool uns) {
    if (bits <= 0) {
      bits = 1;
    }
    return std::string(Dlop::get_mask_value(uns ? bits : bits - 1)->to_pyrope());
  }
  static std::string min_str(int bits, bool uns) {
    if (uns) {
      return "0";
    }
    if (bits <= 0) {
      bits = 1;
    }
    return std::string(Dlop::get_neg_mask_value(bits - 1)->to_pyrope());
  }

  void add_type(const Lnast_nid& parent, int bits, bool uns) {
    auto ty = b_.lnast->add_child(parent, Lnast_ntype::create_prim_type_int());
    b_.lnast->add_child(ty, Lnast_node::create_const(max_str(bits, uns)));
    b_.lnast->add_child(ty, Lnast_node::create_const(min_str(bits, uns)));
  }

  // Pin typing: "type_spec(ref name, prim_type_int(max,min))" from the proven range.
  void type_spec(const std::string& name, const hhds::Pin_class& p) {
    const int bits = bits_of(p);
    if (bits <= 0) {
      return;
    }
    auto ts = b_.add_child(Lnast_ntype::create_type_spec());
    b_.lnast->add_child(ts, Lnast_node::create_ref(name));
    add_type(ts, bits, is_unsign(p));
  }

  // store(ref name, value) with `name` kept whole: a dotted port/leaf name ("o.flag") is
  // ONE flattened name here, which Lnast_builder::create_assign_stmts would split as a path.
  void store_raw(std::string_view name, std::string_view value) {
    auto n = b_.add_child(Lnast_ntype::create_store());
    b_.lnast->add_child(n, Lnast_node::create_ref(std::string(name)));
    leaf(n, value);
  }

  void leaf(const Lnast_nid& parent, std::string_view v) { b_.add_value_child_pub(parent, v); }

  // Operand text of a driver pin (a name, or a literal).
  std::optional<std::string> operand(const hhds::Pin_class& d) {
    if (d.is_invalid()) {
      why = "unconnected operand";
      return std::nullopt;
    }
    if (d.is_const()) {
      // Unknown bits print as `?` (`0ub0?????`), the literal the front ends already emit. The text is
      // kept per constant: spelling a wide constant digit by digit at each of its uses was two fifths
      // of the whole lowering on minion.
      auto [it, fresh] = const_text_.try_emplace(d.get_class_index());
      if (fresh) {
        it->second = const_of(d).to_pyrope();
      }
      return it->second;
    }
    auto it = name_of_.find(d.get_class_index());
    if (it == name_of_.end()) {
      why = std::format("operand driven by a {} cell is used before it is defined (cycle or unsupported driver) [pin {}]",
                        Ntype::get_name(type_op_of(d.get_master_node())), static_cast<int>(d.get_port_id()));
      return std::nullopt;
    }
    return it->second;
  }

  // dest = op(operands...); returns the new tmp name typed by `result`.
  std::string emit(Lnast_ntype::Lnast_ntype_int op, const std::vector<std::string>& ops, const hhds::Pin_class& result, bool typed = true) {
    auto dst = b_.create_lnast_tmp();
    auto n = b_.add_child(op);
    b_.lnast->add_child(n, Lnast_node::create_ref(dst));
    for (const auto& o : ops) {
      leaf(n, o);
    }
    if (typed) {
      type_spec(dst, result);
    }
    return dst;
  }

  // A comparison yields a Bool in LNAST; the lgraph value is the integer 0/1, so
  // convert exactly as the slang front end does: `if c {t=1} else {t=0}`.
  std::string cmp_as_int(Lnast_ntype::Lnast_ntype_int op, const std::vector<std::string>& ops, const hhds::Pin_class& result) {
    const auto c = emit(op, ops, result, false);
    auto t = b_.create_lnast_tmp();
    auto n = b_.create_if_stmt(false);
    b_.add_if_cond(n, c);
    auto th = b_.add_if_stmts(n);
    b_.push_stmts(th);
    store_raw(t, "1");
    b_.pop_stmts();
    auto el = b_.add_if_stmts(n);
    b_.push_stmts(el);
    store_raw(t, "0");
    b_.pop_stmts();
    type_spec(t, result);
    return t;
  }

  bool lower_node(const hhds::Node_class& node);
  bool lower_flop_next(const Flop_rec& f);
  bool lower_sub(const hhds::Node_class& node);
  std::optional<std::string> check_of(const hhds::Node_class& node, std::string_view modname) const;
  static bool holds_check(const hhds::Graph& body);
  void emit_check(const std::string& marker, std::string cond);
  std::string trip_active_;  // loop body whose trips may be inactive: the variable that says this one is
  bool lower_cells();
  int inst_cnt_ = 0;

  // sim.warn_undefined names the source line of an undefined access (a division or remainder by
  // zero, a memory access outside its array). While a Src_scope is alive, every def-bearing LNAST
  // node emitted carries the line of `node` (Lnast::set_pending_srcid), so pass/lnast_llvm can name
  // it. Only those cells are stamped: resolving every node's span would slow the lowering of a big
  // design for nothing.
  class Src_scope {
  public:
    Src_scope(Lowering& l, const hhds::Node_class& node) : ln_(*l.b_.lnast) { ln_.set_pending_srcid(l.src_of(node)); }
    ~Src_scope() { ln_.set_pending_srcid(hhds::SourceId_invalid); }
    Src_scope(const Src_scope&) = delete;
    Src_scope& operator=(const Src_scope&) = delete;

  private:
    Lnast& ln_;
  };
  hhds::SourceId src_of(const hhds::Node_class& node) {
    if (node.is_invalid() || node.get_graph() == nullptr) {
      return hhds::SourceId_invalid;
    }
    auto ref = node.attr(hhds::attrs::srcid);
    if (!ref.has()) {
      return hhds::SourceId_invalid;
    }
    const auto sp = node.get_graph()->source_locator().resolve_span(ref.get());
    if (!sp.start_line || sp.file.empty()) {
      return hhds::SourceId_invalid;
    }
    return b_.lnast->source_locator().mint_line(sp.file, *sp.start_line);
  }
};

bool Lowering::lower_node(const hhds::Node_class& node) {
  using livehd::graph_util::get_driver_of_sink_name;
  const auto op = type_op_of(node);
  auto dpin = node.get_driver_pin(0);
  if (const auto nid = node.get_debug_nid(); skip_.contains(nid)) {
    for (const auto& o : node.out_sorted_pins()) {
      name_of_.insert_or_assign(o.get_class_index(), "0");  // never read: only the overlay cone consumes it
    }
    return true;
  } else if (auto ov = overlay_at_.find(nid); ov != overlay_at_.end()) {
    View_alias va;
    va.mem = ov->second.mem;
    va.ov = true;
    auto c = operand(ov->second.c);
    auto a = operand(ov->second.a);
    auto d = operand(ov->second.d);
    if (!c || !a || !d) {
      return false;
    }
    va.c = *c;
    va.a = *a;
    va.d = *d;
    view_alias_.insert_or_assign(dpin.get_class_index(), va);
    name_of_.insert_or_assign(dpin.get_class_index(), va.mem);
    return true;
  }

  auto all_inputs = [&]() -> std::optional<std::vector<std::string>> {
    std::vector<std::string> v;
    for (const auto& sink : node.inp_sorted_pins()) {
      auto o = operand(sink.get_driver_pin());
      if (!o) {
        return std::nullopt;
      }
      v.push_back(*o);
    }
    return v;
  };
  auto named = [&](std::string_view sink) { return operand(get_driver_of_sink_name(node, sink)); };

  std::string out;
  switch (op) {
    case Ntype_op::Sum: {
      std::vector<std::string> pos;
      std::vector<std::string> neg;
      for (const auto& sink : node.inp_sorted_pins()) {
        auto o = operand(sink.get_driver_pin());
        if (!o) {
          return false;
        }
        (Ntype::sink_bank(Ntype_op::Sum, sink.get_port_id()) == 0 ? pos : neg).push_back(*o);
      }
      if (pos.empty()) {
        pos.push_back("0");
      }
      std::string p = pos.size() == 1 ? pos[0] : emit(Lnast_ntype::create_plus(), pos, dpin, false);
      if (neg.empty()) {
        // plain sum: re-emit typed under the pin result
        out = pos.size() == 1 ? emit(Lnast_ntype::create_plus(), {p, "0"}, dpin) : p;
        if (pos.size() > 1) {
          type_spec(out, dpin);
        }
      } else {
        std::string m = neg.size() == 1 ? neg[0] : emit(Lnast_ntype::create_plus(), neg, dpin, false);
        out = emit(Lnast_ntype::create_minus(), {p, m}, dpin);
      }
      break;
    }
    case Ntype_op::And:
    case Ntype_op::Or :
    case Ntype_op::Xor: {
      auto v = all_inputs();
      if (!v) {
        return false;
      }
      out = emit(op == Ntype_op::And  ? Lnast_ntype::create_bit_and()
                 : op == Ntype_op::Or ? Lnast_ntype::create_bit_or()
                                      : Lnast_ntype::create_bit_xor(),
                 *v, dpin);
      break;
    }
    case Ntype_op::Mult: {
      auto factors = all_inputs();
      if (!factors || factors->empty()) {
        why = "multiply needs at least one factor";
        return false;
      }
      // The graph optimizer merges chains of multiplies into one node. Keep
      // intermediate products unbounded until the graph result is assigned.
      std::string product = factors->front();
      for (size_t i = 1; i < factors->size(); ++i) {
        product = emit(Lnast_ntype::create_mult(), {product, (*factors)[i]}, dpin, false);
      }
      out = factors->size() == 1 ? emit(Lnast_ntype::create_mult(), {product, "1"}, dpin) : product;
      if (factors->size() > 1) {
        type_spec(out, dpin);
      }
      break;
    }
    case Ntype_op::Div:
    case Ntype_op::Rem: {
      auto v = all_inputs();
      if (!v || v->size() != 2) {
        why = "div/rem arity";
        return false;
      }
      out = emit(op == Ntype_op::Div ? Lnast_ntype::create_div() : Lnast_ntype::create_mod(), *v, dpin);
      break;
    }
    case Ntype_op::Not: {
      auto a = named("a");
      if (!a) {
        return false;
      }
      // Unsigned result: the typed form flips exactly `bits` bits. Signed result:
      // the untyped form, LiveHD's unbounded `-a - 1`.
      if (is_unsign(dpin)) {
        out = emit(Lnast_ntype::create_bit_not(), {*a, std::to_string(bits_of(dpin))}, dpin);
      } else {
        out = emit(Lnast_ntype::create_bit_not(), {*a}, dpin);
      }
      break;
    }
    case Ntype_op::Concat: {
      const auto lanes = livehd::graph_util::concat_lanes(node);
      if (lanes.empty()) {
        why = "concat has malformed value/width pairs";
        return false;
      }
      std::vector<std::string> ops;
      ops.reserve(2 * lanes.size());
      for (const auto& lane : lanes) {
        auto value = operand(lane.value);
        if (!value) {
          return false;
        }
        ops.push_back(std::move(*value));
        // Width is integer metadata. The shared one-bit constant can also
        // drive a Boolean signal and print as "true" when used as a value.
        ops.push_back(std::to_string(lane.width));
      }
      out = emit(Lnast_ntype::create_concat(), ops, dpin);
      break;
    }
    case Ntype_op::SHL:
    case Ntype_op::SRA: {
      auto v = all_inputs();
      if (!v || v->size() != 2) {
        why = "shift arity";
        return false;
      }
      if (bits_of(dpin) <= 0) {
        // No proven result width (a shift of a constant 0 whose amount nothing bounds): the value is 0 for
        // every amount, and a shift statement without a type has nowhere to land.
        if ((*v)[0] == "0") {
          out = "0";
          break;
        }
      }
      out = emit(op == Ntype_op::SHL ? Lnast_ntype::create_shl() : Lnast_ntype::create_sra(), *v, dpin);
      break;
    }
    case Ntype_op::Sext: {
      auto a = named("a");
      auto pb = livehd::graph_util::get_driver_of_sink_name(node, "b");
      if (!a || !pb.is_const() || !const_of(pb).is_just_i64()) {
        why = why.empty() ? "sext with a non-constant width" : why;
        return false;
      }
      // The cell's `b` is the kept bit COUNT; LNAST sext takes the sign-bit POSITION.
      out = emit(Lnast_ntype::create_sext(), {*a, std::to_string(const_of(pb).to_just_i64() - 1)}, dpin);
      break;
    }
    case Ntype_op::Get_mask: {
      auto r = livehd::graph_util::bit_range(node);
      auto a = named("a");
      if (!r || !a) {
        why = why.empty() ? "get_mask without a constant range" : why;
        return false;
      }
      out = emit(Lnast_ntype::create_get_mask(), {*a, std::to_string(r->first), std::to_string(r->second)}, dpin);
      break;
    }
    case Ntype_op::Set_mask: {
      auto r = livehd::graph_util::bit_range(node);
      auto a = named("a");
      auto v = named("value");
      if (!r || !a || !v) {
        why = why.empty() ? "set_mask without a constant range" : why;
        return false;
      }
      out = emit(Lnast_ntype::create_set_mask(), {*a, *v, std::to_string(r->first), std::to_string(r->second)}, dpin);
      break;
    }
    case Ntype_op::LT:
    case Ntype_op::GT:
    case Ntype_op::EQ: {
      std::vector<std::string> lhs;
      std::vector<std::string> rhs;
      for (const auto& sink : node.inp_sorted_pins()) {
        auto o = operand(sink.get_driver_pin());
        if (!o) {
          return false;
        }
        if (op == Ntype_op::EQ || Ntype::get_sink_name(op, sink.get_port_id()) == "as") {
          lhs.push_back(*o);
        } else {
          rhs.push_back(*o);
        }
      }
      if (op == Ntype_op::EQ) {
        if (lhs.size() < 2) {
          why = "eq with fewer than two operands";
          return false;
        }
        if (lhs.size() == 2) {
          out = cmp_as_int(Lnast_ntype::create_eq(), lhs, dpin);
        } else {
          // n-ary equality: every operand equals the first (integer values, as the binary form compares them)
          std::vector<std::string> same;
          for (size_t i = 1; i < lhs.size(); ++i) {
            same.push_back(cmp_as_int(Lnast_ntype::create_eq(), {lhs[0], lhs[i]}, dpin));
          }
          out = emit(Lnast_ntype::create_bit_and(), same, dpin);
        }
      } else {
        if (lhs.empty() || rhs.empty()) {
          why = "compare without both sides";
          return false;
        }
        // n-ary: every left operand against every right one (`a < b && c < b` is one cell with {a, c} and {b})
        const auto cmp = op == Ntype_op::LT ? Lnast_ntype::create_lt() : Lnast_ntype::create_gt();
        if (lhs.size() == 1 && rhs.size() == 1) {
          out = cmp_as_int(cmp, {lhs[0], rhs[0]}, dpin);
        } else {
          std::vector<std::string> all;
          for (const auto& l : lhs) {
            for (const auto& r : rhs) {
              all.push_back(cmp_as_int(cmp, {l, r}, dpin));
            }
          }
          out = emit(Lnast_ntype::create_bit_and(), all, dpin);
        }
      }
      break;
    }
    case Ntype_op::Mux: {
      auto pins = node.inp_pins_snapshot();
      if (pins.size() != 3) {
        why = "mux with more than two data inputs";
        return false;
      }
      if (!arm_cells_.empty()
          && (arm_cells_.contains({node.get_class_index(), pins[1].get_port_id()}) || arm_cells_.contains({node.get_class_index(), pins[2].get_port_id()}))) {
        // nest_arms: an arm's own cells go inside its block, then the arm's value is read there.
        auto s = operand(pins[0].get_driver_pin());
        if (!s) {
          return false;
        }
        const auto sel = emit(Lnast_ntype::create_ne(), {*s, "0"}, dpin, false);
        out = b_.create_lnast_tmp();
        auto if_n = b_.create_if_stmt(false);
        b_.add_if_cond(if_n, sel);
        for (const int k : {2, 1}) {  // then = data 1, else = data 0
          auto arm = b_.add_if_stmts(if_n);
          b_.push_stmts(arm);
          if (!emit_arm(node, pins[k].get_port_id())) {
            b_.pop_stmts();
            return false;
          }
          auto d = operand(pins[k].get_driver_pin());
          if (!d) {
            b_.pop_stmts();
            return false;
          }
          store_raw(out, *d);
          b_.pop_stmts();
        }
        type_spec(out, dpin);
        break;
      }
      auto s = operand(pins[0].get_driver_pin());
      auto d0 = operand(pins[1].get_driver_pin());
      auto d1 = operand(pins[2].get_driver_pin());
      if (!s || !d0 || !d1) {
        return false;
      }
      const auto sel = std::make_optional(emit(Lnast_ntype::create_ne(), {*s, "0"}, dpin, false));  // an integer is not a condition
      out = b_.create_lnast_tmp();
      auto if_n = b_.create_if_stmt(false);
      b_.add_if_cond(if_n, *sel);
      auto t = b_.add_if_stmts(if_n);
      b_.push_stmts(t);
      store_raw(out, *d1);
      b_.pop_stmts();
      auto e = b_.add_if_stmts(if_n);
      b_.push_stmts(e);
      store_raw(out, *d0);
      b_.pop_stmts();
      type_spec(out, dpin);
      break;
    }
    case Ntype_op::Rxor    :
    case Ntype_op::Popcount: {
      // The cell reduces the low `b` bits of `a` (extension follows a's sign).
      auto a = named("a");
      if (!a) {
        return false;
      }
      int count = 0;
      try {
        count = livehd::graph_util::reduction_count(node);
      } catch (const std::exception&) {
        why = "Rxor/Popcount without a constant bit count";
        return false;
      }
      if (count == 0) {
        out = "0";
        name_of_.insert_or_assign(dpin.get_class_index(), out);
        return true;
      }
      const auto masked = emit(Lnast_ntype::create_get_mask(), {*a, "0", std::to_string(count)}, dpin, false);
      out = emit(op == Ntype_op::Rxor ? Lnast_ntype::create_red_xor() : Lnast_ntype::create_popcount(), {masked}, dpin);
      break;
    }
    case Ntype_op::Ror: {
      auto v = all_inputs();
      if (!v || v->empty()) {
        return false;
      }
      std::string acc = (*v)[0];
      if (v->size() > 1) {
        for (const auto& sink : node.inp_sorted_pins()) {
          if (!is_unsign(sink.get_driver_pin()) && !sink.get_driver_pin().is_const()) {
            why = "n-ary Ror over a signed operand (M1)";
            return false;
          }
        }
        acc = emit(Lnast_ntype::create_bit_or(), *v, dpin, false);
      }
      out = emit(Lnast_ntype::create_red_or(), {acc}, dpin);
      break;
    }
    case Ntype_op::Hotmux: {
      // Controls are one-bit, mutually exclusive; no arm hot => the fallback (0 when absent).
      const auto hm = livehd::graph_util::hotmux_inputs(node);
      std::string fb = "0";
      if (!hm.fallback.is_invalid()) {
        auto f = operand(hm.fallback);
        if (!f) {
          return false;
        }
        fb = *f;
      }
      // Arms that carry the same value are ONE arm on the OR of their controls (the controls are
      // exclusive, so the arms still are), and an arm that carries the fallback's value is the
      // fallback. minion decodes an "undefined when these collide" value as ~257 arms of one unknown
      // constant, about 15,000 times: one statement per arm was 3.8 million statements in one module.
      std::vector<std::pair<std::vector<std::string>, std::string>> groups;  // controls, value (first-use order)
      absl::flat_hash_map<std::string, size_t> group_of;
      hhds::Pin_class any_control;
      for (const auto& [control, value] : hm.arms) {
        auto c = operand(control);
        auto v = operand(value);
        if (!c || !v) {
          return false;
        }
        if (*v == fb) {
          continue;
        }
        any_control = control;
        auto [it, inserted] = group_of.try_emplace(*v, groups.size());
        if (inserted) {
          groups.emplace_back(std::vector<std::string>{}, *v);
        }
        groups[it->second].first.push_back(*c);
      }
      std::vector<std::pair<std::string, std::string>> arms;  // cond tmp, value
      for (auto& [controls, value] : groups) {
        const auto any = controls.size() == 1 ? controls.front() : emit(Lnast_ntype::create_bit_or(), controls, any_control, false);
        arms.emplace_back(emit(Lnast_ntype::create_ne(), {any, "0"}, any_control, false), value);
      }
      if (arms.empty()) {  // every arm is the fallback
        out = b_.create_lnast_tmp();
        store_raw(out, fb);
        type_spec(out, dpin);
        break;
      }
      out = b_.create_lnast_tmp();
      auto if_n = b_.create_if_stmt(true);
      for (const auto& [c, v] : arms) {
        b_.add_if_cond(if_n, c);
        auto t = b_.add_if_stmts(if_n);
        b_.push_stmts(t);
        store_raw(out, v);
        b_.pop_stmts();
      }
      auto e = b_.add_if_stmts(if_n);
      b_.push_stmts(e);
      store_raw(out, fb);
      b_.pop_stmts();
      type_spec(out, dpin);
      break;
    }
    case Ntype_op::Sub       : return lower_sub(node);
    case Ntype_op::Clock_cell: {
      // The front end's spelling of a clock gate (docs 07-typesystem "Clock and Reset"):
      // `Clock(clock_pin=clk, enable=en)`, `invert=true` for the active-low flavour.
      if (auto dv = get_driver_of_sink_name(node, "div");
          !dv.is_invalid() && !(dv.is_const() && const_of(dv).is_just_i64() && const_of(dv).to_just_i64() == 1)) {
        why = "clock cell with a divider";
        return false;
      }
      auto clk = named("clk_ref");
      if (!clk) {
        return false;
      }
      std::string en = "true";
      for (const auto* name : {"en", "clock_gate_optional_enable"}) {
        const auto e = get_driver_of_sink_name(node, name);
        if (e.is_invalid()) {
          continue;
        }
        auto o = operand(e);
        if (!o) {
          return false;
        }
        auto hot = emit(Lnast_ntype::create_ne(), {*o, "0"}, e, false);
        en = en == "true" ? hot : emit(Lnast_ntype::create_bit_and(), {en, hot}, dpin, false);
      }
      bool invert = false;
      if (auto iv = get_driver_of_sink_name(node, "invert"); iv.is_const()) {
        invert = !const_of(iv).is_known_false();
      }
      out = b_.create_lnast_tmp();
      auto call = b_.add_child(Lnast_ntype::create_func_call());
      b_.lnast->add_child(call, Lnast_node::create_ref(out));
      b_.lnast->add_child(call, Lnast_node::create_ref("Clock"));
      auto arg = [&](std::string_view key, std::string_view value) {
        auto st = b_.lnast->add_child(call, Lnast_ntype::create_store());
        b_.lnast->add_child(st, Lnast_node::create_ref(std::string(key)));
        leaf(st, value);
      };
      arg("clock_pin", *clk);
      arg("enable", en);
      if (invert) {
        arg("invert", "true");
      }
      break;
    }
    case Ntype_op::Flop :
    case Ntype_op::Latch:
    case Ntype_op::IO   : return true;  // handled by the caller
    default             : why = std::format("unsupported cell {}", Ntype::get_name(op)); return false;
  }
  name_of_.insert_or_assign(dpin.get_class_index(), out);
  return true;
}

// ---- Memory ----------------------------------------------------------------------------
// Supported: one clock, wensize 1, plain contents (no initial image / whole-array bus / reset),
// reads that see COMMITTED contents (fwd = undef = 0, the front end's `ordering "old"`).
// Decode a combinational array's per-read forwarding prefix (`rd_prefix`) from the cell's `fwd` matrix, and its
// write count. Row r (read ordinal), bit w (write ordinal): bit (r * n_wr + w). No matrix: every read sees every write.
bool Lowering::decode_array_rows(const hhds::Node_class& node, Mem_rec& m) {
  using livehd::graph_util::get_driver_of_sink_name;
  m.n_wr = 0;
  for (const auto& pt : m.ports) {
    m.n_wr += pt.kind == Ntype::Memory_rdport_write ? 1 : 0;
  }
  m.rd_prefix.assign(m.ports.size(), m.n_wr);
  if (auto fwd = get_driver_of_sink_name(node, "fwd"); !fwd.is_invalid()) {
    if (!fwd.is_const()) {
      why = "combinational array with a runtime forwarding matrix";
      return false;
    }
    return decode_fwd_rows(const_of(fwd), m.ports, m.n_wr, m.rd_prefix, "combinational array whose forwarding row is not a prefix of the writes");
  }
  return true;
}

// One (read x write) forwarding matrix, bit (r * n_wr + w) for read ordinal r and write ordinal w: each read
// port's row must be a prefix of the writes, and its length lands in `prefix[port index]` (write ports keep
// what the caller put there). A row that is not a prefix sets `why` to `not_prefix` and fails.
bool Lowering::decode_fwd_rows(const Dlop& mat, const std::vector<Mem_port>& ports, int n_wr, std::vector<int>& prefix, std::string_view not_prefix) {
  using livehd::graph_util::Memory_access;
  const auto accesses = livehd::graph_util::memory_accesses(
      ports, [](const auto& port) { return port.kind == Ntype::Memory_rdport_write ? Memory_access::write : Memory_access::read; });
  for (size_t ordinal = 0; ordinal < accesses.reads.size(); ++ordinal) {
    const auto pre = livehd::graph_util::Memory_forwarding_row(mat, n_wr, static_cast<int>(ordinal)).prefix();
    if (!pre) {
      why = std::string(not_prefix);
      return false;
    }
    prefix[accesses.reads[ordinal]] = *pre;
  }
  return true;
}

bool Lowering::declare_memory(const hhds::Node_class& node) {
  using livehd::graph_util::get_driver_of_sink_name;
  auto const_i64 = [&](std::string_view nm) -> std::optional<int64_t> {
    auto d = get_driver_of_sink_name(node, nm);
    if (d.is_invalid() || !d.is_const() || !const_of(d).is_just_i64()) {
      return std::nullopt;
    }
    return const_of(d).to_just_i64();
  };
  const bool is_array = const_i64("type").value_or(0) == Ntype::Memory_type_array;
  const bool array_based = is_array && !get_driver_of_sink_name(node, "update").is_invalid();  // `initial` is a reset bus then
  // Contents: only a ZERO image (the front end's scalar `initial` broadcasts to every entry),
  // optionally restored by `reset`.
  bool has_zero_image = false;
  std::string image_text;
  std::string image_file;
  if (auto i = get_driver_of_sink_name(node, "initial"); !i.is_invalid() && !array_based) {
    if (!i.is_const()) {
      why = "memory with a runtime initial image (M2)";
      return false;
    }
    if (const_of(i).is_known_zero()) {
      has_zero_image = true;
    } else {
      if (livehd::graph_util::memory_image_of(node)) {
        // A file preload is external state: the runtime reads the file at power-on (the same parser as the hardware).
        image_file = const_of(i).to_string();
        has_zero_image = true;
      } else if (!const_of(i).is_integer()) {
        why = "memory with a non-integer initial image (M2)";
        return false;
      } else {
        image_text = const_of(i).to_pyrope();
        has_zero_image = true;  // an image of any value: power-on contents and the reset reload
      }
    }
  }
  hhds::Pin_class reset_pin;
  if (auto r = get_driver_of_sink_name(node, "reset"); !r.is_invalid()) {
    reset_pin = r;
    if (!has_zero_image) {
      why = "memory reset without an initial image";
      return false;
    }
    if (!image_file.empty()) {
      why = "memory reset with a file preload image";
      return false;
    }
  }
  const auto wensize = const_i64("wensize").value_or(1);
  // Lane indices select bits of the enable operand, not a host integer.
  // The positive entry width and divisibility check below bound the count.
  if (wensize < 1) {
    why = "memory with an unsupported write-enable lane count";
    return false;
  }
  // `fwd` is a (read x write) forwarding MATRIX: wider than 64 bits it is not an i64, and reading it as
  // "absent" would silently turn a forwarding memory into an `old`-ordering one. Anything driven that is
  // not a constant zero is declined.
  // (A registered memory's `fwd` / `undef` rows are decoded once its ports are known, below.)
  // A combinational array (type 2, the front end's `mut a:[N]T`) has no committed state: its reads see
  // the cycle's base contents plus the writes before them in program order. It is lowered as a packed
  // bus (see Mem_rec::array), never as an `old`-ordering register memory.
  if (is_array) {
    if (!get_driver_of_sink_name(node, "reset").is_invalid() || !get_driver_of_sink_name(node, "update_enable").is_invalid()) {
      why = "combinational array with a reset or an update enable";
      return false;
    }
    if (wensize != 1) {
      why = "combinational array with byte-enable lanes";
      return false;
    }
  }
  const auto size = const_i64("size");
  const auto bits = const_i64("bits");
  if (!size || !bits || *size <= 0 || *bits <= 0) {
    why = "memory without constant size/bits";
    return false;
  }
  int n_ports = 0;
  for (const auto& sink : node.inp_sorted_pins()) {
    n_ports = std::max(n_ports, static_cast<int>(sink.get_port_id() / Ntype::Memory_port_stride) + 1);
  }
  Mem_rec m;
  m.node = node;
  m.name = livehd::sim_names::state(node);
  if (m.name.empty()) {
    m.name = std::format("__mem{}", mem_cnt_);
  }
  ++mem_cnt_;
  m.size = *size;
  m.bits = static_cast<int>(*bits);
  if (*bits % wensize != 0) {
    why = "memory whose width is not a multiple of its write-enable lanes";
    return false;
  }
  m.wensize = static_cast<int>(wensize);
  if (auto p = get_driver_of_sink_name(node, "posclk"); p.is_const()) {
    const auto v = const_of(p);
    if (v.is_just_i64() && v.to_just_i64() == Ntype::Memory_posclk_mixed) {
      why = "memory with mixed clock edges";
      return false;
    }
    m.negedge = v.is_known_false();
  }
  hhds::Pin_class clk;
  bool split_clocks = false;
  auto note_clock = [&](const hhds::Pin_class& c) {
    if (c.is_invalid()) {
      return;
    }
    if (clk.is_invalid()) {
      clk = c;
    } else if (clk.get_class_index() != c.get_class_index()) {
      split_clocks = true;
    }
  };
  note_clock(get_driver_of_sink_name(node, "clock_pin"));
  absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> outs;
  for (const auto& o : node.out_sorted_pins()) {
    outs.emplace(o.get_port_id(), o);
  }
  // A read port's data comes out of driver pin `n_write_ports + read_ordinal` (graph/cell.hpp, the convention every
  // consumer decodes), NOT the port's own index; a `type = sync` memory reads every read port through its register
  // whatever the port's own `rdport` says (cgen_sim: `p.rd && m.type == 1`).
  const bool sync_memory = const_i64("type").value_or(0) == Ntype::Memory_type_sync;
  std::vector<Mem_port> raw_ports;
  for (int i = 0; i < n_ports; ++i) {
    Mem_port pt;
    pt.block = i;
    auto rd = get_driver_of_sink_name(node, mem_sink(i, "rdport"));
    pt.kind = (!rd.is_invalid() && rd.is_const() && const_of(rd).is_just_i64()) ? static_cast<int>(const_of(rd).to_just_i64()) : 0;
    if (sync_memory && pt.kind != Ntype::Memory_rdport_write) {
      pt.kind = Ntype::Memory_rdport_sync;
    }
    pt.addr = get_driver_of_sink_name(node, mem_sink(i, "addr"));
    pt.en = get_driver_of_sink_name(node, mem_sink(i, "enable"));
    pt.din = get_driver_of_sink_name(node, mem_sink(i, "din"));
    pt.clock = get_driver_of_sink_name(node, mem_sink(i, "clock_pin"));
    if (i > 0) {
      note_clock(pt.clock);
    }
    if (pt.addr.is_invalid()) {
      if (pt.din.is_invalid() && pt.en.is_invalid()) {
        continue;  // a port number nothing connects (a gap between used ports): no access, nothing to lower
      }
      why = "memory port without an address";
      return false;
    }
    if (pt.kind == Ntype::Memory_rdport_write && pt.din.is_invalid()) {
      why = "memory write port without data";
      return false;
    }
    raw_ports.push_back(pt);
  }
  using livehd::graph_util::Memory_access;
  const auto accesses = livehd::graph_util::memory_accesses(
      raw_ports, [](const auto& port) { return port.kind == Ntype::Memory_rdport_write ? Memory_access::write : Memory_access::read; });
  const auto n_write_total = static_cast<int>(accesses.writes.size());
  for (size_t ordinal = 0; ordinal < accesses.reads.size(); ++ordinal) {
    auto& port = raw_ports[accesses.reads[ordinal]];
    if (auto it = outs.find(livehd::graph_util::memory_read_output(n_write_total, static_cast<int>(ordinal))); it != outs.end()) {
      port.out = it->second;
      m.uns = is_unsign(port.out);
    }
  }
  m.ports = std::move(raw_ports);
  m.clock = clk;
  if (split_clocks) {
    bool inputs_only = livehd::graph_util::is_graph_input_pin(clk);
    for (const auto& pt : m.ports) {
      inputs_only = inputs_only && (pt.clock.is_invalid() || livehd::graph_util::is_graph_input_pin(pt.clock));
    }
    if (!inputs_only) {
      why = "memory ports on different clocks (M2)";
      return false;
    }
    if (!reset_pin.is_invalid()) {
      why = "memory reset with ports on different clocks";
      return false;
    }
  }
  if (auto it = outs.find(Ntype::Memory_readall_pid); it != outs.end()) {
    m.read_all = it->second;
  }
  m.update = get_driver_of_sink_name(node, "update");
  m.update_en = get_driver_of_sink_name(node, "update_enable");
  m.has_zero_image = has_zero_image;
  m.image_text = std::move(image_text);
  m.image_file = std::move(image_file);
  m.reset = reset_pin;
  m.async_reset = node.attr(livehd::attrs::memory_async_reset).has();
  if (!is_array) {
    // Ordering rows. Bit (r * n_wr + w): read ordinal r, write ordinal w. A `fwd` row is a prefix of the
    // writes whose new data the read sees on a collision; an `undef` (ordering none) collision is a
    // don't-care, read as the committed value; both at once has no ordering spelling.
    const Dlop* fwd_mat = nullptr;
    const Dlop* undef_mat = nullptr;
    if (auto d = get_driver_of_sink_name(node, "fwd"); !d.is_invalid() && !(d.is_const() && const_of(d).is_known_zero())) {
      if (!d.is_const()) {
        why = "memory with a runtime forwarding matrix";
        return false;
      }
      fwd_mat = &const_of(d);
    }
    if (auto d = get_driver_of_sink_name(node, "undef"); !d.is_invalid() && !(d.is_const() && const_of(d).is_known_zero())) {
      if (!d.is_const()) {
        why = "memory with a runtime undefined-collision matrix";
        return false;
      }
      undef_mat = &const_of(d);
    }
    if (fwd_mat != nullptr && undef_mat != nullptr) {
      why = "memory driving both the forwarding and the undefined-collision matrix";
      return false;
    }
    if (fwd_mat != nullptr && split_clocks) {
      why = "memory forwarding with ports on different clocks";
      return false;
    }
    if (undef_mat != nullptr) {
      for (size_t r = 0; r < accesses.reads.size(); ++r) {
        const livehd::graph_util::Memory_forwarding_row row(*undef_mat, n_write_total, static_cast<int>(r));
        for (size_t w = 0; w < accesses.writes.size(); ++w) {
          if (row.selects(static_cast<int>(w))) {
            m.never_meet.emplace_back(accesses.reads[r], accesses.writes[w]);
          }
        }
      }
    }
    if (fwd_mat != nullptr) {
      m.fwd_prefix.assign(m.ports.size(), 0);
      if (!decode_fwd_rows(*fwd_mat, m.ports, n_write_total, m.fwd_prefix, "memory whose forwarding row is not a prefix of its write ports")) {
        return false;
      }
    }
  }
  if (is_array) {
    for (const auto& pt : m.ports) {
      if (pt.kind == Ntype::Memory_rdport_sync) {
        why = "combinational array with a synchronous read port";
        return false;
      }
    }
    m.array = true;
    if (!decode_array_rows(node, m)) {
      return false;
    }
    mems_.push_back(std::move(m));
    return true;  // no declaration: the bus is the storage
  }
  // declare + clock attrs, exactly the front end's spelling
  auto ord = b_.add_child(Lnast_ntype::create_attr_set());
  b_.lnast->add_child(ord, Lnast_node::create_ref(m.name));
  b_.lnast->add_child(ord, Lnast_node::create_const("ordering"));
  b_.lnast->add_child(ord, Lnast_node::create_const("\"old\""));
  auto d = b_.add_child(Lnast_ntype::create_declare());
  b_.lnast->add_child(d, Lnast_node::create_ref(m.name));
  auto arr = b_.lnast->add_child(d, Lnast_ntype::create_comp_type_array());
  add_type(arr, m.bits, m.uns);
  b_.lnast->add_child(arr, Lnast_node::create_const(std::format("[{}]", m.size)));
  b_.lnast->add_child(d, Lnast_node::create_const("reg"));
  b_.lnast->add_child(d, Lnast_node::create_const("nil"));
  // sync read ports are registers named after the memory, by their slot: the index in m.ports, which
  // skips a port block without an address (sim_names::memory_port_slot)
  for (size_t i = 0; i < m.ports.size(); ++i) {
    auto& pt = m.ports[i];
    if (pt.kind != Ntype::Memory_rdport_sync || pt.out.is_invalid()) {
      continue;
    }
    pt.rd_reg = livehd::sim_names::sync_read(m.name, i);
    b_.create_declare_stmts(pt.rd_reg, "reg", max_str(m.bits, m.uns), min_str(m.bits, m.uns), "nil");
    name_of_.insert_or_assign(pt.out.get_class_index(), pt.rd_reg);
  }
  mems_.push_back(std::move(m));
  return true;
}

// A typed temp: dst = op(ops...) with a `bits`-wide unsigned type_spec.
std::string Lowering::typed_tmp(Lnast_ntype::Lnast_ntype_int op, const std::vector<std::string>& ops, int64_t bits) {
  auto dst = b_.create_lnast_tmp();
  auto n = b_.add_child(op);
  b_.lnast->add_child(n, Lnast_node::create_ref(dst));
  for (const auto& o : ops) {
    leaf(n, o);
  }
  auto ts = b_.add_child(Lnast_ntype::create_type_spec());
  b_.lnast->add_child(ts, Lnast_node::create_ref(dst));
  add_type(ts, static_cast<int>(bits), true);
  return dst;
}

// The packed bus `cur` (size*bits wide, entry 0 low) after write port `pt`. An entry write is spelled
// as the front end spells `x#[p..+W] = v` at a position that is not a constant --
// (x & ((1 << p) - 1)) | (((x >> p) with its low W bits replaced) << p), cut to x's width -- which the
// native back end recognizes and turns into one store. A write whose address is outside the array
// changes nothing (the shifted-out mask is empty).
std::optional<std::string> Lowering::bus_after_write(const Mem_rec& m, const std::string& cur, const Mem_port& pt) {
  const int64_t total = m.size * m.bits;
  const auto typed = [&](Lnast_ntype::Lnast_ntype_int op, const std::vector<std::string>& ops, int64_t bits) { return typed_tmp(op, ops, bits); };
  int position_bits = 1;
  while ((int64_t{1} << position_bits) <= total) {
    ++position_bits;
  }
  auto a = operand(pt.addr);
  auto d = operand(pt.din);
  if (!a || !d) {
    return std::nullopt;
  }
  const auto at = typed(Lnast_ntype::create_mult(), {*a, std::to_string(m.bits)}, position_bits);
  const auto down = typed(Lnast_ntype::create_sra(), {cur, at}, total);
  std::string value = *d;
  if (!pt.en.is_invalid() && !(pt.en.is_const() && const_of(pt.en).is_just_i64() && const_of(pt.en).to_just_i64() != 0)) {
    // a write that may not happen stores the entry's own value back
    auto en = operand(pt.en);
    if (!en) {
      return std::nullopt;
    }
    const auto old = typed(Lnast_ntype::create_bit_and(), {down, std::string(Dlop::get_mask_value(m.bits)->to_pyrope())}, m.bits);
    const auto cnd = emit(Lnast_ntype::create_ne(), {*en, "0"}, pt.en, false);
    value = b_.create_lnast_tmp();
    auto n = b_.create_if_stmt(false);
    b_.add_if_cond(n, cnd);
    auto th = b_.add_if_stmts(n);
    b_.push_stmts(th);
    store_raw(value, *d);
    b_.pop_stmts();
    auto el = b_.add_if_stmts(n);
    b_.push_stmts(el);
    store_raw(value, old);
    b_.pop_stmts();
    auto ts = b_.add_child(Lnast_ntype::create_type_spec());
    b_.lnast->add_child(ts, Lnast_node::create_ref(value));
    add_type(ts, m.bits, true);
  }
  const auto one = typed(Lnast_ntype::create_shl(), {"1", at}, total);
  const auto low = typed(Lnast_ntype::create_minus(), {one, "1"}, total);
  const auto kept = typed(Lnast_ntype::create_bit_and(), {cur, low}, total);
  const auto fill = typed(Lnast_ntype::create_set_mask(), {down, value, "0", std::to_string(m.bits)}, total);
  const auto up = typed(Lnast_ntype::create_shl(), {fill, at}, 2 * total);
  const auto cut = typed(Lnast_ntype::create_get_mask(), {up, "0", std::to_string(total)}, total);
  return typed(Lnast_ntype::create_bit_or(), {kept, cut}, total);
}

// A combinational array's bus after its first `writes` write ports (program order); `chain` caches it.
std::optional<std::string> Lowering::array_bus(const Mem_rec& m, int writes) {
  if (m.chain.empty()) {
    std::string base;
    if (!m.update.is_invalid()) {
      auto u = operand(m.update);
      if (!u) {
        return std::nullopt;
      }
      base = *u;
    } else if (!m.image_text.empty()) {
      base = m.image_text;
    } else {
      base = "0";
    }
    m.chain.push_back(base);
  }
  while (static_cast<int>(m.chain.size()) <= writes) {
    int seen = 0;
    const Mem_port* next = nullptr;
    for (const auto& pt : m.ports) {
      if (pt.kind != Ntype::Memory_rdport_write) {
        continue;
      }
      if (seen++ == static_cast<int>(m.chain.size()) - 1) {
        next = &pt;
        break;
      }
    }
    if (next == nullptr) {
      return std::nullopt;
    }
    auto out = bus_after_write(m, m.chain.back(), *next);
    if (!out) {
      return std::nullopt;
    }
    m.chain.push_back(*out);
  }
  return m.chain[static_cast<size_t>(writes)];
}

// read_all: every entry, MSB first (entry size-1 .. entry 0), as one concat.
bool Lowering::lower_read_all(const Mem_rec& m) {
  if (m.array) {
    auto bus = array_bus(m, m.n_wr);
    if (!bus) {
      return false;
    }
    name_of_.insert_or_assign(m.read_all.get_class_index(), *bus);
    return true;
  }
  if (m.view) {
    // A loop-body array: the packed value it was handed, with each write applied in port order.
    auto bus = operand(m.bus);
    if (!bus) {
      return false;
    }
    std::string cur = *bus;
    for (const auto& pt : m.ports) {
      if (pt.kind != Ntype::Memory_rdport_write) {
        continue;
      }
      auto next = bus_after_write(m, cur, pt);
      if (!next) {
        return false;
      }
      cur = *next;
    }
    name_of_.insert_or_assign(m.read_all.get_class_index(), cur);
    return true;
  }
  if (view_only(m.read_all)) {
    // Only compact-loop bodies read this bus, and they read entries of the memory itself: no packed copy.
    view_alias_.insert_or_assign(m.read_all.get_class_index(), View_alias{m.name});
    name_of_.insert_or_assign(m.read_all.get_class_index(), m.name);
    return true;
  }
  std::vector<std::string> lanes;
  for (int64_t i = m.size - 1; i >= 0; --i) {
    auto t = b_.create_lnast_tmp();
    auto g = b_.add_child(Lnast_ntype::create_tuple_get());
    b_.lnast->add_child(g, Lnast_node::create_ref(t));
    b_.lnast->add_child(g, Lnast_node::create_ref(m.name));
    leaf(g, std::to_string(i));
    lanes.push_back(t);
    lanes.push_back(std::to_string(m.bits));
  }
  const auto out = emit(Lnast_ntype::create_concat(), lanes, m.read_all);
  name_of_.insert_or_assign(m.read_all.get_class_index(), out);
  return true;
}

// `committed` (the entry read from the stored contents) with this cycle's writes forwarded: for the first
// fwd_prefix[port] write ports in order, `if (enable && write_addr == addr) value = din`. Later ports win.
std::optional<std::string> Lowering::forward_writes(const Mem_rec& m, size_t port, const std::string& committed, const std::string& addr) {
  if (m.fwd_prefix.empty() || m.fwd_prefix[port] <= 0) {
    return committed;
  }
  std::string cur = committed;
  int seen = 0;
  for (const auto& wp : m.ports) {
    if (wp.kind != Ntype::Memory_rdport_write) {
      continue;
    }
    if (seen++ >= m.fwd_prefix[port]) {
      break;
    }
    if (!may_forward(m.ports[port], wp)) {
      continue;
    }
    auto wa = operand(wp.addr);
    auto wd = operand(wp.din);
    if (!wa || !wd) {
      return std::nullopt;
    }
    std::string hit = cmp_as_int(Lnast_ntype::create_eq(), {addr, *wa}, wp.addr);
    if (m.wensize > 1) {
      // Byte/bit lanes: on an address match, each lane the colliding write enables takes its data; the
      // other lanes keep the value so far.
      const int lane_bits = m.bits / m.wensize;
      const auto merged = std::format("__fwdlane{}", wlane_cnt_++);  // mutable: a %tmp is single-assignment
      store_raw(merged, cur);
      std::string en_all;
      if (!wp.en.is_invalid()) {
        auto we = operand(wp.en);
        if (!we) {
          return std::nullopt;
        }
        en_all = *we;
      }
      for (int j = 0; j < m.wensize; ++j) {
        std::string both = hit;
        if (!en_all.empty()) {
          const auto lane_en = b_.create_get_mask_stmts(en_all, std::to_string(j), std::to_string(j + 1));
          both = emit(Lnast_ntype::create_bit_and(), {hit, lane_en}, wp.addr);
        }
        const auto lane_cnd = emit(Lnast_ntype::create_ne(), {both, "0"}, wp.addr, false);
        auto n = b_.create_if_stmt(false);
        b_.add_if_cond(n, lane_cnd);
        auto th = b_.add_if_stmts(n);
        b_.push_stmts(th);
        const auto lane = b_.create_get_mask_stmts(*wd, std::to_string(j * lane_bits), std::to_string((j + 1) * lane_bits));
        b_.create_set_mask_stmts(merged, lane, std::to_string(j * lane_bits), std::to_string((j + 1) * lane_bits));
        b_.pop_stmts();
      }
      const auto next = b_.create_lnast_tmp();
      store_raw(next, merged);
      auto ts = b_.add_child(Lnast_ntype::create_type_spec());
      b_.lnast->add_child(ts, Lnast_node::create_ref(next));
      add_type(ts, m.bits, m.uns);
      cur = next;
      continue;
    }
    if (!wp.en.is_invalid() && !(wp.en.is_const() && const_of(wp.en).is_just_i64() && const_of(wp.en).to_just_i64() != 0)) {
      auto we = operand(wp.en);
      if (!we) {
        return std::nullopt;
      }
      const auto en_i = cmp_as_int(Lnast_ntype::create_ne(), {*we, "0"}, wp.addr);
      hit = emit(Lnast_ntype::create_bit_and(), {hit, en_i}, wp.addr);
    }
    const auto cnd = emit(Lnast_ntype::create_ne(), {hit, "0"}, wp.addr, false);
    const auto next = b_.create_lnast_tmp();
    auto n = b_.create_if_stmt(false);
    b_.add_if_cond(n, cnd);
    auto th = b_.add_if_stmts(n);
    b_.push_stmts(th);
    store_raw(next, *wd);
    b_.pop_stmts();
    auto el = b_.add_if_stmts(n);
    b_.push_stmts(el);
    store_raw(next, cur);
    b_.pop_stmts();
    auto ts = b_.add_child(Lnast_ntype::create_type_spec());
    b_.lnast->add_child(ts, Lnast_node::create_ref(next));
    add_type(ts, m.bits, m.uns);
    cur = next;
  }
  return cur;
}

bool Lowering::lower_async_read(const Mem_rec& m, size_t port) {
  const auto& pt = m.ports[port];
  auto a = operand(pt.addr);
  if (!a) {
    return false;
  }
  if (m.array) {
    // entry = (bus after the writes this read sees >> addr * bits) & mask; an address past the array
    // shifts everything out and reads 0
    auto bus = array_bus(m, m.rd_prefix[port]);
    if (!bus) {
      return false;
    }
    const int64_t total = m.size * m.bits;
    int position_bits = 1;
    while ((int64_t{1} << position_bits) <= total) {
      ++position_bits;
    }
    const auto at = typed_tmp(Lnast_ntype::create_mult(), {*a, std::to_string(m.bits)}, position_bits);
    const auto down = typed_tmp(Lnast_ntype::create_sra(), {*bus, at}, total);
    const auto mask = std::string(Dlop::get_mask_value(m.bits)->to_pyrope());
    if (!m.uns) {
      // signed entries: the bus holds their two's complement bits; take the low `bits` and extend the sign
      const auto low = typed_tmp(Lnast_ntype::create_bit_and(), {down, mask}, m.bits);
      const auto v = emit(Lnast_ntype::create_sext(), {low, std::to_string(m.bits - 1)}, pt.out);
      name_of_.insert_or_assign(pt.out.get_class_index(), v);
      return true;
    }
    const auto v = emit(Lnast_ntype::create_bit_and(), std::vector<std::string>{down, mask}, pt.out);
    name_of_.insert_or_assign(pt.out.get_class_index(), v);
    return true;
  }
  if (m.view && m.name.empty()) {
    // An array view of a packed bus that is a real value: entry = (bus >> addr * bits) & mask.
    auto bus = operand(m.bus);
    if (!bus) {
      return false;
    }
    const auto off = emit(Lnast_ntype::create_mult(), {*a, std::to_string(m.bits)}, pt.addr, false);
    // The bus pin may carry no proven width (a loop-carried constant): the array's own size*bits types it.
    const auto sh
        = bits_of(m.bus) > 0 ? emit(Lnast_ntype::create_sra(), {*bus, off}, m.bus) : typed_tmp(Lnast_ntype::create_sra(), {*bus, off}, m.size * m.bits);
    const auto v = emit(Lnast_ntype::create_bit_and(), std::vector<std::string>{sh, std::string(Dlop::get_mask_value(m.bits)->to_pyrope())}, pt.out);
    name_of_.insert_or_assign(pt.out.get_class_index(), v);
    return true;
  }
  auto t = b_.create_lnast_tmp();
  auto g = b_.add_child(Lnast_ntype::create_tuple_get());
  b_.lnast->add_child(g, Lnast_node::create_ref(t));
  b_.lnast->add_child(g, Lnast_node::create_ref(m.name));
  leaf(g, *a);
  type_spec(t, pt.out);
  if (m.view && m.alias.ov) {
    // this cycle's write is visible: entry == a && c ? d : committed entry
    const auto hit = cmp_as_int(Lnast_ntype::create_eq(), {*a, m.alias.a}, pt.addr);
    const auto en = emit(Lnast_ntype::create_bit_and(), {hit, m.alias.c}, pt.addr);
    const auto cnd = emit(Lnast_ntype::create_ne(), {en, "0"}, pt.addr, false);
    const auto r = b_.create_lnast_tmp();
    auto n = b_.create_if_stmt(false);
    b_.add_if_cond(n, cnd);
    auto th = b_.add_if_stmts(n);
    b_.push_stmts(th);
    store_raw(r, m.alias.d);
    b_.pop_stmts();
    auto el = b_.add_if_stmts(n);
    b_.push_stmts(el);
    store_raw(r, t);
    b_.pop_stmts();
    type_spec(r, pt.out);
    name_of_.insert_or_assign(pt.out.get_class_index(), r);
    return true;
  }
  if (auto fw = forward_writes(m, port, t, *a); fw) {
    name_of_.insert_or_assign(pt.out.get_class_index(), *fw);
    return true;
  }
  return false;
}

// Writes (program order = port order) and the loads of the sync-read registers.
bool Lowering::lower_memory_tail(const Mem_rec& m) {
  if (m.array) {
    return true;  // the bus chain already applied every write
  }
  auto attr = [&](const std::string& target, std::string_view key, std::string_view value) {
    auto n = b_.add_child(Lnast_ntype::create_attr_set());
    b_.lnast->add_child(n, Lnast_node::create_ref(target));
    b_.lnast->add_child(n, Lnast_node::create_const(std::string(key)));
    b_.add_value_child_pub(n, value);
  };
  std::string clock_op;
  if (!m.clock.is_invalid()) {
    auto c = operand(m.clock);
    if (!c) {
      return false;
    }
    clock_op = *c;
    attr(m.name, "__store_clock_pin", clock_op);
  }
  if (m.negedge) {
    attr(m.name, "__store_posclk", "false");
  } else {
    attr(m.name, "__store_posclk", "true");
  }
  if (m.has_zero_image) {
    // `initial` is the PACKED contents, entry 0 in the low bits (04b-attributes.md): tolg reads it so,
    // and so does lnast_llvm (a non-zero one is the memory's image).
    attr(m.name, "initial", m.image_text.empty() ? std::string{"0"} : m.image_text);
    if (!m.image_file.empty()) {
      attr(m.name, "initial_file", m.image_file);
    }
    if (m.reset.is_invalid()) {
      attr(m.name, "reset_pin", "false");  // power-on contents only
    } else {
      auto r = operand(m.reset);
      if (!r) {
        return false;
      }
      attr(m.name, "reset_pin", *r);
      attr(m.name, "negreset", "false");
      attr(m.name, "sync", m.async_reset ? "false" : "true");
    }
  }
  auto gated = [&](const hhds::Pin_class& en, const auto& body) {
    if (en.is_invalid() || (en.is_const() && !const_of(en).is_known_false())) {
      body();
      return true;
    }
    auto o = operand(en);
    if (!o) {
      return false;
    }
    const auto c = emit(Lnast_ntype::create_ne(), {*o, "0"}, en, false);
    auto n = b_.create_if_stmt(false);
    b_.add_if_cond(n, c);
    auto th = b_.add_if_stmts(n);
    b_.push_stmts(th);
    body();
    b_.pop_stmts();
    return true;
  };
  // Whole-array update first (the per-port writes commit after it), spelled as the front end does:
  // set_mask(mem, mem, bus, 0, size*bits) under the optional enable.
  if (!m.update.is_invalid()) {
    auto u = operand(m.update);
    if (!u) {
      return false;
    }
    if (!gated(m.update_en, [&] {
          auto n = b_.add_child(Lnast_ntype::create_set_mask());
          b_.lnast->add_child(n, Lnast_node::create_ref(m.name));
          b_.lnast->add_child(n, Lnast_node::create_ref(m.name));
          leaf(n, *u);
          leaf(n, "0");
          leaf(n, std::to_string(m.size * m.bits));
        })) {
      return false;
    }
  }
  std::string store_clock = clock_op;
  for (size_t port_i = 0; port_i < m.ports.size(); ++port_i) {
    const auto& pt = m.ports[port_i];
    if (pt.kind == Ntype::Memory_rdport_write) {
      auto a = operand(pt.addr);
      auto d = operand(pt.din);
      auto k = port_clock(m, pt);
      if (!a || !d || !k) {
        return false;
      }
      if (*k != store_clock) {
        attr(m.name, "__store_clock_pin", *k);
        store_clock = *k;
      }
      std::optional<std::string> en_op;
      if (m.wensize > 1) {
        if (pt.en.is_invalid()) {
          why = "memory with write-enable lanes but no enable";
          return false;
        }
        en_op = operand(pt.en);
        if (!en_op) {
          return false;
        }
      }
      if (!gated(pt.en, [&] {
            if (m.wensize == 1) {
              auto st = b_.add_child(Lnast_ntype::create_store());
              b_.lnast->add_child(st, Lnast_node::create_ref(m.name));
              leaf(st, *a);
              leaf(st, *d);
              return;
            }
            // Per-lane write: start from the entry as it is, replace each enabled lane, store back.
            const int lane_bits = m.bits / m.wensize;
            auto old_t = b_.create_lnast_tmp();
            auto g = b_.add_child(Lnast_ntype::create_tuple_get());
            b_.lnast->add_child(g, Lnast_node::create_ref(old_t));
            b_.lnast->add_child(g, Lnast_node::create_ref(m.name));
            leaf(g, *a);
            const auto merged = std::format("__wlane{}", wlane_cnt_++);  // mutable: a %tmp is single-assignment
            store_raw(merged, old_t);
            for (int j = 0; j < m.wensize; ++j) {
              const auto lane_en = b_.create_get_mask_stmts(*en_op, std::to_string(j), std::to_string(j + 1));
              auto c = b_.create_lnast_tmp();
              auto ne = b_.add_child(Lnast_ntype::create_ne());
              b_.lnast->add_child(ne, Lnast_node::create_ref(c));
              b_.lnast->add_child(ne, Lnast_node::create_ref(lane_en));
              leaf(ne, "0");
              auto n = b_.create_if_stmt(false);
              b_.add_if_cond(n, c);
              auto th = b_.add_if_stmts(n);
              b_.push_stmts(th);
              const auto lane = b_.create_get_mask_stmts(*d, std::to_string(j * lane_bits), std::to_string((j + 1) * lane_bits));
              b_.create_set_mask_stmts(merged, lane, std::to_string(j * lane_bits), std::to_string((j + 1) * lane_bits));
              b_.pop_stmts();
            }
            auto st = b_.add_child(Lnast_ntype::create_store());
            b_.lnast->add_child(st, Lnast_node::create_ref(m.name));
            leaf(st, *a);
            leaf(st, merged);
          })) {
        return false;
      }
    } else if (pt.kind == Ntype::Memory_rdport_sync && !pt.rd_reg.empty()) {
      auto a = operand(pt.addr);
      auto k = port_clock(m, pt);
      if (!a || !k) {
        return false;
      }
      if (!k->empty()) {
        attr(pt.rd_reg, "clock_pin", *k);
      }
      if (m.negedge) {
        attr(pt.rd_reg, "posclk", "false");
      }
      bool forward_failed = false;
      if (!gated(pt.en,
                 [&] {
                   auto t = b_.create_lnast_tmp();
                   auto g = b_.add_child(Lnast_ntype::create_tuple_get());
                   b_.lnast->add_child(g, Lnast_node::create_ref(t));
                   b_.lnast->add_child(g, Lnast_node::create_ref(m.name));
                   leaf(g, *a);
                   if (auto fw = forward_writes(m, port_i, t, *a); fw) {
                     store_raw(pt.rd_reg, *fw);
                   } else {
                     forward_failed = true;
                   }
                 })
          || forward_failed) {
        return false;
      }
    }
  }
  return !root_->sim_markers || mark_collisions(m, std::move(store_clock));
}

// The clock of one port (empty: the default clock); the memory's unless the port has its own.
std::optional<std::string> Lowering::port_clock(const Mem_rec& m, const Mem_port& pt) {
  const auto& clock = pt.clock.is_invalid() ? m.clock : pt.clock;
  return clock.is_invalid() ? std::optional<std::string>{std::in_place} : operand(clock);
}

// One marker per read port that must not meet a write, and per clock of those writes: `cond` holds while
// the read is idle or no write it is paired with is enabled at its address. `store_clock` is the
// memory's current `__store_clock_pin`, which gates the marker like a write.
bool Lowering::mark_collisions(const Mem_rec& m, std::string store_clock) {
  const auto never = [](const hhds::Pin_class& en) { return !en.is_invalid() && en.is_const() && const_of(en).is_known_false(); };
  livehd::graph_util::Memory_port_sources sources;
  if (const auto attr = m.node.attr(livehd::attrs::memory_port_src); !m.never_meet.empty() && attr.has()) {
    sources = livehd::graph_util::Memory_port_sources::parse(attr.get());
  }
  // `hit` while the port enable `en` (a condition, or one bit per lane) is on.
  const auto while_enabled = [&](const std::string& hit, const hhds::Pin_class& en) -> std::optional<std::string> {
    if (en.is_invalid() || en.is_const()) {
      return hit;
    }
    const auto on = operand(en);
    if (!on) {
      return std::nullopt;
    }
    return typed_tmp(Lnast_ntype::create_bit_and(), {hit, cmp_as_int(Lnast_ntype::create_ne(), {*on, "0"}, en)}, 1);
  };
  for (size_t k = 0; k < m.never_meet.size();) {
    const auto read = m.never_meet[k].first;
    const auto& rp = m.ports[read];
    const auto ra = operand(rp.addr);
    if (!ra) {
      return false;
    }
    std::vector<std::pair<std::string, std::string>> met_by_clock;
    for (; k < m.never_meet.size() && m.never_meet[k].first == read; ++k) {
      const auto& wp = m.ports[m.never_meet[k].second];
      if (never(rp.en) || never(wp.en)) {
        continue;
      }
      const auto wa = operand(wp.addr);
      const auto wk = port_clock(m, wp);
      if (!wa || !wk) {
        return false;
      }
      const auto hit = while_enabled(cmp_as_int(Lnast_ntype::create_eq(), {*ra, *wa}, wp.addr), wp.en);
      if (!hit) {
        return false;
      }
      if (const auto it = std::ranges::find(met_by_clock, *wk, &std::pair<std::string, std::string>::first); it != met_by_clock.end()) {
        it->second = typed_tmp(Lnast_ntype::create_bit_or(), {it->second, *hit}, 1);
      } else {
        met_by_clock.emplace_back(*wk, *hit);
      }
    }
    std::string where = m.name;
    if (const auto& sites = sources.of(rp.block); !sites.empty()) {
      where = std::format("{}:{}", sites.front().file, sites.front().line);
    } else if (const auto src = src_of(m.node); src != hhds::SourceId_invalid) {
      const auto span = b_.lnast->source_locator().resolve_span(src);
      where = std::format("{}:{}", span.file, *span.start_line);
    }
    for (const auto& [clock, met] : met_by_clock) {
      const auto hit = while_enabled(met, rp.en);
      if (!hit) {
        return false;
      }
      std::vector<std::pair<std::string_view, std::string>> args{
          {"cond", cmp_as_int(Lnast_ntype::create_eq(), {*hit, "0"}, rp.addr)},
          {"memory", m.name}
      };
      if (rp.kind == Ntype::Memory_rdport_sync) {
        const auto rk = port_clock(m, rp);
        if (!rk) {
          return false;
        }
        if (!rk->empty() && *rk != clock) {
          args.emplace_back("clock", *rk);
        }
      }
      if (clock != store_clock) {
        const auto n = b_.add_child(Lnast_ntype::create_attr_set());
        b_.lnast->add_child(n, Lnast_node::create_ref(m.name));
        b_.lnast->add_child(n, Lnast_node::create_const("__store_clock_pin"));
        b_.add_value_child_pub(n, clock);
        store_clock = clock;
      }
      const auto call = b_.add_child(Lnast_ntype::create_func_call());
      b_.lnast->add_child(
          call, Lnast_node::create_ref(std::format("{}{} (`{}` is read at an address it writes in the same cycle)\x1f{}",
                                                   livehd::graph_util::lgundef_name_prefix, livehd::graph_util::lgundef_memory_collision, m.name, where)));
      b_.lnast->add_child(call, Lnast_node::create_ref(std::string(livehd::graph_util::lgundef_module_name)));
      for (const auto& [port, value] : args) {
        const auto st = b_.lnast->add_child(call, Lnast_ntype::create_store());
        b_.lnast->add_child(st, Lnast_node::create_ref(port));
        b_.lnast->add_child(st, Lnast_node::create_ref(value));
      }
    }
  }
  return true;
}

// Recognizes the whole-array bus the front end builds for `if c { mem[a] = d }` seen by a loop in the
// same cycle:  mux(c, R, (R & ~(M << K)) | (M & (d << K)))  with R = read_all(mem), M = (2^bits-1) <<
// shifted by K = a << log2(bits). Anything else (or any cell of it read elsewhere) is left alone.
void Lowering::find_overlays() {
  auto drivers = [](const hhds::Node_class& n) {
    std::vector<hhds::Pin_class> v;
    for (const auto& sink : n.inp_sorted_pins()) {
      v.push_back(sink.get_driver_pin());
    }
    return v;
  };
  auto driver_of = [](const hhds::Node_class& n, hhds::Port_id pid) {
    for (const auto& sink : n.inp_sorted_pins()) {
      if (sink.get_port_id() == pid) {
        return sink.get_driver_pin();
      }
    }
    return hhds::Pin_class{};
  };
  auto op_of = [](const hhds::Pin_class& p) { return p.is_invalid() || p.is_const() ? Ntype_op::Invalid : type_op_of(p.get_master_node()); };
  auto same
      = [](const hhds::Pin_class& a, const hhds::Pin_class& b) { return !a.is_invalid() && !b.is_invalid() && a.get_class_index() == b.get_class_index(); };
  // text of a constant with leading zeros dropped
  auto hex = [](const hhds::Pin_class& p) {
    if (p.is_invalid() || !p.is_const()) {
      return std::string();
    }
    auto t = const_of(p).to_pyrope();
    if (t.size() > 2 && t[0] == '0' && t[1] == 'x') {
      t.erase(0, 2);
      t.erase(0, std::min(t.find_first_not_of('0'), t.size()));
    }
    return std::string(t);
  };
  auto ones = [&](const hhds::Pin_class& p, int64_t bits) {
    const auto t = hex(p);
    if (t.empty() || bits < 1 || t.size() != static_cast<size_t>((bits + 3) / 4)) {
      return false;
    }
    const char top = bits % 4 == 0 ? 'f' : "?137"[bits % 4];
    return t[0] == top && t.find_first_not_of('f', 1) == std::string::npos;
  };
  for (const auto& mux : graph_.body().nodes(hhds::Node_order::forward)) {
    if (type_op_of(mux) != Ntype_op::Mux || mux.get_driver_pin(0).is_invalid()) {
      continue;
    }
    const auto c = driver_of(mux, 0), a = driver_of(mux, 1), b = driver_of(mux, 2);
    if (c.is_invalid() || a.is_invalid() || a.is_const() || b.is_invalid() || op_of(b) != Ntype_op::Or) {
      continue;
    }
    if (type_op_of(a.get_master_node()) != Ntype_op::Memory || a.get_port_id() != Ntype::Memory_readall_pid) {
      continue;
    }
    const Mem_rec* mr = nullptr;
    for (const auto& m : mems_) {
      if (m.node == a.get_master_node() && !m.read_all.is_invalid() && same(m.read_all, a)) {
        mr = &m;
      }
    }
    if (mr == nullptr || mr->array || mr->bits < 1 || (mr->bits & (mr->bits - 1)) != 0) {
      continue;
    }
    const auto orn = b.get_master_node();
    const auto ors = drivers(orn);
    if (ors.size() != 2 || op_of(ors[0]) != Ntype_op::And || op_of(ors[1]) != Ntype_op::And) {
      continue;
    }
    hhds::Pin_class and1, and2;
    for (int k = 0; k < 2; ++k) {
      const auto ins = drivers(ors[k].get_master_node());
      if (ins.size() == 2 && (same(ins[0], a) || same(ins[1], a))) {
        and1 = ors[k];
        and2 = ors[1 - k];
      }
    }
    if (and1.is_invalid()) {
      continue;
    }
    const auto in1 = drivers(and1.get_master_node());
    const auto x = same(in1[0], a) ? in1[1] : in1[0];
    const auto in2 = drivers(and2.get_master_node());
    if (op_of(x) != Ntype_op::Xor || in2.size() != 2) {
      continue;
    }
    const auto xs = drivers(x.get_master_node());
    if (xs.size() != 2) {
      continue;
    }
    const auto s = xs[0].is_const() ? xs[1] : xs[0];
    const auto allones = xs[0].is_const() ? xs[0] : xs[1];
    if (!(xs[0].is_const() != xs[1].is_const()) || op_of(s) != Ntype_op::SHL || !ones(allones, bits_of(s))) {
      continue;
    }
    const auto t = same(in2[0], s) ? in2[1] : (same(in2[1], s) ? in2[0] : hhds::Pin_class{});
    if (t.is_invalid() || op_of(t) != Ntype_op::SHL) {
      continue;
    }
    const auto sn = s.get_master_node(), tn = t.get_master_node();
    const auto lane = driver_of(sn, 0), k1 = driver_of(sn, 1), d = driver_of(tn, 0), k2 = driver_of(tn, 1);
    if (!ones(lane, mr->bits) || !same(k1, k2) || op_of(k1) != Ntype_op::SHL) {
      continue;
    }
    const auto kn = k1.get_master_node();
    const auto addr = driver_of(kn, 0), sh = driver_of(kn, 1);
    if (addr.is_invalid() || d.is_invalid() || !sh.is_const() || !const_of(sh).is_just_i64() || (int64_t{1} << const_of(sh).to_just_i64()) != mr->bits) {
      continue;
    }
    // every cell of the cone is read only inside it (and the mux), the bus only by loop bodies
    std::vector<hhds::Node_class> cone{kn, sn, tn, x.get_master_node(), and1.get_master_node(), and2.get_master_node(), orn};
    bool closed = true;
    for (const auto& cn : cone) {
      for (const auto& o : cn.out_sorted_pins()) {
        for (const auto& e : o.out_edges()) {
          const auto sm = e.sink.get_master_node();
          bool in = sm == mux;
          for (const auto& other : cone) {
            in = in || sm == other;
          }
          closed = closed && in;
        }
      }
    }
    for (const auto& e : a.out_edges()) {
      const auto sm = e.sink.get_master_node();
      closed = closed && (sm == mux || sm == and1.get_master_node() || type_op_of(sm) == Ntype_op::Sub);
    }
    if (!closed || !view_only(mux.get_driver_pin(0))) {
      continue;
    }
    overlay_at_[mux.get_debug_nid()] = Overlay_pins{mr->name, c, addr, d};
    for (const auto& cn : cone) {
      skip_.insert(cn.get_debug_nid());
    }
  }
}

// True when every reader of the read-all bus `ra` is a compact-loop body that only indexes it
// through an array-view memory (`update` bus): such a bus never needs to exist as a value.
bool Lowering::view_only(const hhds::Pin_class& ra) {
  bool any = false;
  for (const auto& e : ra.out_edges()) {
    any = true;
    const auto snk = e.sink;
    const auto n = snk.get_master_node();
    if (skip_.contains(n.get_debug_nid()) || overlay_at_.contains(n.get_debug_nid())) {
      continue;  // a recognized overlay cell: it is not emitted
    }
    if (type_op_of(n) != Ntype_op::Sub || !n.is_loop_subnode()) {
      return false;
    }
    // A carry seed (`mut d:[N]T = q` then a loop rewriting `d`) is stored into the carry variable as a
    // packed value before the first trip: it needs the packed copy, not the memory name (CL2 e).
    for (const auto& c : n.subnode_group().carries()) {
      if (c.input_port() == snk.get_port_id()) {
        return false;
      }
    }
    auto io = n.get_subnode_io();
    auto body = n.get_subnode_graph();
    if (!io || !body) {
      return false;
    }
    std::string pname;
    for (const auto& d : io->get_input_pin_decls()) {
      if (d.port_id == snk.get_port_id()) {
        pname = std::string(d.name);
      }
    }
    if (pname.empty()) {
      return false;
    }
    const auto bp = body->get_input_pin(pname);
    for (const auto& be : bp.out_edges()) {
      const auto bs = be.sink;
      if (type_op_of(bs.get_master_node()) != Ntype_op::Memory || bs.get_port_id() != Ntype::get_sink_pid(Ntype_op::Memory, "update")) {
        return false;
      }
    }
  }
  return any;
}

// A loop-body memory: reads of an array bound to the `update` bus (the loop's invariant input).
bool Lowering::declare_view(const hhds::Node_class& node) {
  using livehd::graph_util::get_driver_of_sink_name;
  auto const_i64 = [&](std::string_view nm) -> std::optional<int64_t> {
    auto d = get_driver_of_sink_name(node, nm);
    if (d.is_invalid() || !d.is_const() || !const_of(d).is_just_i64()) {
      return std::nullopt;
    }
    return const_of(d).to_just_i64();
  };
  Mem_rec m;
  m.node = node;
  m.view = true;
  m.bus = get_driver_of_sink_name(node, "update");
  m.update = hhds::Pin_class{};
  const auto size = const_i64("size");
  const auto bits = const_i64("bits");
  if (m.bus.is_invalid() || !size || !bits || *size <= 0 || *bits <= 0) {
    why = "loop-body memory that is not an array view of an input";
    return false;
  }
  m.size = *size;
  m.bits = static_cast<int>(*bits);
  absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> outs;
  for (const auto& o : node.out_sorted_pins()) {
    outs.emplace(o.get_port_id(), o);
  }
  int n_ports = 0;
  for (const auto& sink : node.inp_sorted_pins()) {
    n_ports = std::max(n_ports, static_cast<int>(sink.get_port_id() / Ntype::Memory_port_stride) + 1);
  }
  int writes = 0, reads = 0;
  for (int i = 0; i < n_ports; ++i) {
    Mem_port pt;
    auto rd = get_driver_of_sink_name(node, mem_sink(i, "rdport"));
    pt.kind = (!rd.is_invalid() && rd.is_const() && const_of(rd).is_just_i64()) ? static_cast<int>(const_of(rd).to_just_i64()) : 0;
    pt.addr = get_driver_of_sink_name(node, mem_sink(i, "addr"));
    if (pt.kind != Ntype::Memory_rdport_async && pt.kind != Ntype::Memory_rdport_write) {
      why = "loop-body memory with a synchronous port";
      return false;
    }
    if (pt.addr.is_invalid()) {
      why = "memory port without an address";
      return false;
    }
    if (pt.kind == Ntype::Memory_rdport_write) {
      // An array the loop body writes: `a[i] = v`. The array is the packed value on the `update`
      // bus, and what the body hands on (the read-all bus) is that value with the entry replaced.
      pt.en = get_driver_of_sink_name(node, mem_sink(i, "enable"));
      pt.din = get_driver_of_sink_name(node, mem_sink(i, "din"));
      if (pt.din.is_invalid()) {
        why = "memory write port without data";
        return false;
      }
      ++writes;
    } else if (auto it = outs.find(static_cast<hhds::Port_id>(i)); it != outs.end()) {
      pt.out = it->second;
      m.uns = is_unsign(pt.out);
      ++reads;
    }
    m.ports.push_back(pt);
  }
  if (auto it = outs.find(Ntype::Memory_readall_pid); it != outs.end()) {
    m.read_all = it->second;
  }
  if (auto it = view_alias_.find(m.bus.get_class_index()); it != view_alias_.end()) {
    m.alias = it->second;
    m.name = it->second.mem;  // read the real memory in place
  }
  if (writes != 0 && m.name.empty() && reads != 0) {
    // A loop-body array that is a bare packed value (no real memory behind it), written AND indexed in one
    // cell: exactly a combinational array. The carried bus is its base, the writes apply in port order, and
    // each read sees the prefix of them the cell's `fwd` row names (all of them without a matrix).
    m.array = true;
    m.update = m.bus;
    if (!decode_array_rows(node, m)) {
      return false;
    }
    mems_.push_back(std::move(m));
    return true;
  }
  if (writes != 0 && !m.name.empty()) {
    // A write through a view of a real memory would have to reach that memory: not lowered yet.
    why = "loop-body write to an array that is a memory";
    return false;
  }
  mems_.push_back(std::move(m));
  return true;
}

// A compact loop: `for` over the index domain with the body graph spelled inline. Carries are
// ordinary variables assigned at the end of the body, finals are assigned every trip, invariant
// inputs are the caller's operands, and a memory the body indexes is read where it lives. No call,
// no per-trip copy of any array. The loop stays rolled (the code footprint does not grow with the
// trip count); upass unrolls it on the LEC round trip, which is exact.
const std::vector<Lowering::Loop_group>& Lowering::loop_groups(const hhds::Node_class& node) {
  if (const auto it = loop_split_cache_.find(node.get_class_index()); it != loop_split_cache_.end()) {
    return it->second;
  }
  auto& cache = loop_split_cache_[node.get_class_index()];
  auto sio = node.get_subnode_io();
  auto body = node.get_subnode_graph();
  auto desc = node.subnode_loop();
  if (!sio || !body || !desc || desc->activation_input || desc->next_active_output || desc->count == 0) {
    return cache;  // a predicated loop is one activation chain: never split
  }
  absl::flat_hash_map<hhds::Class_index, hhds::Port_id> in_port;
  for (const auto& d : sio->get_input_pin_decls()) {
    in_port.emplace(body->get_input_pin(d.name).get_class_index(), d.port_id);
  }
  struct Carry {
    hhds::Port_id in, out;
    std::string out_name;
  };
  std::vector<Carry> carries;
  for (const auto& c : node.subnode_group().carries()) {
    Carry k{c.input_port(), c.output_port(), {}};
    for (const auto& d : sio->get_output_pin_decls()) {
      if (d.port_id == k.out) {
        k.out_name = std::string(d.name);
      }
    }
    if (k.out_name.empty()) {
      return cache;
    }
    carries.push_back(std::move(k));
  }
  absl::flat_hash_set<hhds::Port_id> read_outside;
  for (const auto& o : node.out_sorted_pins()) {
    read_outside.insert(o.get_port_id());
  }
  // the inputs and cells behind a body pin (iterative: a body can be deep)
  const auto walk = [&](const hhds::Pin_class& start, absl::flat_hash_set<hhds::Port_id>& ins, absl::flat_hash_set<hhds::Class_index>& cone) {
    std::vector<hhds::Pin_class> stack{start};
    while (!stack.empty()) {
      const auto pin = stack.back();
      stack.pop_back();
      if (pin.is_invalid() || pin.is_const()) {
        continue;
      }
      if (livehd::graph_util::is_graph_input_pin(pin)) {
        if (const auto it = in_port.find(pin.get_class_index()); it != in_port.end()) {
          ins.insert(it->second);
        }
        continue;
      }
      const auto m = pin.get_master_node();
      if (!cone.insert(m.get_class_index()).second) {
        continue;
      }
      for (const auto& sink : m.inp_sorted_pins()) {
        for (const auto& d : sink.get_driver_pins()) {
          if (!(d.get_master_node() == m)) {
            stack.push_back(d);
          }
        }
      }
    }
  };
  const auto out_driver = [&](std::string_view name) {
    auto drs = body->get_output_pin(name).get_driver_pins();
    return drs.empty() ? hhds::Pin_class{} : *drs.begin();
  };
  struct Per_out {
    hhds::Port_id port;
    absl::flat_hash_set<hhds::Port_id> ins;
    absl::flat_hash_set<hhds::Class_index> cone;
    absl::flat_hash_set<hhds::Port_id> carry_outs;
  };
  std::vector<Per_out> outs;
  for (const auto& d : sio->get_output_pin_decls()) {
    const bool is_carry = std::ranges::any_of(carries, [&](const Carry& c) { return c.out == d.port_id; });
    if (!read_outside.contains(d.port_id) && !is_carry) {
      continue;
    }
    if (!read_outside.contains(d.port_id)) {
      continue;  // a carry nobody outside reads is only run for the outputs that need it
    }
    Per_out po;
    po.port = d.port_id;
    walk(out_driver(d.name), po.ins, po.cone);
    for (bool grew = true; grew;) {  // close over the carries this output's value passes through
      grew = false;
      for (const auto& c : carries) {
        const bool needed = po.ins.contains(c.in) || c.out == d.port_id;
        if (needed && po.carry_outs.insert(c.out).second) {
          walk(out_driver(c.out_name), po.ins, po.cone);
          grew = true;
        }
      }
    }
    for (const auto& c : carries) {
      if (po.carry_outs.contains(c.out)) {
        po.ins.insert(c.in);  // its seed is an external actual
      }
    }
    outs.push_back(std::move(po));
  }
  if (outs.size() < 2) {
    return cache;
  }
  // outputs that share a carry are one group (the carried state is computed once)
  std::vector<size_t> parent(outs.size());
  for (size_t i = 0; i < parent.size(); ++i) {
    parent[i] = i;
  }
  const auto find = [&](size_t x) {
    while (parent[x] != x) {
      x = parent[x] = parent[parent[x]];
    }
    return x;
  };
  for (size_t i = 0; i < outs.size(); ++i) {
    for (size_t j = i + 1; j < outs.size(); ++j) {
      if (std::ranges::any_of(outs[i].carry_outs, [&](hhds::Port_id c) { return outs[j].carry_outs.contains(c); })) {
        parent[find(j)] = find(i);
      }
    }
  }
  absl::flat_hash_map<size_t, size_t> index_of;
  for (size_t i = 0; i < outs.size(); ++i) {
    const auto root = find(i);
    auto [it, fresh] = index_of.try_emplace(root, cache.size());
    if (fresh) {
      cache.emplace_back();
    }
    auto& g = cache[it->second];
    g.outs.push_back(outs[i].port);
    g.ins.insert(outs[i].ins.begin(), outs[i].ins.end());
    g.carry_outs.insert(outs[i].carry_outs.begin(), outs[i].carry_outs.end());
    g.cone.insert(outs[i].cone.begin(), outs[i].cone.end());
  }
  if (cache.size() < 2) {
    cache.clear();
  } else if (root_->sim_markers) {
    // No output needs the checks of the body: they are one more group.
    Loop_group checks;
    const auto need = [&](const hhds::Node_class& n) {
      checks.cone.insert(n.get_class_index());
      for (const auto& sink : n.inp_sorted_pins()) {
        for (const auto& d : sink.get_driver_pins()) {
          if (!(d.get_master_node() == n)) {
            walk(d, checks.ins, checks.cone);
          }
        }
      }
    };
    for (const auto& n : body->body().nodes(hhds::Node_order::forward)) {
      if (type_op_of(n) != Ntype_op::Sub) {
        continue;
      }
      const auto io = n.get_subnode_io();
      if (io && livehd::graph_util::is_marker_module_name(io->get_name()) ? check_of(n, io->get_name()).has_value()
                                                                          : n.get_subnode_graph() && holds_check(*n.get_subnode_graph())) {
        need(n);
      }
    }
    if (!checks.cone.empty()) {
      for (bool grew = true; grew;) {
        grew = false;
        for (const auto& c : carries) {
          if (checks.ins.contains(c.in) && checks.carry_outs.insert(c.out).second) {
            walk(out_driver(c.out_name), checks.ins, checks.cone);
            grew = true;
          }
        }
      }
      cache.push_back(std::move(checks));
    }
  }
  return cache;
}

bool Lowering::lower_loop(const hhds::Node_class& node, const Loop_group* part) {
  auto sio = node.get_subnode_io();
  auto body = node.get_subnode_graph();
  auto desc = node.subnode_loop();
  if (!sio || !body || !desc) {
    why = "unresolved compact loop (M1)";
    return false;
  }
  if (desc->count == 0 || desc->step == 0) {
    why = "compact loop with an empty domain";
    return false;
  }
  auto bio = body->get_io();
  if (!bio) {
    why = "compact loop body without io";
    return false;
  }
  {
    // Module calls in the body are spliced into the body graph (in memory), so the loop stays one `for`
    // with everything inline: no call per trip. A spliced callee may itself call a module (a comb calling
    // a comb), so splice until the body holds no call; the bound only stops a recursive hierarchy.
    constexpr int kMaxSpliceDepth = 64;

    const auto is_call = [&](const hhds::Node_class& bn) {
      if (type_op_of(bn) != Ntype_op::Sub || bn.is_loop_subnode()) {
        return false;
      }
      auto io = bn.get_subnode_io();
      return io && !livehd::graph_util::is_marker_module_name(io->get_name()) && bn.get_subnode_graph();
    };
    std::vector<hhds::Node_class> calls;
    for (const auto& bn : body->body().nodes(hhds::Node_order::forward)) {
      if (is_call(bn)) {
        calls.push_back(bn);
      }
    }
    // Each round splices the calls the previous round cloned in (splice hands them back), so the body is
    // walked once, not once per nesting level.
    for (int depth = 0; !calls.empty(); ++depth) {
      if (depth >= kMaxSpliceDepth) {
        why = std::format("module call nested more than {} levels inside a compact-loop body", kMaxSpliceDepth);
        return false;
      }
      livehd::graph_util::Host_inliner inliner(body.get(), "pass.lg2lnast");
      size_t spliced = 0;
      std::string refused;
      std::vector<hhds::Node_class> cloned;
      for (const auto& c : calls) {
        if (inliner.splice(c, &cloned)) {
          ++spliced;
        } else if (refused.empty()) {
          refused = std::string(c.get_subnode_io()->get_name());
        }
      }
      inliner.flush();
      if (spliced != calls.size()) {
        why = std::format("call to '{}' inside a compact-loop body that cannot be inlined", refused);
        return false;
      }
      calls.clear();
      for (const auto& c : cloned) {
        if (is_call(c)) {
          calls.push_back(c);
        }
      }
    }
  }
  for (const auto& bn : body->body().nodes(hhds::Node_order::forward)) {
    const auto op = type_op_of(bn);
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch || op == Ntype_op::Clock_cell) {
      why = "state element inside a compact-loop body";
      return false;
    }
  }
  const auto id = root_->loop_cnt_++;

  absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> actual;
  for (const auto& sink : node.inp_sorted_pins()) {
    for (const auto& d : sink.get_driver_pins()) {
      if (!(d.get_master_node() == node)) {  // the carry self-edge is the descriptor, not a value
        actual.emplace(sink.get_port_id(), d);
        break;
      }
    }
  }
  absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> out_conn;
  for (const auto& o : node.out_sorted_pins()) {
    out_conn.emplace(o.get_port_id(), o);
  }
  struct Carry {
    hhds::Port_id in = 0, out = 0;
    std::string in_name, out_name, var;
  };
  std::vector<Carry> carries;
  for (const auto& c : node.subnode_group().carries()) {
    if (part != nullptr && !part->carry_outs.contains(c.output_port())) {
      continue;  // a part runs only the carries its outputs pass through
    }
    Carry k;
    k.in = c.input_port();
    k.out = c.output_port();
    for (const auto& d : sio->get_input_pin_decls()) {
      if (d.port_id == k.in) {
        k.in_name = std::string(d.name);
      }
    }
    for (const auto& d : sio->get_output_pin_decls()) {
      if (d.port_id == k.out) {
        k.out_name = std::string(d.name);
      }
    }
    if (k.in_name.empty() || k.out_name.empty()) {
      why = "compact loop carry without port declarations";
      return false;
    }
    k.var = std::format("__lc{}_{}", id, k.out_name);
    carries.push_back(std::move(k));
  }
  auto carry_of_in = [&](hhds::Port_id p) -> const Carry* {
    for (const auto& c : carries) {
      if (c.in == p) {
        return &c;
      }
    }
    return nullptr;
  };
  auto carry_of_out = [&](hhds::Port_id p) -> const Carry* {
    for (const auto& c : carries) {
      if (c.out == p) {
        return &c;
      }
    }
    return nullptr;
  };

  auto type_bits = [&](const std::string& name, int bits, bool uns) {
    if (bits <= 0) {
      return;
    }
    auto ts = b_.add_child(Lnast_ntype::create_type_spec());
    b_.lnast->add_child(ts, Lnast_node::create_ref(name));
    add_type(ts, bits, uns);
  };
  // break/continue as predication, not as a statement (the reference semantics, cgen_verilog's loop expansion):
  // trip k is active when trip k-1 was active AND its `next_active` output was set; a carry enters trip k as
  // `act(k-1) ? out(k-1) : in(k-1)`; finals are the last trip's body outputs. So the loop stays one `for` whose
  // body always runs, with an `act` variable the body reads as its activation input and the carries updated
  // only while it holds. An unconditionally active loop (no next_active, activation absent or constant true)
  // keeps no `act` variable at all.
  bool use_act = desc->next_active_output.has_value();
  std::string act_init = "1";
  const auto act_var = std::format("__la{}", id);
  if (desc->activation_input) {
    const auto it = actual.find(*desc->activation_input);
    const bool const_true = it == actual.end() || (it->second.is_const() && !const_of(it->second).is_known_false());
    use_act |= !const_true;
  }
  Lowering sub(*body, *this);
  if (part != nullptr) {  // lower only the cells in the part's cone
    sub.cone_only_ = true;
    for (const auto& bn : body->body().nodes(hhds::Node_order::forward)) {
      if (!part->cone.contains(bn.get_class_index())) {
        sub.skip_.insert(bn.get_debug_nid());
      }
    }
  }
  const auto ivar = std::format("__li{}", id);
  std::string bad;
  for (const auto& d : sio->get_input_pin_decls()) {
    const auto bp = body->get_input_pin(d.name);
    if (desc->index_input && *desc->index_input == d.port_id) {
      sub.name_of_.insert_or_assign(bp.get_class_index(), ivar);
    } else if (desc->activation_input && *desc->activation_input == d.port_id) {
      if (use_act) {
        if (auto it = actual.find(d.port_id); it != actual.end()) {
          auto o = operand(it->second);
          if (!o) {
            return false;
          }
          act_init = typed_tmp(Lnast_ntype::create_ne(), {*o, "0"}, 1);  // a 1-bit flag, whatever width drives it
        }
        sub.name_of_.insert_or_assign(bp.get_class_index(), act_var);
      } else {
        sub.name_of_.insert_or_assign(bp.get_class_index(), "1");
      }
    } else if (const auto* c = carry_of_in(d.port_id)) {
      sub.name_of_.insert_or_assign(bp.get_class_index(), c->var);
    } else {
      auto it = actual.find(d.port_id);
      if (it == actual.end()) {
        continue;  // unconnected: the body must not read it (operand() reports it if it does)
      }
      if (part != nullptr && !part->ins.contains(d.port_id)) {
        continue;  // outside this part's cone: it may be a net that is not defined yet (the ring being broken)
      }
      if (auto va = view_alias_.find(it->second.get_class_index()); va != view_alias_.end()) {
        sub.view_alias_.insert_or_assign(bp.get_class_index(), va->second);
        sub.name_of_.insert_or_assign(bp.get_class_index(), va->second.mem);
        continue;
      }
      auto o = operand(it->second);
      if (!o) {
        return false;
      }
      sub.name_of_.insert_or_assign(bp.get_class_index(), *o);
    }
  }
  auto out_decl_bits = [&](std::string_view name) { return bits_of(body->get_output_pin(name), *bio, name); };

  // Initial values: the carry seeds and a defined value for every final.
  struct Final {
    hhds::Port_id port;
    std::string name, var;
    bool uns;
  };
  std::vector<Final> finals;
  for (const auto& c : carries) {
    std::string init = "0";
    if (auto it = actual.find(c.in); it != actual.end()) {
      auto o = operand(it->second);
      if (!o) {
        return false;
      }
      init = *o;
    }
    bool uns = true;
    for (const auto& d : sio->get_output_pin_decls()) {
      if (d.port_id == c.out) {
        uns = d.unsign;
      }
    }
    store_raw(c.var, init);
    type_bits(c.var, out_decl_bits(c.out_name), uns);
  }
  if (use_act) {
    sub.trip_active_ = act_var;
    store_raw(act_var, act_init);
    type_bits(act_var, 1, true);
  }
  for (const auto& d : sio->get_output_pin_decls()) {
    if (carry_of_out(d.port_id) != nullptr || (desc->next_active_output && *desc->next_active_output == d.port_id)) {
      continue;
    }
    if (out_conn.find(d.port_id) == out_conn.end()) {
      continue;  // nobody reads it
    }
    if (part != nullptr && std::ranges::find(part->outs, d.port_id) == part->outs.end()) {
      continue;  // another part publishes it
    }
    Final f{d.port_id, std::string(d.name), std::format("__lf{}_{}", id, std::string(d.name)), d.unsign};
    store_raw(f.var, "0");
    type_bits(f.var, out_decl_bits(f.name), f.uns);
    finals.push_back(std::move(f));
  }

  // for __liN in first..last { body; carries/finals <- this trip's values }
  // A domain that is not 0.. or 1.. up (a negative first index or any other step) counts trips `0..count-1`
  // and derives the index in the body: index = first + trip * step.
  const bool direct = desc->first >= 0 && desc->step == 1;
  const auto kvar = direct ? ivar : std::format("__lk{}", id);
  const auto last = direct ? desc->first + static_cast<int64_t>(desc->count - 1) : static_cast<int64_t>(desc->count - 1);
  auto rt = b_.create_lnast_tmp();
  auto rg = b_.add_child(Lnast_ntype::create_range());
  b_.lnast->add_child(rg, Lnast_node::create_ref(rt));
  leaf(rg, std::to_string(direct ? desc->first : 0));
  leaf(rg, std::to_string(last));
  auto lp = b_.add_child(Lnast_ntype::create_for());
  b_.lnast->add_child(lp, Lnast_node::create_ref(kvar));
  b_.lnast->add_child(lp, Lnast_node::create_ref(rt));
  auto bs = b_.lnast->add_child(lp, Lnast_ntype::create_stmts());
  b_.push_stmts(bs);
  if (!direct && desc->index_input) {
    const auto scaled = b_.create_lnast_tmp();
    auto m = b_.add_child(Lnast_ntype::create_mult());
    b_.lnast->add_child(m, Lnast_node::create_ref(scaled));
    leaf(m, kvar);
    leaf(m, std::to_string(desc->step));
    auto p = b_.add_child(Lnast_ntype::create_plus());
    b_.lnast->add_child(p, Lnast_node::create_ref(ivar));
    leaf(p, scaled);
    leaf(p, std::to_string(desc->first));
    for (const auto& d : sio->get_input_pin_decls()) {
      if (d.port_id == *desc->index_input) {
        type_bits(ivar, bits_of(body->get_input_pin(d.name), *bio, d.name), d.unsign);
      }
    }
  }
  for (const auto& bn : body->body().nodes(hhds::Node_order::forward)) {
    if (type_op_of(bn) == Ntype_op::Memory && !sub.declare_view(bn)) {
      why = sub.why;
      b_.pop_stmts();
      return false;
    }
  }
  if (!sub.lower_cells()) {
    why = sub.why;
    b_.pop_stmts();
    return false;
  }
  auto body_value = [&](std::string_view name) -> std::optional<std::string> {
    auto spin = body->get_output_pin(name);
    auto drs = spin.get_driver_pins();
    if (drs.empty()) {
      sub.why = "compact loop output without a driver";
      return std::nullopt;
    }
    return sub.operand(*drs.begin());
  };
  // Values first (they may name a carry variable that is overwritten below), then the stores.
  absl::flat_hash_set<std::string> carry_vars;
  for (const auto& c : carries) {
    carry_vars.insert(c.var);
  }
  std::vector<std::pair<std::string, std::string>> stores;  // variable, value
  std::vector<std::pair<std::string, std::pair<int, bool>>> tys;
  for (const auto& c : carries) {
    auto v = body_value(c.out_name);
    if (!v) {
      why = sub.why;
      b_.pop_stmts();
      return false;
    }
    bool uns = true;
    for (const auto& d : sio->get_output_pin_decls()) {
      if (d.port_id == c.out) {
        uns = d.unsign;
      }
    }
    stores.emplace_back(c.var, *v);
    tys.emplace_back(c.var, std::make_pair(out_decl_bits(c.out_name), uns));
  }
  for (const auto& f : finals) {
    auto v = body_value(f.name);
    if (!v) {
      why = sub.why;
      b_.pop_stmts();
      return false;
    }
    stores.emplace_back(f.var, *v);
    tys.emplace_back(f.var, std::make_pair(out_decl_bits(f.name), f.uns));
  }
  // The activation of the NEXT trip and the condition of THIS one, from the body's outputs and the current `act`,
  // all evaluated before any store (the stores overwrite the carries they may read).
  std::string act_cnd, act_next;
  if (use_act) {
    act_cnd = typed_tmp(Lnast_ntype::create_ne(), {act_var, "0"}, 1);
    if (desc->next_active_output) {
      std::string na_name;
      for (const auto& d : sio->get_output_pin_decls()) {
        if (d.port_id == *desc->next_active_output) {
          na_name = std::string(d.name);
        }
      }
      auto na = na_name.empty() ? std::nullopt : body_value(na_name);
      if (!na) {
        why = na_name.empty() ? "compact loop next_active output without a declaration" : sub.why;
        b_.pop_stmts();
        return false;
      }
      const auto na1 = typed_tmp(Lnast_ntype::create_ne(), {*na, "0"}, 1);
      act_next = typed_tmp(Lnast_ntype::create_bit_and(), {act_var, na1}, 1);
    }
  }
  for (auto& [var, val] : stores) {
    if (carry_vars.contains(val) && val != var && stores.size() > 1) {
      const auto snap = b_.create_lnast_tmp();
      store_raw(snap, val);
      val = snap;
    }
  }
  for (size_t i = 0; i < stores.size(); ++i) {
    if (use_act && i < carries.size()) {  // an inactive trip leaves the carry as it entered
      auto n = b_.create_if_stmt(false);
      b_.add_if_cond(n, act_cnd);
      auto th = b_.add_if_stmts(n);
      b_.push_stmts(th);
      store_raw(stores[i].first, stores[i].second);
      b_.pop_stmts();
    } else {
      store_raw(stores[i].first, stores[i].second);
    }
    type_bits(tys[i].first, tys[i].second.first, tys[i].second.second);
  }
  if (use_act && !act_next.empty()) {
    store_raw(act_var, act_next);
    type_bits(act_var, 1, true);
  }
  b_.pop_stmts();
  b_.lnast->add_child(lp, Lnast_node::create_const("val"));

  for (const auto& c : carries) {
    if (part != nullptr && std::ranges::find(part->outs, c.out) == part->outs.end()) {
      continue;  // run for another output's sake; its own reader is another part
    }
    if (auto it = out_conn.find(c.out); it != out_conn.end()) {
      name_of_.insert_or_assign(it->second.get_class_index(), c.var);
    }
  }
  for (const auto& f : finals) {
    name_of_.insert_or_assign(out_conn.at(f.port).get_class_index(), f.var);
  }
  return true;
}

// The `lgundef` marker `lhd sim` checks a property marker as, when it checks it: an `assume_nocheck`
// constrains without a check, and an `lgassert` (a range that is reversed, an index out of its array) is no
// assertion of the design: the value it checks may be one that nothing uses. The `proven` stamp of an `lg:` input does not count: it holds under the
// assumptions of that compile, which a test may break.
std::optional<std::string> Lowering::check_of(const hhds::Node_class& node, std::string_view modname) const {
  const std::string name{livehd::graph_util::node_name_of(node)};
  std::string what, where;
  if (modname == livehd::graph_util::fproperty_module_name) {  // "<kind>\x1f<loc>\x1f<msg>"
    const auto p1 = name.find('\x1f');
    const auto p2 = p1 == std::string::npos ? p1 : name.find('\x1f', p1 + 1);
    what = name.substr(0, p1);
    if (!livehd::graph_util::is_lgundef_assert(what) || what == "assume_nocheck") {
      return std::nullopt;
    }
    if (p1 != std::string::npos) {
      where = name.substr(p1 + 1, p2 == std::string::npos ? p2 : p2 - p1 - 1);
    }
    if (p2 != std::string::npos && p2 + 1 < name.size()) {
      std::string_view message = std::string_view{name}.substr(p2 + 1);
      if (message.size() >= 2 && message.front() == '\'' && message.back() == '\'') {
        message = message.substr(1, message.size() - 2);  // a string literal of the source
      }
      absl::StrAppend(&what, ": ", message);
    }
  } else {
    return std::nullopt;
  }
  if (where.empty()) {
    where = std::string(graph_.get_name());
  }
  return std::format("{}{}\x1f{}", livehd::graph_util::lgundef_name_prefix, what, where);
}

// A loop body (or a module it calls) with a check in it.
bool Lowering::holds_check(const hhds::Graph& body) {
  for (const auto& n : body.body().nodes()) {
    if (type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    const auto io = n.get_subnode_io();
    if (io && livehd::graph_util::is_marker_module_name(io->get_name())) {
      return true;
    }
    if (const auto callee = n.get_subnode_graph(); callee && holds_check(*callee)) {
      return true;
    }
  }
  return false;
}

void Lowering::emit_check(const std::string& marker, std::string cond) {
  for (const auto* body = this; body != nullptr; body = body->parent_) {
    if (!body->trip_active_.empty()) {  // an inactive trip checks nothing
      const auto held = typed_tmp(Lnast_ntype::create_ne(), {cond, "0"}, 1);
      cond = typed_tmp(Lnast_ntype::create_bit_or(), {held, typed_tmp(Lnast_ntype::create_eq(), {body->trip_active_, "0"}, 1)}, 1);
    }
  }
  auto call = b_.add_child(Lnast_ntype::create_func_call());
  b_.lnast->add_child(call, Lnast_node::create_ref(marker));
  b_.lnast->add_child(call, Lnast_node::create_ref(std::string(livehd::graph_util::lgundef_module_name)));
  auto st = b_.lnast->add_child(call, Lnast_ntype::create_store());
  b_.lnast->add_child(st, Lnast_node::create_ref("cond"));
  leaf(st, cond);
}

// A module instance: fcall(inst, module, store(port, arg)...), then one tuple_get
// per output that something reads -- the shape the slang front end emits.
bool Lowering::lower_sub(const hhds::Node_class& node) {
  if (node.is_loop_subnode()) {
    return lower_loop(node);
  }
  auto sub_io = node.get_subnode_io();
  if (!sub_io) {
    why = "unresolved sub instance (M1)";
    return false;
  }
  const auto modname = std::string(sub_io->get_name());
  if (livehd::graph_util::is_marker_module_name(modname)) {
    // fproperty / lgassert / lgundef: body-less, stateless, no hardware and no readable output
    // (a later read of one fails by name below), so they only matter to the checkers.
    if (!root_->sim_markers) {
      return true;
    }
    std::string marker;
    if (modname == livehd::graph_util::lgundef_module_name) {
      marker = std::string(livehd::graph_util::node_name_of(node));
      if (!marker.starts_with(livehd::graph_util::lgundef_name_prefix)) {
        return true;  // no site name: nothing to report it as
      }
    } else if (auto check = check_of(node, modname)) {
      marker = std::move(*check);
    } else {
      return true;
    }
    // `cond` is the first input (a loaded `lg:` marker keeps no binding to the body-less primitive, so
    // the sink is found by position, not by name); an fproperty's `guard`, already part of `cond`, is
    // the second.
    hhds::Pin_class cond_pin;
    for (const auto& sink : node.inp_sorted_pins()) {
      cond_pin = sink.get_driver_pin();
      break;
    }
    if (!cond_pin.is_invalid() && cond_pin.is_const() && const_of(cond_pin).is_known_true()) {
      return true;
    }
    auto cond = operand(cond_pin);
    if (!cond) {
      return false;
    }
    emit_check(marker, *cond);
    return true;
  }
  if (parent_ != nullptr) {
    why = "module call inside a compact-loop body (inline it first)";
    return false;
  }
  absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> in_conn;
  for (const auto& sink : node.inp_sorted_pins()) {
    in_conn.emplace(sink.get_port_id(), sink.get_driver_pin());
  }
  absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> out_conn;
  for (const auto& odrv : node.out_sorted_pins()) {
    out_conn.emplace(odrv.get_port_id(), odrv);
  }
  auto inst = livehd::sim_names::instance(node);
  if (inst.empty()) {
    inst = std::format("__inst{}", inst_cnt_);
  }
  ++inst_cnt_;
  auto call = b_.add_child(Lnast_ntype::create_func_call());
  b_.lnast->add_child(call, Lnast_node::create_ref(inst));
  b_.lnast->add_child(call, Lnast_node::create_ref(modname));
  for (const auto& d : sub_io->get_input_pin_decls()) {
    auto it = in_conn.find(d.port_id);
    if (it == in_conn.end()) {
      continue;
    }
    auto o = operand(it->second);
    if (!o) {
      return false;
    }
    auto st = b_.lnast->add_child(call, Lnast_ntype::create_store());
    b_.lnast->add_child(st, Lnast_node::create_ref(std::string(d.name)));
    leaf(st, *o);
  }
  for (const auto& d : sub_io->get_output_pin_decls()) {
    auto it = out_conn.find(d.port_id);
    if (it == out_conn.end()) {
      continue;
    }
    auto t = b_.create_lnast_tmp();
    auto g = b_.add_child(Lnast_ntype::create_tuple_get());
    b_.lnast->add_child(g, Lnast_node::create_ref(t));
    b_.lnast->add_child(g, Lnast_node::create_ref(inst));
    b_.lnast->add_child(g, Lnast_node::create_const(std::string(d.name)));
    name_of_.insert_or_assign(it->second.get_class_index(), t);
  }
  return true;
}

// next-state of one register: reset (priority) -> initial, else enable-gated din.
bool Lowering::lower_flop_next(const Flop_rec& f) {
  using livehd::graph_util::get_driver_of_sink_name;
  const auto din = get_driver_of_sink_name(f.node, "din");
  if (din.is_invalid()) {
    return true;  // disconnected flop: holds
  }
  auto d = operand(din);
  if (!d) {
    return false;
  }
  std::optional<std::string> en;
  if (auto e = get_driver_of_sink_name(f.node, "enable"); !e.is_invalid() && !(e.is_const() && !const_of(e).is_known_false())) {
    auto o = operand(e);
    if (!o) {
      return false;
    }
    en = emit(Lnast_ntype::create_ne(), {*o, "0"}, e, false);
  }
  // every register of the (possibly pipelined) flop: the hidden stages, then Q
  std::vector<std::string> regs;
  for (int i = 0; i < f.depth - 1; ++i) {
    regs.push_back(livehd::sim_names::pipe_stage(f.name, i));
  }
  regs.push_back(f.name);
  auto attr = [&](std::string_view key, std::string_view value) {
    for (const auto& reg : regs) {  // clock, reset and initial value are the same for every stage
      auto n = b_.add_child(Lnast_ntype::create_attr_set());
      b_.lnast->add_child(n, Lnast_node::create_ref(reg));
      b_.lnast->add_child(n, Lnast_node::create_const(std::string(key)));
      b_.add_value_child_pub(n, value);
    }
  };
  if (f.latch) {
    // `reg l:[latch=true, enable=gate, enable_high=false]`: the gate IS the enable (graph/cell.cpp),
    // and the stored value follows `din` while it is open. No clock, no edge.
    attr("latch", "true");
    attr("enable", en ? *en : std::string("true"));
    if (auto pc = get_driver_of_sink_name(f.node, "posclk"); pc.is_const() && const_of(pc).is_known_false()) {
      attr("enable_high", "false");
    }
  }
  // Clock: always explicit, so the result never depends on the default-clock naming rule.
  if (auto c = get_driver_of_sink_name(f.node, "clock_pin"); !f.latch && !c.is_invalid() && !c.is_const()) {
    auto o = operand(c);
    if (!o) {
      return false;
    }
    attr("clock_pin", *o);
  }
  if (auto pc = get_driver_of_sink_name(f.node, "posclk"); !f.latch && pc.is_const() && const_of(pc).is_known_false()) {
    attr("posclk", "false");
  }
  const auto init_pin = get_driver_of_sink_name(f.node, "initial");
  std::string init_txt;
  if (!init_pin.is_invalid()) {
    auto io = operand(init_pin);
    if (!io) {
      return false;
    }
    init_txt = *io;
  }
  if (auto r = get_driver_of_sink_name(f.node, "reset_pin"); !r.is_invalid() && !(r.is_const() && const_of(r).is_known_false())) {
    auto o = operand(r);
    if (!o) {
      return false;
    }
    bool neg = false;
    if (auto n = get_driver_of_sink_name(f.node, "negreset"); n.is_const()) {
      neg = !const_of(n).is_known_false();
    }
    // A reset with NO initializer (the `initial` pin is not driven) is not an initializer: the register is
    // unknown until the reset lands. Spelling it `initial 0` would also power it on at zero.
    if (!init_txt.empty()) {
      attr("initial", init_txt);
    }
    attr("reset_pin", *o);
    bool is_async = false;
    if (auto a = get_driver_of_sink_name(f.node, "async"); a.is_const()) {
      is_async = !const_of(a).is_known_false();
    }
    attr("sync", is_async ? "false" : "true");
    attr("negreset", neg ? "true" : "false");
  } else if (!init_txt.empty()) {
    attr("initial", init_txt);  // power-on value, no reset signal (the front end's spelling)
    attr("reset_pin", "false");
  }
  // stage 0 loads din, each later stage the one before it (a register read is the CURRENT value, so the chain
  // shifts by one stage per enabled clock, as cgen_sim's `next_of` does)
  auto store_gated = [&](const std::string& reg, const std::string& value) {
    if (!en || f.latch) {  // a latch's enable is its gate (the attribute above), not a write condition
      store_raw(reg, value);
      return;
    }
    auto n = b_.create_if_stmt(false);
    b_.add_if_cond(n, *en);
    auto th = b_.add_if_stmts(n);
    b_.push_stmts(th);
    store_raw(reg, value);
    b_.pop_stmts();
  };
  store_gated(regs[0], *d);
  for (size_t i = 1; i < regs.size(); ++i) {
    store_gated(regs[i], regs[i - 1]);
  }
  return true;
}

bool Lowering::emit_arm(const hhds::Node_class& mux, int port) {
  const auto it = arm_cells_.find({mux.get_class_index(), port});
  if (it == arm_cells_.end()) {
    return true;
  }
  for (const auto& cell : it->second) {
    if (!lower_node(cell)) {
      return false;
    }
  }
  return true;
}

bool Lowering::lower_cells() {
  if (parent_ == nullptr) {
    find_overlays();
  }
  // Dependency order (Kahn): hhds `forward` order is not topological around loop-last cells
  // such as Sub, and a use must follow its definition in the LNAST text. Registers and graph
  // inputs are already named, so they never block.
  //
  // A ring through a ROLLED loop is a cycle only while the loop is one atomic cell. When the order gets stuck,
  // it is tried again with every splittable loop broken into its independent output groups (loop_groups): a
  // group depends only on the inputs its own cone reads, so the ring opens.
  for (int attempt = 0;; ++attempt) {
    struct Item {
      hhds::Node_class node;
      int mem = -1;  // index into mems_ for an async memory read
      size_t port = 0;
      const Loop_group* part = nullptr;  // a loop broken into groups: this item runs only that group
    };
    std::vector<Item> nodes;
    bool splittable = false;
    for (auto node : graph_.body().nodes(hhds::Node_order::forward)) {
      const auto op = type_op_of(node);
      if (cone_only_ && skip_.contains(node.get_debug_nid())) {
        continue;  // outside the part's cone: not lowered, and what it reads need not exist
      }
      if (op != Ntype_op::Flop && op != Ntype_op::Latch && op != Ntype_op::IO && op != Ntype_op::Memory) {
        if (op == Ntype_op::Sub && node.is_loop_subnode() && parent_ == nullptr) {
          const auto& groups = loop_groups(node);
          if (groups.size() > 1) {
            splittable = true;
            if (attempt > 0) {
              for (const auto& g : groups) {
                nodes.push_back({node, -1, 0, &g});
              }
              continue;
            }
          }
        }
        nodes.push_back({node, -1, 0, nullptr});
      }
    }
    for (size_t mi = 0; mi < mems_.size(); ++mi) {
      for (size_t pi = 0; pi < mems_[mi].ports.size(); ++pi) {
        const auto& pt = mems_[mi].ports[pi];
        if (pt.kind == Ntype::Memory_rdport_async && !pt.out.is_invalid()) {
          nodes.push_back({mems_[mi].node, static_cast<int>(mi), pi, nullptr});
        }
      }
      if (!mems_[mi].read_all.is_invalid()) {
        nodes.push_back({mems_[mi].node, static_cast<int>(mi), SIZE_MAX, nullptr});
      }
    }
    std::vector<size_t> waiting(nodes.size(), 0);
    absl::flat_hash_map<hhds::Class_index, std::vector<size_t>> waiters;
    std::vector<size_t> ready;
    for (size_t i = 0; i < nodes.size(); ++i) {
      absl::flat_hash_set<hhds::Class_index> seen;
      auto need = [&](const hhds::Pin_class& d) {
        if (d.is_invalid() || d.is_const() || name_of_.contains(d.get_class_index()) || !seen.insert(d.get_class_index()).second) {
          return;
        }
        waiters[d.get_class_index()].push_back(i);
        ++waiting[i];
      };
      if (nodes[i].mem >= 0 && nodes[i].port == SIZE_MAX) {
        // read_all has no combinational inputs -- except a loop-body array's, which is the value it
        // was handed with this trip's writes applied
        const auto& vm = mems_[static_cast<size_t>(nodes[i].mem)];
        if (vm.array) {
          need(vm.update);
          for (const auto& pt : vm.ports) {
            if (pt.kind == Ntype::Memory_rdport_write) {
              need(pt.addr);
              need(pt.din);
              need(pt.en);
            }
          }
        } else if (vm.view) {
          need(vm.bus);
          for (const auto& pt : vm.ports) {
            if (pt.kind == Ntype::Memory_rdport_write) {
              need(pt.addr);
              need(pt.din);
              need(pt.en);
            }
          }
        }
      } else if (nodes[i].mem >= 0) {
        const auto& vm = mems_[static_cast<size_t>(nodes[i].mem)];
        need(vm.ports[nodes[i].port].addr);
        if (vm.view && vm.name.empty()) {
          need(vm.bus);
        }
        if (!vm.array && !vm.fwd_prefix.empty() && vm.fwd_prefix[nodes[i].port] > 0) {
          int visible = 0;
          for (const auto& pt : vm.ports) {  // forwarding reads the first fwd_prefix write ports' operands
            if (pt.kind == Ntype::Memory_rdport_write && visible++ < vm.fwd_prefix[nodes[i].port] && may_forward(vm.ports[nodes[i].port], pt)) {
              need(pt.addr);
              need(pt.din);
              need(pt.en);
            }
          }
        }
        if (vm.array) {
          need(vm.update);
          int visible = 0;
          for (const auto& pt : vm.ports) {  // the writes this read sees: the first `rd_prefix` write ports
            if (pt.kind == Ntype::Memory_rdport_write && visible++ < vm.rd_prefix[nodes[i].port]) {
              need(pt.addr);
              need(pt.din);
              need(pt.en);
            }
          }
        }
      } else {
        for (const auto& sink : nodes[i].node.inp_sorted_pins()) {
          if (nodes[i].part != nullptr && !nodes[i].part->ins.contains(sink.get_port_id())) {
            continue;  // a loop part reads only its own cone's inputs
          }
          for (const auto& d : sink.get_driver_pins()) {
            if (d.get_master_node() == nodes[i].node) {
              continue;  // a compact loop's carry self-edge
            }
            need(d);
          }
        }
      }
      if (waiting[i] == 0) {
        ready.push_back(i);
      }
    }
    // First the order alone (nothing is emitted). When nothing is ready and cells remain, the
    // cells left are on, or behind, a ring: an instance among them is called early, with what it
    // still waits for read as settled values (see Late). The one waiting for the fewest drivers
    // goes first -- a choice that depends on the graph alone, so the text is stable.
    std::vector<uint8_t> forced(nodes.size(), 0);
    size_t done = 0;
    bool retry = false;
    for (size_t head = 0; done != nodes.size();) {
      if (head == ready.size()) {
        size_t pick = SIZE_MAX;
        for (size_t i = 0; i < nodes.size(); ++i) {
          if (waiting[i] == 0 || forced[i] != 0 || nodes[i].mem >= 0 || type_op_of(nodes[i].node) != Ntype_op::Sub || nodes[i].node.is_loop_subnode()) {
            continue;
          }
          const auto io = nodes[i].node.get_subnode_io();
          if (!io || livehd::graph_util::is_marker_module_name(io->get_name()) || !nodes[i].node.get_subnode_graph()) {
            continue;
          }
          if (pick == SIZE_MAX || waiting[i] < waiting[pick]) {
            pick = i;
          }
        }
        if (pick == SIZE_MAX && attempt == 0 && splittable) {
          retry = true;
          break;
        }
        if (pick == SIZE_MAX) {
          std::string names;
          for (size_t i = 0, shown = 0; i < nodes.size() && shown < 4; ++i) {
            if (waiting[i] != 0 && forced[i] == 0) {
              const auto op = type_op_of(nodes[i].node);
              names += std::format(
                  " {}{}", Ntype::get_name(op),
                  op == Ntype_op::Sub && nodes[i].node.get_subnode_io() ? std::format("({})", std::string(nodes[i].node.get_subnode_io()->get_name())) : "");
              ++shown;
            }
          }
          why = std::format("combinational cycle through cells that are not instances; stuck:{}", names);
          return false;
        }
        forced[pick] = 1;
        waiting[pick] = 0;
        ready.push_back(pick);
      }
      const auto i = ready[head++];
      ++done;
      std::vector<hhds::Pin_class> produced;
      if (nodes[i].mem >= 0) {
        const auto& mm = mems_[static_cast<size_t>(nodes[i].mem)];
        produced.push_back(nodes[i].port == SIZE_MAX ? mm.read_all : mm.ports[nodes[i].port].out);  // only THIS read's data
      } else {
        for (const auto& o : nodes[i].node.out_sorted_pins()) {
          if (nodes[i].part == nullptr || std::ranges::find(nodes[i].part->outs, o.get_port_id()) != nodes[i].part->outs.end()) {
            produced.push_back(o);
          }
        }
      }
      for (const auto& o : produced) {
        auto it = waiters.find(o.get_class_index());
        if (it == waiters.end()) {
          continue;
        }
        for (const auto w : it->second) {
          if (forced[w] == 0 && --waiting[w] == 0) {
            ready.push_back(w);
          }
        }
      }
    }
    if (retry) {
      continue;  // the ring needs the loops split: order again
    }
    // nest_arms: each cell's arm (the one Mux data input all its uses reach), consumers first.
    absl::flat_hash_set<size_t> sunk;
    if (root_->nest_arms) {
      using Arm = std::pair<hhds::Class_index, int>;
      absl::flat_hash_map<hhds::Class_index, Arm> home;  // cell -> its arm
      const auto movable = [](Ntype_op op) {
        switch (op) {
          case Ntype_op::Sum     :
          case Ntype_op::Mult    :
          case Ntype_op::And     :
          case Ntype_op::Or      :
          case Ntype_op::Xor     :
          case Ntype_op::Not     :
          case Ntype_op::Concat  :
          case Ntype_op::SHL     :
          case Ntype_op::SRA     :
          case Ntype_op::Sext    :
          case Ntype_op::Get_mask:
          case Ntype_op::Set_mask:
          case Ntype_op::LT      :
          case Ntype_op::GT      :
          case Ntype_op::EQ      :
          case Ntype_op::Mux     :
          case Ntype_op::Rxor    :
          case Ntype_op::Popcount:
          case Ntype_op::Ror     : return true;
          default                : return false;  // instances, state, division (its undefined-value report), ...
        }
      };
      for (auto r = ready.size(); r-- > 0;) {
        const auto i = ready[r];
        if (nodes[i].mem >= 0 || forced[i] != 0) {
          continue;
        }
        const auto node = nodes[i].node;
        // A recognized memory overlay is lowered as a view alias (its Mux) and placeholders (its
        // cone): neither is an ordinary cell, so neither moves nor takes arm cells.
        if (!movable(type_op_of(node)) || skip_.contains(node.get_debug_nid()) || overlay_at_.contains(node.get_debug_nid())) {
          continue;
        }
        std::optional<Arm> arm;
        bool ok = true;
        bool used = false;
        for (const auto& e : node.out_edges()) {
          used = true;
          const auto user = e.sink.get_master_node();
          std::optional<Arm> a;
          if (type_op_of(user) == Ntype_op::Mux && e.sink.get_port_id() != 0 && !overlay_at_.contains(user.get_debug_nid())) {
            a = Arm{user.get_class_index(), static_cast<int>(e.sink.get_port_id())};
          } else if (const auto h = home.find(user.get_class_index()); h != home.end()) {
            a = h->second;
          }
          if (!a || (arm && *arm != *a)) {
            ok = false;
            break;
          }
          arm = a;
        }
        if (ok && used && arm) {
          home.emplace(node.get_class_index(), *arm);
          sunk.insert(i);
        }
      }
      for (const auto i : ready) {  // dependency order inside each arm
        if (sunk.contains(i)) {
          arm_cells_[home.at(nodes[i].node.get_class_index())].push_back(nodes[i].node);
        }
      }
    }
    for (const auto i : ready) {
      if (sunk.contains(i)) {
        continue;  // emitted inside its Mux arm (emit_arm)
      }
      // An instance called before a driver it reads exists (it was called early, or it reads one of
      // its own outputs): that driver is a net read at its settled value.
      std::vector<hhds::Class_index> borrowed;
      std::vector<std::string> borrowed_as;
      if (nodes[i].mem < 0 && type_op_of(nodes[i].node) == Ntype_op::Sub && !nodes[i].node.is_loop_subnode()) {
        std::vector<hhds::Pin_class> missing;
        for (const auto& sink : nodes[i].node.inp_sorted_pins()) {
          for (const auto& d : sink.get_driver_pins()) {
            if (!d.is_invalid() && !d.is_const() && !name_of_.contains(d.get_class_index())
                && std::ranges::find(borrowed, d.get_class_index()) == borrowed.end()) {
              missing.push_back(d);
              borrowed.push_back(d.get_class_index());
            }
          }
        }
        borrowed.clear();
        for (const auto& d : missing) {
          const int bits = bits_of(d);
          if (bits <= 0) {
            why = "an instance on a ring reads a value of unknown width";
            return false;
          }
          const auto net = std::format("__late_{}", root_->late_count_++);
          b_.create_declare_stmts(net, "mut", max_str(bits, is_unsign(d)), min_str(bits, is_unsign(d)));
          const auto tmp = b_.create_settled_read_stmts(net);
          type_spec(tmp, d);
          name_of_[d.get_class_index()] = tmp;
          borrowed.push_back(d.get_class_index());
          borrowed_as.push_back(tmp);
          if (livehd::debug::env<"LHD_LG2LNAST_DEBUG">() != nullptr) {
            const auto dn = d.get_master_node();
            std::fprintf(stderr, "lg2lnast: %s: instance of %s reads %s late (driver: %s%s, %d bits)\n", std::string(graph_.get_name()).c_str(),
                         std::string(nodes[i].node.get_subnode_io()->get_name()).c_str(), net.c_str(), std::string(Ntype::get_name(type_op_of(dn))).c_str(),
                         dn == nodes[i].node ? " (itself)" : "", bits);
          }
          late_.push_back({d, net});
        }
      }
      bool ok = false;
      if (nodes[i].mem < 0) {
        const auto op = type_op_of(nodes[i].node);
        if (nodes[i].part != nullptr) {
          ok = lower_loop(nodes[i].node, nodes[i].part);
        } else if (op == Ntype_op::Div || op == Ntype_op::Rem) {
          Src_scope src(*this, nodes[i].node);
          ok = lower_node(nodes[i].node);
        } else {
          ok = lower_node(nodes[i].node);
        }
      } else if (nodes[i].port == SIZE_MAX) {
        ok = lower_read_all(mems_[static_cast<size_t>(nodes[i].mem)]);
      } else {
        Src_scope src(*this, mems_[static_cast<size_t>(nodes[i].mem)].node);
        ok = lower_async_read(mems_[static_cast<size_t>(nodes[i].mem)], nodes[i].port);
      }
      if (!ok) {
        return false;
      }
      for (size_t b = 0; b < borrowed.size(); ++b) {
        // Everyone else waits for the driver itself -- which the call just named, when the instance
        // reads one of its own outputs.
        if (auto it = name_of_.find(borrowed[b]); it != name_of_.end() && it->second == borrowed_as[b]) {
          name_of_.erase(it);
        }
      }
      flush();
    }
    for (const auto& late : late_) {
      auto value = operand(late.driver);
      if (!value) {
        return false;
      }
      store_raw(late.net, *value);
    }
    late_.clear();
    flush();
    break;
  }
  return true;
}

std::shared_ptr<Lnast> Lowering::run(livehd::lnast_stream::Sink* stream) {
  sink_ = stream;
  auto gio = graph_.get_io();
  if (!gio) {
    why = "no io";
    return nullptr;
  }
  // Same tree order as the slang front end: top { io, stmts }.
  b_.lnast = std::make_shared<Lnast>(graph_.get_name());
  b_.lnast->set_lambda_kind("mod");
  b_.lnast->set_verilog_origin(true);  // flops are state, not Pyrope feed-forward stages
  auto root = b_.lnast->set_root(Lnast_ntype::create_top());
  auto io_nid = b_.lnast->add_child(root, Lnast_ntype::create_io());
  auto in_tup = b_.lnast->add_child(io_nid, Lnast_ntype::create_tuple_add());
  auto out_tup = b_.lnast->add_child(io_nid, Lnast_ntype::create_tuple_add());
  b_.idx_stmts = b_.lnast->add_child(root, Lnast_ntype::create_stmts());

  for (const auto& d : gio->get_input_pin_decls()) {
    auto p = graph_.get_input_pin(d.name);
    auto entry = b_.lnast->add_child(in_tup, Lnast_ntype::create_store());
    b_.lnast->add_child(entry, Lnast_node::create_ref(std::string(d.name)));
    b_.lnast->add_child(entry, Lnast_node::create_const("nil"));
    add_type(entry, bits_of(p, *gio, d.name), d.unsign);
    name_of_.insert_or_assign(p.get_class_index(), std::string(d.name));
  }
  for (const auto& d : gio->get_output_pin_decls()) {
    auto p = graph_.get_output_pin(d.name);
    auto entry = b_.lnast->add_child(out_tup, Lnast_ntype::create_store());
    b_.lnast->add_child(entry, Lnast_node::create_ref(std::string(d.name)));
    b_.lnast->add_child(entry, Lnast_node::create_const("nil"));
    add_type(entry, bits_of(p, *gio, d.name), d.unsign);
    auto st = b_.lnast->add_child(entry, Lnast_ntype::create_stages());
    b_.lnast->add_child(st, Lnast_node::create_const("nil"));
    b_.lnast->add_child(st, Lnast_node::create_const("nil"));
  }
  for (const auto& pair : livehd::graph_util::release_pairs(graph_)) {
    for (auto entry = b_.lnast->get_first_child(pair.input ? in_tup : out_tup); !entry.is_invalid(); entry = b_.lnast->get_sibling_next(entry)) {
      if (b_.lnast->get_name(b_.lnast->get_first_child(entry)) != pair.value) {
        continue;
      }
      b_.lnast->add_port_attr(entry, pair.value, "drive", pair.drive);
      if (!pair.pad.empty()) {
        b_.lnast->add_port_attr(entry, pair.value, "pad", pair.pad);
      }
    }
  }

  if (sink_ != nullptr) {
    sink_->begin(b_.lnast);
  }

  // Registers first so every read of Q has a name.
  for (auto node : graph_.body().nodes(hhds::Node_order::forward)) {
    const bool latch = type_op_of(node) == Ntype_op::Latch;
    if (type_op_of(node) != Ntype_op::Flop && !latch) {
      continue;
    }
    // A comptime `pipe_min` makes this Flop a depth-d shift register (cgen_sim and cgen_verilog expand it to d chained
    // flops; `pipe_max` only bounds the range the tool may pick from, and the realized depth is `pipe_min`).
    int depth = 1;
    for (const char* pin : {"pipe_min", "pipe_max"}) {
      const auto drv = latch ? hhds::Pin_class{} : livehd::graph_util::get_driver_of_sink_name(node, pin);
      if (drv.is_invalid()) {
        continue;
      }
      if (!drv.is_const()) {
        why = std::format("flop with a run-time {} pin (a pipeline depth is a compile-time constant)", pin);
        return nullptr;
      }
      if (std::string_view(pin) == "pipe_min") {
        depth = std::max<int>(1, static_cast<int>(const_of(drv).to_just_i64()));
      }
    }
    auto q = node.get_driver_pin(0);
    auto nm = livehd::sim_names::state(node);
    if (nm.empty()) {
      nm = std::format("__reg{}", name_of_.size());
    }
    // `nil` init: the reset value and reset signal ride attr_set statements, exactly as the
    // slang front end spells them (a plain init would bind to the DEFAULT reset signal).
    b_.create_declare_stmts(nm, "reg", max_str(bits_of(q), is_unsign(q)), min_str(bits_of(q), is_unsign(q)), "nil");
    for (int i = 0; i < depth - 1; ++i) {  // the hidden stages ahead of Q, din side first
      b_.create_declare_stmts(livehd::sim_names::pipe_stage(nm, i), "reg", max_str(bits_of(q), is_unsign(q)), min_str(bits_of(q), is_unsign(q)), "nil");
    }
    name_of_.insert_or_assign(q.get_class_index(), nm);
    flop_next_.push_back({nm, node, latch, depth});
  }

  flush();
  for (auto node : graph_.body().nodes(hhds::Node_order::forward)) {
    if (type_op_of(node) == Ntype_op::Memory && !declare_memory(node)) {
      return nullptr;
    }
  }
  flush();

  if (!lower_cells()) {
    return nullptr;
  }
  // Outputs and register next values.
  for (const auto& d : gio->get_output_pin_decls()) {
    auto spin = graph_.get_output_pin(d.name);
    auto drs = spin.get_driver_pins();
    auto drv = drs.empty() ? hhds::Pin_class{} : *drs.begin();
    if (drv.is_invalid()) {
      continue;
    }
    auto o = operand(drv);
    if (!o) {
      return nullptr;
    }
    store_raw(std::string(d.name), *o);
  }
  flush();
  for (const auto& m : mems_) {
    Src_scope src(*this, m.node);
    if (!lower_memory_tail(m)) {
      return nullptr;
    }
    flush();
  }
  for (const auto& f : flop_next_) {
    if (!lower_flop_next(f)) {
      return nullptr;
    }
    flush();
  }
  if (sink_ != nullptr) {
    sink_->end();
  }
  return b_.lnast;
}

}  // namespace

void Pass_lg2lnast::setup() {
  Eprp_method m1("pass.lg2lnast", "lower lgraphs to ordinary front-end LNAST (prototype)", &Pass_lg2lnast::work);
  m1.add_label_optional("passes", "comma separated LNAST stream passes applied as statements are produced (balance)", "");
  register_pass(m1);
}

Pass_lg2lnast::Pass_lg2lnast(const Eprp_var& var) : Pass("pass.lg2lnast", var) {}

void Pass_lg2lnast::work(Eprp_var& var) {
  Pass_lg2lnast p(var);
  (void)lower(var.graphs, var.get("passes"), var.lnasts);
}

bool Pass_lg2lnast::lower(const std::vector<std::shared_ptr<hhds::Graph>>& graphs, std::string_view passes, std::vector<std::shared_ptr<Lnast>>& lnasts,
                          std::vector<std::pair<std::string, std::string>>* skipped, bool warn, bool sim_markers) {
  // A compact-loop body is lowered inline into its caller (a `for`); on its own it is not a module.
  absl::flat_hash_set<std::string> loop_bodies;
  for (const auto& g : graphs) {
    if (!g) {
      continue;
    }
    for (const auto& n : g->body().nodes(hhds::Node_order::forward)) {
      if (type_op_of(n) == Ntype_op::Sub && n.is_loop_subnode()) {
        if (auto cg = n.get_subnode_graph()) {
          loop_bodies.insert(std::string(cg->get_name()));
        }
      }
    }
  }
  for (const auto& g : graphs) {
    if (!g || loop_bodies.contains(g->get_name())) {
      continue;
    }
    Lowering lw(*g);
    lw.sim_markers = sim_markers;
    lw.nest_arms = sim_markers;
    // `passes`: comma separated stream passes (lnast/lnast_stream.hpp) run on the
    // statements as they are produced; the output is what the last one forwards.
    livehd::lnast_stream::Chain chain;
    livehd::lnast_stream::Tree_sink tree;
    std::string chain_error;
    if (!livehd::lnast_stream::parse_chain(std::string(passes), chain, chain_error)) {
      livehd::diag::warn("pass.lg2lnast", "bad-passes", "unsupported").msg("{}", chain_error).emit();
      return false;
    }
    auto ln = chain.empty() ? lw.run() : lw.run(&chain.link(tree));
    if (ln && !chain.empty()) {
      ln = tree.result();
    }
    if (!ln) {
      if (skipped != nullptr) {
        skipped->emplace_back(std::string(g->get_name()), lw.why);
      }
      if (warn) {
        livehd::diag::warn("pass.lg2lnast", "graph-skipped", "unsupported").msg("graph {} skipped: {}", std::string(g->get_name()), lw.why).emit();
      }
      continue;
    }
    lnasts.push_back(std::move(ln));
  }
  return true;
}
