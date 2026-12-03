// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "inline_sub.hpp"

#include <algorithm>
#include <format>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attr_carry.hpp"
#include "cell.hpp"
#include "diag.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "sim_program.hpp"
#include "synth_policy.hpp"

namespace livehd::graph_util {

namespace detail {

// IO declaration lookups hhds only answers by walking every declaration of a
// graph: an output decl by port id (GraphIO keeps decls searchable by name
// only) and the name of a graph input pin (Graph::pin_name scans every input).
// The boundary fit check and resolve_driver ask once per connection, which is
// O(ports) apiece -- quadratic across a wide wrapper's boundary. Each graph /
// definition is indexed once, on first use. Decls do not change while
// instances are being spliced.
class Io_decl_index {
public:
  [[nodiscard]] const hhds::GraphIO::DeclaredIoPin* output_decl(const std::shared_ptr<hhds::GraphIO>& io, hhds::Port_id port) {
    auto [it, fresh] = outputs_.try_emplace(io.get());
    if (fresh) {
      keepalive_.push_back(io);  // a released GraphIO must not hand its address to another
      const auto& decls = io->get_output_pin_decls();
      for (size_t i = 0; i < decls.size(); ++i) {
        it->second.try_emplace(decls[i].port_id, &decls[i]);  // first decl per port, as a walk finds it
      }
    }
    const auto dit = it->second.find(port);
    return dit != it->second.end() ? dit->second : nullptr;
  }

  // hhds's own name of `pin`, a pin of `graph`'s input node (Pin_class::get_pin_name).
  [[nodiscard]] std::string_view input_name(hhds::Graph& graph, const hhds::Pin_class& pin) {
    auto [it, fresh] = inputs_.try_emplace(&graph);
    if (fresh) {
      if (const auto io = graph.get_io()) {
        keepalive_.push_back(io);
        for (const auto& d : io->get_input_pin_decls()) {
          if (auto ip = graph.get_input_pin(d.name); !ip.is_invalid()) {
            it->second.try_emplace(canonical(ip), d.name);
          }
        }
      }
    }
    const auto nit = it->second.find(canonical(pin));
    return nit != it->second.end() ? nit->second : pin.get_pin_name();
  }

private:
  [[nodiscard]] static hhds::Pid canonical(const hhds::Pin_class& pin) { return pin.get_debug_pid() & ~static_cast<hhds::Pid>(2); }

  absl::flat_hash_map<const hhds::GraphIO*, absl::flat_hash_map<hhds::Port_id, const hhds::GraphIO::DeclaredIoPin*>> outputs_;
  absl::flat_hash_map<const hhds::Graph*, absl::flat_hash_map<hhds::Pid, std::string_view>> inputs_;  // names live in the decls
  std::vector<std::shared_ptr<hhds::GraphIO>>                                               keepalive_;
};

// What a Host_inliner batch keeps across its splices.
struct Host_state {
  // The host's simulation_init program: decoded on the first spliced callee
  // that carries a program, re-encoded by flush().
  std::optional<livehd::sim_ir::Node> program;
  // The same wide neighbor is met by many splices: index each graph and
  // definition once per batch.
  Io_decl_index                       io_decls;
  // The batch's wall deadline (unset = none) and whether a splice stopped at it.
  livehd::work_clock::time_point      deadline{};
  bool                                budget_spent = false;
};

}  // namespace detail

namespace {
bool driver_fits_port_impl(const hhds::Pin_class& driver, int bits, bool is_signed, detail::Io_decl_index* io_decls);
}  // namespace

namespace {

// Would hhds mint `ports` ((port, is_driver), in this order) on a pin-less node
// in O(ports) list steps? hhds::Graph::find_or_create_pin keeps a node's pins
// in one port-sorted list and walks it from the head -- or from just past the
// pin the previous create on that node minted, when that pin's port is
// smaller (its append cursor) -- up to the insertion point. This replays that
// walk over the ports minted so far and gives up past 4 steps per port. Only
// the cost depends on it: the pins are the same in any order.
bool mints_in_linear_steps(const std::vector<std::pair<hhds::Port_id, bool>>& ports) {
  const size_t            budget = 4 * ports.size() + 64;
  size_t                  steps  = 0;
  std::set<hhds::Port_id> minted;
  auto                    cursor = minted.end();
  for (const auto& entry : ports) {
    const auto port = entry.first;
    if (port == 0) {
      continue;  // the node itself
    }
    auto it = cursor != minted.end() && *cursor < port ? std::next(cursor) : minted.begin();
    for (; it != minted.end() && *it < port; ++it) {
      if (++steps > budget) {
        return false;
      }
    }
    if (it != minted.end() && *it == port) {
      continue;  // found: hhds leaves its cursor where it was
    }
    cursor = minted.insert(it, port);
  }
  return true;
}

class Sub_inliner {
public:
  Sub_inliner(hhds::Graph* parent, const hhds::Node_class& inst, std::string_view from_pass, hhds::Graph* def = nullptr,
              bool name_state = false, bool prefix_instance = true, bool inherit_color = false,
              const std::optional<std::string>& state_name = std::nullopt, detail::Host_state* host_state = nullptr)
      : parent_(parent)
      , inst_(inst)
      , from_pass_(from_pass)
      , def_(def)
      , name_state_(name_state)
      , prefix_instance_(prefix_instance)
      , inherit_color_(inherit_color)
      , state_name_(state_name)
      , host_state_(host_state) {}

  bool run();

