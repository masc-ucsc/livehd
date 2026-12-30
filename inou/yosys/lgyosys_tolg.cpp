// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// External package includes
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wsign-compare"

#include <algorithm>
#include <cstring>
#include <format>
#include <iostream>
#include <numeric>
#include <regex>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "kernel/celltypes.h"
#include "kernel/ff.h"
#include "kernel/ffinit.h"
#include "kernel/sigtools.h"
#include "kernel/yosys.h"

#pragma GCC diagnostic pop

// LiveHD includes — HHDS only (no //lgraph dep)
#include "bench.hpp"
#include "bus_name.hpp"
#include "graph_library_singleton.hpp"
#include "hhds/attrs/srcid.hpp"
#include "hhds/graph.hpp"
#include "hlop/dlop.hpp"
#include "lgyosys_tolg.hpp"
#include "node_util.hpp"
#include "register_lanes.hpp"
#include "source_path.hpp"
#include "split_selfref.hpp"
#include "str_tools.hpp"

using livehd::Hhds_graph_library;
using livehd::graph_util::bits_of;
using livehd::graph_util::create_const;
using livehd::graph_util::create_typed_node;
using livehd::graph_util::debug_name;
using livehd::graph_util::get_driver_of_sink_name;
using livehd::graph_util::has_name;
using livehd::graph_util::is_graph_input_pin;
using livehd::graph_util::is_graph_output_pin;
using livehd::graph_util::is_unsign;
using livehd::graph_util::node_name_of;
using livehd::graph_util::pin_name_of;
using livehd::graph_util::set_bits;
using livehd::graph_util::set_pin_offset;
using livehd::graph_util::set_sign;
using livehd::graph_util::set_type_op;
using livehd::graph_util::set_ubits;
using livehd::graph_util::set_unsign;
using livehd::graph_util::setup_sink_by_name;
using livehd::graph_util::type_op_of;

// When true, the cell bits should have no effect (set to zero or large num for
// bitwidth to adjust should work too)
#define CELL_SIZE_IGNORE 1

// Built-gid channel for do_tolg (see lgyosys_tolg.hpp). Defined outside the
// yosys PRIVATE_NAMESPACE so Inou_yosys_api::do_tolg (other TU, same
// cc_library) can read it.
namespace livehd::yosys_tolg {
static std::vector<hhds::Gid> g_built_gids;
void reset_built_gids() { g_built_gids.clear(); }
void record_built_gid(hhds::Gid id) { g_built_gids.push_back(id); }
const std::vector<hhds::Gid>& built_gids() { return g_built_gids; }
}  // namespace livehd::yosys_tolg

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

static CellTypes ct_all;
static absl::flat_hash_set<size_t> driven_signals;
static absl::flat_hash_set<std::string> cell_port_inputs;
static absl::flat_hash_set<std::string> cell_port_outputs;

typedef std::pair<const RTLIL::Wire*, int> Wire_bit;

static absl::flat_hash_map<const RTLIL::Wire*, hhds::Pin_class> wire2pin;
static absl::flat_hash_map<const RTLIL::Cell*, hhds::Node_class> cell2node;
static absl::flat_hash_map<const RTLIL::Wire*, std::vector<hhds::Pin_class>> partially_assigned;
static absl::flat_hash_map<const RTLIL::Wire*, std::vector<int>> partially_assigned_bits;
static absl::flat_hash_map<const RTLIL::Wire*, std::vector<int>> partially_assigned_fwd;
static absl::flat_hash_set<hhds::Class_index> explicit_pin_signs;
// Per $mem/$mem_v2 cell, per read port: the Mux resolve_memory put after the
// read data to return 0 past a depth that is not a power of two (invalid when
// the port cannot get there). process_cells wires its select from the address.
static absl::flat_hash_map<const RTLIL::Cell*, std::vector<hhds::Node_class>> mem_rd_past_depth;

static std::vector<const RTLIL::Wire*> pending_outputs;

// Import-local reverse index. Naming is common on flattened designs: walking
// every graph pin for every wire made BlackParrot import quadratic. All pin
// name writes in this file update the index, including unconditional renames.
static absl::flat_hash_map<std::string, absl::flat_hash_set<hhds::Pin_class>> driver_names;

static void set_pin_name(const hhds::Pin_class& pin, std::string_view name) {
  const auto old = pin_name_of(pin);
  if (!old.empty()) {
    auto it = driver_names.find(old);
    if (it != driver_names.end()) {
      it->second.erase(pin);
      if (it->second.empty()) {
        driver_names.erase(it);
      }
    }
  }
  livehd::graph_util::set_pin_name(pin, name);
  if (!name.empty()) {
    driver_names[std::string(name)].insert(pin);
  }
}

// ---------------------------------------------------------------------------
// Local helpers
// ---------------------------------------------------------------------------
static void mark_pin_sign_from_wire(const hhds::Pin_class& pin, const RTLIL::Wire* wire) {
  if (pin.is_invalid() || wire == nullptr) {
    return;
  }
  if (wire->is_signed) {
    set_sign(pin);
  } else {
    set_unsign(pin);
  }
  explicit_pin_signs.insert(pin.get_class_index());
}
namespace {

[[nodiscard]] hhds::Node_class master_node(const hhds::Pin_class& pin) { return pin.get_master_node(); }

[[nodiscard]] hhds::Port_id next_io_port_id(const hhds::GraphIO& gio) {
  hhds::Port_id max = 0;
  for (const auto& d : gio.get_input_pin_decls()) {
    if (d.port_id > max) {
      max = d.port_id;
    }
  }
  for (const auto& d : gio.get_output_pin_decls()) {
    if (d.port_id > max) {
      max = d.port_id;
    }
  }
  return max + 1;
}

// Declare a graph input on the GraphIO and return its driver pin on the
// materialized body. Mirrors `Lgraph::add_graph_input(name, port_id, bits)`.
[[nodiscard]] hhds::Pin_class add_graph_input(hhds::Graph* g, std::string_view name, hhds::Port_id port_id, uint32_t bits, bool unsign) {
  auto gio = g->get_io();
  if (!gio->has_input(name) && !gio->has_output(name)) {
    gio->add_input(name, port_id);
  }
  gio->set_bits(name, bits);
  gio->set_unsign(name, unsign);
  auto pin = g->get_input_pin(name);
  // Stamp the width on the body pin attr too (not only the GraphIO decl):
  // downstream consumers size derived nodes from bits_of(pin) — e.g. the
  // tposs wrappers below use bits_of(dpin), which read 0 (a 1-bit reg in
  // cgen, truncating the port) when only the GraphIO carried the width.
  set_bits(pin, static_cast<int32_t>(bits));
  return pin;
}

[[nodiscard]] hhds::Pin_class add_graph_output(hhds::Graph* g, std::string_view name, hhds::Port_id port_id, uint32_t bits, bool unsign) {
  auto gio = g->get_io();
  if (!gio->has_output(name) && !gio->has_input(name)) {
    gio->add_output(name, port_id);
  }
  gio->set_bits(name, bits);
  gio->set_unsign(name, unsign);
  return g->get_output_pin(name);  // sink counterpart (for internal -> output connections)
}

[[nodiscard]] hhds::Pin_class get_graph_output_sink(hhds::Graph* g, std::string_view name) { return g->get_output_pin(name); }

[[nodiscard]] bool has_graph_input(hhds::Graph* g, std::string_view name) { return g->get_io()->has_input(name); }
[[nodiscard]] bool has_graph_output(hhds::Graph* g, std::string_view name) { return g->get_io()->has_output(name); }

// Yosys src attributes are "file.v:42[.column]" strings; mint a line-only
// anchor in the graph's Source_locator and stamp the node's srcid.

[[nodiscard]] bool is_power_of_two(uint32_t v) { return v != 0 && (v & (v - 1)) == 0; }

[[nodiscard]] uint32_t log2_exact(uint32_t v) {
  I(is_power_of_two(v));
  uint32_t r = 0;
  while (v > 1) {
    v >>= 1;
    ++r;
  }
  return r;
}

[[nodiscard]] uint32_t ceil_log2(uint32_t v) {
  if (v <= 1) {
    return 1;
  }
  uint32_t r = 0;
  --v;
  while (v != 0) {
    v >>= 1;
    ++r;
  }
  return r;
}

static void set_loc(hhds::Node_class& node, const std::string& src) {
  if (src.empty()) {
    return;
  }

  std::vector<std::string> line = absl::StrSplit(src, ':');

  if (line.size() >= 2) {
    const auto path = livehd::srcloc::workspace_relative(line[0]);
    auto* g = node.get_graph();
    if (path.empty() || g == nullptr) {
      return;
    }
    const auto id = g->source_locator().mint_line(path, static_cast<uint32_t>(str_tools::to_i(line[1])));
    node.attr(hhds::attrs::srcid).set(id);
  }
}

static bool set_driver_name_if_free(hhds::Pin_class& pin, std::string_view name) {
  if (name.empty()) {
    return false;
  }
  // A graph-IO pin already carries its declared port name (pin_name_of resolves
  // it from the graph's IO maps); stamping a cosmetic alias attr here would
  // SHADOW the port name for every downstream consumer. Reachable e.g. when a
  // port's declared name itself starts with '_' (the rename sites treat a
  // leading '_' as "free to rename").
  if (is_graph_input_pin(pin) || is_graph_output_pin(pin)) {
    return false;
  }

  // Graph IO names live in declarations, outside the cosmetic attribute index.
  const auto gio = pin.get_graph()->get_io();
  if (gio->has_input(name) || gio->has_output(name)) {
    return false;
  }
  if (const auto it = driver_names.find(name); it != driver_names.end()) {
    if (it->second.size() != 1 || !it->second.contains(pin)) {
      return false;
    }
  }

  set_pin_name(pin, name);
  return true;
}

}  // namespace

static void look_for_wire(hhds::Graph* g, const RTLIL::Wire* wire) {
  if (wire2pin.find(wire) != wire2pin.end()) {
    return;
  }

  if (wire->port_input) {
    I(!wire->port_output);
    I(wire->name.c_str()[0] == '\\');
    hhds::Pin_class pin;
    std::string wname(&wire->name.c_str()[1]);
    if (has_graph_input(g, wname)) {
      pin = g->get_input_pin(wname);
      I(static_cast<int>(bits_of(pin, *g->get_io(), wname)) == wire->width);
      // The port may have been declared on the GraphIO before this wire was
      // seen; make sure the body pin attr carries the width as well (the
      // tposs wrappers size themselves from bits_of(pin)).
      set_bits(pin, static_cast<int32_t>(wire->width));
    } else {
      pin = add_graph_input(g, wname, wire->port_id, wire->width, !wire->is_signed);
    }
    if (wire->start_offset) {
      set_pin_offset(pin, wire->start_offset);
    }
    // Carry the RTLIL signedness onto the graph-input driver pin. Bits are
    // declared on the GraphIO (set in add_graph_input); sign lives per-pin.
    mark_pin_sign_from_wire(pin, wire);
    auto node = pin.get_master_node();
    set_loc(node, wire->get_src_attribute());
    wire2pin[wire] = pin;
  } else if (wire->port_output) {
    I(wire->name.c_str()[0] == '\\');
    auto node = create_typed_node(*g, Ntype_op::Or, wire->width);
    set_loc(node, wire->get_src_attribute());
    auto dpin = node.create_driver_pin(0);
    pending_outputs.emplace_back(wire);
    if (wire->name.c_str()[0] != '$') {
      std::string wname(&wire->name.c_str()[1]);
      set_pin_name(dpin, wname);
    }
    wire2pin[wire] = dpin;
    mark_pin_sign_from_wire(dpin, wire);
  }
}

static hhds::Pin_class resolve_constant(hhds::Graph* g, const std::vector<RTLIL::State>& data, bool is_signed) {
  RTLIL::Const v(data);
  if (v.is_fully_zero()) {
    return create_const(*g, *Dlop::create_integer(0));
  }

  if (v.is_fully_def() && data.size() < 30) {
    auto x = v.as_int(is_signed);
    return create_const(*g, *Dlop::create_integer(x));
  }

  std::string val;
  if (is_signed) {
    val = "0sb";
  } else {
    val = "0ub";
  }

  for (size_t i = data.size(); i > 0; i--) {
    switch (data[i - 1]) {
      case RTLIL::S0: absl::StrAppend(&val, "0"); break;
      case RTLIL::S1: absl::StrAppend(&val, "1"); break;
      case RTLIL::Sz: absl::StrAppend(&val, "z"); break;
      default       : absl::StrAppend(&val, "?"); break;
    }
  }

  auto lc = Dlop::from_pyrope(val);
  return create_const(*g, *lc);
}

class Pick_ID {
public:
  hhds::Pin_class driver;
  int offset;
  int width;
  bool is_signed;

  Pick_ID(hhds::Pin_class _driver, int _offset, int _width, bool _is_signed) : driver(_driver), offset(_offset), width(_width), is_signed(_is_signed) {}

  template <typename H>
  friend H AbslHashValue(H h, const Pick_ID& s) {
    return H::combine(std::move(h), s.driver.get_class_index(), s.offset, s.width, s.is_signed);
  }
};

bool operator==(const Pick_ID& lhs, const Pick_ID& rhs) {
  return lhs.driver == rhs.driver && lhs.width == rhs.width && lhs.offset == rhs.offset && lhs.is_signed == rhs.is_signed;
}

static absl::flat_hash_map<Pick_ID, hhds::Pin_class> picks;

struct Register_slice {
  hhds::Node_class node;
  std::string base;
  int32_t packed_lsb;
  int offset;
};

// Yosys process cell IDs change whenever the source is regenerated. A whole
// public Q wire or slice is the stable identity of a register/latch across
// that round trip; using $procdff$123 gives unrelated state symbols, while
// dropping the slice offset aliases distinct registers onto the same name.
static void name_state_node(const hhds::Node_class& node, const RTLIL::Cell* cell, std::vector<Register_slice>& slices) {
  std::string name = cell->name.str();
  if (!name.empty() && name.front() == '\\') {
    name.erase(0, 1);
  }
  // hasPort FIRST: RTLIL::Cell::getPort is `connections_.at()`, which THROWS
  // (uncaught -> silent process abort, and on macOS an exit 1 with no output)
  // for a `$dff`-prefixed cell that arrives without a Q connection -- a
  // read_rtlil input or a blackbox stub. Both call sites already guard the same
  // port right after this call.
  if (cell->hasPort(ID::Q)) {
    auto chunks = cell->getPort(ID::Q).chunks();
    if (chunks.size() == 1) {
      const auto& q = chunks.at(0);
      if (q.wire && q.wire->name.c_str()[0] == '\\') {
        name = q.wire->name.str().substr(1);
        // RTLIL chunk offsets count from the low bit even on an ascending
        // declaration. Keep a whole flop's range for later cell expansion.
        int32_t lsb = 0;
        const bool packed = type_op_of(node) == Ntype_op::Flop && q.wire->start_offset >= 0;
        if (packed) {
          lsb = q.wire->upto ? -q.wire->start_offset - (q.wire->width - 1) : q.wire->start_offset;
        }
        if (q.width == 1 && q.wire->width > 1) {
          name = livehd::bus_name::bit(name, livehd::bus_name::declared_index(lsb, q.offset));
        } else if (q.offset != 0 || q.width != q.wire->width) {
          if (packed && q.width == bits_of(node.get_driver_pin(0))) {
            slices.push_back({node, name, lsb, q.offset});
          }
          name += absl::StrCat("[", livehd::bus_name::declared_index(lsb, q.offset + q.width - 1), ":", livehd::bus_name::declared_index(lsb, q.offset), "]");
        } else if (lsb != 0) {
          node.attr(livehd::attrs::packed_lsb).set(lsb);
        }
      }
    }
  }
  node.attr(hhds::attrs::name).set(name);
  set_pin_name(node.create_driver_pin(0), name);
}

// An optimization can cut constant bits out of the middle of a register. What is left drives several pieces of its wire, and
// then no wire names it. One register per piece has a stable identity again.
static void split_cut_registers(RTLIL::Module* mod) {
  std::vector<RTLIL::Cell*> cut;
  for (auto* cell : mod->cells()) {
    if (!cell->is_builtin_ff() || !cell->hasPort(ID::Q)) {
      continue;
    }
    const auto chunks = cell->getPort(ID::Q).chunks();
    bool named = chunks.size() > 1;
    bool part = false;
    for (const auto& q : chunks) {
      named = named && q.wire != nullptr && q.wire->name.isPublic();
      part = part || (named && q.width != q.wire->width);
    }
    if (named && part) {
      cut.push_back(cell);
    }
  }
  if (cut.empty()) {
    return;
  }
  SigMap sigmap(mod);
  FfInitVals initvals(&sigmap, mod);
  for (auto* cell : cut) {
    FfData whole(&initvals, cell);
    whole.remove();
    int bit = 0;
    for (const auto& q : whole.sig_q.chunks()) {
      std::vector<int> piece(static_cast<size_t>(q.width));
      std::iota(piece.begin(), piece.end(), bit);
      whole.slice(piece).emit();
      bit += q.width;
    }
  }
}

static hhds::Pin_class create_pick_operator(const hhds::Pin_class& wide_dpin, int offset, int width, bool is_signed) {
  Pick_ID pick_id(wide_dpin, offset, width, is_signed);
  if (picks.find(pick_id) != picks.end()) {
    return picks.at(pick_id);
  }

  hhds::Pin_class dpin;

  auto* g = wide_dpin.get_graph();

  if (is_signed) {
    // Pick(a,width,offset, true): x = a>>offset; y = Sext(x, width)
    auto sext_node = create_typed_node(*g, Ntype_op::Sext, width);

    if (offset) {
      auto shr_node = create_typed_node(*g, Ntype_op::SRA, width);
      setup_sink_by_name(shr_node, "a").connect_driver(wide_dpin);
      setup_sink_by_name(shr_node, "b").connect_driver(create_const(*g, *Dlop::create_integer(offset)));

      setup_sink_by_name(sext_node, "a").connect_driver(shr_node.create_driver_pin(0));
    } else {
      setup_sink_by_name(sext_node, "a").connect_driver(wide_dpin);
    }

    setup_sink_by_name(sext_node, "b").connect_driver(create_const(*g, *Dlop::create_integer(width)));
    dpin = sext_node.create_driver_pin(0);
  } else {
    // A SigChunk is a finite selection even when its width equals the
    // producer's initial hint. Arithmetic producers can grow during bitwidth
    // inference; forwarding that hint used to put a 65-bit value into a
    // one-bit Concat lane in picorv32. Encode the selection intrinsically.
    auto get = create_typed_node(*g, Ntype_op::Get_mask, width);
    livehd::graph_util::connect_mask_operands(get, wide_dpin, offset, offset + width);
    dpin = get.create_driver_pin(0);
    set_ubits(dpin, width);
  }

  picks.insert(std::make_pair(pick_id, dpin));

  return dpin;
}

static hhds::Pin_class get_edge_pin(hhds::Graph* g, const RTLIL::Wire* wire, bool is_signed) {
  if (wire2pin.find(wire) == wire2pin.end()) {
    look_for_wire(g, wire);
  }

  if (wire2pin.find(wire) != wire2pin.end()) {
    auto& dpin = wire2pin[wire];
    if (wire->width != (int)bits_of(dpin)) {
      if (wire->width > static_cast<int>(bits_of(dpin))) {
        return dpin;
      }
    }

    if (is_signed) {
      return dpin;
    }

    auto node = master_node(dpin);

    if (type_op_of(node) == Ntype_op::Get_mask) {
      return dpin;
    }

    if (dpin.is_const() && !livehd::graph_util::const_of(dpin).is_negative()) {
      return dpin;
    }

    auto tposs_node = create_typed_node(*g, Ntype_op::Get_mask, bits_of(dpin));
    livehd::graph_util::connect_mask_operands(tposs_node, dpin, 0, std::max(1, livehd::graph_util::bits_of(dpin)));

    return tposs_node.create_driver_pin(0);
  }

  I(!wire->port_input);
  I(!wire->port_output);

  auto node = create_typed_node(*g, Ntype_op::Or, wire->width);
  set_loc(node, wire->get_src_attribute());

  wire2pin[wire] = node.create_driver_pin(0);
  mark_pin_sign_from_wire(wire2pin[wire], wire);
  return wire2pin[wire];
}

static hhds::Pin_class create_pick_operator(hhds::Graph* g, const RTLIL::Wire* wire, int offset, int width, bool is_signed) {
  if (wire->width == width && offset == 0) {
    auto dpin = get_edge_pin(g, wire, is_signed);
    // A_SIGNED/B_SIGNED reinterpret the finite RTLIL vector before extending
    // it.  The LGraph input may correctly hold the same bits as a non-negative
    // unlimited integer, so a full-width signed use still needs an explicit
    // Sext boundary (including the important one-bit 1 -> -1 case).
    // Unsigned whole-wire reads are finite selections too. A temporary wire
    // may name a producer whose arithmetic range grows beyond this RTLIL bus.
    return create_pick_operator(dpin, 0, width, is_signed);
  }
  if (auto it = partially_assigned.find(wire); it != partially_assigned.end()) {
    const auto it_bits = partially_assigned_bits.find(wire);
    I(it_bits != partially_assigned_bits.end());
    for (auto pos = 0u; pos < it_bits->second.size(); ++pos) {
      const auto assigned_width = it_bits->second[pos];
      if (assigned_width <= 0) {
        continue;
      }
      const auto assigned_begin = static_cast<int>(pos);
      const auto assigned_end = assigned_begin + assigned_width;
      if (assigned_begin <= offset && offset + width <= assigned_end) {
        I(it->second.size() > pos);
        const auto& src_pin = it->second[pos];
        I(!src_pin.is_invalid());
        return create_pick_operator(src_pin, offset - assigned_begin, width, is_signed);
      }
    }
  }

  return create_pick_operator(get_edge_pin(g, wire, is_signed), offset, width, is_signed);
}

// bits_of() reads the pin attr, which is 0 for const pins (the value implies
// the width). Undersizing matters: cprop's replace_node truncates folded
// constants to the driver-pin bits, so shl(9,4) on a 4-bit pin becomes 0.
[[nodiscard]] static int32_t dpin_width(const hhds::Pin_class& dpin) {
  auto w = bits_of(dpin);
  if (w == 0 && is_graph_input_pin(dpin) && dpin.get_graph() != nullptr) {
    if (const auto gio = dpin.get_graph()->get_io(); gio) {
      w = bits_of(dpin, *gio, dpin.get_pin_name());
    }
  }
  if (w == 0 && dpin.is_const()) {
    // Dlop reports zero significant bits for literal zero; an RTL realization
    // still needs the one-bit 0 container.
    w = std::max<int32_t>(1, static_cast<int32_t>(livehd::graph_util::const_of(dpin).get_signed_bits()));
  }
  return w;
}

static void append_to_or_node(hhds::Graph* g, const hhds::Node_class& or_node, const hhds::Pin_class& dpin, int or_offset) {
  if (or_node.has_inp_edges() && dpin.is_const()) {
    const auto& val = livehd::graph_util::const_of(dpin);
    if (val.is_known_zero()) {
      return;
    }
  }

  I(!dpin.is_invalid());

  auto tposs_node = create_typed_node(*g, Ntype_op::Get_mask);
  auto selected = dpin;

  if (or_offset) {
    auto shl_node = create_typed_node(*g, Ntype_op::SHL, or_offset + dpin_width(dpin));
    setup_sink_by_name(shl_node, "a").connect_driver(dpin);
    setup_sink_by_name(shl_node, "b").connect_driver(create_const(*g, *Dlop::create_integer(or_offset)));

    set_ubits(tposs_node.create_driver_pin(0), or_offset + dpin_width(dpin));
    selected = shl_node.create_driver_pin(0);
  } else {
    set_ubits(tposs_node.create_driver_pin(0), dpin_width(dpin));
  }

  // The selected window is the whole value. bits_of() is 0 for a constant (or an
  // unstamped graph input), so size it from dpin_width, never from the pin attr.
  livehd::graph_util::connect_mask_operands(tposs_node, selected, 0, std::max(1, or_offset + dpin_width(dpin)));
  tposs_node.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(or_node, 0));
}

static hhds::Pin_class create_pick_concat_dpin(hhds::Graph* g, const RTLIL::SigSpec& ss, bool is_signed) {
  std::vector<hhds::Pin_class> inp_pins;
  I(ss.chunks().size() != 0);

  const std::vector<RTLIL::SigChunk> chunk_list(ss.chunks().begin(), ss.chunks().end());

  // WHERE THE SIGN BELONGS when there is more than one chunk: on the ASSEMBLED
  // result, not on the top lane.
  //
  // The multi-chunk path below already sign-extends the finished Concat (`if
  // (is_signed)`, further down), and it stamps the Concat itself `set_ubits(...,
  // total)` -- "Always non-negative: the declared result width is exactly the
  // sum of the positional lane widths". That is only true if every lane is a
  // FINITE SELECTION of its own window, which is exactly what the unsigned arm
  // of create_pick_operator builds (a Get_mask clamped to chunk.width, with the
  // comment explaining it was introduced because forwarding a producer's width
  // hint "used to put a 65-bit value into a one-bit Concat lane in picorv32").
  //
  // Signing the top chunk as well applied the sign TWICE and broke that
  // invariant: a 1-bit top chunk became `Sext(x, 1)`, i.e. the 1-bit signed
  // {-1, 0}. Mixed with ordinary 1-bit unsigned [0..1] values in a selection,
  // the union is [-1..1], which needs two SIGNED bits -- so the value stamped 2
  // bits and `concat_lane_violation` refused it for driving a 1-bit lane
  // (minion_dcache_top: `mux_95536` into lane 0 of `concat_223984`, and
  // `mux_94508` into lane 0 of `concat_264964`, the same defect by two routes).
  //
  // A SINGLE chunk keeps its signed read: there is no Concat and no outer Sext
  // to carry the sign, and that sign is observable -- `inou/slang/tests/reader/
  // issue_047.v` exists for it (`input signed [0:0] a; y = b ^ (a|a)` must
  // sign-extend a to 'b11).
  const bool sign_on_assembled_result = chunk_list.size() > 1;
  for (auto i = 0u; i < chunk_list.size(); ++i) {
    const auto& chunk = chunk_list[i];
    bool signed_last = ((i + 1) == chunk_list.size()) && is_signed && !sign_on_assembled_result;
    if (chunk.wire == nullptr) {
      inp_pins.emplace_back(resolve_constant(g, chunk.data, signed_last));
    } else {
      inp_pins.emplace_back(create_pick_operator(g, chunk.wire, chunk.offset, chunk.width, signed_last));
    }
  }

  hhds::Pin_class dpin;
  if (inp_pins.size() > 1) {
    // ONE Concat cell. The old shape was an Or of shifted chunks where every
    // chunk first had to be wrapped in a full-width Get_mask "to-positive" node --
    // without it a negative chunk smears its sign over the whole plane, not
    // just its own window. The cell masks each lane into its OWN declared
    // window by construction, so that per-chunk dance is gone; what is left is
    // the packing itself, which is pure wiring.
    auto concat_node = create_typed_node(*g, Ntype_op::Concat);

    // Provenance: the Or shape stamped itself from whichever chunk happened to
    // need a to-positive wrap. There is a single node now, so take the first
    // chunk that actually carries a src attribute (RTLIL order, LSB-first).
    for (const auto& chunk : chunk_list) {
      if (chunk.wire && !chunk.wire->get_src_attribute().empty()) {
        set_loc(concat_node, chunk.wire->get_src_attribute());
        break;
      }
    }

    // Yosys SigSpec chunks are LSB-first; the cell is MSB-first, hence the
    // reverse walk. Lane i occupies sink pids 2i (value) and 2i+1 (an Nconst
    // holding that lane's DECLARED width) -- chunk.width IS that declared
    // width, which is exactly why it can never be re-derived from the driver.
    hhds::Port_id pid = 0;
    int total = 0;
    for (auto i = chunk_list.size(); i > 0; --i) {
      const auto& chunk = chunk_list[i - 1];
      auto value = inp_pins[i - 1];
      if (value.is_invalid()) {
        // A lane is POSITIONAL: dropping one would shift every lane below it.
        // The Or shape simply left that window at zero by never or-ing
        // anything in; keep that reading explicit.
        value = create_const(*g, *Dlop::create_integer(0));
      }
      concat_node.create_sink_pin(pid++).connect_driver(value);
      concat_node.create_sink_pin(pid++).connect_driver(create_const(*g, *Dlop::create_integer(chunk.width)));
      total += chunk.width;
    }
    I(total == ss.size());

    dpin = concat_node.create_driver_pin(0);
    // Always non-negative: the declared result width is exactly the sum of
    // the positional lane widths.
    set_ubits(dpin, total);

    if (is_signed) {
      auto sext_node = create_typed_node(*g, Ntype_op::Sext, ss.size());
      setup_sink_by_name(sext_node, "a").connect_driver(dpin);
      setup_sink_by_name(sext_node, "b").connect_driver(create_const(*g, *Dlop::create_integer(ss.size())));
      dpin = sext_node.create_driver_pin(0);
      set_sign(dpin);
    }
  } else {
    I(!inp_pins.empty());
    dpin = inp_pins[0];
  }

  if (dpin.is_invalid()) {
    return create_const(*g, *Dlop::create_integer(0));
  }

  return dpin;
}

static hhds::Pin_class get_dpin(hhds::Graph* g, const RTLIL::Cell* cell, const RTLIL::IdString& name) {
  if (cell->hasParam(name)) {
    const RTLIL::Const& v = cell->getParam(name);
    if (v.is_fully_def() && v.size() < 30) {
      return create_const(*g, *Dlop::create_integer(v.as_int()));
    }
    auto v_str = absl::StrCat("0ub", v.as_string());
    return create_const(*g, *Dlop::from_pyrope(v_str));
  }
  bool is_signed = true;
  if (name == ID::A && cell->hasParam(ID::A_SIGNED)) {
    is_signed = cell->getParam(ID::A_SIGNED).as_bool();
  } else if (name == ID::B && cell->hasParam(ID::B_SIGNED)) {
    is_signed = cell->getParam(ID::B_SIGNED).as_bool();
  }

  if (!cell->hasPort(name)) {
    return create_const(*g, *Dlop::from_pyrope("0ub?"));
  }

  return create_pick_concat_dpin(g, cell->getPort(name), is_signed);
}

static hhds::Pin_class get_unsigned_dpin(hhds::Graph* g, const RTLIL::Cell* cell, const RTLIL::IdString& name) {
  bool no_need = false;
  int bits = 0;
  (void)bits;

  if (name == ID::A) {
    bits = cell->getParam(ID::A_WIDTH).as_int();
    if (cell->hasParam(ID::A_SIGNED)) {
      no_need = cell->getParam(ID::A_SIGNED).as_bool();
    }
  } else if (name == ID::B) {
    bits = cell->getParam(ID::B_WIDTH).as_int();
    if (cell->hasParam(ID::B_SIGNED)) {
      no_need = cell->getParam(ID::B_SIGNED).as_bool();
    }
  } else {
    I(false);
  }
  auto dpin = get_dpin(g, cell, name);
  if (no_need) {
    return dpin;
  }

  auto node = master_node(dpin);
  if (type_op_of(node) == Ntype_op::Get_mask) {
    return dpin;
  }
  if (dpin.is_const() && !livehd::graph_util::const_of(dpin).is_negative()) {
    return dpin;
  }

  auto a_tposs = create_typed_node(*g, Ntype_op::Get_mask);
  // Constants do not carry a pin-width attribute, but the RTLIL cell port does.
  // Use that declared operand width so the explicit to-positive boundary never
  // leaves an unbounded Get_mask for cprop to guess later.
  const int32_t operand_bits = bits_of(dpin) != 0 ? bits_of(dpin) : bits;
  if (operand_bits > 0) {
    set_ubits(a_tposs.create_driver_pin(0), operand_bits);
  }
  livehd::graph_util::connect_mask_operands(a_tposs, dpin, 0, std::max(1, operand_bits));

  return a_tposs.create_driver_pin(0);
}

static bool cell_port_is_signed(const RTLIL::Cell* cell, const RTLIL::IdString& name) {
  if (name == ID::A && cell->hasParam(ID::A_SIGNED)) {
    return cell->getParam(ID::A_SIGNED).as_bool();
  }
  if (name == ID::B && cell->hasParam(ID::B_SIGNED)) {
    return cell->getParam(ID::B_SIGNED).as_bool();
  }
  return false;
}

static hhds::Pin_class unwrap_to_positive_for_signed_compare(const hhds::Pin_class& dpin) {
  if (dpin.is_invalid() || dpin.is_const()) {
    return dpin;
  }

  auto node = master_node(dpin);
  if (type_op_of(node) != Ntype_op::Get_mask) {
    return dpin;
  }

  const auto mask = livehd::graph_util::bit_range(node);
  if (!mask.has_value()) {
    return dpin;
  }

  auto a = get_driver_of_sink_name(node, "a");
  if (a.is_invalid()) {
    return dpin;
  }

  const auto dpin_bits = bits_of(dpin);
  const auto a_bits = bits_of(a);
  if (mask->first != 0 || mask->second != dpin_bits || a_bits != dpin_bits || is_unsign(a)) {
    return dpin;
  }

  // get_unsigned_dpin() and concatenation normalization use Get_mask(a,0,width) as
  // a to-positive wrapper. For signed RTLIL comparisons, keeping that wrapper
  // zero-extends the operand and turns checks such as signed(~addr) < 0 into
  // unsigned comparisons. Drop the wrapper so the original signed pin reaches
  // the LT/GT node.
  return a;
}

static hhds::Pin_class get_comparator_dpin(hhds::Graph* g, const RTLIL::Cell* cell, const RTLIL::IdString& name) {
  if (cell_port_is_signed(cell, name)) {
    return unwrap_to_positive_for_signed_compare(get_dpin(g, cell, name));
  }
  return get_unsigned_dpin(g, cell, name);
}

static bool is_yosys_output(const std::string& idstring) { return idstring == "\\Y" || idstring == "\\Q" || idstring == "\\RD_DATA"; }

// Fold every non-output connection of `cell` into the operand bank `pid` of
// `node`. Each driver gets its OWN sink pin (setup_sink_pid appends within the
// bank), because a sink pin takes exactly one driver -- piling them onto one
// pin also DEDUPED a repeated operand, which for a Xor meant `a ^ a` silently
// became `a`.
static void connect_all_inputs(const hhds::Node_class& node, hhds::Port_id pid, const RTLIL::Cell* cell) {
  bool is_signed = false;
  for (auto& conn : cell->connections()) {
    RTLIL::SigSpec ss = conn.second;
    if (ss.size() == 0) {
      continue;
    }
    if (is_yosys_output(conn.first.c_str())) {
      continue;
    }
    if (conn.first == ID::A && cell->hasParam(ID::A_SIGNED)) {
      is_signed = cell->getParam(ID::A_SIGNED).as_bool();
    } else if (conn.first == ID::B && cell->hasParam(ID::B_SIGNED)) {
      is_signed = cell->getParam(ID::B_SIGNED).as_bool();
    }
    if (!is_signed) {
      break;
    }
  }

  for (auto& conn : cell->connections()) {
    RTLIL::SigSpec ss = conn.second;
    if (ss.size() == 0) {
      continue;
    }
    if (is_yosys_output(conn.first.c_str())) {
      continue;
    }

    auto spin = livehd::graph_util::setup_sink_pid(node, pid);
    spin.connect_driver(create_pick_concat_dpin(spin.get_graph(), ss, is_signed));
  }
}

static const std::regex dc_name("(\\|/)n(\\d\\+)|^N(\\d\\+)");

static void set_bits_wirename(hhds::Pin_class& pin, const RTLIL::Wire* wire) {
  if (!wire) {
    return;
  }

  if (!wire->port_input && !wire->port_output) {
    if (wire->name.c_str()[0] != '$' && wire->name.str().rfind("\\lg_") != 0 && !std::regex_match(wire->name.str(), dc_name)) {
      auto pn = pin_name_of(pin);
      if (!pn.empty()) {
        auto current_name = std::string(pn);
        if (!current_name.empty() && current_name[0] != '_') {
          return;
        }
      }
      if (!set_driver_name_if_free(pin, std::string(&wire->name.c_str()[1]))) {
        return;
      }
      return;
    }
  }
}

static hhds::Pin_class get_partial_dpin(hhds::Graph* g, const RTLIL::Wire* wire) {
  auto or_dpin = get_edge_pin(g, wire, true);
  auto or_node = master_node(or_dpin);

  if (type_op_of(or_node) != Ntype_op::Or) {
    auto real_or_node = create_typed_node(*g, Ntype_op::Or, bits_of(or_dpin));
    auto real_dpin = real_or_node.create_driver_pin(0);

    if (unlikely(is_graph_output_pin(or_dpin))) {
      // Convert output-driver-counterpart to sink: use graph's named output sink
      auto out_name = or_dpin.get_pin_name();
      auto out_sink = g->get_output_pin(out_name);
      out_sink.connect_driver(real_dpin);
    } else if (unlikely(type_op_of(master_node(or_dpin)) == Ntype_op::Sub)) {
      livehd::graph_util::setup_sink_pid(real_or_node, 0).connect_driver(or_dpin);
    } else if (type_op_of(master_node(or_dpin)) != Ntype_op::Or) {
      std::cerr << "WARNING: wire:" << wire->name.str() << " is mapped to dpin:" << debug_name(master_node(or_dpin)) << "\n";
    }

    or_dpin = real_dpin;
    wire2pin[wire] = real_dpin;
    mark_pin_sign_from_wire(real_dpin, wire);
  }

  set_bits_wirename(or_dpin, wire);

  return or_dpin;
}

// The address bits a memory of `depth` entries decodes: clog2(depth).
static int memory_index_bits(int64_t depth) {
  int k = 0;
  while ((int64_t{1} << k) < depth) {
    ++k;
  }
  return k;
}

// $mem/$mem_v2 port addresses are ABSOLUTE (the declared Verilog index) and
// OFFSET is the index of entry 0 (`reg [1:0] mem [5:50]` -> 5). True when
// `addr - OFFSET` of an ABITS-wide address can land past a depth that is not a
// power of two, i.e. on no entry at all.
static bool memory_read_can_pass_depth(const RTLIL::Cell* cell) {
  const int64_t depth = cell->getParam(ID::SIZE).as_int();
  const int64_t abits = cell->getParam(ID::ABITS).as_int();
  const int64_t offset = cell->hasParam(ID::OFFSET) ? cell->getParam(ID::OFFSET).as_int(true) : 0;
  if ((int64_t{1} << memory_index_bits(depth)) == depth) {
    return false;
  }
  return offset != 0 || abits >= 63 || (int64_t{1} << abits) > depth;
}

static hhds::Node_class resolve_memory(hhds::Graph* g, RTLIL::Cell* cell) {
  auto node = create_typed_node(*g, Ntype_op::Memory);
  set_loc(node, cell->get_src_attribute());
  std::string inst_name{cell->name.str()};
  if (!inst_name.empty()) {
    std::string nm = inst_name[0] == '\\' ? inst_name.substr(1) : inst_name;
    node.attr(hhds::attrs::name).set(nm);
  }

  uint32_t rdports = cell->getParam(ID::RD_PORTS).as_int();
  uint32_t wrports = cell->getParam(ID::WR_PORTS).as_int();

  uint32_t bits = cell->getParam(ID::WIDTH).as_int();

  const bool past_depth = memory_read_can_pass_depth(cell);
  auto& rd_zero = mem_rd_past_depth[cell];
  rd_zero.assign(rdports, hhds::Node_class{});
  for (uint32_t rdport = 0; rdport < rdports; rdport++) {
    RTLIL::SigSpec ss = cell->getPort("\\RD_DATA").extract(rdport * bits, bits);
    auto dpin = node.create_driver_pin(static_cast<hhds::Port_id>(wrports + rdport));
    set_bits(dpin, bits);
    if (past_depth) {
      // An out-of-range read is X; past the last entry the refinement is 0
      // (the slang reader's choice too), so no engine reads a missing entry.
      auto zero_mux = create_typed_node(*g, Ntype_op::Mux, bits);
      setup_sink_by_name(zero_mux, "p1").connect_driver(create_const(*g, *Dlop::create_integer(0)));
      setup_sink_by_name(zero_mux, "p2").connect_driver(dpin);
      rd_zero[rdport] = zero_mux;
      dpin = zero_mux.create_driver_pin(0);
    }

    uint32_t offset = 0;
    for (auto& chunk : ss.chunks()) {
      const RTLIL::Wire* wire = chunk.wire;

      if (wire == 0) {
        continue;
      }

      if (chunk.width == wire->width) {
        if (wire2pin.find(wire) != wire2pin.end()) {
          const auto& or_dpin = wire2pin[wire];
          // A known wire (a module output, or a placeholder a reader made) that
          // is ONE piece of a wider read port gets its slice, not the whole port:
          // `RD_DATA = {x[35:27], \q, \v, ...}` (memory_share merged a struct
          // array's ports) wired all 36 bits to the 8-bit output q, which then
          // read the low bits -- another entry's lanes.
          const auto src = chunk.width == ss.size() ? dpin : create_pick_operator(dpin, offset, chunk.width, false);
          if (is_graph_output_pin(or_dpin)) {
            auto out_name = or_dpin.get_pin_name();
            auto out_sink = g->get_output_pin(out_name);
            src.connect_sink(out_sink);
          } else {
            auto or_node = master_node(or_dpin);
            I(type_op_of(or_node) == Ntype_op::Or);
            I(!or_node.has_inp_edges());

            livehd::graph_util::setup_sink_pid(or_node, 0).connect_driver(src);
            I((int)bits_of(or_dpin) == wire->width);
          }
        } else if (chunk.width == ss.size()) {
          wire2pin[wire] = dpin;
          mark_pin_sign_from_wire(dpin, wire);
          set_bits_wirename(dpin, wire);
        } else {
          hhds::Pin_class pick_pin = create_pick_operator(dpin, offset, chunk.width, false);
          wire2pin[wire] = pick_pin;
          mark_pin_sign_from_wire(pick_pin, wire);
          set_bits_wirename(pick_pin, wire);
        }
        offset += chunk.width;
      } else {
        if (partially_assigned.find(wire) == partially_assigned.end()) {
          partially_assigned[wire].resize(wire->width);
          partially_assigned_bits[wire].resize(wire->width);

          // A reader processed in process_assigns (e.g. a module-level
          // `connect rf_read {rf_full[..]}` whose RHS is this memory's wide
          // read-port output) may have already created an empty Or placeholder
          // for `wire` via get_edge_pin(). Reuse it as the partial-assign
          // accumulator instead of asserting it absent; the
          // process_partially_assigned materializer (get_partial_dpin) expects
          // exactly that Or node. Mirrors the guarded pattern in
          // process_cell_drivers_intialization's parallel else branch.
          if (wire2pin.find(wire) == wire2pin.end()) {
            auto pa_node = create_typed_node(*g, Ntype_op::Or, wire->width);
            set_loc(pa_node, wire->get_src_attribute());
            auto pa_dpin = pa_node.create_driver_pin(0);
            wire2pin[wire] = pa_dpin;
            // Stamp the wire's sign; without it finalize_module leaves the
            // memory-read placeholder unsigned-by-default and can mis-sign the
            // read wire (mirrors get_edge_pin and the parallel else branch).
            mark_pin_sign_from_wire(pa_dpin, wire);
          }
        }
        set_bits(dpin, ss.size());

        auto src_pin = create_pick_operator(dpin, offset, chunk.width, false);
        offset += chunk.width;
        // Segment convention (same as every other partial-assign writer and
        // the process_partially_assigned materializer): the source pin sits
        // at the segment's START index with its width in _bits. The old
        // per-bit fill left _bits at 0, so the materializer skipped the
        // whole RD_DATA segment — the memory dout never reached its readers.
        I((size_t)chunk.offset < partially_assigned[wire].size());
        partially_assigned[wire][chunk.offset] = src_pin;
        partially_assigned_bits[wire][chunk.offset] = chunk.width;
      }
    }
  }

  return node;
}