  // The Sub clones this splice created, in creation (= ascending node id) order.
  [[nodiscard]] const std::vector<hhds::Node_class>& cloned_subs() const { return cloned_subs_; }
  // Every body node and its clone in the parent (child node -> parent clone).
  [[nodiscard]] const absl::flat_hash_map<hhds::Node_class, hhds::Node_class>& node_map() const { return node_map_; }

private:
  hhds::Graph*               parent_;
  hhds::Node_class           inst_;
  std::string_view           from_pass_;
  // Explicit body, for an instance whose def is NOT in the parent's own graph
  // library (a `lec --lib` cell model lives in a side library, so
  // get_subnode_graph() is null for it). nullptr = resolve the ordinary way.
  hhds::Graph*               def_             = nullptr;
  // Name an UNNAMED spliced state node after the instance (see the header): a
  // cell model's internal flop carries no name attr, so the cut would otherwise
  // be keyed on a synthesized net name that corresponds to nothing.
  bool                       name_state_      = false;
  // False drops a NAMED instance's component too; an unnamed or `__flat___*`
  // instance adds none either way (logical_instance_prefix).
  bool                       prefix_instance_ = true;
  bool                       inherit_color_   = false;
  // Replaces the body's own name on every spliced flop/latch (see the header):
  // non-empty is prefixed like any name, empty leaves the node unnamed.
  std::optional<std::string> state_name_;
  // The Host_inliner batch this splice belongs to (nullptr = a lone splice:
  // merge simulation_init now, index decls for this splice only).
  detail::Host_state*        host_state_ = nullptr;
  detail::Io_decl_index      own_io_decls_;
  hhds::Graph*               child_ = nullptr;
  std::string                prefix_;

  absl::flat_hash_map<hhds::Node_class, hhds::Node_class> node_map_;   // child node -> parent clone
  absl::flat_hash_map<hhds::Pin_class, hhds::Pin_class>   pin_cache_;  // child driver -> parent driver
  absl::flat_hash_map<std::string, uint32_t>              in_name2pid_;
  absl::flat_hash_map<uint32_t, std::string>              out_pid2name_;
  absl::flat_hash_map<hhds::Pin_class, hhds::Pin_class>   fit_source_;  // fit_boundary driver -> the driver it fits
  bool                                                    failed_ = false;

  // Every Sub clone's pin with a non-zero port, by (clone nid, port, is_driver).
  // hhds keeps a node's pins in ONE sorted singly-linked list, so a
  // create_*_pin(port) that finds an existing pin walks that list. A nested
  // Sub clone gets one pin per declared port up front (create_nodes), and
  // resolving each of its drivers then walked the list again: Theta(P^2) per
  // nested instance, and a netlist region wrapper has tens of thousands of
  // ports (the cva6 netlist LEC sat >9 min in find_or_create_pin). Each pin
  // still goes through hhds ONCE, at the same point as before -- same pin ids,
  // same direction marks -- and every later request is answered here.
  absl::flat_hash_map<std::tuple<hhds::Nid, hhds::Port_id, bool>, hhds::Pin_class> clone_pins_;
  // The instance's input sink pin of each port, indexed on first use (see
  // driver_feeding_inst_port) instead of a walk over every instance sink per
  // resolved child input.
  absl::flat_hash_map<uint32_t, hhds::Pin_class>                                   inst_input_sink_;
  bool                                                                             inst_inputs_indexed_ = false;
  std::vector<hhds::Node_class>                                                    cloned_subs_;
  uint32_t                                                                         deadline_ticks_ = 0;
  // Work units per splice step (a node clone or edge rewire, ~1-4 us):
  // work_clock charges 250 units per ~ms of cvc5.
  static constexpr int64_t                                                         kInlineUnitsPerStep = 1;

  // The batch deadline (Host_inliner) has passed: checked once every 4096
  // steps of a splice's node walks, so a lone splice or an unset deadline
  // costs one compare per step. Sets failed_: the caller abandons the host.
  // Each step is counted work (livehd::work_clock, kInlineUnitsPerStep), so the
  // run allowance stops a splice at the same step on any machine and load.
  [[nodiscard]] bool past_deadline() {
    livehd::work_clock::charge(kInlineUnitsPerStep);
    if (host_state_ == nullptr || host_state_->deadline == livehd::work_clock::time_point{} || (++deadline_ticks_ & 4095U) != 0) {
      return false;
    }
    if (livehd::work_clock::now() < host_state_->deadline) {
      return false;
    }
    host_state_->budget_spent = true;
    failed_                = true;
    return true;
  }

  [[nodiscard]] hhds::Pin_class        clone_pin(const hhds::Node_class& neo, hhds::Port_id pid, bool driver);
  [[nodiscard]] std::string_view       child_input_name(const hhds::Pin_class& pin);
  [[nodiscard]] detail::Io_decl_index& io_decls() { return host_state_ != nullptr ? host_state_->io_decls : own_io_decls_; }
  [[nodiscard]] bool                   fits(const hhds::Pin_class& driver, int bits, bool is_signed) {
    return driver_fits_port_impl(driver, bits, is_signed, &io_decls());
  }