static bool is_black_box_output(const RTLIL::Cell* cell, const RTLIL::IdString& port_name) {
  const RTLIL::Wire* wire = cell->getPort(port_name).chunks().at(0).wire;

  if (!wire) {
    return false;
  }

  if (wire->port_input) {
    return false;
  }

  auto cell_port = absl::StrCat(cell->type.str(), "_:_", port_name.str());

  if (cell_port_outputs.find(cell_port) != cell_port_outputs.end()) {
    fprintf(stderr, "WARNING: lgyosys_tolg guessing that cell %s pin %s is an output\n", cell->name.c_str(), port_name.c_str());
    return true;
  }
  if (cell_port_inputs.find(cell_port) != cell_port_inputs.end()) {
    fprintf(stderr, "WARNING: lgyosys_tolg guessing that cell %s pin %s is an input\n", cell->name.c_str(), port_name.c_str());
    return false;
  }

  return false;
}

static bool is_black_box_input(const RTLIL::Cell* cell, const RTLIL::IdString& port_name) {
  const RTLIL::Wire* wire = cell->getPort(port_name).chunks().at(0).wire;

  if (!wire) {
    return true;
  }

  if (wire->port_input) {
    return true;
  }

  auto cell_port = absl::StrCat(cell->type.str(), "_:_", port_name.str());

  if (cell_port_outputs.find(cell_port) != cell_port_outputs.end()) {
    fprintf(stderr, "WARNING: lgyosys_tolg guessing that cell %s pin %s is an output\n", cell->name.c_str(), port_name.c_str());
    return false;
  }
  if (cell_port_inputs.find(cell_port) != cell_port_inputs.end()) {
    fprintf(stderr, "WARNING: lgyosys_tolg guessing that cell %s pin %s is an input\n", cell->name.c_str(), port_name.c_str());
    return true;
  }

  return false;
}

static void process_cell_drivers_intialization(RTLIL::Module* mod, hhds::Graph* g) {
  auto& lib = *g->get_io()->get_library();

  for (auto cell : mod->cells()) {
    if (cell->type == "$mem" || cell->type == "$mem_v2") {
      cell2node[cell] = resolve_memory(g, cell);
      continue;
    }
    // $print / $check are effect-only debug cells (Yosys lowers $display /
    // $write / assert-with-message to them). They have no data output, so
    // materializing a node would leave a 0-bit driver pin that trips the
    // post-conversion width invariant. LiveHD has no debug-print semantics to
    // model, so drop them (skipped symmetrically in process_cells()).
    if (cell->type == "$print" || cell->type == "$check") {
      continue;
    }

    auto node = g->create_node();
    set_loc(node, cell->get_src_attribute());
    cell2node[cell] = node;

    std::shared_ptr<hhds::GraphIO> sub_gio;
    bool is_sub_cell = (cell->type.c_str()[0] == '\\' || strncmp(cell->type.c_str(), "$paramod\\", 8) == 0);

    if (is_sub_cell) {
      std::string mod_name(&(cell->type.c_str()[1]));
      sub_gio = lib.find_io(mod_name);
      if (!sub_gio) {
        sub_gio = lib.create_io(mod_name);
      }

      if (sub_gio && type_op_of(node) != Ntype_op::Sub) {
        set_type_op(node, Ntype_op::Sub);
        node.set_subnode(sub_gio);
        std::string inst_name{cell->name.str()};
        if (!inst_name.empty()) {
          node.attr(hhds::attrs::name).set(inst_name.substr(1));
        }
      }
    }

    for (const auto& conn : cell->connections()) {
      if (conn.second.empty()) {
        continue;
      }

      if (sub_gio) {
        std::string pin_name(&(conn.first.c_str()[1]));

        if (str_tools::is_i(pin_name)) {
          int pos = str_tools::to_i(pin_name);

          if (!sub_gio->has_pin_with_port_id(pos)) {
            if (cell->output(conn.first)) {
              sub_gio->add_output(pin_name, pos);
            } else if (cell->input(conn.first)) {
              sub_gio->add_input(pin_name, pos);
            } else if (conn.second.is_fully_undef()) {
              sub_gio->add_output(pin_name, pos);
            } else if (conn.second.is_fully_const()) {
              sub_gio->add_input(pin_name, pos);
            } else {
              bool is_input = false;
              bool is_output = false;
              for (auto& chunk : conn.second.chunks()) {
                const RTLIL::Wire* wire = chunk.wire;
                if (wire->port_input) {
                  is_input = true;
                }
                if (driven_signals.count(wire->hashidx_) != 0) {
                  is_input = true;
                }
              }
              if (is_input && !is_output) {
                sub_gio->add_input(pin_name, pos);
              } else if (!is_input && is_output) {
                sub_gio->add_output(pin_name, pos);
              } else {
                fprintf(stderr, "Warning: impossible to figure out direction in module %s cell type %s pin_name to %s\n", mod->name.c_str(), cell->type.c_str(),
                        pin_name.c_str());
                continue;
              }
            }
          }
          if (sub_gio->has_input_with_port_id(pos)) {
            continue;  // input — fed externally, not a driver
          }
        } else {
          if (!sub_gio->has_input(pin_name) && !sub_gio->has_output(pin_name)) {
            hhds::Port_id new_pos = next_io_port_id(*sub_gio);
            if (cell->input(conn.first) || is_black_box_input(cell, conn.first)) {
              sub_gio->add_input(pin_name, new_pos);
            } else if (cell->output(conn.first) || is_black_box_output(cell, conn.first)) {
              sub_gio->add_output(pin_name, new_pos);
            } else if (conn.second.is_fully_undef()) {
              sub_gio->add_output(pin_name, new_pos);
            } else if (conn.second.is_fully_const()) {
              sub_gio->add_input(pin_name, new_pos);
            } else {
              bool is_input = false;
              bool is_output = false;
              for (auto& chunk : conn.second.chunks()) {
                const RTLIL::Wire* wire = chunk.wire;
                if (wire->port_input) {
                  is_input = true;
                  continue;
                }
                if (driven_signals.count(wire->hashidx_) != 0) {
                  is_input = true;
                }
              }
              if (is_input && !is_output) {
                sub_gio->add_input(pin_name, new_pos);
              } else if (!is_input && is_output) {
                sub_gio->add_output(pin_name, new_pos);
              } else {
                log_error("unknown port %s at module %s cell %s\n", conn.first.c_str(), mod->name.c_str(), cell->type.c_str());
              }
            }
          }

          if ((!sub_gio->has_input(pin_name) && !sub_gio->has_output(pin_name)) || sub_gio->has_input(pin_name)) {
            continue;
          }
        }
      } else {
        set_type_op(node, Ntype_op::Or);  // updated later

        if (cell->input(conn.first)) {
          continue;
        }
      }

      hhds::Pin_class driver_pin;
      if (type_op_of(node) == Ntype_op::Sub) {
        std::string pin_name(&(conn.first.c_str()[1]));
        driver_pin = node.create_driver_pin(pin_name);
      } else {
        driver_pin = node.create_driver_pin(0);
      }

      const RTLIL::SigSpec ss = conn.second;

      if (ss.chunks().size() > 0) {
        set_bits(driver_pin, ss.size());
      }

      // An instance output's SIGN is the CALLEE port's, not any one connected
      // wire's. Only the single-full-width-chunk case below reaches
      // mark_pin_sign_from_wire for this pin; a multi-chunk connection stamps
      // the derived pick pins and leaves this one bare. Bare reads as UNSIGNED
      // (is_unsign is attribute ABSENCE), and cprop now treats unsigned as a
      // non-negative RANGE guarantee, so an unstamped signed instance output
      // would let collapse_forward_for_pin drop the wrapper that carries its
      // sign. Stamp it from the declaration; the per-chunk pass may refine it.
      if (sub_gio != nullptr && type_op_of(node) == Ntype_op::Sub) {
        const std::string port_name(&(conn.first.c_str()[1]));
        if (sub_gio->has_output(port_name)) {
          if (sub_gio->is_unsign(port_name)) {
            set_unsign(driver_pin);
          } else {
            set_sign(driver_pin);
          }
          explicit_pin_signs.insert(driver_pin.get_class_index());
        }
      }

      uint32_t offset = 0;
      for (auto& chunk : ss.chunks()) {
        const RTLIL::Wire* wire = chunk.wire;

        if (wire == 0) {
          continue;
        }

        if (chunk.width == wire->width) {
          if (chunk.width == ss.size()) {
            I((int)bits_of(driver_pin) == wire->width);
            I((int)bits_of(driver_pin) == ss.size());
            auto prev_it = wire2pin.find(wire);
            if (prev_it != wire2pin.end()) {
              auto prev_pin = prev_it->second;
              auto prev_node = master_node(prev_pin);
              if (type_op_of(prev_node) == Ntype_op::Or && !prev_node.has_inp_edges()) {
                append_to_or_node(g, prev_node, driver_pin, 0);
              }
            }
            wire2pin[wire] = driver_pin;
            mark_pin_sign_from_wire(driver_pin, wire);
            set_bits_wirename(driver_pin, wire);
          } else {
            I((chunk.width + offset) <= bits_of(driver_pin));
            hhds::Pin_class pick_pin = create_pick_operator(driver_pin, offset, chunk.width, wire->is_signed);
            wire2pin[wire] = pick_pin;
            mark_pin_sign_from_wire(pick_pin, wire);
            set_bits_wirename(pick_pin, wire);
          }
          offset += chunk.width;

        } else {
          if (partially_assigned.find(wire) == partially_assigned.end()) {
            partially_assigned[wire].resize(wire->width);
            partially_assigned_bits[wire].resize(wire->width);

            // Reuse a pre-existing placeholder Or as the partial accumulator
            // rather than minting a second one and orphaning the pass-1 readers
            // that already point at it (mirrors resolve_memory / process_assigns).
            if (wire2pin.find(wire) == wire2pin.end()) {
              auto n2 = create_typed_node(*g, Ntype_op::Or, wire->width);
              set_loc(n2, wire->get_src_attribute());

              auto n2_dpin = n2.create_driver_pin(0);
              if (wire->name.c_str()[0] != '$') {
                std::string wname(&wire->name.c_str()[1]);
                set_pin_name(n2_dpin, wname);
              }
              wire2pin[wire] = n2_dpin;
              mark_pin_sign_from_wire(n2_dpin, wire);
            }
          }

          auto src_pin = create_pick_operator(driver_pin, offset, chunk.width, wire->is_signed);
          offset += chunk.width;

          if (!wire->port_input && !wire->port_output) {
            auto s = chunk.offset;
            auto e = chunk.offset + chunk.width - 1;

            if (s == e) {
              set_pin_name(src_pin, absl::StrCat(&wire->name.str()[1], "[", s, "]"));
            } else {
              set_pin_name(src_pin, absl::StrCat(&wire->name.str()[1], "[", e, ":", s, "]"));
            }
          }

          partially_assigned[wire][chunk.offset] = src_pin;
          partially_assigned_bits[wire][chunk.offset] = chunk.width;
        }
      }
    }
  }
}

static void process_assigns(RTLIL::Module* mod, hhds::Graph* g) {
  for (const auto& conn : mod->connections()) {
    const RTLIL::SigSpec lhs = conn.first;
    const RTLIL::SigSpec rhs = conn.second;

    int global_lhs_pos = 0;

    for (auto& lchunk : lhs.chunks()) {
      const RTLIL::Wire* lhs_wire = lchunk.wire;

      if (lchunk.width == 0) {
        continue;
      }

      if (lhs_wire->port_input) {
        log_error("Assignment to input port %s\n", lhs_wire->name.c_str());
      } else if (lchunk.width == lhs_wire->width) {
        auto ss = rhs.extract(lchunk.offset, lchunk.width);

        std::string lhs_name;
        bool lhs_is_temp = true;
        bool lhs_is_internal = (lhs_wire->name.c_str()[0] == '$');
        if (!lhs_is_internal) {
          lhs_name = std::string(&lhs_wire->name.c_str()[1]);
          lhs_is_temp = (!lhs_name.empty() && lhs_name[0] == '_');
        }

        std::string rhs_name;
        bool rhs_is_temp = true;
        bool rhs_is_internal = true;
        const RTLIL::Wire* rhs_wire = (ss.size() == 1) ? ss[0].wire : nullptr;
        if (rhs_wire && rhs_wire->name.c_str()[0] != '$') {
          rhs_name = std::string(&rhs_wire->name.c_str()[1]);
          rhs_is_internal = false;
          rhs_is_temp = (!rhs_name.empty() && rhs_name[0] == '_');
        }

        std::string best_name;
        if (!lhs_is_internal && !lhs_is_temp) {
          best_name = lhs_name;
        } else if (!rhs_is_internal && !rhs_is_temp) {
          best_name = rhs_name;
        } else if (!lhs_is_internal) {
          best_name = lhs_name;
        }
        bool needs_alias_node
            = rhs_wire && !lhs_wire->port_output && !lhs_is_internal && !rhs_is_internal && !lhs_is_temp && !rhs_is_temp && lhs_name != rhs_name;

        if (!best_name.empty() && !lhs_wire->port_output) {
          auto lhs_it = wire2pin.find(lhs_wire);
          if (lhs_it != wire2pin.end()) {
            auto& prev_pin = lhs_it->second;
            auto prev_n = master_node(prev_pin);
            bool is_placeholder = type_op_of(prev_n) == Ntype_op::Or && !prev_n.has_inp_edges();
            if (!is_placeholder) {
              auto pn = pin_name_of(prev_pin);
              if (pn.empty() || pn[0] == '_') {
                set_driver_name_if_free(prev_pin, best_name);
              } else if (pn != best_name && best_name[0] != '_') {
                auto or_node = create_typed_node(*g, Ntype_op::Or, lhs_wire->width);
                auto or_dpin = or_node.create_driver_pin(0);
                set_driver_name_if_free(or_dpin, best_name);
                livehd::graph_util::setup_sink_pid(or_node, 0).connect_driver(prev_pin);
                wire2pin[lhs_wire] = or_dpin;
                mark_pin_sign_from_wire(or_dpin, lhs_wire);
              }
              global_lhs_pos += lhs_wire->width;
              continue;
            }
          }
        }

        hhds::Pin_class dpin = create_pick_concat_dpin(g, ss, lhs_wire->is_signed);

        if (!best_name.empty() && !rhs_wire && ss.size() > 1) {
          const std::vector<RTLIL::SigChunk> chunks(ss.chunks().begin(), ss.chunks().end());
          int bit_offset = 0;
          for (const auto& chunk : chunks) {
            // Cosmetic only: name internal temp wires after the lhs bus. Port
            // wires keep their own names, and an undriven placeholder Or must
            // not be wrapped/remapped — the real driver hooks into it later
            // via the `is_placeholder` checks, which an alias node defeats
            // (the output then reads an empty Or and cgen emits 'hx).
            if (chunk.wire && !chunk.wire->port_input && !chunk.wire->port_output) {
              auto it = wire2pin.find(chunk.wire);
              bool in_w2p = (it != wire2pin.end());
              if (in_w2p) {
                auto& chunk_pin = it->second;
                std::string bit_name;
                if (chunk.width == 1) {
                  bit_name = absl::StrCat(best_name, "[", bit_offset, "]");
                } else {
                  bit_name = absl::StrCat(best_name, "[", bit_offset + chunk.width - 1, ":", bit_offset, "]");
                }
                auto pn = pin_name_of(chunk_pin);
                if (pn.empty() || pn[0] == '_') {
                  set_driver_name_if_free(chunk_pin, bit_name);
                } else if (pn != bit_name) {
                  auto chunk_master = master_node(chunk_pin);
                  bool is_placeholder = type_op_of(chunk_master) == Ntype_op::Or && !chunk_master.has_inp_edges();
                  if (!is_placeholder && !is_graph_input_pin(chunk_pin) && !is_graph_output_pin(chunk_pin)) {
                    auto or_node = create_typed_node(*g, Ntype_op::Or, chunk.width);
                    auto or_dpin = or_node.create_driver_pin(0);
                    set_driver_name_if_free(or_dpin, bit_name);
                    livehd::graph_util::setup_sink_pid(or_node, 0).connect_driver(chunk_pin);
                    wire2pin[chunk.wire] = or_dpin;
                    mark_pin_sign_from_wire(or_dpin, chunk.wire);
                  }
                }
              }
            }
            bit_offset += chunk.width;
          }
        }

        if (needs_alias_node) {
          auto alias_node = create_typed_node(*g, Ntype_op::Or, lhs_wire->width);
          set_loc(alias_node, lhs_wire->get_src_attribute());

          auto alias_dpin = alias_node.create_driver_pin(0);
          set_driver_name_if_free(alias_dpin, lhs_name);
          livehd::graph_util::setup_sink_pid(alias_node, 0).connect_driver(dpin);
          dpin = alias_dpin;
        } else if (!lhs_is_internal) {
          bool rhs_adjusted_name = false;
          if (!lhs_wire->port_output && rhs_wire) {
            auto it = wire2pin.find(rhs_wire);
            if (it != wire2pin.end()) {
              auto& rhs_dpin = it->second;
              auto rn = pin_name_of(rhs_dpin);
              if (rn.empty() || rn[0] == '_') {
                auto set_name = best_name.empty() ? lhs_name : best_name;
                set_driver_name_if_free(rhs_dpin, set_name);
                rhs_adjusted_name = true;
              }
            }
          }
          if (!rhs_adjusted_name && !best_name.empty()) {
            auto dn = pin_name_of(dpin);
            if (dn.empty() || dn[0] == '_') {
              set_driver_name_if_free(dpin, best_name);
            } else if (dn != best_name && best_name[0] != '_') {
              auto or_node = create_typed_node(*g, Ntype_op::Or, lhs_wire->width);
              auto or_dpin = or_node.create_driver_pin(0);
              set_driver_name_if_free(or_dpin, best_name);
              livehd::graph_util::setup_sink_pid(or_node, 0).connect_driver(dpin);
              dpin = or_dpin;
            }
          }
        }
        if (wire2pin.find(lhs_wire) != wire2pin.end()) {
          auto prev_dpin = wire2pin[lhs_wire];
          auto prev_n = master_node(prev_dpin);
          bool is_placeholder = type_op_of(prev_n) == Ntype_op::Or && !prev_n.has_inp_edges();
          if (is_placeholder) {
            append_to_or_node(g, prev_n, dpin, 0);
          } else {
            wire2pin[lhs_wire] = dpin;
            mark_pin_sign_from_wire(dpin, lhs_wire);
          }
        } else {
          wire2pin[lhs_wire] = dpin;
          mark_pin_sign_from_wire(dpin, lhs_wire);
        }

        global_lhs_pos += lhs_wire->width;

      } else {
        if (partially_assigned.find(lhs_wire) == partially_assigned.end()) {
          partially_assigned[lhs_wire].resize(lhs_wire->width);
          partially_assigned_bits[lhs_wire].resize(lhs_wire->width);

          if (wire2pin.find(lhs_wire) == wire2pin.end()) {
            auto or_node = create_typed_node(*g, Ntype_op::Or, lhs_wire->width);
            set_loc(or_node, lhs_wire->get_src_attribute());
            auto or_dpin = or_node.create_driver_pin(0);
            if (lhs_wire->name.c_str()[0] != '$') {
              std::string wname(&lhs_wire->name.c_str()[1]);
              set_pin_name(or_dpin, wname);
            }
            wire2pin[lhs_wire] = or_dpin;
            mark_pin_sign_from_wire(or_dpin, lhs_wire);
          } else {
            auto& dpin = wire2pin[lhs_wire];
            I((int)bits_of(dpin) == lhs_wire->width);
            auto pn = pin_name_of(dpin);
            if (pn.empty()) {
              if (lhs_wire->name.c_str()[0] != '$') {
                std::string wname(&lhs_wire->name.c_str()[1]);
                set_pin_name(dpin, wname);
              }
            }
          }
        }

        {
          const int lhs_off = lchunk.offset;
          int lhs_pos = 0;

          int global_rhs_pos = 0;
          for (auto& rchunk : rhs.chunks()) {
            if (lhs_pos >= lchunk.width) {
              break;
            }

            const int rhs_off = rchunk.offset;
            int rhs_pos = 0;

            while (global_lhs_pos > global_rhs_pos && rhs_pos < rchunk.width) {
              global_rhs_pos++;
              rhs_pos++;
            }

            if (rhs_pos == rchunk.width) {
              continue;
            }

            if (rchunk.wire == lhs_wire) {
              if (partially_assigned_fwd.find(lhs_wire) == partially_assigned_fwd.end()) {
                partially_assigned_fwd[lhs_wire].resize(lhs_wire->width);
              }
              int delta = (lhs_off + lhs_pos) - (rhs_off + rhs_pos);
              for (int pos = 0; pos < rchunk.width; ++pos) {
                I(lhs_off + lhs_pos < lhs_wire->width);
                // process_assigns runs TWICE per module (an alias re-resolution
                // pass was added alongside process_cell_drivers_intialization so
                // partial slices bind to real cell/flop drivers instead of
                // placeholders). The second pass re-walks the same connections,
                // so a self-referencing partial (e.g. `y[3:0] = y[27:24]`) records
                // the same per-bit shift again. Tolerate an identical re-record;
                // only a CONFLICTING shift to the same bit (two distinct
                // self-references overlapping) is a real error. partially_assigned
                // is NOT cleared between the two passes (it also accumulates the
                // cell-driver-init slices), so this slot can legitimately be
                // pre-set to `delta` here.
                auto& fwd_slot = partially_assigned_fwd[lhs_wire][lhs_off + lhs_pos];
                I(fwd_slot == 0 || fwd_slot == delta);
                fwd_slot = delta;
                ++lhs_pos;
                ++rhs_pos;
                ++global_lhs_pos;
                ++global_rhs_pos;
              }
              continue;
            }

            I(lhs_off + lhs_pos >= rhs_pos);

            int from_in_rchunk = rhs_pos + rhs_off;
            int max_bits = std::min(rchunk.width, lchunk.width - lhs_pos);
            int to_in_rchunk = from_in_rchunk + max_bits;

            int bits_needed;
            if (to_in_rchunk > rchunk.offset + rchunk.width) {
              to_in_rchunk = rchunk.offset + rchunk.width;
              bits_needed = to_in_rchunk - from_in_rchunk;
            } else {
              bits_needed = max_bits;
            }

            I(from_in_rchunk < rchunk.offset + rchunk.width);
            I(from_in_rchunk >= rchunk.offset);
            I(from_in_rchunk <= to_in_rchunk);
            I(from_in_rchunk >= rhs_off);
            I(bits_needed > 0);
            I(bits_needed <= rchunk.width);

            hhds::Pin_class dpin;
            if (rchunk.wire == nullptr) {
              dpin = resolve_constant(g, rchunk.data, false);
              if (from_in_rchunk > 0) {
                auto sra_node = create_typed_node(*g, Ntype_op::SRA, bits_needed);
                setup_sink_by_name(sra_node, "a").connect_driver(dpin);
                auto c_pin = create_const(*g, *Dlop::create_integer(from_in_rchunk));
                setup_sink_by_name(sra_node, "b").connect_driver(c_pin);
                dpin = sra_node.create_driver_pin(0);
              }
              if (to_in_rchunk < rchunk.width) {
                auto and_node = create_typed_node(*g, Ntype_op::And, bits_needed);
                livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(dpin);
                auto c_pin = create_const(*g, *Dlop::get_mask_value(bits_needed));
                livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(c_pin);
                dpin = and_node.create_driver_pin(0);
              }
            } else {
              dpin = create_pick_operator(g, rchunk.wire, from_in_rchunk, bits_needed, true);
            }

            partially_assigned[lhs_wire][lhs_off + lhs_pos] = dpin;
            partially_assigned_bits[lhs_wire][lhs_off + lhs_pos] = bits_needed;
            lhs_pos += bits_needed;
            rhs_pos += bits_needed;
            global_lhs_pos += bits_needed;
            global_rhs_pos += bits_needed;
          }
        }
      }
    }
  }
}

static uint32_t get_input_size(const RTLIL::Cell* cell) {
  I(cell->known());

  uint32_t max_input = 0;
  for (const auto& conn : cell->connections()) {
    if (cell->output(conn.first)) {
      continue;
    }

    const RTLIL::SigSpec ss = conn.second;
    if (static_cast<uint32_t>(ss.size()) > max_input) {  // max input BIT WIDTH (was chunk count)
      max_input = ss.size();
    }
  }

  return max_input;
}

static uint32_t get_output_size(const RTLIL::Cell* cell) {
  I(cell->known());

  if (cell->hasParam(ID::Y_WIDTH)) {
    return cell->getParam(ID::Y_WIDTH).as_int();
  }

  for (const auto& conn : cell->connections()) {
    if (cell->input(conn.first)) {
      continue;
    }

    const RTLIL::SigSpec& ss = conn.second;
    if (ss.chunks().size() > 0) {
      return ss.size();
    }
  }

  I(0);

  return 0;
}

static void connect_partial_dpin(hhds::Graph* g, hhds::Node_class& or_node, uint32_t or_offset, int32_t nbits, const hhds::Pin_class& current_dpin) {
  I(type_op_of(or_node) == Ntype_op::Or);

  // NOTE: probe the PIN (consts are CONST_NODE pool pins, never body nodes).
  // A const falling through used to hit the bits_of()==0 padding branch below
  // and OR an all-'?' mask into the wire (x-leak on partially assigned bits).
  if (current_dpin.is_const()) {
    append_to_or_node(g, or_node, current_dpin, or_offset);
  } else if (bits_of(current_dpin) > nbits) {
    auto and_node = create_typed_node(*g, Ntype_op::And, nbits);
    create_const(*g, *Dlop::get_mask_value(nbits)).connect_sink(livehd::graph_util::setup_sink_pid(and_node, 0));
    livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(current_dpin);

    append_to_or_node(g, or_node, and_node.create_driver_pin(0), or_offset);
  } else if (bits_of(current_dpin) == nbits) {
    append_to_or_node(g, or_node, current_dpin, or_offset);
  } else {
    auto n_x = nbits - bits_of(current_dpin);
    auto n_z = bits_of(current_dpin);

    auto local_or_node = create_typed_node(*g, Ntype_op::Or, nbits);
    std::string mask("0ub");
    mask = mask.append(n_x, '?');
    mask = mask.append(n_z, '0');

    create_const(*g, *Dlop::from_pyrope(mask)).connect_sink(livehd::graph_util::setup_sink_pid(local_or_node, 0));
    livehd::graph_util::setup_sink_pid(local_or_node, 0).connect_driver(current_dpin);

    append_to_or_node(g, or_node, local_or_node.create_driver_pin(0), or_offset);
  }
}

// Visit the partially-assigned wires in a deterministic wire-name order.
// `partially_assigned` is keyed by RTLIL::Wire* (a heap pointer) and abseil
// perturbs flat_hash_map iteration order by the table's heap address, so
// iterating it directly creates the synthesized Or/And/Get_mask/SHL helper
// nodes (and therefore their Class_index ids / cgen wire names) in a
// run-to-run-varying order, yielding non-reproducible emitted Verilog.
template <typename MapT>
static std::vector<const RTLIL::Wire*> sorted_wire_keys(const MapT& m) {
  std::vector<const RTLIL::Wire*> wires;
  wires.reserve(m.size());
  for (const auto& it : m) {
    wires.push_back(it.first);
  }
  std::sort(wires.begin(), wires.end(), [](const RTLIL::Wire* a, const RTLIL::Wire* b) { return a->name.str() < b->name.str(); });
  return wires;
}

static void process_partially_assigned_other(hhds::Graph* g) {
  for (const RTLIL::Wire* wire : sorted_wire_keys(partially_assigned)) {
    const auto& pclasses = partially_assigned[wire];
    I(pclasses.size() == wire->width);

    auto or_dpin = get_partial_dpin(g, wire);
    auto or_node = master_node(or_dpin);

    int i = 0;
    while (i < (int)pclasses.size()) {
      auto width = partially_assigned_bits[wire][i];
      if (width == 0) {
        i++;
        continue;
      }
      const auto& dpin = pclasses[i];
      if (!dpin.is_invalid()) {
        connect_partial_dpin(g, or_node, i, width, dpin);
      }

      i += width;
    }
  }
}

static void process_partially_assigned_self_chains(hhds::Graph* g) {
  // Deterministic wire-name order (see sorted_wire_keys): the body creates graph
  // nodes, so pointer-keyed hash iteration would make node ids run-to-run
  // varying.
  for (const RTLIL::Wire* wire : sorted_wire_keys(partially_assigned_fwd)) {
    bool pending_chain = true;

    std::set<int> processed_pos;
    for (int pos = 0; pos < (int)partially_assigned_fwd[wire].size(); ++pos) {
      auto shift = partially_assigned_fwd[wire][pos];
      if (shift == 0) {
        processed_pos.insert(pos);
      }
    }

    if ((int)processed_pos.size() == wire->width) {
      continue;  // this wire is fully resolved; was `return`, which wrongly
                 // abandoned every remaining wire (which wires got dropped then
                 // depended on hash iteration order — an intermittent miscompile)
    }

    while (pending_chain) {
      pending_chain = false;
      absl::flat_hash_set<int> ready_pos;
      // ordered so the per-shift node creation below is deterministic
      std::set<int> shifts;

      for (int pos = 0; pos < (int)partially_assigned_fwd[wire].size(); ++pos) {
        auto shift = partially_assigned_fwd[wire][pos];
        if (shift == 0) {
          continue;
        }

        I(partially_assigned[wire].size() > pos);
        I(pos - shift >= 0);
        I(pos - shift < partially_assigned[wire].size());

        if (!processed_pos.count(pos - shift)) {
          pending_chain = true;
          continue;
        }

        ready_pos.insert(pos);
        shifts.insert(shift);
      }

      if (shifts.empty()) {
        break;  // no position became ready this round: stop on THIS wire only
                // (was `return`, which abandoned every remaining wire)
      }

      auto master_or_dpin = get_partial_dpin(g, wire);
      auto master_or_node = master_node(master_or_dpin);

      auto pre_or_node = create_typed_node(*g, Ntype_op::Or, wire->width);
      set_loc(pre_or_node, wire->get_src_attribute());

      // SNAPSHOT: the loop rewires the graph (connect_driver on one node,
      // del_sink on the other) while walking, so a live view would dangle.
      // get_driver_pinS, PLURAL: del_sink() drops EVERY driver of the pin, so
      // reading only one would silently lose the rest.
      for (auto sink : master_or_node.inp_pins_snapshot()) {
        for (const auto& drv : sink.get_driver_pins()) {
          livehd::graph_util::setup_sink_pid(pre_or_node, 0).connect_driver(drv);
        }
        sink.del_sink();
      }
      I(!master_or_node.has_inp_edges());
      livehd::graph_util::setup_sink_pid(master_or_node, 0).connect_driver(pre_or_node.create_driver_pin(0));

      for (auto shift : shifts) {
        Dlop wr_mask;
        wr_mask = Dlop::create_integer(0);
        bool started = false;
        const auto& v = partially_assigned_fwd[wire];
        for (int pos = static_cast<int>(v.size()) - 1; pos >= 0; --pos) {
          auto i = v[pos];
          if (started) {
            wr_mask = wr_mask.shl_op(*Dlop::create_integer(1));
          }
          started = true;

          if (i == shift && processed_pos.count(pos - shift)) {
            wr_mask = wr_mask.or_op(*Dlop::create_integer(1));
          }
        }
        Dlop rd_mask;
        if (shift < 0) {
          rd_mask = wr_mask.shl_op(*Dlop::create_integer(-shift))->adjust_bits(wire->width);
        } else {
          rd_mask = wr_mask.sra_op(*Dlop::create_integer(shift))->adjust_bits(wire->width);
        }

        auto and_node = create_typed_node(*g, Ntype_op::And, wire->width);

        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(pre_or_node.create_driver_pin(0));
        create_const(*g, rd_mask).connect_sink(livehd::graph_util::setup_sink_pid(and_node, 0));

        auto tposs_node = create_typed_node(*g, Ntype_op::Get_mask, wire->width);
        livehd::graph_util::connect_mask_operands(tposs_node, and_node.create_driver_pin(0), 0,
                                                  std::max(1, livehd::graph_util::bits_of(and_node.create_driver_pin(0))));

        I(shift);
        if (shift < 0) {
          auto sra_node = create_typed_node(*g, Ntype_op::SRA, wire->width);
          setup_sink_by_name(sra_node, "a").connect_driver(tposs_node.create_driver_pin(0));
          setup_sink_by_name(sra_node, "b").connect_driver(create_const(*g, *Dlop::create_integer(-shift)));

          livehd::graph_util::setup_sink_pid(master_or_node, 0).connect_driver(sra_node.create_driver_pin(0));
        } else {
          auto shl_node = create_typed_node(*g, Ntype_op::SHL, wire->width);
          setup_sink_by_name(shl_node, "a").connect_driver(tposs_node.create_driver_pin(0));
          setup_sink_by_name(shl_node, "b").connect_driver(create_const(*g, *Dlop::create_integer(shift)));

          livehd::graph_util::setup_sink_pid(master_or_node, 0).connect_driver(shl_node.create_driver_pin(0));
        }
      }

      for (auto pos : ready_pos) {
        processed_pos.insert(pos);
      }
    }
  }
}

static void connect_comparator(hhds::Node_class& exit_node, const RTLIL::Cell* cell) {
  auto* g = exit_node.get_graph();

  auto a_dpin = get_comparator_dpin(g, cell, ID::A);
  auto b_dpin = get_comparator_dpin(g, cell, ID::B);

  setup_sink_by_name(exit_node, "as").connect_driver(a_dpin);

  if (type_op_of(exit_node) == Ntype_op::EQ) {
    setup_sink_by_name(exit_node, "as").connect_driver(b_dpin);
  } else {
    setup_sink_by_name(exit_node, "bs").connect_driver(b_dpin);
  }

  // Comparisons are structurally boolean regardless of operand signedness.
  auto out = exit_node.create_driver_pin(0);
  set_ubits(out, 1);
  explicit_pin_signs.insert(out.get_class_index());
}

static void process_partially_assigned(hhds::Graph* g) {
  process_partially_assigned_other(g);
  process_partially_assigned_self_chains(g);

  // Yosys can pack an unpacked array into one wire. A later lane may read an
  // earlier lane, closing a word-level cycle through the partial-wire Or even
  // though every bit has an acyclic definition. Resolve those reads after ALL
  // partial writes are attached, using the same lowering operation as LNAST.
  for (const RTLIL::Wire* wire : sorted_wire_keys(partially_assigned)) {
    auto buffer_pin = get_partial_dpin(g, wire);
    auto buffer = master_node(buffer_pin);
    std::vector<hhds::Node_class> readers;
    for (auto dpin : buffer.out_sorted_pins()) {  // a driver's fanout is a SET
      for (auto e : dpin.out_edges()) {
        readers.push_back(e.sink.get_master_node());
      }
    }
    if (readers.empty() || !buffer.has_inp_edges()) {
      continue;
    }
    auto definition = create_typed_node(*g, Ntype_op::Or, bits_of(buffer_pin));
    set_loc(definition, wire->get_src_attribute());
    auto driver = definition.create_driver_pin(0);
    mark_pin_sign_from_wire(driver, wire);
    // SNAPSHOT: this loop rewires while walking (see above). PLURAL driver
    // read, because del_sink() drops every driver of the pin.
    for (auto sink : buffer.inp_pins_snapshot()) {
      for (const auto& drv : sink.get_driver_pins()) {
        livehd::graph_util::setup_sink_pid(definition, 0).connect_driver(drv);
      }
      sink.del_sink();
    }
    livehd::graph_util::setup_sink_pid(buffer, 0).connect_driver(driver);
    livehd::graph_util::split_packed_selfref_wire(g, buffer, driver, readers);
  }
}

static void process_connect_outputs(RTLIL::Module* mod, hhds::Graph* g) {
  (void)mod;

  for (auto* wire : pending_outputs) {
    std::string wname(&wire->name.c_str()[1]);

    if (!has_graph_output(g, wname)) {
      (void)add_graph_output(g, wname, wire->port_id, wire->width, !wire->is_signed);
    }

    if (wire2pin.find(wire) == wire2pin.end()) {
      continue;
    }

    hhds::Pin_class dpin3 = wire2pin[wire];

    I(wire->port_output);
    if (is_graph_output_pin(dpin3)) {
      continue;
    }

    hhds::Pin_class spin = get_graph_output_sink(g, wname);
    dpin3.connect_sink(spin);

    auto pn = pin_name_of(dpin3);
    if (pn.empty()) {
      set_pin_name(dpin3, wname);
    }

    // Note: LiveHD's change_to_driver_from_graph_out_sink swapped to driver
    // counterpart and stored that. In HHDS we can store the sink itself —
    // future readers use is_graph_output_pin to detect.
    if (wire->start_offset) {
      set_pin_offset(spin, wire->start_offset);
    }

    wire2pin[wire] = spin;
  }
}

// $and/$or/$xor share the RTLIL operand-extension rule. Equal-width
// operands retain their individual signs; otherwise both must be signed to
// sign-extend. Keep this in one place so mixed-sign cases cannot drift.
static void connect_bitwise_inputs(hhds::Graph* g, RTLIL::Cell* cell, const hhds::Node_class& node) {
  const bool a_signed = cell->getParam(ID::A_SIGNED).as_bool();
  const bool b_signed = cell->getParam(ID::B_SIGNED).as_bool();
  const auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();
  const auto a_bits = cell->getParam(ID::A_WIDTH).as_int();
  const auto b_bits = cell->getParam(ID::B_WIDTH).as_int();
  const bool preserve_sign = (a_bits == y_bits && b_bits == y_bits) || (a_signed && b_signed);
  for (auto port : {ID::A, ID::B}) {
    auto driver = preserve_sign ? get_dpin(g, cell, port) : get_unsigned_dpin(g, cell, port);
    livehd::graph_util::setup_sink_pid(node, 0).connect_driver(driver);
  }
}