  void                          fit_boundary();
  [[nodiscard]] hhds::Pin_class add_fit(const hhds::Pin_class& driver, int bits, bool is_signed);
  [[nodiscard]] bool            fit_loops_back(hhds::Pin_class src, const hhds::Pin_class& sink) const;
  [[noreturn]] void             report_cycle(const hhds::Pin_class& at);
  void                          create_nodes();
  void                          wire_edges();
  void                          rewire_instance_outputs();
  [[nodiscard]] hhds::Pin_class resolve_driver(const hhds::Pin_class& d);
  [[nodiscard]] hhds::Pin_class resolve_output_of(std::string_view oname);
  [[nodiscard]] hhds::Pin_class driver_feeding_inst_port(uint32_t pid);
  void                          carry_node_attrs(const hhds::Node_class& orig, const hhds::Node_class& neo);
  void                          carry_driver_attrs(const hhds::Pin_class& orig, const hhds::Pin_class& neo);
};

void Sub_inliner::carry_node_attrs(const hhds::Node_class& orig, const hhds::Node_class& neo) {
  graph_util::carry_node_attrs(orig,
                               neo,
                               {.names            = false,
                                .colors           = false,
                                .placement        = false,
                                .analysis         = false,
                                .synth_policy     = false,
                                .aggregate_origin = false,
                                .matches          = false});
  if (orig.attr(livehd::attrs::preroute_exclude).has() || inst_.attr(livehd::attrs::preroute_exclude).has()
      || child_->get_input_node().attr(livehd::attrs::preroute_exclude).has()) {
    neo.attr(livehd::attrs::preroute_exclude).set();
  }
  const auto op = type_op_of(orig);
  auto policy = orig.attr(livehd::attrs::synth_policy).has() ? synth_attr::read(orig.attr(livehd::attrs::synth_policy).get()) : synth_attr::Policy{};
  if (auto a = inst_.attr(livehd::attrs::synth_policy); a.has()) {auto call=synth_attr::read(a.get()); if(!call.contains("_specialized")) synth_attr::rescope(policy,call);}
  if (!policy.empty()) neo.attr(livehd::attrs::synth_policy).set(synth_attr::write(policy));
  if (state_name_.has_value() && (is_type_flop(orig) || op == Ntype_op::Latch)) {
    if (!state_name_->empty()) {
      neo.attr(hhds::attrs::name).set(prefix_ + *state_name_);
    } else if (name_state_ && (is_type_flop(neo) || type_op_of(neo) == Ntype_op::Latch) && !prefix_.empty()) {
      neo.attr(hhds::attrs::name).set(prefix_.substr(0, prefix_.size() - 1));
    }
  } else if (has_name(orig)) {
    auto nm = std::string{node_name_of(orig)};
    // fproperty/lgassert marker Subs pack "<kind>\x1f<loc>\x1f<msg>" into the name
    // attr; a prefix would corrupt the kind field (cgen/pass.formal parse it up to
    // the first \x1f -- an assume would re-emit as an assert). The payload is
    // parsed, never used as an identifier: copy it verbatim.
    neo.attr(hhds::attrs::name).set(nm.find('\x1f') == std::string::npos ? prefix_ + nm : nm);
  } else if (name_state_ && (is_type_flop(neo) || op == Ntype_op::Latch) && !prefix_.empty()) {
    // Unnamed spliced STATE (a flop, or the latch of a latch cell): take the instance's own name (prefix_ minus its
    // trailing '.'). Done here, once per spliced node, instead of re-walking the
    // parent body after every inline.
    neo.attr(hhds::attrs::name).set(prefix_.substr(0, prefix_.size() - 1));
  } else if (op == Ntype_op::Sub && !prefix_.empty() && !orig.is_loop_subnode()) {
    // An ANONYMOUS nested instance is hierarchy-transparent: everything below it
    // sits logically directly under the instance being inlined (`inst.q`).
    // Cloned unnamed, it would sit directly under the PARENT instead, so the
    // next inline of it (prefix "") drops `inst.` from every name below it --
    // two instances of one def holding an anonymous wrapper (cgen/abc region
    // wrappers, `__flat___<module>`) then collapse onto the same logical state
    // names and the LEC encoder refuses them as ambiguous. Keep the position as
    // a reserved transparent component: logical_instance_prefix of the clone is
    // prefix_ again, and logical_hier_name of anything under it keeps `inst.`.
    // (A replicated loop site keeps its anonymity: its occurrence ordinal is
    // its identity, and a transparent name would swallow it.)
    std::string def;
    if (const auto io = orig.get_subnode_io()) {
      def = std::string{io->get_name()};
    }
    std::replace(def.begin(), def.end(), '.', '_');  // one dot-free component (as cgen's flat module name)
    neo.attr(hhds::attrs::name).set(prefix_ + std::string{transparent_instance_prefix} + def);
  }
  carry_srcid(orig, neo, child_->source_locator(), parent_->source_locator());
  if (inherit_color_ && has_color(inst_)) {
    set_color(neo, color_of(inst_));
  }
  // A color on an absorbed node is meaningless in the parent's id space (colors
  // are per-def), and pass.color recolors the parent right after. Dropping it is
  // the honest move: carrying it would silently claim the child's region ids mean
  // something here.
  // Scalar-replacement provenance, or the spliced bits of a blasted register
  // stop being recognizable as ONE register. pass.semdiff reassembles a mapped
  // `q_0..q_15` into the ref's single wide `q` from exactly these five, and the
  // LEC inlines the netlist's region defs into the top before it pairs state --
  // so dropping them here is what left br_arb_weighted_rr with 96 unpaired impl
  // flops, a flop-cut inductive miter built from the 18 that did pair, and a
  // PROVEN that disagreed with a real lgyosys counterexample.
  //
  // `aggregate_origin` is a hierarchical NAME and follows the same prefixing
  // rule the `name` attr does above; the ordinals are positions inside the
  // register and are position-invariant, so they copy verbatim.
  if (auto a = orig.attr(livehd::attrs::aggregate_origin); a.has() && !a.get().empty()) {
    neo.attr(livehd::attrs::aggregate_origin).set(prefix_ + std::string{a.get()});
  }
}

void Sub_inliner::carry_driver_attrs(const hhds::Pin_class& orig, const hhds::Pin_class& neo) {
  carry_pin_attrs(orig, neo, {.names = false, .placement = false, .matches = false});
  if (auto a = orig.attr(livehd::attrs::pin_name); a.has()) {
    set_pin_name(neo, prefix_ + std::string{a.get()});  // wire names are per-def: prefix like node names
  }
}

// Spell every unfit connection as the fit its port performs (inline_sub.hpp,
// Sub port boundary), in the PARENT and before anything is cloned, so the
// splice below reads the fitted value through ordinary parent nodes. Outputs
// go first: an instance output that feeds one of the instance's own inputs is
// then read through its output fit, which the input check sees as the driver
// it really is.
void Sub_inliner::fit_boundary() {
  const auto gio = child_->get_io();

  // An output crosses TWO declarations, exactly as cgen spells it: the
  // callee's port, then the parent net the instance output drives (the
  // instance pin's own stamp; bitwidth seeds it from the port, so the two
  // normally agree). When that net is no wider than the port, only its low
  // bits survive and the port leaves those untouched, so the net alone decides.
  struct Out_fit {
    hhds::Pin_class                   drv;    // the instance's output driver pin
    std::vector<std::pair<int, bool>> steps;  // (bits, signed), applied in order
  };
  std::vector<Out_fit> out_fits;
  for (auto drv : inst_.out_sorted_pins()) {  // only outputs somebody reads
    const auto oit = out_pid2name_.find(static_cast<uint32_t>(drv.get_port_id()));
    if (oit == out_pid2name_.end()) {
      continue;
    }
    const auto opin  = child_->get_output_pin(oit->second);
    const auto inner = opin.is_invalid() ? hhds::Pin_class{} : opin.get_driver_pin();  // an output pin is a sink: one driver
    if (inner.is_invalid()) {
      continue;
    }
    const int  bits      = sub_port_width(opin, *gio, oit->second);
    const bool is_signed = !gio->is_unsign(oit->second);
    const int  net_bits  = bits_of(drv);
    const bool net_sign  = !is_unsign(drv);
    Out_fit    f{drv, {}};
    if (net_bits != 0 && net_bits <= bits) {
      if (!fits(inner, net_bits, net_sign)) {
        f.steps.emplace_back(net_bits, net_sign);
      }
    } else {
      const bool port_step = !fits(inner, bits, is_signed);
      if (port_step) {
        f.steps.emplace_back(bits, is_signed);
      }
      // A wider net extends the port's value by the port's sign.
      if (net_bits != 0 && (port_step ? !range_fits_port(bits, is_signed, net_bits, net_sign) : !fits(inner, net_bits, net_sign))) {
        f.steps.emplace_back(net_bits, net_sign);
      }
    }
    if (!f.steps.empty()) {
      out_fits.push_back(std::move(f));
    }
  }
  for (const auto& f : out_fits) {
    std::vector<hhds::Pin_class> readers;  // collect first: the rewire edits this fanout
    for (const auto& e : f.drv.out_edges()) {
      readers.push_back(e.sink);
    }
    auto fitted = f.drv;
    for (const auto& [bits, is_signed] : f.steps) {
      fitted = add_fit(fitted, bits, is_signed);
    }
    for (const auto& sink : readers) {
      sink.del_sink(f.drv);
      fitted.connect_sink(sink);
    }
  }

  // An input the child never reads needs no fit: nothing observes it.
  absl::flat_hash_map<uint32_t, std::string_view> in_pid2name;
  for (const auto& [name, pid] : in_name2pid_) {
    in_pid2name.emplace(pid, name);
  }
  struct In_fit {
    hhds::Pin_class driver;
    hhds::Pin_class sink;  // the instance's input sink pin
    int             bits;
    bool            is_signed;
  };
  std::vector<In_fit> in_fits;
  for (auto sink : inst_.inp_sorted_pins()) {
    const auto nit = in_pid2name.find(static_cast<uint32_t>(sink.get_port_id()));
    if (nit == in_pid2name.end()) {
      continue;
    }
    const auto ipin = child_->get_input_pin(std::string{nit->second});
    if (ipin.is_invalid() || !ipin.has_sink()) {
      continue;
    }
    const int  bits      = sub_port_width(ipin, *gio, nit->second);
    const bool is_signed = !gio->is_unsign(nit->second);
    for (auto driver : sink.get_driver_pins()) {
      if (!fits(driver, bits, is_signed)) {
        in_fits.push_back(In_fit{driver, sink, bits, is_signed});
      }
    }
  }
  for (const auto& f : in_fits) {
    const auto fitted = add_fit(f.driver, f.bits, f.is_signed);
    f.sink.del_sink(f.driver);
    fitted.connect_sink(f.sink);
  }
}

// One fit node in the parent, colored like a clone of the body would be.
hhds::Pin_class Sub_inliner::add_fit(const hhds::Pin_class& driver, int bits, bool is_signed) {
  auto fitted = fit_to_port(*parent_, driver, bits, is_signed);
  if (fitted != driver && (inst_.attr(livehd::attrs::preroute_exclude).has()
                           || child_->get_input_node().attr(livehd::attrs::preroute_exclude).has())) {
    fitted.get_master_node().attr(livehd::attrs::preroute_exclude).set();
  }
  if (inherit_color_ && has_color(inst_)) {
    set_color(fitted.get_master_node(), color_of(inst_));
  }
  fit_source_.emplace(fitted, driver);
  return fitted;
}

// Does `src` reach `sink` back through fit nodes only? A feed-through cycle
// (`y = a` in the child, the parent wiring inst.y back into inst.a) is caught
// by resolve_driver's alias walk, but once fit_boundary put a fit on that loop
// the walk stops at the fit's driver, and rewiring inst.y's reader -- the fit
// itself -- to that driver would close a silent combinational self-loop.
bool Sub_inliner::fit_loops_back(hhds::Pin_class src, const hhds::Pin_class& sink) const {
  const auto target = sink.get_master_node();
  for (auto it = fit_source_.find(src); it != fit_source_.end(); it = fit_source_.find(src)) {
    if (src.get_master_node() == target) {
      return true;
    }
    src = it->second;
  }
  return false;
}

void Sub_inliner::report_cycle(const hhds::Pin_class& at) {
  failed_ = true;
  livehd::diag::err(from_pass_, "inline-cycle", "unsupported")
      .msg("inline: combinational feed-through cycle through instance '{}' at '{}{}'",
           default_instance_name(inst_),
           prefix_,
           wire_name(at))
      .fatal();
}

void Sub_inliner::create_nodes() {
  for (auto n : child_->body().nodes(hhds::Node_order::forward)) {
    if (past_deadline()) {
      return;
    }
    if (n.is_invalid() || is_builtin_node(n) || node_map_.contains(n)) {
      continue;
    }
    auto op = type_op_of(n);
    if (op == Ntype_op::IO || op == Ntype_op::Invalid) {
      continue;  // IO dissolves into the boundary; constants are recreated per consuming edge
    }
    auto neo = create_typed_node(*parent_, op);
    if (op == Ntype_op::Sub) {
      // A sub inside the child stays a sub: this transform is single-level, and
      // the target def already lives in the same library the parent resolves
      // through, so the gid binds without cloning anything.
      if (auto io = n.get_subnode_io()) {
        if (auto loop = n.subnode_loop()) {
          neo.set_subnode(io, *loop);
        } else {
          neo.set_subnode(io);
        }

        // Preserve the complete call boundary, including declared ports with
        // no parent-side edge.  HHDS hierarchy resolution crosses a child's
        // output node through the corresponding instance driver pin even when
        // that output is otherwise dead.  Edge-driven cloning alone therefore
        // leaves a nested Sub structurally incomplete: walking an internally
        // driven but unused output asks for a pin that was never created.  The
        // same applies to an internally read, unconnected input.
        //
        // Inputs then outputs, each in declaration order: the order the
        // inliner has always minted them in, so the clone gets the same pin
        // ids (hhds numbers a pin by creation). hhds keeps a node's pins in one
        // port-sorted list and resumes a create just past the previous one
        // when that one had a smaller port, so two ascending runs -- every
        // front end's GraphIO, where declaration order IS port order -- cost
        // O(ports) in all. An unsorted declaration list goes through
        // mints_in_linear_steps: the input splitter's (`a` at port 1, outputs
        // W+1 down to 2) inserts every pin next to the head and stays in
        // declaration order; an order that would walk the list per pin is
        // minted in one ascending pass instead -- the same pins, other ids.
        const auto& ins     = io->get_input_pin_decls();
        const auto& outs    = io->get_output_pin_decls();
        auto        by_port = [](const auto& a, const auto& b) { return a.port_id < b.port_id; };
        if (std::is_sorted(ins.begin(), ins.end(), by_port) && std::is_sorted(outs.begin(), outs.end(), by_port)) {
          for (const auto& d : ins) {
            (void)clone_pin(neo, d.port_id, false);
          }
          for (const auto& d : outs) {
            (void)clone_pin(neo, d.port_id, true);
          }
        } else {
          std::vector<std::pair<hhds::Port_id, bool>> ports;  // (port, is_driver), in mint order
          ports.reserve(ins.size() + outs.size());
          for (const auto& d : ins) {
            ports.emplace_back(d.port_id, false);
          }
          for (const auto& d : outs) {
            ports.emplace_back(d.port_id, true);
          }
          if (!mints_in_linear_steps(ports)) {
            std::sort(ports.begin(), ports.end());
          }
          for (const auto& [port, driver] : ports) {
            (void)clone_pin(neo, port, driver);
          }
        }
      }
      cloned_subs_.push_back(neo);
    }
    node_map_[n] = neo;
    carry_node_attrs(n, neo);
    // Driver pin 0 rides with the NODE, not with the edge tables: a
    // single-output cell whose output has zero fanout (a dead hold-mux cprop
    // bypassed but did not delete) never appears as an edge driver, so the
    // edge-driven carry in resolve_driver() would clone it at bits==0 -- an
    // unsized cell that trips debug_assert_cells_sized at the next cprop
    // entry (same bug class as pass_partition carry_node_attrs). Port 0 is
    // THE driver of every single-output op and create_driver_pin(0) is the
    // non-allocating node-as-pin handle on both sides; live pins get the same
    // values re-stamped by resolve_driver (idempotent). Multi-driver ops
    // (Sub/Memory/Flop) are excluded: their outputs carry per-port decls.
    if (!Ntype::has_multiple_driver_pins(op)) {
      carry_driver_attrs(n.create_driver_pin(0), neo.create_driver_pin(0));
    }
  }
}

// A clone's pin. Only a Sub clone goes through clone_pins_: it is the one cell
// with a pin per declared port (create_nodes), so a lookup on it walks a long
// list. Every other cell has a handful of pins, and asking hhds again is
// cheaper than a map entry per pin -- recording every pin of every clone cost
// the minion LEC ~20% of its run. Port 0 is the node itself: no list walk.
hhds::Pin_class Sub_inliner::clone_pin(const hhds::Node_class& neo, hhds::Port_id pid, bool driver) {
  if (pid == 0 || type_op_of(neo) != Ntype_op::Sub) {
    return driver ? neo.create_driver_pin(pid) : neo.create_sink_pin(pid);
  }
  auto [it, fresh] = clone_pins_.try_emplace(std::tuple{neo.get_debug_nid() & ~static_cast<hhds::Nid>(3), pid, driver});
  if (fresh) {
    it->second = driver ? neo.create_driver_pin(pid) : neo.create_sink_pin(pid);
  }
  return it->second;
}

// pin_name_of(pin) for a pin of the child's input node, without hhds's scan
// over every input of the graph.
std::string_view Sub_inliner::child_input_name(const hhds::Pin_class& pin) {
  if (auto a = pin.attr(livehd::attrs::pin_name); a.has()) {
    return pin_name_of(pin);  // a caller-stamped override wins (pin_name_of)
  }
  return io_decls().input_name(*child_, pin);
}

// The parent-side driver feeding instance port `pid`, or an invalid pin when the
// parent left that port unconnected.
hhds::Pin_class Sub_inliner::driver_feeding_inst_port(uint32_t pid) {
  // The instance's sink pins are indexed once (a splice never adds or removes
  // one); the driver is still read here, per request, from the live edge, and
  // only for the port asked about. First sink per port wins, as the old walk's
  // `break` did. Read-only pin walk; the const clone below is deliberately
  // OUTSIDE it: it creates a node in the parent graph, which holds the instance.
  if (!inst_inputs_indexed_) {
    inst_inputs_indexed_ = true;
    for (auto sink : inst_.inp_sorted_pins()) {
      inst_input_sink_.try_emplace(static_cast<uint32_t>(sink.get_port_id()), sink);
    }
  }
  const auto      sit = inst_input_sink_.find(pid);
  hhds::Pin_class drv = sit != inst_input_sink_.end() ? sit->second.get_driver_pin() : hhds::Pin_class{};  // one driver per sink
  if (drv.is_invalid()) {
    return {};
  }
  if (drv.is_const()) {
    return create_const(*parent_, const_of(drv));
  }
  return drv;  // already a parent pin -- single-level inline needs no hop
}

// Parent driver pin for the child-local driver pin `d`. A child graph input pops
// out to whatever the parent wired into the instance port; anything else is the
// clone's own driver.
hhds::Pin_class Sub_inliner::resolve_driver(const hhds::Pin_class& d) {
  // Inlining a neighboring pass-through can turn a pin-level acyclic path
  // into a self-edge on this instance. Follow those IO aliases before deleting
  // the instance; retaining one of its own output pins would disconnect the
  // reader when del_node() removes that pin. This walk is per pin, so an
  // apparent cycle between independent lanes is resolved without recursion.
  std::vector<hhds::Pin_class>         path;
  absl::flat_hash_set<hhds::Pin_class> seen;
  hhds::Pin_class                      cur = d;
  hhds::Pin_class                      res;
  while (!cur.is_invalid()) {
    if (auto it = pin_cache_.find(cur); it != pin_cache_.end()) {
      res = it->second;
      break;
    }
    if (!seen.insert(cur).second) {
      report_cycle(cur);
    }
    path.push_back(cur);
    if (cur.is_const()) {
      res = create_const(*parent_, const_of(cur));
      break;
    }
    if (!is_graph_input_pin(cur)) {
      if (auto it = node_map_.find(cur.get_master_node()); it != node_map_.end()) {
        res = clone_pin(it->second, cur.get_port_id(), true);
        carry_driver_attrs(cur, res);
      }
      break;
    }
    const auto pit = in_name2pid_.find(child_input_name(cur));
    if (pit == in_name2pid_.end()) {
      break;
    }
    auto parent_driver = driver_feeding_inst_port(pit->second);
    if (parent_driver.is_invalid() || parent_driver.is_const() || parent_driver.get_master_node() != inst_) {
      res = parent_driver;
      break;
    }
    const auto oit = out_pid2name_.find(static_cast<uint32_t>(parent_driver.get_port_id()));
    if (oit == out_pid2name_.end()) {
      break;
    }
    auto output = child_->get_output_pin(oit->second);
    cur         = {};
    if (!output.is_invalid()) {
      cur = output.get_driver_pin();  // a graph output pin is a sink: one driver
    }
  }
  if (!res.is_invalid()) {
    if (!res.is_const() && (inst_.attr(livehd::attrs::preroute_exclude).has()
                           || child_->get_input_node().attr(livehd::attrs::preroute_exclude).has())) {
      res.attr(livehd::attrs::preroute_net_exclude).set();
    }
    for (const auto& pin : path) {
      carry_signal_roles(pin, res);
      carry_preroute_exclusion(pin, res);
      pin_cache_[pin] = res;
    }
  }
  return res;
}

// The parent driver behind the child's output port `oname` -- the child-internal
// driver, itself resolved (so a child feed-through lands on the parent's own
// driver, and a constant output is cloned into the parent).
hhds::Pin_class Sub_inliner::resolve_output_of(std::string_view oname) {
  auto opin = child_->get_output_pin(std::string{oname});
  if (opin.is_invalid()) {
    return {};
  }
  auto drv = opin.get_driver_pin();  // output pin is a sink: at most one driver
  if (drv.is_invalid()) {
    return {};  // declared but undriven
  }
  if (drv.is_const()) {
    return create_const(*parent_, const_of(drv));
  }
  return resolve_driver(drv);
}

void Sub_inliner::wire_edges() {
  for (auto n : child_->body().nodes(hhds::Node_order::forward)) {
    if (failed_ || past_deadline()) {
      return;
    }
    auto it = node_map_.find(n);
    if (it == node_map_.end()) {
      continue;  // consts and builtins: not cloned
    }
    auto neo = it->second;
    // SNAPSHOT: the body below creates pins/nodes and adds edges, and
    // resolve_driver() can clone a child constant into the parent. The walk is
    // over the CHILD body, but keeping a snapshot makes it immune to any
    // mutation either graph sees mid-loop -- the old inp_edges() materialized
    // for exactly this reason.
    for (auto sink : n.inp_pins_snapshot()) {
      auto sp = clone_pin(neo, sink.get_port_id(), false);
      for (auto driver : sink.get_driver_pins()) {
        if (driver.is_const()) {
          create_const(*parent_, const_of(driver)).connect_sink(sp);
        } else if (auto dp = resolve_driver(driver); !dp.is_invalid()) {
          dp.connect_sink(sp);
        }
      }
    }
  }
}

// Everything the instance drove now reads the child-internal driver directly.
void Sub_inliner::rewire_instance_outputs() {
  // SNAPSHOT: the loop below both adds edges and (via the caller) deletes the
  // node it is walking, so the whole fanout is collected first. A driver's
  // fanout is a SET, so the inner read stays edge-shaped; out_sorted_pins()
  // only saves decoding the instance's SINK-pin edges on the way there.
  std::vector<std::pair<uint32_t, hhds::Pin_class>> readers;
  for (auto drv : inst_.out_sorted_pins()) {
    const auto pid = static_cast<uint32_t>(drv.get_port_id());
    for (const auto& e : drv.out_edges()) {
      readers.emplace_back(pid, e.sink);
    }
  }
  // Resolve every output before rewiring: a feed-through can read another
  // instance input, which must still have its original, single driver.
  std::vector<std::pair<hhds::Pin_class, hhds::Pin_class>> rewires;
  for (const auto& [pid, sink] : readers) {
    if (failed_ || past_deadline()) {
      return;
    }
    auto oit = out_pid2name_.find(pid);
    if (oit == out_pid2name_.end()) {
      continue;  // a driver port with no decl: nothing on the child side to bind
    }
    if (auto src = resolve_output_of(oit->second); !src.is_invalid()) {
      if (fit_loops_back(src, sink)) {
        report_cycle(src);
      }
      rewires.emplace_back(src, sink);
    }
    // An undriven child output leaves the reader unconnected -- exactly what the
    // instance did.
  }
  for (const auto& [src, sink] : rewires) {
    src.connect_sink(sink);
  }
}

bool Sub_inliner::run() {
  // A loop Sub denotes `count` occurrences in native HHDS structure.
  // Inlining it would splice ONE body copy and delete the node, silently
  // dropping count-1 replicas. Refuse — WITH a diagnostic: every caller treats
  // a false return as a hard failure whose message came from here (pass.color
  // bails out of coloring entirely), so a silent false aborts the run with no
  // output at all.
  if (inst_.is_loop_subnode()) {
    livehd::diag::err(from_pass_, "inline-replicated-sub", "unsupported")
        .msg("inline: instance '{}' is a replicated Sub (it stands for several occurrences)", default_instance_name(inst_))
        .hint("consume occurrences() directly, or materialize into a backend-private output graph")
        .emit();
    return false;
  }
  auto cg = def_ != nullptr ? std::shared_ptr<hhds::Graph>(def_, [](hhds::Graph*) {}) : inst_.get_subnode_graph();
  if (!cg) {
    livehd::diag::err(from_pass_, "inline-no-body", "internal")
        .msg("inline: instance '{}' has no body to inline", default_instance_name(inst_))
        .fatal();
    return false;
  }
  child_  = cg.get();
  prefix_ = prefix_instance_ ? logical_instance_prefix(inst_) : std::string{};

  auto gio = child_->get_io();
  if (!gio) {
    livehd::diag::err(from_pass_, "inline-no-io", "internal")
        .msg("inline: instance '{}' target has no GraphIO", default_instance_name(inst_))
        .fatal();
    return false;
  }
  // The two maps are keyed by the INSTANCE's port ids (its sink/driver pins)
  // and name the CHILD's ports. For the instance's own definition that is one
  // GraphIO, so the ids coincide. An override `def_` is a different GraphIO
  // that may number the same ports differently (a --lib cell model against the
  // library copy the instance was elaborated with), so it is bound by NAME
  // through the instance's IO -- checked before anything is mutated.
  auto iio = inst_.get_subnode_io();
  if (def_ != nullptr && iio.get() != gio.get()) {
    if (const auto why = sub_def_port_mismatch(inst_, def_); !why.empty()) {
      livehd::diag::err(from_pass_, "inline-port-mismatch", "unsupported")
          .msg("inline: instance '{}' does not bind to the definition '{}' by port name: {}",
               default_instance_name(inst_),
               child_->get_name(),
               why)
          .hint("the override would rewire the instance's edges onto other ports; nothing was spliced")
          .emit();
      return false;
    }
    for (const auto& d : gio->get_input_pin_decls()) {
      in_name2pid_[d.name] = static_cast<uint32_t>(iio->get_input_port_id(d.name));
    }
    for (const auto& d : iio->get_output_pin_decls()) {
      out_pid2name_[static_cast<uint32_t>(d.port_id)] = d.name;
    }
  } else {
    for (const auto& d : gio->get_input_pin_decls()) {
      in_name2pid_[d.name] = static_cast<uint32_t>(d.port_id);
    }
    for (const auto& d : gio->get_output_pin_decls()) {
      out_pid2name_[static_cast<uint32_t>(d.port_id)] = d.name;
    }
  }

  fit_boundary();
  create_nodes();
  if (!failed_) {
    wire_edges();
  }
  if (!failed_) {
    rewire_instance_outputs();
  }
  if (failed_) {
    return false;
  }
  if (const auto program = child_->get_input_node().attr(livehd::attrs::simulation_init);
      program.has() && !program.get().empty()) {
    auto metadata = parent_->get_input_node().attr(livehd::attrs::simulation_init);
    auto load     = [&] {
      return metadata.has() && !metadata.get().empty() ? livehd::sim_ir::decode(metadata.get())
                                                           : livehd::sim_ir::Node{"seq", "", 0, false, {}};
    };
    if (host_state_ != nullptr) {
      // Batched (Host_inliner): one decode per host here, one encode in flush().
      if (!host_state_->program.has_value()) {
        host_state_->program = load();
      }
      host_state_->program->kids.push_back(livehd::sim_ir::decode(program.get()));
    } else {
      auto combined = load();
      combined.kids.push_back(livehd::sim_ir::decode(program.get()));
      metadata.set(livehd::sim_ir::encode(combined));
    }
  }
  inst_.del_node();  // its edges go with it; everything it carried is now inline
  return true;
}

}  // namespace

Host_inliner::Host_inliner(hhds::Graph* host, std::string_view from_pass, livehd::work_clock::time_point deadline)
    : host_(host), from_pass_(from_pass), state_(std::make_unique<detail::Host_state>()) {
  state_->deadline = deadline;
}

bool Host_inliner::budget_spent() const { return state_->budget_spent; }

Host_inliner::~Host_inliner() {
  try {
    flush();
  } catch (...) {  // NOLINT(bugprone-empty-catch): a destructor must not throw; flush() first to see the error
  }
}

bool Host_inliner::splice(const hhds::Node_class& inst, std::vector<hhds::Node_class>* new_subs,
                          std::vector<std::pair<hhds::Node_class, hhds::Node_class>>* clones) {
  Sub_inliner s(host_, inst, from_pass_, nullptr, false, true, false, std::nullopt, state_.get());
  const bool  ok = s.run();
  if (ok && new_subs != nullptr) {
    new_subs->insert(new_subs->end(), s.cloned_subs().begin(), s.cloned_subs().end());
  }
  if (ok && clones != nullptr) {
    clones->reserve(clones->size() + s.node_map().size());
    for (const auto& [child, clone] : s.node_map()) {
      clones->emplace_back(child, clone);
    }
  }
  return ok;
}

void Host_inliner::flush() {
  if (!state_->program.has_value()) {
    return;
  }
  auto program = std::move(*state_->program);
  state_->program.reset();
  host_->get_input_node().attr(livehd::attrs::simulation_init).set(livehd::sim_ir::encode(program));
}

int sub_port_width(const hhds::Pin_class& port, const hhds::GraphIO& io, std::string_view name) {
  return std::max(1, bits_of(port, io, name));
}

bool driver_fits_port(const hhds::Pin_class& driver, int bits, bool is_signed) {
  return driver_fits_port_impl(driver, bits, is_signed, nullptr);
}

namespace {
// `io_decls`, when set, answers a graph input's name and an unstamped Sub
// output's decl from its index; nullptr asks hhds (one lone query).
bool driver_fits_port_impl(const hhds::Pin_class& driver, int bits, bool is_signed, detail::Io_decl_index* io_decls) {
  if (driver.is_const()) {
    const auto& value = const_of(driver);
    if (value.is_nil()) {
      return true;
    }
    return is_signed ? value.get_signed_bits() <= bits : !value.is_negative() && value.get_payload_bits() <= bits;
  }
  int  dbits   = bits_of(driver);
  bool dsigned = !is_unsign(driver);
  if (is_graph_input_pin(driver)) {
    const auto io = driver.get_graph()->get_io();
    if (io == nullptr) {
      return true;
    }
    const auto name = io_decls != nullptr ? io_decls->input_name(*driver.get_graph(), driver) : driver.get_pin_name();
    dbits           = sub_port_width(driver, *io, name);
    dsigned         = !io->is_unsign(name);
  } else if (dbits == 0) {
    // An unstamped Sub output is as wide as the callee realizes that port.
    const auto sub = driver.get_master_node();
    const auto io  = type_op_of(sub) == Ntype_op::Sub ? sub.get_subnode_io() : nullptr;
    if (io == nullptr) {
      return true;
    }
    const hhds::GraphIO::DeclaredIoPin* decl = nullptr;
    if (io_decls != nullptr) {
      decl = io_decls->output_decl(io, driver.get_port_id());
    } else {
      for (const auto& d : io->get_output_pin_decls()) {
        if (d.port_id == driver.get_port_id()) {
          decl = &d;
          break;
        }
      }
    }
    if (decl != nullptr) {
      const auto callee = sub.get_subnode_graph();
      dbits             = callee ? sub_port_width(callee->get_output_pin(decl->name), *io, decl->name)
                                 : std::max(1, static_cast<int>(decl->bits));
      dsigned           = !decl->unsign;
    }
    if (dbits == 0) {
      return true;
    }
  }
  return range_fits_port(dbits, dsigned, bits, is_signed);
}
}  // namespace

bool range_fits_port(int dbits, bool dsigned, int bits, bool is_signed) {
  if (dsigned) {
    return is_signed && dbits <= bits;
  }
  return dbits <= (is_signed ? bits - 1 : bits);
}

void complete_sub_output_pins(const hhds::Node_class& instance, const std::function<void()>& step) {
  const auto io = instance.get_subnode_io();
  if (!io) {
    return;
  }
  absl::flat_hash_set<hhds::Port_id> connected;
  for (const auto& pin : instance.out_sorted_pins()) {
    step();
    connected.insert(pin.get_port_id());
  }
  for (const auto& decl : io->get_output_pin_decls()) {
    step();
    if (!connected.contains(decl.port_id)) {
      auto pin = instance.create_driver_pin(decl.port_id);
      if (decl.bits != 0) {
        set_bits(pin, static_cast<int>(decl.bits));
      }
    }
  }
}

hhds::Pin_class fit_to_port(hhds::Graph& graph, const hhds::Pin_class& driver, int bits, bool is_signed) {
  if (is_signed) {
    auto sext = create_typed_node(graph, Ntype_op::Sext);
    driver.connect_sink(setup_sink_pid(sext, 0));
    create_const(graph, *Dlop::create_integer(bits)).connect_sink(setup_sink_pid(sext, 1));  // the KEPT bit count
    auto fitted = sext.create_driver_pin(0);
    set_sbits(fitted, bits);
    return fitted;
  }
  auto fitted = create_get_mask(graph, driver, 0, bits).create_driver_pin(0);
  set_ubits(fitted, bits);
  return fitted;
}

bool is_pure_comb_body(hhds::Graph* body, bool single_product) {
  if (body == nullptr) {
    return false;
  }
  for (auto node : body->body().nodes()) {
    const auto op = type_op_of(node);
    if (is_type_register(node) || op == Ntype_op::Memory || op == Ntype_op::Sub || op == Ntype_op::Clock_cell
        || (single_product && op == Ntype_op::Or)) {
      return false;
    }
  }
  return true;
}

std::string splice_refusal_reason(const hhds::Node_class& inst, hhds::Graph* override_def) {
  if (override_def != nullptr) {
    if (auto why = sub_def_port_mismatch(inst, override_def); !why.empty()) {
      return why;
    }
  }
  return "the inliner refused it (see the diagnostic above)";
}

std::string sub_def_port_mismatch(const hhds::Node_class& inst, hhds::Graph* def) {
  const auto dio = def != nullptr ? def->get_io() : nullptr;
  if (dio == nullptr) {
    return "the definition has no declared IO";
  }
  const auto iio = inst.get_subnode_io();
  if (iio == nullptr) {
    return "the instance declares no IO to bind by name";
  }
  if (iio.get() == dio.get()) {
    return {};  // the instance's own definition
  }
  auto width_differs = [](uint32_t a, uint32_t b) { return a != 0 && b != 0 && a != b; };
  for (const auto& d : iio->get_input_pin_decls()) {
    if (!dio->has_input(d.name)) {
      return std::format("input '{}' of the instance is not an input of '{}'", d.name, dio->get_name());
    }
    if (const auto b = dio->get_bits(d.name); width_differs(d.bits, b)) {
      return std::format("input '{}' is {} bit(s) on the instance but {} on '{}'", d.name, d.bits, b, dio->get_name());
    }
  }
  for (const auto& d : iio->get_output_pin_decls()) {
    if (!dio->has_output(d.name)) {
      return std::format("output '{}' of the instance is not an output of '{}'", d.name, dio->get_name());
    }
    if (const auto b = dio->get_bits(d.name); width_differs(d.bits, b)) {
      return std::format("output '{}' is {} bit(s) on the instance but {} on '{}'", d.name, d.bits, b, dio->get_name());
    }
  }
  // An input the definition reads but the instance cannot drive would float.
  // A definition-only OUTPUT is harmless: nothing on the instance can read it.
  for (const auto& d : dio->get_input_pin_decls()) {
    if (!iio->has_input(d.name)) {
      return std::format("'{}' reads input '{}', which the instance does not declare", dio->get_name(), d.name);
    }
  }
  return {};
}

bool inline_sub_instance(hhds::Graph* parent, const hhds::Node_class& inst, std::string_view from_pass, hhds::Graph* def,
                         bool name_state, bool prefix_instance, bool inherit_color, const std::optional<std::string>& state_name) {
  Sub_inliner s(parent, inst, from_pass, def, name_state, prefix_instance, inherit_color, state_name);
  return s.run();
}

}  // namespace livehd::graph_util