static void process_cells(RTLIL::Module* mod, hhds::Graph* g, std::vector<Register_slice>& slices) {
  SigMap sigmap(mod);
  FfInitVals initvals(&sigmap, mod);
  for (auto cell : mod->cells()) {
    if (cell->type == "$print" || cell->type == "$check") {
      continue;  // effect-only debug cells, dropped in process_cell_drivers_intialization()
    }
    I(cell2node.find(cell) != cell2node.end());
    hhds::Node_class exit_node = cell2node[cell];

    if (std::strncmp(cell->type.c_str(), "$and", 4) == 0) {
      set_type_op(exit_node, Ntype_op::And);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));

      connect_bitwise_inputs(g, cell, exit_node);
    } else if (std::strncmp(cell->type.c_str(), "$reduce_and", 11) == 0) {
      bool all_1bit = true;
      I(cell->hasParam(ID::A_WIDTH));
      if (cell->getParam(ID::A_WIDTH).as_int() > 1) {
        all_1bit = false;
      }

      if (all_1bit) {
        connect_all_inputs(exit_node, 0, cell);
      } else {
        auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();
        hhds::Node_class and_node;
        if (y_bits == 1) {
          set_type_op(exit_node, Ntype_op::And);
          set_bits(exit_node.create_driver_pin(0), 1);
          and_node = exit_node;
        } else {
          and_node = create_typed_node(*g, Ntype_op::And, 1);
          set_type_op(exit_node, Ntype_op::Get_mask);
          set_bits(exit_node.create_driver_pin(0), y_bits);
          livehd::graph_util::connect_mask_operands(exit_node, and_node.create_driver_pin(0), 0,
                                                    std::max(1, livehd::graph_util::bits_of(and_node.create_driver_pin(0))));
        }

        auto ror_node = create_typed_node(*g, Ntype_op::Ror, 1);

        auto not_ror_node = create_typed_node(*g, Ntype_op::Xor, 1);
        livehd::graph_util::setup_sink_pid(not_ror_node, 0).connect_driver(ror_node.create_driver_pin(0));
        livehd::graph_util::setup_sink_pid(not_ror_node, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));
        set_ubits(not_ror_node.create_driver_pin(0), 1);
        explicit_pin_signs.insert(not_ror_node.create_driver_pin(0).get_class_index());

        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(not_ror_node.create_driver_pin(0));

        auto a_dpin = get_unsigned_dpin(g, cell, ID::A);
        auto a_bits = cell->getParam(ID::A_WIDTH).as_int();

        if (a_bits > 1) {
          auto sra_node = create_typed_node(*g, Ntype_op::SRA, 1);

          // `a_dpin` is the unsigned RTLIL A vector. LGraph Not is unlimited:
          // ~uW ranges from -2^W through -1 and therefore needs W+1 signed
          // carrier bits until the surrounding reduction consumes it.
          auto not_a_node = create_typed_node(*g, Ntype_op::Not, a_bits + 1);
          livehd::graph_util::setup_sink_pid(not_a_node, 0).connect_driver(a_dpin);

          // RTLIL reduction consumes exactly A_WIDTH bits. The unlimited
          // inversion above has a leading one; allowing Ror to consume that
          // carrier bit makes every reduction-AND constant zero after ABC.
          auto finite_not = create_typed_node(*g, Ntype_op::And, a_bits);
          set_ubits(finite_not.create_driver_pin(0), a_bits);
          explicit_pin_signs.insert(finite_not.create_driver_pin(0).get_class_index());
          livehd::graph_util::setup_sink_pid(finite_not, 0).connect_driver(not_a_node.create_driver_pin(0));
          livehd::graph_util::setup_sink_pid(finite_not, 0).connect_driver(create_const(*g, *Dlop::get_mask_value(a_bits)));
          livehd::graph_util::setup_sink_pid(ror_node, 0).connect_driver(finite_not.create_driver_pin(0));

          setup_sink_by_name(sra_node, "a").connect_driver(a_dpin);
          setup_sink_by_name(sra_node, "b").connect_driver(create_const(*g, *Dlop::create_integer(a_bits - 1)));

          livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(sra_node.create_driver_pin(0));
        } else {
          livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(a_dpin);
        }
      }
    } else if (std::strncmp(cell->type.c_str(), "$logic_and", 10) == 0 || std::strncmp(cell->type.c_str(), "$logic_or", 9) == 0) {
      I(cell->hasParam(ID::A_WIDTH));
      I(cell->hasParam(ID::B_WIDTH));

      auto op = Ntype_op::Or;
      if (std::strncmp(cell->type.c_str(), "$logic_and", 10) == 0) {
        op = Ntype_op::And;
      }

      auto a_dpin = get_dpin(g, cell, ID::A);
      auto b_dpin = get_dpin(g, cell, ID::B);

      auto a_bits = cell->getParam(ID::A_WIDTH).as_int();
      auto b_bits = cell->getParam(ID::B_WIDTH).as_int();
      auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();
      hhds::Node_class and_node;
      if (y_bits == 1) {
        set_type_op(exit_node, op);
        set_bits(exit_node.create_driver_pin(0), 1);
        and_node = exit_node;
      } else {
        and_node = create_typed_node(*g, op, 1);
        set_type_op(exit_node, Ntype_op::Get_mask);
        livehd::graph_util::connect_mask_operands(exit_node, and_node.create_driver_pin(0), 0,
                                                  std::max(1, livehd::graph_util::bits_of(and_node.create_driver_pin(0))));
      }

      if (a_bits == 1) {
        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(a_dpin);
      } else {
        auto ror_node = create_typed_node(*g, Ntype_op::Ror, 1);
        livehd::graph_util::setup_sink_pid(ror_node, 0).connect_driver(a_dpin);
        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(ror_node.create_driver_pin(0));
      }
      if (b_bits == 1) {
        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(b_dpin);
      } else {
        auto ror_node = create_typed_node(*g, Ntype_op::Ror, 1);
        livehd::graph_util::setup_sink_pid(ror_node, 0).connect_driver(b_dpin);
        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(ror_node.create_driver_pin(0));
      }
    } else if (std::strncmp(cell->type.c_str(), "$not", 4) == 0) {
      I(get_input_size(cell) == get_output_size(cell));
      const auto y_bits = get_output_size(cell);
      const bool a_signed = cell->hasParam(ID::A_SIGNED) && cell->getParam(ID::A_SIGNED).as_bool();
      auto bit_not = create_typed_node(*g, Ntype_op::Not, y_bits + (a_signed ? 0 : 1));
      connect_all_inputs(bit_not, 0, cell);

      // LGraph Not is an unlimited signed operation. RTLIL $not is a finite
      // vector operation, so make its legal precision reduction explicit.
      set_type_op(exit_node, Ntype_op::And);
      set_ubits(exit_node.create_driver_pin(0), y_bits);
      explicit_pin_signs.insert(exit_node.create_driver_pin(0).get_class_index());
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(bit_not.create_driver_pin(0));
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(create_const(*g, *Dlop::get_mask_value(y_bits)));
    } else if (std::strncmp(cell->type.c_str(), "$logic_not", 10) == 0) {
      auto entry_node = create_typed_node(*g, Ntype_op::Ror, 1);
      auto not_node = create_typed_node(*g, Ntype_op::Xor, 1);
      livehd::graph_util::setup_sink_pid(not_node, 0).connect_driver(entry_node.create_driver_pin(0));
      livehd::graph_util::setup_sink_pid(not_node, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));
      set_ubits(not_node.create_driver_pin(0), 1);
      explicit_pin_signs.insert(not_node.create_driver_pin(0).get_class_index());

      auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();
      if (y_bits == 1) {
        set_type_op(exit_node, Ntype_op::And);
        set_bits(exit_node.create_driver_pin(0), 1);
        livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(not_node.create_driver_pin(0));
        livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));
      } else {
        set_type_op(exit_node, Ntype_op::Get_mask);
        livehd::graph_util::connect_mask_operands(exit_node, not_node.create_driver_pin(0), 0,
                                                  std::max(1, livehd::graph_util::bits_of(not_node.create_driver_pin(0))));
      }

      connect_all_inputs(entry_node, 0, cell);
    } else if (std::strncmp(cell->type.c_str(), "$or", 3) == 0) {
      set_type_op(exit_node, Ntype_op::Or);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));

      connect_bitwise_inputs(g, cell, exit_node);
    } else if (std::strncmp(cell->type.c_str(), "$reduce_or", 10) == 0 || std::strncmp(cell->type.c_str(), "$reduce_bool", 12) == 0) {
      hhds::Node_class entry_node2;  // the Ror that folds the cell's operands
      auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();
      if (y_bits == 1) {
        set_type_op(exit_node, Ntype_op::Ror);
        set_bits(exit_node.create_driver_pin(0), 1);
        entry_node2 = exit_node;
      } else {
        auto ror_node = create_typed_node(*g, Ntype_op::Ror, 1);
        entry_node2 = ror_node;

        set_type_op(exit_node, Ntype_op::Get_mask);
        set_bits(exit_node.create_driver_pin(0), y_bits);
        livehd::graph_util::connect_mask_operands(exit_node, ror_node.create_driver_pin(0), 0,
                                                  std::max(1, livehd::graph_util::bits_of(ror_node.create_driver_pin(0))));
      }
      connect_all_inputs(entry_node2, 0, cell);
    } else if (std::strncmp(cell->type.c_str(), "$xor", 4) == 0) {
      set_type_op(exit_node, Ntype_op::Xor);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));

      connect_bitwise_inputs(g, cell, exit_node);
    } else if (std::strncmp(cell->type.c_str(), "$reduce_xor", 11) == 0) {
      auto a_bits = cell->getParam(ID::A_WIDTH).as_int();
      auto a_dpin = get_dpin(g, cell, ID::A);
      auto y_bits = get_output_size(cell);

      if (a_bits == 1 && y_bits == 1) {
        set_type_op(exit_node, Ntype_op::And);
        set_bits(exit_node.create_driver_pin(0), 1);
        livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(a_dpin);
      } else {
        hhds::Node_class and_node;
        if (y_bits == 1) {
          set_type_op(exit_node, Ntype_op::And);
          set_bits(exit_node.create_driver_pin(0), 1);
          and_node = exit_node;
        } else {
          and_node = create_typed_node(*g, Ntype_op::And, 1);

          set_type_op(exit_node, Ntype_op::Get_mask);
          set_bits(exit_node.create_driver_pin(0), y_bits);  // zext the 1-bit reduce to y_bits (match $reduce_and/or)
          livehd::graph_util::connect_mask_operands(exit_node, and_node.create_driver_pin(0), 0,
                                                    std::max(1, livehd::graph_util::bits_of(and_node.create_driver_pin(0))));
        }

        auto xor_node = create_typed_node(*g, Ntype_op::Xor, 1);
        livehd::graph_util::setup_sink_pid(xor_node, 0).connect_driver(a_dpin);

        for (int i = 1; i < a_bits; ++i) {
          auto sra_node = create_typed_node(*g, Ntype_op::SRA, 1);
          setup_sink_by_name(sra_node, "a").connect_driver(a_dpin);
          setup_sink_by_name(sra_node, "b").connect_driver(create_const(*g, *Dlop::create_integer(i)));

          livehd::graph_util::setup_sink_pid(xor_node, 0).connect_driver(sra_node.create_driver_pin(0));
        }

        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(xor_node.create_driver_pin(0));
        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));
      }
    } else if (std::strncmp(cell->type.c_str(), "$xnor", 5) == 0) {
      auto s = get_output_size(cell);
      auto size = static_cast<int32_t>(s);

      auto entry_node = create_typed_node(*g, Ntype_op::Xor, size);

      set_type_op(exit_node, Ntype_op::Not);
      set_bits(exit_node.create_driver_pin(0), size);
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(entry_node.create_driver_pin(0));

      connect_all_inputs(entry_node, 0, cell);
    } else if (std::strncmp(cell->type.c_str(), "$reduce_xnor", 11) == 0) {
      auto a_bits = cell->getParam(ID::A_WIDTH).as_int();
      auto a_dpin = get_dpin(g, cell, ID::A);
      auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();

      if (a_bits == 1 && y_bits == 1) {
        set_type_op(exit_node, Ntype_op::Xor);
        set_ubits(exit_node.create_driver_pin(0), 1);
        livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(a_dpin);
        livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));
      } else {
        hhds::Node_class not_node;
        if (y_bits == 1) {
          set_type_op(exit_node, Ntype_op::Xor);
          set_ubits(exit_node.create_driver_pin(0), 1);
          not_node = exit_node;
        } else {
          not_node = create_typed_node(*g, Ntype_op::Xor, 1);

          set_type_op(exit_node, Ntype_op::Get_mask);
          set_bits(exit_node.create_driver_pin(0), y_bits);  // zext the 1-bit reduce to y_bits (match $reduce_and/or)
          livehd::graph_util::connect_mask_operands(exit_node, not_node.create_driver_pin(0), 0,
                                                    std::max(1, livehd::graph_util::bits_of(not_node.create_driver_pin(0))));
        }
        livehd::graph_util::setup_sink_pid(not_node, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));
        set_ubits(not_node.create_driver_pin(0), 1);
        explicit_pin_signs.insert(not_node.create_driver_pin(0).get_class_index());

        auto and_node = create_typed_node(*g, Ntype_op::And, 1);
        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));

        auto xor_node = create_typed_node(*g, Ntype_op::Xor, 1);
        livehd::graph_util::setup_sink_pid(xor_node, 0).connect_driver(a_dpin);

        for (int i = 1; i < a_bits; ++i) {
          auto sra_node = create_typed_node(*g, Ntype_op::SRA, 1);
          setup_sink_by_name(sra_node, "a").connect_driver(a_dpin);
          setup_sink_by_name(sra_node, "b").connect_driver(create_const(*g, *Dlop::create_integer(i)));

          livehd::graph_util::setup_sink_pid(xor_node, 0).connect_driver(sra_node.create_driver_pin(0));
        }

        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(xor_node.create_driver_pin(0));
        livehd::graph_util::setup_sink_pid(not_node, 0).connect_driver(and_node.create_driver_pin(0));
      }
    } else if (std::strncmp(cell->type.c_str(), "$dff", 4) == 0 || std::strncmp(cell->type.c_str(), "$dffe", 5) == 0
               || std::strncmp(cell->type.c_str(), "$dffsr", 6) == 0 || std::strncmp(cell->type.c_str(), "$adff", 5) == 0
               || std::strncmp(cell->type.c_str(), "$adffe", 6) == 0 || std::strncmp(cell->type.c_str(), "$adffsr", 7) == 0
               || std::strncmp(cell->type.c_str(), "$aldff", 6) == 0 || std::strncmp(cell->type.c_str(), "$sdff", 5) == 0
               || std::strncmp(cell->type.c_str(), "$sdffe", 6) == 0 || std::strncmp(cell->type.c_str(), "$sdffsr", 7) == 0) {
      set_type_op(exit_node, Ntype_op::Flop);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));
      name_state_node(exit_node, cell, slices);

      if (cell->hasParam(ID::CLK_POLARITY) && !cell->getParam(ID::CLK_POLARITY).as_bool()) {
        setup_sink_by_name(exit_node, "posclk").connect_driver(create_const(*g, *Dlop::create_integer(0)));
      }

      if (cell->hasParam(ID::CLR)) {
        I(false);
        bool wants_negreset = false;
        if (cell->hasParam(ID::EN)) {
          if (cell->hasParam(ID::EN_POLARITY)) {
            wants_negreset = !cell->getParam(ID::EN_POLARITY).as_bool();
          }
          setup_sink_by_name(exit_node, "enable").connect_driver(get_dpin(g, cell, ID::EN));
        }

        if (cell->hasParam(ID::CLR_POLARITY)) {
          bool wants_negreset2 = cell->getParam(ID::CLR_POLARITY).as_int() == 0;
          I(wants_negreset2 == wants_negreset);
        }
        setup_sink_by_name(exit_node, "reset_pin").connect_driver(get_dpin(g, cell, ID::CLR));
      } else if (cell->hasPort(ID::SRST)) {
        if (cell->hasParam(ID::SRST_POLARITY)) {
          if (cell->getParam(ID::SRST_POLARITY).as_bool()) {
            setup_sink_by_name(exit_node, "negreset").connect_driver(create_const(*g, *Dlop::create_integer(0)));
          } else {
            setup_sink_by_name(exit_node, "negreset").connect_driver(create_const(*g, *Dlop::create_integer(1)));
          }
        }

        setup_sink_by_name(exit_node, "reset_pin").connect_driver(get_dpin(g, cell, ID::SRST));

        if (cell->hasParam(ID::SRST_VALUE)) {
          const auto& v = cell->getParam(ID::SRST_VALUE);
          if (!v.is_fully_zero()) {
            setup_sink_by_name(exit_node, "initial").connect_driver(get_dpin(g, cell, ID::SRST_VALUE));
          }
        }
      } else if (cell->hasPort(ID::ARST)) {
        if (cell->hasParam(ID::ARST_POLARITY)) {
          if (cell->getParam(ID::ARST_POLARITY).as_bool()) {
            setup_sink_by_name(exit_node, "negreset").connect_driver(create_const(*g, *Dlop::create_integer(0)));
          } else {
            setup_sink_by_name(exit_node, "negreset").connect_driver(create_const(*g, *Dlop::create_integer(1)));
          }
        }

        setup_sink_by_name(exit_node, "reset_pin").connect_driver(get_dpin(g, cell, ID::ARST));

        if (cell->hasParam(ID::ARST_VALUE)) {
          const auto& v = cell->getParam(ID::ARST_VALUE);
          if (!v.is_fully_zero()) {
            setup_sink_by_name(exit_node, "initial").connect_driver(get_dpin(g, cell, ID::ARST_VALUE));
          }
        }
      } else if (cell->hasPort(ID::ALOAD)) {
        if (cell->hasParam(ID::ALOAD_POLARITY)) {
          if (cell->getParam(ID::ALOAD_POLARITY).as_bool()) {
            setup_sink_by_name(exit_node, "negreset").connect_driver(create_const(*g, *Dlop::create_integer(0)));
          } else {
            setup_sink_by_name(exit_node, "negreset").connect_driver(create_const(*g, *Dlop::create_integer(1)));
          }
        }

        setup_sink_by_name(exit_node, "reset_pin").connect_driver(get_dpin(g, cell, ID::ALOAD));

        if (cell->hasPort(ID::AD)) {
          setup_sink_by_name(exit_node, "initial").connect_driver(get_dpin(g, cell, ID::AD));
        }
      }

      I(!cell->hasParam(ID::SET));

      if (cell->hasPort(ID::EN)) {
        auto enable_dpin = get_dpin(g, cell, ID::EN);
        if (cell->hasParam(ID::EN_POLARITY) && !cell->getParam(ID::EN_POLARITY).as_bool()) {
          // Invert an UNSIGNED pick of EN. get_dpin reads every port but A/B as
          // signed, so a high 1-bit EN is -1, and -1 ^ 1 = -2 is nonzero: the
          // inverted enable stayed on while EN was high. That is the register
          // an async-reset block writes only outside its reset branch (yosys
          // $dffe, EN = reset, EN_POLARITY 0): it updated during reset instead
          // of holding. The $adlatch path below already picks its gates
          // unsigned (gate_dpin).
          auto not_node = create_typed_node(*g, Ntype_op::Xor, 1);
          livehd::graph_util::setup_sink_pid(not_node, 0).connect_driver(create_pick_concat_dpin(g, cell->getPort(ID::EN), false));
          livehd::graph_util::setup_sink_pid(not_node, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));
          set_ubits(not_node.create_driver_pin(0), 1);
          explicit_pin_signs.insert(not_node.create_driver_pin(0).get_class_index());
          setup_sink_by_name(exit_node, "enable").connect_driver(not_node.create_driver_pin(0));
        } else {
          setup_sink_by_name(exit_node, "enable").connect_driver(enable_dpin);
        }
      }
      if (std::strncmp(cell->type.c_str(), "$adff", 5) == 0 || std::strncmp(cell->type.c_str(), "$adffe", 6) == 0
          || std::strncmp(cell->type.c_str(), "$adffsr", 7) == 0 || std::strncmp(cell->type.c_str(), "$aldff", 6) == 0) {
        setup_sink_by_name(exit_node, "async").connect_driver(create_const(*g, *Dlop::create_integer(1)));
      }

      // memory_map and proc put power-on values on Q wires, rather than
      // on the DFF cell. Resolve aliases and slices through FfInitVals.
      // With reset, the initial sink already describes the RESET value.
      const bool has_reset = cell->hasPort(ID::SRST) || cell->hasPort(ID::ARST) || cell->hasPort(ID::ALOAD);
      if (!has_reset && cell->hasPort(ID::Q)) {
        const auto init = initvals(cell->getPort(ID::Q));
        if (!init.is_fully_undef()) {
          setup_sink_by_name(exit_node, "initial").connect_driver(create_const(*g, *Dlop::from_pyrope("0ub" + init.as_string())));
        }
      } else if (has_reset && cell->hasPort(ID::Q)) {
        // The Flop cell has ONE value pin, `initial`, and with a reset pin it
        // holds the reset value; every consumer (lhd sim, lec, the Lean
        // exporter) also starts the flop at it. So an initializer
        // (`reg q = 5;`) that disagrees with the reset value is lost here. A
        // warning, not an error: the flop is still read, a reset wins.
        const auto init = initvals(cell->getPort(ID::Q));
        if (!init.is_fully_undef()) {
          std::string reset_bits;  // MSB first; empty when the value is not a constant
          if (cell->hasPort(ID::ALOAD)) {
            const auto ad = sigmap(cell->getPort(ID::AD));
            if (ad.is_fully_const()) {
              reset_bits = ad.as_const().as_string();
            }
          } else {
            const auto value_id = cell->hasPort(ID::SRST) ? ID::SRST_VALUE : ID::ARST_VALUE;
            reset_bits = cell->hasParam(value_id) ? cell->getParam(value_id).as_string() : std::string(static_cast<size_t>(init.size()), '0');
          }
          const auto init_bits = init.as_string();
          // An x bit of the initializer is "any value", so the reset value
          // keeps it; only a defined bit that differs is lost.
          bool lost = reset_bits.size() != init_bits.size();
          for (size_t i = 0; !lost && i < init_bits.size(); ++i) {
            lost = (init_bits[i] == '0' || init_bits[i] == '1') && init_bits[i] != reset_bits[i];
          }
          if (lost) {
            log_warning(
                "flop '%s' has an initializer (%d'b%s) that differs from its reset value (%s). A LiveHD flop has one "
                "value, used both as the reset value and as the start value, so the initializer is DROPPED: lhd sim, "
                "`lhd lec` and the Lean simulators start this flop at its reset value.\n",
                log_signal(cell->getPort(ID::Q)), init.size(), init_bits.c_str(),
                reset_bits.empty() ? "the async-load data input" : (std::to_string(reset_bits.size()) + "'b" + reset_bits).c_str());
          }
        }
      }
      setup_sink_by_name(exit_node, "clock_pin").connect_driver(get_dpin(g, cell, ID::CLK));
      auto flop_dpin = get_dpin(g, cell, ID::D);
      setup_sink_by_name(exit_node, "din").connect_driver(flop_dpin);
    } else if (std::strncmp(cell->type.c_str(), "$dlatchsr", 9) == 0) {
      // MUST precede the "$dlatch" test below: strncmp(..., 7) is a PREFIX
      // match, so $dlatchsr used to fall into the plain-$dlatch branch, which
      // wires only D and EN — silently DROPPING the SET and CLR ports. The
      // resulting latch looks fine and ignores its set/clear entirely. Fail
      // closed until the Latch cell carries set/clear (
      // the reset-family pins are reserved on the cell).
      //
      // DEFENSIVE, AND NOT REPRODUCED END-TO-END (stated so nobody trusts a
      // test that does not exist): this reader's yosys script runs `proc -ifx`
      // plus the opt passes, which LOWER a behavioural set/reset latch into a
      // plain $dlatch with the set/clear folded into D and EN — verified, and
      // that lowering round-trips LEC-PROVEN. So no source was found that
      // delivers a literal $dlatchsr here. The guard costs nothing while the
      // branch is unreachable and prevents a silent drop if a future script
      // change (or a pre-synthesized netlist) makes it reachable.
      log_error(
          "$dlatchsr (set/reset latch) is not supported: the Latch cell has no SET/CLR yet, and importing it as a "
          "plain $dlatch would SILENTLY DROP them (cell %s).\n",
          cell->type.c_str());
    } else if (cell->type == ID($adlatch) || cell->type == ID($dlatch)) {
      set_type_op(exit_node, Ntype_op::Latch);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));

      // Keep Q's identity on both the state node and packed bus, as above.
      // pass.color cuts at this node and pass.abc uses
      // one boundary PI per Q bit, so the pin name is what lets read-back join
      // those bits to the original bus instead of a synthetic latch_<nid> net.
      name_state_node(exit_node, cell, slices);

      // Unsigned: EN/ARST are 1-bit gate signals, and the $adlatch folding
      // below inverts them with a 1-bit Xor. Mirror get_dpin's missing-port
      // fallback so a malformed cell cannot connect an invalid pin.
      auto gate_dpin = [&](const RTLIL::IdString& port) {
        if (!cell->hasPort(port)) {
          return create_const(*g, *Dlop::from_pyrope("0ub?"));
        }
        return create_pick_concat_dpin(g, cell->getPort(port), false);
      };
      // A missing polarity parameter means ACTIVE HIGH; Yosys' getParam returns
      // an empty Const for an absent key, whose as_bool() would read as active
      // LOW and silently invert the signal.
      auto polarity_of = [&](const RTLIL::IdString& param) { return !cell->hasParam(param) || cell->getParam(param).as_bool(); };

      auto enable = gate_dpin(ID::EN);
      auto data = get_dpin(g, cell, ID::D);
      if (cell->type == ID($adlatch)) {
        // An asynchronous reset makes a transparent latch open, independent
        // of EN. Fold reset into both its gate and data, preserving priority.
        auto active_high = [&](auto pin, bool polarity) {
          if (polarity) {
            return pin;
          }
          auto inv = create_typed_node(*g, Ntype_op::Xor, 1);
          livehd::graph_util::setup_sink_pid(inv, 0).connect_driver(pin);
          livehd::graph_util::setup_sink_pid(inv, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));
          set_ubits(inv.create_driver_pin(0), 1);
          explicit_pin_signs.insert(inv.create_driver_pin(0).get_class_index());
          return inv.create_driver_pin(0);
        };
        enable = active_high(enable, polarity_of(ID::EN_POLARITY));
        auto reset = active_high(gate_dpin(ID::ARST), polarity_of(ID::ARST_POLARITY));
        auto gate = create_typed_node(*g, Ntype_op::Or, 1);
        livehd::graph_util::setup_sink_pid(gate, 0).connect_driver(enable);
        livehd::graph_util::setup_sink_pid(gate, 0).connect_driver(reset);
        set_ubits(gate.create_driver_pin(0), 1);
        auto mux = create_typed_node(*g, Ntype_op::Mux, get_output_size(cell));
        setup_sink_by_name(mux, "s").connect_driver(reset);
        setup_sink_by_name(mux, "p1").connect_driver(data);
        setup_sink_by_name(mux, "p2").connect_driver(get_dpin(g, cell, ID::ARST_VALUE));
        enable = gate.create_driver_pin(0);
        data = mux.create_driver_pin(0);
      } else if (!polarity_of(ID::EN_POLARITY)) {
        setup_sink_by_name(exit_node, "posclk").connect_driver(create_const(*g, *Dlop::create_integer(0)));
      }
      setup_sink_by_name(exit_node, "din").connect_driver(data);
      setup_sink_by_name(exit_node, "enable").connect_driver(enable);
    } else if (std::strncmp(cell->type.c_str(), "$neg", 4) == 0) {
      set_type_op(exit_node, Ntype_op::Sum);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));
      set_sign(exit_node.create_driver_pin(0));
      explicit_pin_signs.insert(exit_node.create_driver_pin(0).get_class_index());

      setup_sink_by_name(exit_node, "as").connect_driver(create_const(*g, *Dlop::create_integer(0)));
      setup_sink_by_name(exit_node, "bs").connect_driver(get_dpin(g, cell, ID::A));
    } else if (std::strncmp(cell->type.c_str(), "$lt", 3) == 0 || std::strncmp(cell->type.c_str(), "$gt", 3) == 0
               || std::strncmp(cell->type.c_str(), "$eq", 3) == 0) {
      Ntype_op op = Ntype_op::LT;
      if (std::strncmp(cell->type.c_str(), "$gt", 3) == 0) {
        op = Ntype_op::GT;
      } else if (std::strncmp(cell->type.c_str(), "$eq", 3) == 0) {
        op = Ntype_op::EQ;
      }
      int y_bits = get_output_size(cell);
      if (y_bits == 1) {
        set_type_op(exit_node, op);
        set_bits(exit_node.create_driver_pin(0), 1);
        connect_comparator(exit_node, cell);
      } else {
        auto cmp_node = create_typed_node(*g, op, 1);
        set_type_op(exit_node, Ntype_op::Get_mask);
        set_bits(exit_node.create_driver_pin(0), 1);
        livehd::graph_util::connect_mask_operands(exit_node, cmp_node.create_driver_pin(0), 0,
                                                  std::max(1, livehd::graph_util::bits_of(cmp_node.create_driver_pin(0))));
        connect_comparator(cmp_node, cell);
      }
    } else if (std::strncmp(cell->type.c_str(), "$ge", 3) == 0 || std::strncmp(cell->type.c_str(), "$le", 3) == 0
               || std::strncmp(cell->type.c_str(), "$ne", 3) == 0) {
      Ntype_op op = Ntype_op::LT;
      if (std::strncmp(cell->type.c_str(), "$le", 3) == 0) {
        op = Ntype_op::GT;
      } else if (std::strncmp(cell->type.c_str(), "$ne", 3) == 0) {
        op = Ntype_op::EQ;
      }

      auto cmp_node = create_typed_node(*g, op, 1);
      connect_comparator(cmp_node, cell);

      int y_bits = get_output_size(cell);
      if (y_bits == 1) {
        set_type_op(exit_node, Ntype_op::Xor);
        set_ubits(exit_node.create_driver_pin(0), 1);
        livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(cmp_node.create_driver_pin(0));
        livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));
      } else {
        auto not_node = create_typed_node(*g, Ntype_op::Xor, 1);
        livehd::graph_util::setup_sink_pid(not_node, 0).connect_driver(cmp_node.create_driver_pin(0));
        livehd::graph_util::setup_sink_pid(not_node, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));
        set_ubits(not_node.create_driver_pin(0), 1);
        explicit_pin_signs.insert(not_node.create_driver_pin(0).get_class_index());

        set_type_op(exit_node, Ntype_op::Get_mask);
        livehd::graph_util::connect_mask_operands(exit_node, not_node.create_driver_pin(0), 0,
                                                  std::max(1, livehd::graph_util::bits_of(not_node.create_driver_pin(0))));
      }
    } else if (std::strncmp(cell->type.c_str(), "$demux", 6) == 0) {
      // Yosys $demux: place A into one WIDTH-bit lane selected by S, all
      // other lanes zero. Lower to a variable shift so downstream HHDS
      // consumers only need the existing SHL/Mult vocabulary.
      auto width = cell->getParam(ID::WIDTH).as_int();
      auto y_bits = get_output_size(cell);
      I(width > 0);
      I(y_bits >= width);

      set_type_op(exit_node, Ntype_op::SHL);
      set_bits(exit_node.create_driver_pin(0), y_bits);
      setup_sink_by_name(exit_node, "a").connect_driver(create_pick_concat_dpin(g, cell->getPort(ID::A), false));

      auto s_dpin = create_pick_concat_dpin(g, cell->getPort(ID::S), false);
      hhds::Pin_class shift_dpin;
      if (width == 1) {
        shift_dpin = s_dpin;
      } else if (is_power_of_two(static_cast<uint32_t>(width))) {
        auto amount_w = std::max<uint32_t>(1, ceil_log2(static_cast<uint32_t>(y_bits)));
        auto scale = log2_exact(static_cast<uint32_t>(width));
        auto shl_node = create_typed_node(*g, Ntype_op::SHL, amount_w);
        setup_sink_by_name(shl_node, "a").connect_driver(s_dpin);
        setup_sink_by_name(shl_node, "b").connect_driver(create_const(*g, *Dlop::create_integer(scale)));
        shift_dpin = shl_node.create_driver_pin(0);
      } else {
        auto amount_w = std::max<uint32_t>(1, ceil_log2(static_cast<uint32_t>(y_bits)));
        auto mul_node = create_typed_node(*g, Ntype_op::Mult, amount_w);
        setup_sink_by_name(mul_node, "as").connect_driver(s_dpin);
        setup_sink_by_name(mul_node, "as").connect_driver(create_const(*g, *Dlop::create_integer(width)));
        shift_dpin = mul_node.create_driver_pin(0);
      }
      setup_sink_by_name(exit_node, "b").connect_driver(shift_dpin);
    } else if (std::strncmp(cell->type.c_str(), "$bwmux", 6) == 0) {
      // Yosys $bwmux is a bitwise mux:
      //   Y = (A & ~S) | (B & S)
      // It appears in byte-enabled SRAM update logic. Import it explicitly so
      // the write-data input is preserved instead of treating the cell as an
      // unsupported black-box-ish placeholder.
      auto y_bits = get_output_size(cell);

      auto a_dpin = create_pick_concat_dpin(g, cell->getPort(ID::A), false);
      auto b_dpin = create_pick_concat_dpin(g, cell->getPort(ID::B), false);
      auto s_dpin = create_pick_concat_dpin(g, cell->getPort(ID::S), false);

      // S is an unsigned y_bits-wide mask. Its unlimited complement needs one
      // signed headroom bit; A and B then mask that bit away again.
      auto not_s = create_typed_node(*g, Ntype_op::Not, y_bits + 1);
      livehd::graph_util::setup_sink_pid(not_s, 0).connect_driver(s_dpin);

      auto keep_a = create_typed_node(*g, Ntype_op::And, y_bits);
      livehd::graph_util::setup_sink_pid(keep_a, 0).connect_driver(a_dpin);
      livehd::graph_util::setup_sink_pid(keep_a, 0).connect_driver(not_s.create_driver_pin(0));
      set_ubits(keep_a.create_driver_pin(0), y_bits);
      explicit_pin_signs.insert(keep_a.create_driver_pin(0).get_class_index());

      auto take_b = create_typed_node(*g, Ntype_op::And, y_bits);
      livehd::graph_util::setup_sink_pid(take_b, 0).connect_driver(b_dpin);
      livehd::graph_util::setup_sink_pid(take_b, 0).connect_driver(s_dpin);
      set_ubits(take_b.create_driver_pin(0), y_bits);
      explicit_pin_signs.insert(take_b.create_driver_pin(0).get_class_index());

      set_type_op(exit_node, Ntype_op::Or);
      set_ubits(exit_node.create_driver_pin(0), y_bits);
      explicit_pin_signs.insert(exit_node.create_driver_pin(0).get_class_index());
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(keep_a.create_driver_pin(0));
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(take_b.create_driver_pin(0));
    } else if (std::strncmp(cell->type.c_str(), "$mux", 4) == 0) {
      set_type_op(exit_node, Ntype_op::Mux);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));

      // $mux selectors are bit-vector control values, not signed data. Using
      // get_dpin() defaults to signed and can turn a one-bit slice such as
      // addr[0] into a sign-extension of the whole address wire, which in turn
      // corrupts bmuxmap-generated SRAM read trees.
      setup_sink_by_name(exit_node, "s").connect_driver(create_pick_concat_dpin(g, cell->getPort(ID::S), false));
      setup_sink_by_name(exit_node, "p1").connect_driver(get_dpin(g, cell, ID::A));
      setup_sink_by_name(exit_node, "p2").connect_driver(get_dpin(g, cell, ID::B));
    } else if (std::strncmp(cell->type.c_str(), "$add", 4) == 0 || std::strncmp(cell->type.c_str(), "$sub", 4) == 0) {
      bool a_sign = cell->getParam(ID::A_SIGNED).as_bool();
      bool b_sign = cell->getParam(ID::B_SIGNED).as_bool();

      auto a_bits = cell->getParam(ID::A_WIDTH).as_int();
      auto b_bits = cell->getParam(ID::B_WIDTH).as_int();
      int y_bits = get_output_size(cell);

      auto sum_node = exit_node;
      if (y_bits <= a_bits || y_bits <= b_bits) {
        sum_node = create_typed_node(*g, Ntype_op::Sum, y_bits);
        set_type_op(exit_node, Ntype_op::And);
        set_ubits(exit_node.create_driver_pin(0), y_bits);
        explicit_pin_signs.insert(exit_node.create_driver_pin(0).get_class_index());
        livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(sum_node.create_driver_pin(0));
        livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(create_const(*g, *Dlop::get_mask_value(y_bits)));
      } else {
        set_type_op(exit_node, Ntype_op::Sum);
        set_bits(exit_node.create_driver_pin(0), y_bits);
      }

      // Sum sinks: "as" (pid 0) adds, "bs" (pid 1) subtracts. $add folds the 2nd
      // operand onto the multi-driver "as"; $sub puts it on "bs".
      std::string b{"as"};
      if (std::strncmp(cell->type.c_str(), "$sub", 4) == 0) {
        b = "bs";
      }

      // The arithmetic carrier's sign follows the operation, not the RTLIL
      // wire receiving its (possibly masked) result. Subtraction can be
      // negative even for two unsigned operands; addition is negative only
      // when both operands are signed. In the truncating shape above the
      // outer And is the unsigned y_bits result, while this internal Sum must
      // retain its signed range until the mask.
      auto sum_dpin = sum_node.create_driver_pin(0);
      if (b == "bs" || (a_sign && b_sign)) {
        set_sign(sum_dpin);
      } else {
        set_unsign(sum_dpin);
      }
      explicit_pin_signs.insert(sum_dpin.get_class_index());

      if (a_sign && b_sign) {
        auto a_dpin = get_dpin(g, cell, ID::A);
        auto b_dpin = get_dpin(g, cell, ID::B);
        setup_sink_by_name(sum_node, "as").connect_driver(a_dpin);
        setup_sink_by_name(sum_node, b).connect_driver(b_dpin);
      } else {
        auto a_dpin = get_unsigned_dpin(g, cell, ID::A);
        auto b_dpin = get_unsigned_dpin(g, cell, ID::B);
        setup_sink_by_name(sum_node, "as").connect_driver(a_dpin);
        setup_sink_by_name(sum_node, b).connect_driver(b_dpin);
      }
    } else if (std::strncmp(cell->type.c_str(), "$mul", 4) == 0) {
      auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();

#ifdef CELL_SIZE_IGNORE
      set_type_op(exit_node, Ntype_op::And);
      set_bits(exit_node.create_driver_pin(0), y_bits);
      auto mul_node = create_typed_node(*g, Ntype_op::Mult, y_bits);
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(mul_node.create_driver_pin(0));
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(create_const(*g, *Dlop::get_mask_value(y_bits)));
#else
      set_type_op(exit_node, Ntype_op::Mult);
      set_bits(exit_node.create_driver_pin(0), y_bits);
      auto mul_node = exit_node;
#endif
      setup_sink_by_name(mul_node, "as").connect_driver(get_dpin(g, cell, ID::A));
      setup_sink_by_name(mul_node, "as").connect_driver(get_dpin(g, cell, ID::B));
    } else if (std::strncmp(cell->type.c_str(), "$div", 4) == 0) {
      auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();

#ifdef CELL_SIZE_IGNORE
      set_type_op(exit_node, Ntype_op::And);
      set_bits(exit_node.create_driver_pin(0), y_bits);
      auto div_node = create_typed_node(*g, Ntype_op::Div, y_bits);
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(div_node.create_driver_pin(0));
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(create_const(*g, *Dlop::get_mask_value(y_bits)));
#else
      set_type_op(exit_node, Ntype_op::Div);
      set_bits(exit_node.create_driver_pin(0), y_bits);
      auto div_node = exit_node;
#endif
      auto a_dpin = get_unsigned_dpin(g, cell, ID::A);
      auto b_dpin = get_unsigned_dpin(g, cell, ID::B);

      setup_sink_by_name(div_node, "a").connect_driver(a_dpin);
      setup_sink_by_name(div_node, "b").connect_driver(b_dpin);
    } else if (std::strncmp(cell->type.c_str(), "$mod", 4) == 0) {
      auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();

      // ONE Rem cell. This used to build `a - (a/b)*b` out of Div+Mult+Sum,
      // which is arithmetically right but leaves nothing downstream able to
      // recognize a remainder -- bitwidth in particular cannot recover the
      // correlation between `a` and `a/b` and computes a hugely pessimistic
      // (and negative) range. Mirrors the `$div` arm above.
      hhds::Pin_class a_dpin = get_unsigned_dpin(g, cell, ID::A);
      hhds::Pin_class b_dpin = get_unsigned_dpin(g, cell, ID::B);

      // The remainder truncates: its sign follows the DIVIDEND, which
      // get_unsigned_dpin reads signed exactly when A_SIGNED. A signed `a % b`
      // is then negative for a negative `a`, while the RTLIL wire receiving Y
      // carries no sign: it holds the low Y_WIDTH bits. Stamping the Rem pin
      // with that wire's unsigned width therefore claimed [0, 2^Y) for a value
      // that can be -1 (a hint that cannot hold its value, node_util.hpp).
      // Bitwidth keeps a Rem's stamp, so every reader that trusts it (the
      // Lean certificate, emitted Verilog) compared `r >= 0` unsigned once
      // aegraph's sext_fits had -- correctly, on the integer value -- dropped
      // the Sext a signed reader puts in front of the wire.
      //
      // Same shape as $add/$sub: the Rem carries the remainder's own range,
      // and the cell's result is the unsigned Y_WIDTH selection of it. Since
      // |a % b| <= |a| with the sign of a, A_WIDTH signed bits always hold a
      // signed remainder. An unsigned remainder is never negative and keeps
      // the single Rem cell: an unsigned reader of the wire selects its low
      // Y_WIDTH bits (create_pick_operator), which agrees with the stamp.
      const bool a_signed = cell->getParam(ID::A_SIGNED).as_bool();
      auto rem_node = exit_node;
      if (a_signed) {
        rem_node = create_typed_node(*g, Ntype_op::Rem);
        auto rem_dpin = rem_node.create_driver_pin(0);
        livehd::graph_util::set_sbits(rem_dpin, cell->getParam(ID::A_WIDTH).as_int());
        explicit_pin_signs.insert(rem_dpin.get_class_index());

        set_type_op(exit_node, Ntype_op::Get_mask);
        set_ubits(exit_node.create_driver_pin(0), y_bits);
        explicit_pin_signs.insert(exit_node.create_driver_pin(0).get_class_index());
        livehd::graph_util::connect_mask_operands(exit_node, rem_dpin, 0, y_bits);
      } else {
        set_type_op(exit_node, Ntype_op::Rem);
        set_bits(exit_node.create_driver_pin(0), y_bits);
      }

      setup_sink_by_name(rem_node, "a").connect_driver(a_dpin);
      setup_sink_by_name(rem_node, "b").connect_driver(b_dpin);
    } else if (std::strncmp(cell->type.c_str(), "$pos", 4) == 0) {
      auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();

      if (cell->getParam(ID::A_SIGNED).as_bool()) {
        set_type_op(exit_node, Ntype_op::And);
        set_bits(exit_node.create_driver_pin(0), y_bits);
        livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(create_const(*g, *Dlop::get_mask_value(y_bits)));
        livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(get_dpin(g, cell, ID::A));
      } else {
        auto and_node = create_typed_node(*g, Ntype_op::And, y_bits);
        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(create_const(*g, *Dlop::get_mask_value(y_bits)));
        livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(get_unsigned_dpin(g, cell, ID::A));

        set_type_op(exit_node, Ntype_op::Get_mask);
        set_ubits(exit_node.create_driver_pin(0), y_bits);
        livehd::graph_util::connect_mask_operands(exit_node, and_node.create_driver_pin(0), 0,
                                                  std::max(1, livehd::graph_util::bits_of(and_node.create_driver_pin(0))));
      }
    } else if (std::strncmp(cell->type.c_str(), "$shiftx", 6) == 0 && cell->getParam(ID::B_SIGNED).as_bool()) {
      auto a_bits = cell->getParam(ID::A_WIDTH).as_int();
      auto b_bits = cell->getParam(ID::B_WIDTH).as_int();
      auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();
      auto max_out_bits = a_bits + (1 << b_bits);

      set_type_op(exit_node, Ntype_op::And);
      set_bits(exit_node.create_driver_pin(0), y_bits);

      auto sra_node = create_typed_node(*g, Ntype_op::SRA, max_out_bits);
      auto shl_node = create_typed_node(*g, Ntype_op::SHL, max_out_bits);
      auto mux_node = create_typed_node(*g, Ntype_op::Mux, max_out_bits);
      auto neg_node = create_typed_node(*g, Ntype_op::Sum, b_bits);
      auto lt_node = create_typed_node(*g, Ntype_op::LT, 1);

      auto a_dpin = get_dpin(g, cell, ID::A);
      auto b_dpin = get_dpin(g, cell, ID::B);

      setup_sink_by_name(sra_node, "a").connect_driver(get_unsigned_dpin(g, cell, ID::A));
      setup_sink_by_name(sra_node, "b").connect_driver(get_dpin(g, cell, ID::B));
      auto y0_dpin = sra_node.create_driver_pin(0);

      setup_sink_by_name(neg_node, "as").connect_driver(create_const(*g, *Dlop::create_integer(0)));
      setup_sink_by_name(neg_node, "bs").connect_driver(b_dpin);
      setup_sink_by_name(shl_node, "a").connect_driver(a_dpin);
      setup_sink_by_name(shl_node, "b").connect_driver(neg_node.create_driver_pin(0));
      auto y1_dpin = shl_node.create_driver_pin(0);

      setup_sink_by_name(lt_node, "as").connect_driver(b_dpin);
      setup_sink_by_name(lt_node, "bs").connect_driver(create_const(*g, *Dlop::create_integer(0)));

      setup_sink_by_name(mux_node, "s").connect_driver(lt_node.create_driver_pin(0));
      setup_sink_by_name(mux_node, "p1").connect_driver(y0_dpin);
      setup_sink_by_name(mux_node, "p2").connect_driver(y1_dpin);
      auto y2_dpin = mux_node.create_driver_pin(0);

      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(y2_dpin);
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(create_const(*g, *Dlop::get_mask_value(y_bits)));
    } else if (std::strncmp(cell->type.c_str(), "$shr", 4) == 0
               || (std::strncmp(cell->type.c_str(), "$shiftx", 6) == 0 && !cell->getParam(ID::B_SIGNED).as_bool())
               || (std::strncmp(cell->type.c_str(), "$sshr", 5) == 0 && !cell->getParam(ID::A_SIGNED).as_bool())) {
      auto y_bits = cell->getParam(ID::Y_WIDTH).as_int();
      set_type_op(exit_node, Ntype_op::SRA);
      set_bits(exit_node.create_driver_pin(0), y_bits);

      hhds::Pin_class dpin_a;
      hhds::Pin_class dpin_a_signed = get_dpin(g, cell, ID::A);
      if (cell->getParam(ID::A_SIGNED).as_bool()) {
        if ((int)bits_of(dpin_a_signed) < y_bits) {
          auto and_node = create_typed_node(*g, Ntype_op::And, y_bits);
          livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(dpin_a_signed);
          livehd::graph_util::setup_sink_pid(and_node, 0).connect_driver(create_const(*g, *Dlop::get_mask_value(y_bits)));

          auto tposs_node = create_typed_node(*g, Ntype_op::Get_mask, y_bits);
          set_unsign(tposs_node.create_driver_pin(0));
          livehd::graph_util::connect_mask_operands(tposs_node, and_node.create_driver_pin(0), 0,
                                                    std::max(1, livehd::graph_util::bits_of(and_node.create_driver_pin(0))));

          dpin_a = tposs_node.create_driver_pin(0);
        }
      }
      if (dpin_a.is_invalid()) {
        auto node = master_node(dpin_a_signed);
        if (type_op_of(node) == Ntype_op::Get_mask) {
          dpin_a = dpin_a_signed;
        } else if (dpin_a_signed.is_const() && !livehd::graph_util::const_of(dpin_a_signed).is_negative()) {
          dpin_a = dpin_a_signed;
        } else {
          auto tposs_node = create_typed_node(*g, Ntype_op::Get_mask);
          if (bits_of(dpin_a_signed)) {
            set_ubits(tposs_node.create_driver_pin(0), bits_of(dpin_a_signed));
          }
          livehd::graph_util::connect_mask_operands(tposs_node, dpin_a_signed, 0, cell->getParam(ID::A_WIDTH).as_int());

          dpin_a = tposs_node.create_driver_pin(0);
        }
      }

      setup_sink_by_name(exit_node, "a").connect_driver(dpin_a);
      setup_sink_by_name(exit_node, "b").connect_driver(get_dpin(g, cell, ID::B));
    } else if (std::strncmp(cell->type.c_str(), "$sshr", 5) == 0 && cell->getParam(ID::A_SIGNED).as_bool()) {
      set_type_op(exit_node, Ntype_op::SRA);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));

      setup_sink_by_name(exit_node, "a").connect_driver(get_dpin(g, cell, ID::A));
      setup_sink_by_name(exit_node, "b").connect_driver(get_dpin(g, cell, ID::B));
    } else if (std::strncmp(cell->type.c_str(), "$shl", 4) == 0 || std::strncmp(cell->type.c_str(), "$sshl", 5) == 0) {
      set_type_op(exit_node, Ntype_op::SHL);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));

      setup_sink_by_name(exit_node, "a").connect_driver(get_dpin(g, cell, ID::A));
      setup_sink_by_name(exit_node, "b").connect_driver(get_dpin(g, cell, ID::B));
    } else if (cell->type == "$mem" || cell->type == "$mem_v2") {
      set_type_op(exit_node, Ntype_op::Memory);

      uint32_t width = cell->getParam(ID::WIDTH).as_int();
      uint32_t depth = cell->getParam(ID::SIZE).as_int();
      auto abits = cell->getParam(ID::ABITS).as_int();
      auto rdports = cell->getParam(ID::RD_PORTS).as_int();
      auto wrports = cell->getParam(ID::WR_PORTS).as_int();
      // RD_TRANSPARENCY_MASK is indexed rd*WR_PORTS + wr (yosys simlib.v), which
      // is EXACTLY the Memory cell's per-(read,write) `fwd` matrix layout — so
      // it transfers verbatim. Build it bit-exactly (as_int() keeps only the
      // low 32 bits, losing the high read-port rows once RD*WR > 32) the same
      // way the INIT param below is handled.
      spool_ptr<Dlop> transp;
      if (cell->hasParam(ID::RD_TRANSPARENCY_MASK)) {
        const RTLIL::Const& tv = cell->getParam(ID::RD_TRANSPARENCY_MASK);
        if (!tv.is_fully_zero()) {
          std::string val = "0ub";
          for (char c : tv.as_string()) {  // MSB first
            val += c == '1' ? '1' : '0';
          }
          transp = Dlop::from_pyrope(val);
        }
      }
      // RD_COLLISION_X_MASK is the OTHER half of yosys's three-state
      // read-during-write model and shares RD_TRANSPARENCY_MASK's rd*WR_PORTS+wr
      // layout, so it transfers verbatim into the Memory cell's `undef` matrix
      // (graph/cell.cpp pid 15). Reading only the transparency half landed an
      // "undefined collision" memory in LGraph as defined-OLD, and lec then
      // REFUTED a forwarding implementation on a window the source RTL had
      // explicitly left undefined.
      spool_ptr<Dlop> collx;
      if (cell->hasParam(ID::RD_COLLISION_X_MASK)) {
        const RTLIL::Const& xv = cell->getParam(ID::RD_COLLISION_X_MASK);
        if (!xv.is_fully_zero()) {
          std::string val = "0ub";
          for (char c : xv.as_string()) {  // MSB first
            val += c == '1' ? '1' : '0';
          }
          collx = Dlop::from_pyrope(val);
        }
      }
      // READ TIMING is PER PORT. `type` is a scalar and cannot express a memory
      // whose read ports disagree, so a mixed cell carries the MIXED sentinel
      // and the authoritative per-port timing goes in each port's `rdport` pin
      // (Ntype::Memory_rdport_*), exactly as `posclk` already does for a mixed
      // edge. Collapsing yosys's RD_CLK_ENABLE bitmask into `type` with
      // `as_int()` is what aliased one async + one sync read onto 2, the
      // encoding for "combinational array" -- a stateless lookup with the read
      // registers gone, not a refusal.
      //
      // This used to log_error on a mix. It no longer has to: the shape is
      // representable. The default reader path still runs `memory -nomap
      // -nordff`, so a mix does not arise there; it is `memory_mode=collect`,
      // which preserves whatever the RTL wrote, that can produce one.
      const auto& rd_clocks = cell->getParam(ID::RD_CLK_ENABLE);
      const int rd_clke = rd_clocks.size() > 0 && rd_clocks[0] == RTLIL::State::S1 ? 1 : 0;
      bool rd_mixed = false;
      for (int i = 0; i < rd_clocks.size(); ++i) {
        if (rd_clocks[i] != (rd_clke ? RTLIL::State::S1 : RTLIL::State::S0)) {
          rd_mixed = true;
          break;
        }
      }
      const int mem_type = rd_mixed ? Ntype::Memory_type_mixed : rd_clke ? Ntype::Memory_type_sync : Ntype::Memory_type_async;

      // ---- ONE edge per memory ----------------------------------------------
      // The Memory cell carries a SINGLE global `posclk`; yosys keeps a bit per
      // port. Taking WR_CLK_POLARITY whole (`as_int()`) collapsed a mixed set to
      // "nonzero == posedge", and RD_CLK_POLARITY was dropped outright, so a
      // negedge synchronous read imported as posedge with no diagnostic -- and a
      // clocked ROM, having NO write ports and therefore an EMPTY write vector,
      // imported as NEGEDGE. Both silent. The polarity is derived from every
      // CLOCKED port now, read ports included, which fixes both.
      //
      // A memory whose ports DISAGREE (decision #9) keeps every port's edge on
      // that port's own clock pin: the cell is marked rising, and a falling
      // port's clock pin is driven by `clk == 0`, i.e. `posedge ~clk`. Every
      // consumer reads a port's edge from its clock pin (the commit class walks
      // the inversion; cgen emits per-port clocks), so nothing is lost. A
      // WARNING still names the memory, because `lhd lec`/`lhd formal` refuse
      // a derived memory clock.
      const auto param_bit = [&](const RTLIL::IdString& id, int i) {
        if (!cell->hasParam(id)) {
          return false;
        }
        const auto s = cell->getParam(id).as_string();  // MSB first
        const int n = static_cast<int>(s.size());
        return i < n && s[n - 1 - i] == '1';
      };
      bool have_edge = false;
      bool mem_pos = false;
      bool mem_mixed = false;
      std::string edge_why;
      const auto note_edge = [&](const char* kind, int port, bool pos) {
        if (!have_edge) {
          have_edge = true;
          mem_pos = pos;
          edge_why = std::string(kind) + " port " + std::to_string(port) + " is " + (pos ? "posedge" : "negedge");
          return;
        }
        if (pos != mem_pos && !mem_mixed) {
          mem_mixed = true;
          log_warning(
              "memory '%s' mixes clock edges across its ports (%s, but %s port %d is %s). The Memory cell has ONE "
              "global posclk, so it is marked rising and each falling port is clocked through an inverter; "
              "`lhd lec`/`lhd formal` refuse the derived clock (opt back in with "
              "--set formal.ignore_memory=<name>, which blackboxes it).\n",
              cell->name.c_str(), edge_why.c_str(), kind, port, pos ? "posedge" : "negedge");
        }
      };
      for (int i = 0; i < wrports; ++i) {
        if (!cell->hasParam(ID::WR_CLK_ENABLE) || param_bit(ID::WR_CLK_ENABLE, i)) {
          note_edge("write", i, param_bit(ID::WR_CLK_POLARITY, i));
        }
      }
      for (int i = 0; i < rdports; ++i) {
        if (param_bit(ID::RD_CLK_ENABLE, i)) {  // an async read has no edge
          note_edge("read", i, param_bit(ID::RD_CLK_POLARITY, i));
        }
      }
      // A memory with no clocked port (async ROM, comb read) has no edge to record: keep the default
      // posedge. Marking it negedge made an undriven clock look like a falling-edge state element, so
      // the phase schedule saw a second root clock next to the design's real one.
      const int wr_clkp = (mem_mixed || !have_edge || mem_pos) ? 1 : 0;

      // A port's clock pin. On a MIXED memory a falling port's pin is `clk == 0`
      // (one inverter per clock net), so its own pin carries its edge.
      std::vector<std::pair<hhds::Pin_class, hhds::Pin_class>> inverted_clocks;

      const auto port_clock = [&](hhds::Pin_class clk, bool pos) {
        if (!mem_mixed || pos) {
          return clk;
        }
        for (const auto& [c, inv] : inverted_clocks) {
          if (c == clk) {
            return inv;
          }
        }
        auto eq = create_typed_node(*g, Ntype_op::EQ, 1);
        livehd::graph_util::setup_sink_pid(eq, 0).connect_driver(clk);
        livehd::graph_util::setup_sink_pid(eq, 0).connect_driver(create_const(*g, *Dlop::create_integer(0)));
        auto inv = eq.create_driver_pin(0);
        inverted_clocks.emplace_back(clk, inv);
        return inv;
      };

      setup_sink_by_name(exit_node, "bits").connect_driver(create_const(*g, *Dlop::create_integer(width)));
      setup_sink_by_name(exit_node, "fwd").connect_driver(create_const(*g, transp ? *transp : *Dlop::create_integer(0)));
      // Driven only when non-zero, exactly like the cgen UNDEF parameter: every
      // pre-existing graph stays byte-identical.
      if (collx) {
        setup_sink_by_name(exit_node, "undef").connect_driver(create_const(*g, *collx));
      }
      setup_sink_by_name(exit_node, "posclk").connect_driver(create_const(*g, *Dlop::create_integer(wr_clkp)));
      setup_sink_by_name(exit_node, "type").connect_driver(create_const(*g, *Dlop::create_integer(mem_type)));
      setup_sink_by_name(exit_node, "wensize").connect_driver(create_const(*g, *Dlop::create_integer(width)));
      setup_sink_by_name(exit_node, "size").connect_driver(create_const(*g, *Dlop::create_integer(depth)));

      // $mem_v2 INIT (memory_collect folds $meminit / initial blocks into
      // it) → the Memory `initial` sink: same packing (entry 0 in the low
      // WIDTH bits). Fully-undef = uninitialized; partial x bits load as 0.
      if (cell->hasParam(ID::INIT)) {
        const RTLIL::Const& iv = cell->getParam(ID::INIT);
        if (!iv.is_fully_undef()) {
          std::string val = "0ub";
          for (char c : iv.as_string()) {  // MSB first
            val += c == '1' ? '1' : '0';
          }
          setup_sink_by_name(exit_node, "initial").connect_driver(create_const(*g, *Dlop::from_pyrope(val)));
        }
      }

      // Port addresses are ABSOLUTE and OFFSET is the index of entry 0, while
      // the Memory cell is 0-based. yosys widens ABITS until OFFSET + SIZE - 1
      // fits, and a negative OFFSET comes with a two's-complement address
      // (`mem [-3:4]`, signed 4-bit index: OFFSET=-3, ABITS=4, -3 is 13), so
      // an address is decoded modulo 2^ABITS, like yosys' own memory_map:
      // `(addr - OFFSET) mod 2^ABITS` is the entry, in range iff < SIZE. Every
      // port addresses that offset cut to the clog2(depth) bits the cell
      // decodes (the entry memory_map picks, which is what an out-of-range read
      // refines X to).
      const int64_t offset = cell->hasParam(ID::OFFSET) ? cell->getParam(ID::OFFSET).as_int(true) : 0;
      const int index_bits = memory_index_bits(depth);
      const auto lt_node = [&](hhds::Pin_class a, hhds::Pin_class b) {
        auto lt = create_typed_node(*g, Ntype_op::LT, 1);
        setup_sink_by_name(lt, "as").connect_driver(a);
        setup_sink_by_name(lt, "bs").connect_driver(b);
        return lt.create_driver_pin(0);
      };
      const auto int_const = [&](int64_t v) { return create_const(*g, *Dlop::create_integer(v)); };
      // `(addr - OFFSET) mod 2^bits` (the low bits survive the Sum's wrap).
      const auto offset_low = [&](hhds::Pin_class addr, int bits) {
        if (offset == 0 && abits <= bits) {
          return addr;
        }
        if (bits == 0) {
          return int_const(0);
        }
        if (offset != 0) {
          auto sum = create_typed_node(*g, Ntype_op::Sum, static_cast<int32_t>(abits) + 1);
          setup_sink_by_name(sum, "as").connect_driver(addr);
          setup_sink_by_name(sum, "bs").connect_driver(int_const(offset));
          auto sum_dpin = sum.create_driver_pin(0);
          set_sign(sum_dpin);
          explicit_pin_signs.insert(sum_dpin.get_class_index());
          addr = sum_dpin;
        }
        auto low = create_typed_node(*g, Ntype_op::And, bits);
        livehd::graph_util::setup_sink_pid(low, 0).connect_driver(addr);
        livehd::graph_util::setup_sink_pid(low, 0).connect_driver(create_const(*g, *Dlop::get_mask_value(bits)));
        auto low_dpin = low.create_driver_pin(0);
        set_ubits(low_dpin, bits);
        explicit_pin_signs.insert(low_dpin.get_class_index());
        return low_dpin;
      };
      const auto mem_index = [&](hhds::Pin_class addr) { return offset_low(addr, index_bits); };
      // pass.bitwidth must PROVE every Memory address inside [0, depth)
      // (mem-address-overflow). Past a depth that is not a power of two the
      // decoded index above can still name no entry, so the cell gets it
      // through the clamp the slang reader generates and bitwidth recognizes:
      //   index < depth ? index : 0
      // The clamp changes no value: an out-of-range write has its enables
      // gated off (below) and an out-of-range read returns 0 (the
      // mem_rd_past_depth mux), so whatever entry the clamped address names is
      // never written or seen. Returns the index the cell gets and the
      // `index < depth` test (invalid when the width alone proves the range).
      const int index_width = offset == 0 && abits <= index_bits ? static_cast<int>(abits) : index_bits;
      const auto clamp_index = [&](hhds::Pin_class index) -> std::pair<hhds::Pin_class, hhds::Pin_class> {
        if (index.is_const() || index_width >= 63 || (int64_t{1} << index_width) <= static_cast<int64_t>(depth)) {
          return {index, hhds::Pin_class{}};
        }
        const auto in_range = lt_node(index, int_const(static_cast<int64_t>(depth)));
        auto clamp = create_typed_node(*g, Ntype_op::Mux, index_width);
        setup_sink_by_name(clamp, "s").connect_driver(in_range);
        setup_sink_by_name(clamp, "p1").connect_driver(int_const(0));
        setup_sink_by_name(clamp, "p2").connect_driver(index);
        auto clamped = clamp.create_driver_pin(0);
        set_ubits(clamped, index_width);
        explicit_pin_signs.insert(clamped.get_class_index());
        return {clamped, in_range};
      };

      for (int i = 0; i < wrports; i++) {
        auto port_n = i * static_cast<int>(Ntype::Memory_port_stride);
        livehd::graph_util::setup_sink_pid(exit_node, static_cast<hhds::Port_id>(10 + port_n)).connect_driver(create_const(*g, *Dlop::create_integer(0)));
        livehd::graph_util::setup_sink_pid(exit_node, static_cast<hhds::Port_id>(3 + port_n))
            .connect_driver(create_pick_concat_dpin(g, cell->getPort(ID::WR_DATA).extract(i * width, width), false));

        auto wr_addr_dpin = create_pick_concat_dpin(g, cell->getPort(ID::WR_ADDR).extract(i * abits, abits), false);
        auto wr_en_dpin = create_pick_concat_dpin(g, cell->getPort(ID::WR_EN).extract(i * width, width), false);
        // $mem semantics drop an out-of-range write (a Verilog out-of-range
        // array write is a no-op), but the cell decodes only the low index
        // bits, so such a write would alias an in-range entry. Gate the
        // per-bit enables with the modular range check above; an address
        // space of exactly SIZE entries needs none.
        if (abits >= 63 || (int64_t{1} << abits) > static_cast<int64_t>(depth)) {
          auto en_mux = create_typed_node(*g, Ntype_op::Mux, width);
          setup_sink_by_name(en_mux, "s").connect_driver(lt_node(offset_low(wr_addr_dpin, static_cast<int>(abits)), int_const(static_cast<int64_t>(depth))));
          setup_sink_by_name(en_mux, "p1").connect_driver(create_const(*g, *Dlop::create_integer(0)));
          setup_sink_by_name(en_mux, "p2").connect_driver(wr_en_dpin);
          wr_en_dpin = en_mux.create_driver_pin(0);
        }
        livehd::graph_util::setup_sink_pid(exit_node, static_cast<hhds::Port_id>(4 + port_n)).connect_driver(wr_en_dpin);
        livehd::graph_util::setup_sink_pid(exit_node, static_cast<hhds::Port_id>(0 + port_n)).connect_driver(clamp_index(mem_index(wr_addr_dpin)).first);
        livehd::graph_util::setup_sink_pid(exit_node, static_cast<hhds::Port_id>(2 + port_n))
            .connect_driver(port_clock(create_pick_concat_dpin(g, cell->getPort(ID::WR_CLK).extract(i, 1), false),
                                       (cell->hasParam(ID::WR_CLK_ENABLE) && !param_bit(ID::WR_CLK_ENABLE, i)) || param_bit(ID::WR_CLK_POLARITY, i)));
      }
      for (int i = 0; i < rdports; i++) {
        auto port_n = (wrports + i) * static_cast<int>(Ntype::Memory_port_stride);
        // Per-port read timing, the authoritative record. Widened from the old
        // boolean 1: every consumer that only asks "is this a read port"
        // decides with `!is_known_false()` or `!= 0`, so the 2 is transparent
        // to all of them.
        const int rd_timing = param_bit(ID::RD_CLK_ENABLE, i) ? Ntype::Memory_rdport_sync : Ntype::Memory_rdport_async;
        livehd::graph_util::setup_sink_pid(exit_node, static_cast<hhds::Port_id>(10 + port_n))
            .connect_driver(create_const(*g, *Dlop::create_integer(rd_timing)));
        livehd::graph_util::setup_sink_pid(exit_node, static_cast<hhds::Port_id>(4 + port_n))
            .connect_driver(create_pick_concat_dpin(g, cell->getPort(ID::RD_EN).extract(i, 1), false));
        const auto rd_index = mem_index(create_pick_concat_dpin(g, cell->getPort(ID::RD_ADDR).extract(i * abits, abits), false));
        const auto [rd_cell_addr, rd_lt] = clamp_index(rd_index);
        livehd::graph_util::setup_sink_pid(exit_node, static_cast<hhds::Port_id>(0 + port_n)).connect_driver(rd_cell_addr);
        if (const auto& zero_mux = mem_rd_past_depth[cell].at(static_cast<size_t>(i)); !zero_mux.is_invalid()) {
          // The zero mux and the clamp test the same `rd_index < depth`.
          auto sel = rd_lt.is_invalid() ? lt_node(rd_index, int_const(static_cast<int64_t>(depth))) : rd_lt;
          if (param_bit(ID::RD_CLK_ENABLE, i)) {
            // A clocked read port registers its data (Memory type=1): select
            // with the address sampled at the same edge, held while RD_EN is low.
            auto sel_ff = create_typed_node(*g, Ntype_op::Flop, 1);
            if (!param_bit(ID::RD_CLK_POLARITY, i)) {
              setup_sink_by_name(sel_ff, "posclk").connect_driver(int_const(0));
            }
            setup_sink_by_name(sel_ff, "clock_pin").connect_driver(create_pick_concat_dpin(g, cell->getPort(ID::RD_CLK).extract(i, 1), false));
            setup_sink_by_name(sel_ff, "enable").connect_driver(create_pick_concat_dpin(g, cell->getPort(ID::RD_EN).extract(i, 1), false));
            setup_sink_by_name(sel_ff, "din").connect_driver(sel);
            sel = sel_ff.create_driver_pin(0);
          }
          setup_sink_by_name(zero_mux, "s").connect_driver(sel);
        }
        livehd::graph_util::setup_sink_pid(exit_node, static_cast<hhds::Port_id>(2 + port_n))
            .connect_driver(port_clock(create_pick_concat_dpin(g, cell->getPort(ID::RD_CLK).extract(i, 1), false),
                                       !param_bit(ID::RD_CLK_ENABLE, i) || param_bit(ID::RD_CLK_POLARITY, i)));
      }
    } else if (cell->type.in(ID($memrd), ID($memrd_v2), ID($memwr), ID($memwr_v2), ID($meminit), ID($meminit_v2))) {
      // A memory port cell is only representable once `memory_collect` packs it
      // into $mem/$mem_v2 (above). A bare one is left by a script that skips the
      // collect, or by `memory_map` refusing a memory (e.g. write ports on two
      // clocks); dropping it here silently left every read output undriven.
      log_error("Memory port cell %s (%s) was not collected into a $mem cell; run memory_collect before yosys2lg\n", cell->name.c_str(), cell->type.c_str());
    } else if (cell->type.c_str()[0] == '$' && cell->type.c_str()[1] != '_' && strncmp(cell->type.c_str(), "$paramod", 8) != 0) {
      log("likely error: add this cell type %s to lgraph\n", cell->type.c_str());
    } else if (std::strncmp(cell->type.c_str(), "$_AND_", 6) == 0) {
      set_type_op(exit_node, Ntype_op::And);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(get_dpin(g, cell, ID::A));
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(get_dpin(g, cell, ID::B));
    } else if (std::strncmp(cell->type.c_str(), "$_OR_", 6) == 0) {
      set_type_op(exit_node, Ntype_op::Or);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(get_dpin(g, cell, ID::A));
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(get_dpin(g, cell, ID::B));
    } else if (std::strncmp(cell->type.c_str(), "$_XOR_", 6) == 0) {
      set_type_op(exit_node, Ntype_op::Xor);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(get_dpin(g, cell, ID::A));
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(get_dpin(g, cell, ID::B));
    } else if (std::strncmp(cell->type.c_str(), "$_NOT_", 6) == 0) {
      I(get_output_size(cell) == 1);
      set_type_op(exit_node, Ntype_op::Xor);
      set_ubits(exit_node.create_driver_pin(0), 1);
      explicit_pin_signs.insert(exit_node.create_driver_pin(0).get_class_index());
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(get_dpin(g, cell, ID::A));
      livehd::graph_util::setup_sink_pid(exit_node, 0).connect_driver(create_const(*g, *Dlop::create_integer(1)));
    } else if (std::strncmp(cell->type.c_str(), "$_DFF_P_", 8) == 0) {
      set_type_op(exit_node, Ntype_op::Flop);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));
      setup_sink_by_name(exit_node, "clock_pin").connect_driver(get_dpin(g, cell, ID::C));
      setup_sink_by_name(exit_node, "din").connect_driver(get_dpin(g, cell, ID::D));
    } else if (std::strncmp(cell->type.c_str(), "$_DFF_N_", 8) == 0) {
      set_type_op(exit_node, Ntype_op::Flop);
      set_bits(exit_node.create_driver_pin(0), get_output_size(cell));
      setup_sink_by_name(exit_node, "posclk").connect_driver(create_const(*g, *Dlop::create_integer(0)));
      setup_sink_by_name(exit_node, "clock_pin").connect_driver(get_dpin(g, cell, ID::C));
      setup_sink_by_name(exit_node, "din").connect_driver(get_dpin(g, cell, ID::D));
    } else if (std::strncmp(cell->type.c_str(), "$_DFF_NN", 8) == 0 || std::strncmp(cell->type.c_str(), "$_DFF_NP", 8) == 0
               || std::strncmp(cell->type.c_str(), "$_DFF_PP", 8) == 0 || std::strncmp(cell->type.c_str(), "$_DFF_PN", 8) == 0) {
      log_error("Found complex yosys DFFs, run `techmap -map +/adff2dff.v` before calling the yosys2lg pass\n");
      I(false);
    } else if (cell->type.c_str()[0] == '\\' || strncmp(cell->type.c_str(), "$paramod\\", 8) == 0) {
      if (cell->connections().empty()) {
        set_type_op(exit_node, Ntype_op::Or);
      } else {
        I(type_op_of(exit_node) == Ntype_op::Sub);

        absl::flat_hash_set<std::pair<hhds::Class_index, hhds::Class_index>> added_edges;

        // The sub's GraphIO (declared pin shape) comes straight from the
        // set_subnode bookkeeping HHDS already maintains on this Sub node.
        auto gio_ptr = exit_node.get_subnode_io();
        I(gio_ptr);

        for (auto& conn : cell->connections()) {
          RTLIL::SigSpec ss = conn.second;
          if (ss.size() == 0) {
            continue;
          }

          std::string name(&conn.first.c_str()[1]);
          if (str_tools::is_i(name)) {
            int pos = str_tools::to_i(name);
            // find name from pos
            std::string found_name;
            for (const auto& d : gio_ptr->get_input_pin_decls()) {
              if ((int)d.port_id == pos) {
                found_name = d.name;
                break;
              }
            }
            if (found_name.empty()) {
              for (const auto& d : gio_ptr->get_output_pin_decls()) {
                if ((int)d.port_id == pos) {
                  found_name = d.name;
                  break;
                }
              }
            }
            name = found_name;
          }

          if (gio_ptr->has_output(name)) {
            continue;
          }
          if (!gio_ptr->has_input(name)) {
            log_error("sub:%s does not have pin:%s as input\n", std::string{gio_ptr->get_name()}.c_str(), name.c_str());
          }

          hhds::Pin_class spin = exit_node.create_sink_pin(name);
          if (spin.is_invalid()) {
            continue;
          }

          hhds::Pin_class dpin = create_pick_concat_dpin(g, ss, true);

          auto edge_key = std::make_pair(dpin.get_class_index(), spin.get_class_index());
          if (added_edges.find(edge_key) != added_edges.end()) {
            auto or_node = create_typed_node(*g, Ntype_op::Or, ss.size());
            dpin.connect_sink(livehd::graph_util::setup_sink_pid(or_node, 0));
            dpin = or_node.create_driver_pin(0);
          }
          dpin.connect_sink(spin);
          added_edges.insert(edge_key);
        }
      }
    } else {
      log_error("Black box addition from yosys frontend, cell type %s not found instance %s\n", cell->type.c_str(), cell->name.c_str());
      I(false);
    }
  }
}

// Populate per-driver-pin sign and verify bits on every materialised driver
// pin once the body is fully built.
//
// RTLIL records width and signedness per wire/cell; the body we just built must
// carry that onto its driver pins so downstream consumers (cgen, bitwidth) read
// the sign without re-deriving it. LiveHD's structural convention is "a value is
// unsigned iff it flows through a Get_mask (to_positive) node, which appends a
// zero MSB; every other driver is signed". We make that explicit here as a
// pin_signed attribute so cgen's is_unsign() reflects the real sign instead of
// defaulting every driver pin to unsigned. Graph-input pin signs were already
// set from wire->is_signed in look_for_wire(); sink pins are intentionally left
// untouched (their sign is the driver's).
static void finalize_module(hhds::Graph* g) {
  for (auto node : g->body().nodes()) {
    auto op = type_op_of(node);
    if (op == Ntype_op::Invalid || Ntype::has_multiple_driver_pins(op)) {
      // Invalid: untyped placeholder (no real driver). Sub/Memory: per-port
      // driver pins whose sign comes from the callee. Nconst: sign + width are
      // carried in the serialized const value, not the pin attr.
      continue;
    }

    auto dpin = node.create_driver_pin(0);
    if (dpin.is_invalid() || dpin.is_const()) {
      continue;
    }
    if (is_graph_input_pin(dpin)) {
      // Graph-input signedness was already copied from the RTLIL port wire in
      // look_for_wire(). Do not overwrite unsigned source ports such as clock
      // and reset with LiveHD's internal signed-by-default convention.
      continue;
    }
    if (op == Ntype_op::LT || op == Ntype_op::GT || op == Ntype_op::EQ || op == Ntype_op::Ror || op == Ntype_op::Clock_cell) {
      set_ubits(dpin, 1);
      continue;
    }
    if (op == Ntype_op::Get_mask || op == Ntype_op::Concat) {
      set_unsign(dpin);
      continue;
    }
    if (explicit_pin_signs.contains(dpin.get_class_index())) {
      // Internal RTLIL wires may be explicitly unsigned (the common case for
      // logic vectors and generated FIFO pointers). Unsigned is represented by
      // deleting the pin_signed attr, so preserve the explicit import-time
      // decision instead of treating attr absence as "unknown".
      continue;
    }

    set_sign(dpin);

    // Every RTLIL-derived single-driver pin must carry its width here. Get_mask
    // (to_positive) and Sext widths are intentionally left for the bitwidth
    // pass to back-fill, so they are exempt from this invariant.
    GI(op != Ntype_op::Get_mask && op != Ntype_op::Sext, bits_of(dpin) > 0);
  }
}

struct Yosys2lg_Pass : public Yosys::Pass {
  Yosys2lg_Pass() : Pass("yosys2lg") {}
  virtual void help() {
    log("\n");
    log("    yosys2lg [options]\n");
    log("\n");
    log("Write multiple hhds graphs from the selected modules.\n");
    log("\n");
    log("    -path [default=lgdb]\n");
    log("        Specify from which path to read\n");
    log("\n");
    log("    -whole_registers\n");
    log("        Keep one flop per slice of a register that separate processes write.\n");
    log("        By default each of its bits becomes a flop.\n");
    log("\n");
    log("\n");
  }

  virtual void execute(std::vector<std::string> args, RTLIL::Design* design) {
    log_header(design, "Executing yosys2lg pass (convert from yosys to hhds::Graph).\n");

    size_t argidx;
    std::string path("lgdb");
    bool whole_registers = false;

    for (argidx = 1; argidx < args.size(); argidx++) {
      if (args[argidx] == "-whole_registers") {
        whole_registers = true;
        continue;
      }
      if (args[argidx] == "-path") {
        path = std::string(args[++argidx]);
        continue;
      }
      break;
    }

    extra_args(args, argidx, design);

    ct_all.setup(design);
    cell_port_outputs.clear();
    cell_port_inputs.clear();
    driven_signals.clear();

    // Records the gid of every module body (re)built below so do_tolg can
    // collect exactly this run's graphs (gids are stable name-hashes, so an
    // all_gids() diff is empty when re-running into a saved lgdb).
    livehd::yosys_tolg::reset_built_gids();

    auto& lib = Hhds_graph_library::instance(path);

    // First pass: declare IOs for every module so cross-module Sub references
    // can resolve pin shapes.
    for (const auto& it : design->modules_) {
      RTLIL::Module* mod = it.second;
      std::string mod_name(&mod->name.c_str()[1]);

      auto gio = lib.find_io(mod_name);
      if (!gio) {
        gio = lib.create_io(mod_name);
      } else if (design->selected_module(it.first)) {
        // Re-elaboration into a saved lgdb: drop the stale loaded body BEFORE
        // reconciling IO decls below. A loaded body's IO pins are connected,
        // and delete_input/add_input (the port_id-reorder dance) forbids
        // deleting a connected pin. The second pass rebuilds the body fresh.
        // delete_graph keeps the GraphIO, its IO decls, and the stable gid.
        if (gio->has_graph()) {
          lib.delete_graph(gio->get_gid());
        }
        // Replace the interface too: renamed or removed ports must not survive
        // next to the new declarations on the same positional port id.
        while (!gio->get_input_pin_decls().empty()) {
          const auto name = gio->get_input_pin_decls().back().name;
          gio->delete_input(name);
        }
        while (!gio->get_output_pin_decls().empty()) {
          const auto name = gio->get_output_pin_decls().back().name;
          gio->delete_output(name);
        }
      }

      for (const auto& port : mod->ports) {
        RTLIL::Wire* wire = mod->wire(port);
        std::string wire_name(&wire->name.c_str()[1]);

        auto cell_port = absl::StrCat(mod_name, "_:_", wire_name);
        if (wire->port_input && !wire->port_output) {
          cell_port_inputs.insert(cell_port);
          if (gio->has_input(wire_name) || gio->has_output(wire_name)) {
            // Update positional port_id if needed: delete + re-add
            if (gio->has_input(wire_name)) {
              gio->delete_input(wire_name);
            } else {
              gio->delete_output(wire_name);
            }
            gio->add_input(wire_name, wire->port_id);
          } else {
            gio->add_input(wire_name, wire->port_id);
          }
          gio->set_bits(wire_name, wire->width);
          gio->set_unsign(wire_name, !wire->is_signed);
        } else if (!wire->port_input && wire->port_output) {
          cell_port_outputs.insert(cell_port);
          if (gio->has_input(wire_name) || gio->has_output(wire_name)) {
            if (gio->has_input(wire_name)) {
              gio->delete_input(wire_name);
            } else {
              gio->delete_output(wire_name);
            }
            gio->add_output(wire_name, wire->port_id);
          } else {
            gio->add_output(wire_name, wire->port_id);
          }
          gio->set_bits(wire_name, wire->width);
          gio->set_unsign(wire_name, !wire->is_signed);
        } else {
          log_error("inou.yosys.tolg: mod:%s bidirectional:%s NOT supported by livehd\n", mod->name.c_str(), wire->name.c_str());
        }
      }
    }

    // Second pass: build module bodies.
    for (const auto& it : design->modules_) {
      RTLIL::Module* mod = it.second;
      if (design->selected_module(it.first)) {
        std::string mod_name(&(mod->name.c_str()[1]));

        driven_signals.clear();
        cell_port_inputs.clear();
        cell_port_outputs.clear();
        driver_names.clear();
        wire2pin.clear();
        cell2node.clear();
        mem_rd_past_depth.clear();
        partially_assigned.clear();
        partially_assigned_bits.clear();
        partially_assigned_fwd.clear();
        explicit_pin_signs.clear();

        LHD_BENCH("inou", "yosys.tolg", mod_name);

        split_cut_registers(mod);

        for (const auto& conn : mod->connections()) {
          const RTLIL::SigSpec lhs = conn.first;
          for (auto& lchunk : lhs.chunks()) {
            const RTLIL::Wire* lhs_wire = lchunk.wire;
            if (lchunk.width == 0) {
              continue;
            }
            driven_signals.insert(lhs_wire->hashidx_);
          }
        }

        for (const auto& port : mod->ports) {
          RTLIL::Wire* wire = mod->wire(port);
          if (wire->port_output) {
            pending_outputs.emplace_back(wire);
          }
        }

        auto gio = lib.find_io(mod_name);
        I(gio);
        // Build a fresh body. Any stale loaded body was already dropped in the
        // first pass (re-elaboration must replace, not append onto, the loaded
        // graph — building into it would double every node and double-drive
        // the outputs), so create_graph() always starts clean here.
        I(!gio->has_graph());
        std::shared_ptr<hhds::Graph> g_shared = gio->create_graph();
        I(g_shared);
        auto* g = g_shared.get();

        // Record the gid so do_tolg can collect exactly this run's graphs.
        livehd::yosys_tolg::record_built_gid(gio->get_gid());

        process_assigns(mod, g);
        process_cell_drivers_intialization(mod, g);
        process_assigns(mod, g);
        std::vector<Register_slice> slices;
        process_cells(mod, g, slices);
        process_partially_assigned(g);
        process_connect_outputs(mod, g);
        finalize_module(g);

        // Separate processes can drive disjoint slices of one register.
        // Once all readers and signs are known, give their lanes the same
        // identities as single-bit chunks. Unsupported splits retain the
        // unique range name and the original transition, and so does every
        // slice with -whole_registers.
        if (whole_registers) {
          slices.clear();
        }
        for (const auto& slice : slices) {
          const auto lanes = livehd::graph_util::split_register_bits(*g, slice.node);
          for (size_t i = 0; i < lanes.size(); ++i) {
            const auto name = livehd::bus_name::bit(slice.base, livehd::bus_name::declared_index(slice.packed_lsb, slice.offset + i));
            lanes[i].get_master_node().set_name(name);
            set_pin_name(lanes[i], name);
          }
        }

        driver_names.clear();
        wire2pin.clear();
        cell2node.clear();
        mem_rd_past_depth.clear();
        partially_assigned.clear();
        explicit_pin_signs.clear();
        picks.clear();
        pending_outputs.clear();
      }
    }
  }
} Yosys2lg_Pass;

PRIVATE_NAMESPACE_END
