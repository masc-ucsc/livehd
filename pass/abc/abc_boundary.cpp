// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// Partition-boundary environment for pass.abc -- see abc_boundary.hpp for the
// why. Three pieces live here:
//
//   * Boundary_table: the per-PI/PO `SC_Bnd` table the local ABC patch's SCL
//     timer reads (packages/abc.patch, map/scl/sclSize.[ch]), owned and
//     installed on the frame from LiveHD.
//   * Phase A (Abc_backend::fill_static_boundary): the source-graph estimate a
//     region is mapped against, before any neighbour exists.
//   * Phase B (Abc_backend::refine): re-import every mapped region into
//     ABC, join every port bit through the wrappers to its real driver cell
//     and real sink pins, re-size each region in place against that exact
//     environment, and write the cell swaps back into the netlist.

#include "abc_boundary.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <print>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "abc_backend.hpp"
#include "abc_flow.hpp"  // lib_has_nldm_timing
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "cell.hpp"
#include "diag.hpp"
#include "dlop.hpp"
#include "fanin_lookup.hpp"
#include "hhds/attrs/name.hpp"
#include "hhds/graph.hpp"
#include "host_mem.hpp"
#include "node_util.hpp"
#include "pass/partition/flatten.hpp"
#include "pin_tracker.hpp"
#include "region_cache.hpp"

// clang-format off
// ABC headers must stay in dependency order (see abc_map.cpp). Do not sort.
extern "C" {
#include "base/abc/abc.h"
#include "base/main/abcapis.h"
#include "base/main/main.h"
#include "base/main/mainInt.h"
#include "base/cmd/cmd.h"
#include "map/mio/mio.h"
#include "map/scl/sclLib.h"
#include "map/scl/sclSize.h"
#include "misc/extra/extra.h"
int Abc_NtkDarCec(Abc_Ntk_t*, Abc_Ntk_t*, int, int, int);
}
// clang-format on

namespace gu = livehd::graph_util;

namespace livehd::abc {
Wire_load_scope::Wire_load_scope(const synth::Wire_load& wire, std::string_view module) {
  if (wire.empty()) {
    return;
  }
  auto* lib = static_cast<SC_Lib*>(Abc_FrameReadLibScl());
  if (!lib) {
    return;
  }
  auto* model  = Abc_SclWireLoadAlloc();
  model->pName = Extra_UtilStrsav(std::format("lhd_{}", module).c_str());
  model->cap   = wire.capacitance_ff_um;
  auto lengths = wire.length_um;
  // ABC returns early when fanout one is absent. Anchor interpolation there.
  if (!lengths.contains(1)) {
    lengths[1] = lengths.begin()->second / lengths.begin()->first;
  }
  if (lengths[1] == 0 && std::any_of(lengths.begin(), lengths.end(), [](const auto& entry) { return entry.second > 0; })) {
    lengths[1] = 1e-9;  // avoid ABC's zero-fanout-one early return
  }
  unsigned previous        = 0;
  double   previous_length = 0;
  for (const auto& [fanout, length] : lengths) {
    Vec_IntPush(&model->vFanout, fanout);
    Vec_FltPush(&model->vLen, length);
    model->slope    = (length - previous_length) / (fanout - previous);
    previous        = fanout;
    previous_length = length;
  }
  model->slope               = std::max(0.f, model->slope);
  old_default_               = lib->default_wire_load;
  old_selection_             = lib->default_wire_load_sel;
  lib->default_wire_load     = model->pName;
  lib->default_wire_load_sel = nullptr;
  Vec_PtrPush(&lib->vWireLoads, model);
  library_ = lib;
  model_   = model;
}
Wire_load_scope::~Wire_load_scope() {
  if (!library_) {
    return;
  }
  auto* lib                  = static_cast<SC_Lib*>(library_);
  lib->default_wire_load     = old_default_;
  lib->default_wire_load_sel = old_selection_;
  Vec_PtrRemove(&lib->vWireLoads, model_);
  Abc_SclWireLoadFree(static_cast<SC_WireLoad*>(model_));
}

// ---------------------------------------------------------------------------
// Boundary_table
// ---------------------------------------------------------------------------

Boundary_table::Boundary_table(size_t n_pi, size_t n_po) {
  auto* b     = ABC_CALLOC(SC_Bnd, 1);
  b->vPoLoad  = Vec_FltStart(static_cast<int>(n_po));
  b->vPoDelay = Vec_FltStart(static_cast<int>(n_po));
  b->vPiCell  = Vec_PtrStart(static_cast<int>(n_pi));
  b->vPiSlew  = Vec_FltStart(static_cast<int>(n_pi));
  b->vPiArr   = Vec_FltStart(static_cast<int>(n_pi));
  Vec_FltFill(b->vPoLoad, static_cast<int>(n_po), -1.0f);
  Vec_FltFill(b->vPoDelay, static_cast<int>(n_po), -1.0f);
  Vec_FltFill(b->vPiArr, static_cast<int>(n_pi), -1.0f);
  Vec_FltFill(b->vPiSlew, static_cast<int>(n_pi), -1.0f);
  bnd_ = b;
}

Boundary_table::~Boundary_table() {
  uninstall();
  auto* b = static_cast<SC_Bnd*>(bnd_);
  if (b == nullptr) {
    return;
  }
  Vec_FltFreeP(&b->vPoLoad);
  Vec_FltFreeP(&b->vPoDelay);
  Vec_PtrFreeP(&b->vPiCell);
  Vec_FltFreeP(&b->vPiArr);
  Vec_FltFreeP(&b->vPiSlew);
  ABC_FREE(b);
  bnd_ = nullptr;
}

void Boundary_table::set_po(size_t i, float load_ff, float delay_ps) {
  auto* b = static_cast<SC_Bnd*>(bnd_);
  if (static_cast<int>(i) >= Vec_FltSize(b->vPoLoad)) {
    return;
  }
  Vec_FltWriteEntry(b->vPoLoad, static_cast<int>(i), load_ff);
  Vec_FltWriteEntry(b->vPoDelay, static_cast<int>(i), delay_ps);
}

void Boundary_table::set_pi(size_t i, void* sc_cell, float arrival_ps, float slew_ps) {
  auto* b = static_cast<SC_Bnd*>(bnd_);
  if (static_cast<int>(i) >= Vec_PtrSize(b->vPiCell)) {
    return;
  }
  Vec_PtrWriteEntry(b->vPiCell, static_cast<int>(i), sc_cell);
  Vec_FltWriteEntry(b->vPiArr, static_cast<int>(i), arrival_ps);
  Vec_FltWriteEntry(b->vPiSlew, static_cast<int>(i), slew_ps);
}

float Boundary_table::po_load(size_t i) const {
  auto* b = static_cast<SC_Bnd*>(bnd_);
  return static_cast<int>(i) < Vec_FltSize(b->vPoLoad) ? Vec_FltEntry(b->vPoLoad, static_cast<int>(i)) : -1.0f;
}

void Boundary_table::install() {
  Abc_FrameSetBnd(bnd_);
  installed_ = true;
}

void Boundary_table::uninstall() {
  if (installed_) {
    // Only clear the frame slot when it still points at THIS table: a nested
    // table (Phase B inside a Phase A scope cannot happen, but be exact).
    if (Abc_FrameReadBnd() == bnd_) {
      Abc_FrameSetBnd(nullptr);
    }
    installed_ = false;
  }
}

// ---------------------------------------------------------------------------
// Library-derived defaults (start())
// ---------------------------------------------------------------------------

namespace {

// The library's "typical input pin": the mean input capacitance over the
// smallest cell of every single-output class with up to four inputs -- what
// an unmapped consumer beyond the partition most plausibly costs. In fF (ABC
// normalizes every SCL library to ps/fF on read).
float typical_input_cap_ff(SC_Lib* lib) {
  double   sum = 0.0;
  uint64_t n   = 0;
  SC_Cell* cls = nullptr;
  int      i   = 0;
  SC_LibForEachCellClass(lib, cls, i) {
    auto* rep = cls->pRepr != nullptr ? cls->pRepr : cls;
    if (rep->n_inputs < 1 || rep->n_inputs > 4 || rep->n_outputs != 1) {
      continue;
    }
    sum += SC_CellPinCapAve(rep);
    ++n;
  }
  if (n == 0) {
    return -1.0f;
  }
  return static_cast<float>(sum / static_cast<double>(n));
}

}  // namespace

void Abc_backend::resolve_boundary_defaults() {
  auto* scl   = static_cast<SC_Lib*>(Abc_FrameReadLibScl());
  scl_lib_ok_ = lib_has_nldm_timing(scl);
  drive_cell_ = nullptr;
  Abc_FrameSetDrivingCell(nullptr);  // never a name left over from a previous library
  if (!scl_lib_ok_) {
    return;
  }
  typical_cap_ff_  = typical_input_cap_ff(scl);
  const auto& want = base_.boundary_drive;
  if (want == "none") {
    drive_cell_ = nullptr;
  } else if (!want.empty()) {
    const int id = Abc_SclCellFind(scl, const_cast<char*>(want.c_str()));
    if (id < 0) {
      livehd::diag::err("pass.abc", "boundary-drive", "io")
          .msg("synth.boundary_drive names '{}', which is not a combinational cell of '{}'", want, base_.library)
          .hint("name a single-output cell of the Liberty (a buffer or inverter), or `none` for an ideal driver")
          .fatal();
      return;
    }
    drive_cell_ = SC_LibCell(scl, id);
  } else {
    // The smallest ORDINARY buffer: the stand-in for "some upstream gate or
    // flop". A library's buffer class also holds its delay lines (sky130
    // dlygate4sd3_1 is what the class representative resolves to), so rank
    // every single-input non-inverting cell by delay at a moderate load and
    // keep the smallest one within twice the fastest -- a buffer, never a
    // delay element. Falls back to the inverter class.
    SC_Cell*                                best     = nullptr;
    float                                   best_dly = std::numeric_limits<float>::infinity();
    std::vector<std::pair<SC_Cell*, float>> cands;
    SC_Cell*                                c    = nullptr;
    int                                     i    = 0;
    const float                             load = 4.0f * std::max(typical_cap_ff_, 0.0f);
    SC_LibForEachCell(scl, c, i) {
      if (c->n_inputs != 1 || c->n_outputs != 1 || Vec_WrdEntry(&SC_CellPin(c, 1)->vFunc, 0) != ABC_CONST(0xAAAAAAAAAAAAAAAA)
          || Scl_CellPinTime(c, 0) == nullptr) {
        continue;
      }
      const float dly = Scl_LibPinArrivalEstimate(c, 0, 0.0f, load);
      cands.emplace_back(c, dly);
      best_dly = std::min(best_dly, dly);
    }
    for (const auto& [cell, dly] : cands) {
      if (dly <= 2.0f * best_dly && (best == nullptr || cell->area < best->area)) {
        best = cell;
      }
    }
    if (best == nullptr) {
      if (auto* inv = Abc_SclFindInvertor(scl, 0); inv != nullptr && inv->n_inputs == 1 && inv->n_outputs == 1) {
        best = inv;
      }
    }
    drive_cell_ = best;
  }
  // ABC's `buffer` trees a primary input's fanout only when the frame names a
  // driving cell (Abc_SclBufSize skips a CI without one; `buffer -p` belongs
  // to the older buffering code and is inert there). Declare the stand-in, so
  // every region's inputs -- the design's primary inputs and the sink side of
  // crossing nets alike -- fan out through a buffer tree, the way yosys's
  // `abc -constr` (set_driving_cell) flow gets them. The timer's per-CI table
  // still wins wherever the exact driver is known (Phase B), and the estimate
  // already assumed this very cell (Phase A).
  if (drive_cell_ != nullptr && base_.boundary_buffer && base_.max_fanout != 0) {
    Abc_FrameSetDrivingCell(Extra_UtilStrsav(static_cast<SC_Cell*>(drive_cell_)->pName));
  }
  if (base_.verbose) {
    std::print("[pass.abc] boundary: typical input pin {:.3f} fF, stand-in driver {}, io_load {:.3f} fF\n",
               typical_cap_ff_,
               drive_cell_ != nullptr ? static_cast<SC_Cell*>(drive_cell_)->pName : "none",
               base_.io_load >= 0.0f ? base_.io_load : typical_cap_ff_);
  }
}

// ---------------------------------------------------------------------------
// Phase A: the static estimate
// ---------------------------------------------------------------------------

int Abc_backend::fill_static_boundary(Boundary_table& table, const livehd::partition::Region_body& rb,
                                      const absl::flat_hash_set<hhds::Node_class>& region, const std::vector<int>& pi_port,
                                      const std::vector<std::pair<size_t, int>>& po_order) {
  const float        io_load = base_.io_load >= 0.0f ? base_.io_load : std::max(typical_cap_ff_, 0.0f);
  int                bits    = 0;
  // Per output port: consumer pins outside the region (each reads the whole
  // bus, the per-bit refinement is Phase B's) and whether it feeds a graph
  // output of the def.
  std::vector<float> port_load(rb.outputs.size(), -1.0f);
  for (size_t po = 0; po < rb.outputs.size(); ++po) {
    const auto& drv = rb.outputs[po].src_driver;
    if (drv.is_invalid() || drv.is_const()) {
      continue;
    }
    uint32_t ext     = 0;
    bool     primary = false;
    for (const auto& e : drv.out_edges()) {
      if (gu::is_graph_output_pin(e.sink)) {
        primary = true;
        continue;
      }
      const auto m = e.sink.get_master_node();
      if (m.is_invalid() || region.contains(m)) {
        continue;
      }
      ++ext;
    }
    if (ext == 0 && !primary) {
      continue;
    }
    port_load[po] = static_cast<float>(ext) * std::max(typical_cap_ff_, 0.0f) + (primary ? io_load : 0.0f);
  }
  for (size_t i = 0; i < po_order.size(); ++i) {
    const auto po = po_order[i].first;
    if (po < port_load.size() && port_load[po] >= 0.0f) {
      table.set_po(i, port_load[po], -1.0f);
      ++bits;
    }
  }
  // Per input port: a stand-in driver unless the source is a constant.
  for (size_t i = 0; i < pi_port.size(); ++i) {
    if (pi_port[i] < 0 || static_cast<size_t>(pi_port[i]) >= rb.inputs.size()) {
      continue;
    }
    const auto& drv = rb.inputs[static_cast<size_t>(pi_port[i])].src_driver;
    if (drv.is_invalid() || drv.is_const()) {
      continue;
    }
    table.set_pi(i, drive_cell_, -1.0f);
    ++bits;
  }
  return bits;
}

// ---------------------------------------------------------------------------
// Phase B: exact refinement over the stitched netlist
// ---------------------------------------------------------------------------

namespace {

using Pin_key = std::pair<hhds::Pin_class, int>;  // (leaf driver pin, bit)

// What one imported PI/PO stands for. `port` indexes the def's input (PI) or
// output (PO) decls; `inst` indexes Imp_def::insts when the terminal is an
// instance pin (a PI for a child's output bit, a PO for a child's input bit);
// both -1 for an opaque net (a native flop, an unmapped node, a memory).
struct Terminal {
  int         port = -1;
  int         bit  = -1;
  int         inst = -1;
  std::string inst_port;  // child decl name when inst >= 0
};

struct Instance {
  hhds::Node_class node;
  std::string      def;       // child def name (an imported def, or an opaque one)
  int              idx = -1;  // index into Refine::defs, -1 when not imported
};

// One def of the output library reachable from --top: region modules and
// wrappers alike (a wrapper is a def with zero cells and only instances).
struct Imp_def {
  bool                                                        combinational_cuts = false;
  std::vector<Pin_key>                                        pi_leaves, po_sinks;
  bool                                                        depth_complete = true;
  std::string                                                 name;
  hhds::Graph*                                                g   = nullptr;
  Abc_Ntk_t*                                                  ntk = nullptr;  // netlist form, ABC_FUNC_MAP
  std::vector<std::string>                                    in_names, out_names;
  std::vector<int>                                            in_bits, out_bits;
  std::vector<Terminal>                                       pi, po;    // by PI/PO index
  std::vector<hhds::Node_class>                               node_sub;  // netlist node id -> Liberty cell Sub
  std::vector<Instance>                                       insts;
  absl::flat_hash_map<std::pair<int, int>, int>               in_pi;   // (input port, bit) -> PI index
  absl::flat_hash_map<std::pair<int, int>, int>               out_po;  // (output port, bit) -> PO index
  // (instance idx, child output decl, bit) -> PI ; (instance idx, child input decl, bit) -> PO
  absl::flat_hash_map<std::tuple<int, std::string, int>, int> inst_out_pi, inst_in_po;
  int                                                         cells    = 0;
  int                                                         latches  = 0;
  bool                                                        imported = false;
  // ABC object id -> PI / PO index (ABC's own iTemp/iData are scratch that
  // the logic conversion and the sizer overwrite).
  std::vector<int>                                            pi_of_obj, po_of_obj;
  // Environment memo (per round)
  std::vector<float>                                          pi_load;  // internal load of PI i (fF), <0 = not computed
  // Port times propagated between rounds (ps): the arrival at each PI /
  // output driver, the departure (longest path to an endpoint) at each PI /
  // beyond each PO.
  std::vector<float>                                          pi_arr, pi_dept, po_arr, po_delay;
};

struct Refine {
  Abc_backend&                                                mapper;
  hhds::GraphLibrary&                                         outlib;
  Abc_Frame_t*                                                frame = nullptr;
  Mio_Library_t*                                              mio   = nullptr;
  SC_Lib*                                                     scl   = nullptr;
  std::vector<std::unique_ptr<Imp_def>>                       defs;
  absl::flat_hash_map<std::string, int>                       def_idx;
  absl::flat_hash_set<std::string>                            dff_names;
  absl::flat_hash_set<std::string>                            latch_names;  // the latch cells among dff_names
  absl::flat_hash_map<std::string, SC_Cell*>                  cell_by_name;
  float                                                       typical_cap = 0.0f;
  float                                                       io_load     = 0.0f;
  SC_Cell*                                                    drive_cell  = nullptr;
  int                                                         top         = -1;
  // Mio pin names of a gate, in pin order (Abc_backend::cell_desc_for -- the same
  // decl a region read-back mints, so the swap below keeps port ids).
  std::function<const std::vector<std::string>&(Mio_Gate_t*)> pin_names;
  // parents: def idx -> list of (parent def idx, instance idx)
  std::vector<std::vector<std::pair<int, int>>>               parents;
  uint64_t                                                    unresolved_bits = 0;

  Refine(Abc_backend& m, hhds::GraphLibrary& lib) : mapper(m), outlib(lib) {}

  SC_Cell* sc_cell(Mio_Gate_t* g) {
    if (g == nullptr) {
      return nullptr;
    }
    const std::string name = Mio_GateReadName(g);
    if (auto it = cell_by_name.find(name); it != cell_by_name.end()) {
      return it->second;
    }
    SC_Cell*  c  = nullptr;
    const int id = Abc_SclCellFind(scl, const_cast<char*>(name.c_str()));
    if (id >= 0) {
      c = SC_LibCell(scl, id);
    }
    cell_by_name.emplace(name, c);
    return c;
  }
  // Input capacitance of pin k of the cell behind gate g (typical when the
  // cell is unknown to the SCL library).
  float pin_cap(Mio_Gate_t* g, int k) {
    auto* c = sc_cell(g);
    if (c == nullptr || k < 0 || k >= c->n_inputs) {
      return typical_cap;
    }
    return SC_CellPinCap(c, k);
  }
  // The D pin of a DFF cell (sequential cells are usually absent from the SCL
  // library: typical).
  float dff_d_cap(std::string_view cell, std::string_view d_pin) {
    const int id = Abc_SclCellFind(scl, const_cast<char*>(std::string{cell}.c_str()));
    if (id < 0) {
      return typical_cap;
    }
    auto* c = SC_LibCell(scl, id);
    for (int k = 0; k < c->n_inputs; ++k) {
      if (d_pin == SC_CellPinName(c, k)) {
        return SC_CellPinCap(c, k);
      }
    }
    return typical_cap;
  }
};

bool is_splitter_def(std::string_view n) { return n.starts_with("__livehd_abc_input_bits_"); }
bool is_tie_def(std::string_view n) { return n == "_const0_" || n == "_const1_"; }

// ABC names logic POs after their incoming net. Distinct native sink cuts may
// share that net; decouple repeated outputs so the logic network has unique
// CO names. Readback aliases these CO-only identity buffers back to one driver.
Abc_Ntk_t* io_logic(Abc_Ntk_t* network) {
  std::set<Abc_Obj_t*> outputs;
  Abc_Obj_t*           po    = nullptr;
  int                  index = 0;
  Abc_NtkForEachPo(network, po, index) {
    auto* net = Abc_ObjFanin0(po);
    if (outputs.insert(net).second) {
      continue;
    }
    auto* buffer = Mio_LibraryReadBuf(static_cast<Mio_Library_t*>(network->pManFunc));
    if (!buffer) {
      return nullptr;
    }
    auto* node  = Abc_NtkCreateNode(network);
    node->pData = buffer;
    Abc_ObjAddFanin(node, net);
    auto* output = Abc_NtkCreateNet(network);
    Abc_ObjAddFanin(output, node);
    (void)Abc_ObjName(output);
    Abc_ObjPatchFanin(po, net, output);
  }
  return Abc_NtkToLogic(network);
}

}  // namespace

// Import one def's mapped body into an ABC mapped netlist. Every port bit the
// body consumes/produces becomes a PI/PO; Liberty cells become mapped nodes;
// DFF cells become latches; instances (region modules inside a wrapper, child
// defs inside a region) and anything native become PI/PO cuts recorded as
// Terminals so the join can follow them. Returns false when the body cannot
// be represented (the def is then left alone: its neighbours still see it
// through the estimate).
static bool import_def(Refine& R, Imp_def& d) {
  auto*      g   = d.g;
  const auto gio = g->get_io();
  if (!gio) {
    return false;
  }
  Pin_tracker<hhds::Pin_class>                      trk{hhds::Pin_class{}};
  absl::flat_hash_map<Pin_key, Abc_Obj_t*>          leaf_net;
  absl::flat_hash_map<hhds::Pin_class, int>         in_port_of;   // input pin -> decl index
  absl::flat_hash_map<hhds::Pin_class, int>         opaque_inst;  // opaque driver pin -> instance idx (or -1)
  absl::flat_hash_map<hhds::Pin_class, std::string> opaque_port;
  struct Cell {
    hhds::Node_class node;
    Mio_Gate_t*      gate = nullptr;
    hhds::Pin_class  out;
    Abc_Obj_t*       abc = nullptr;
  };
  struct Latch {
    hhds::Node_class node;
    hhds::Pin_class  q;
    hhds::Pin_class  d_drv;
    Abc_Obj_t*       bi = nullptr;
  };
  struct Cut_in {  // a PO that feeds something native: (driver, bit) with its terminal
    hhds::Pin_class drv;
    int             bit;
    Terminal        term;
    hhds::Pin_class sink;
  };
  std::vector<Cell>   cells;
  std::vector<Latch>  latches;
  std::vector<Cut_in> cut_ins;

  d.ntk           = Abc_NtkAlloc(ABC_NTK_NETLIST, ABC_FUNC_MAP, 1);
  d.ntk->pName    = Extra_UtilStrsav(const_cast<char*>(d.name.c_str()));
  d.ntk->pManFunc = R.mio;
  auto* ntk       = d.ntk;

  // ports
  for (const auto& decl : gio->get_input_pin_decls()) {
    auto pin = g->get_input_pin(decl.name);
    if (pin.is_invalid()) {
      continue;
    }
    int bits = gu::bits_of(pin);
    if (bits <= 0) {
      bits = static_cast<int>(decl.bits);
    }
    bits = std::max(bits, 1);
    in_port_of.emplace(pin, static_cast<int>(d.in_names.size()));
    d.in_names.push_back(decl.name);
    d.in_bits.push_back(bits);
    trk.add_input(pin, bits);
  }
  for (const auto& decl : gio->get_output_pin_decls()) {
    d.out_names.push_back(decl.name);
    d.out_bits.push_back(std::max(static_cast<int>(decl.bits), 1));
  }

  // The width a driver pin carries, for tracker seeding.
  const auto width_of = [&](const hhds::Pin_class& p) -> int {
    const int b = gu::bits_of(p);
    return b > 0 ? b : 1;
  };
  const auto seed = [&](const hhds::Pin_class& p) {
    if (p.is_invalid() || p.is_const() || trk.has_pin(p)) {
      return;
    }
    // An operand nobody declared: a cell output seen before its producer, or
    // a native driver. Provisional bus identity; the producer's own entry
    // (add_scalar/add_opaque) replaces it when the walk reaches it.
    trk.add_input(p, width_of(p));
  };
  const auto mark_opaque = [&](const hhds::Node_class& node, const hhds::Pin_class& out, int inst, std::string_view port) {
    if (out.is_invalid()) {
      return;
    }
    trk.add_opaque(out, width_of(out));
    opaque_inst[out] = inst;
    opaque_port[out] = std::string{port};
    (void)node;
  };
  synth::Fanin_lookup driver_of_pid;

  // The node's CONNECTED driver pins. out_sorted_pins() is exactly that set --
  // each pin once, ascending port -- so it keeps the property this lambda was
  // written for: it is driven by EDGES, so it still reports a driver whose
  // readers are all node-as-pin sinks (Q feeding Get_mask.a), which the pinned
  // HHDS out_pins() omits and which would leave those slices opaque. The old
  // shape re-derived it by visiting every consumer and linear-scanning `pins`
  // to drop repeats: O(fanout * pins) work for an O(pins) answer.
  const auto driven_pins = [](const hhds::Node_class& node) {
    std::vector<hhds::Pin_class> pins;
    for (const auto& out_pin : node.out_sorted_pins()) {
      pins.push_back(out_pin);
    }
    return pins;
  };

  // 0. The clock cone: combinational cells whose output reaches a register, latch or macro clock pin. A remap
  // may restructure them (a gate AND became NAND+INV with buffers on the clock port), which leaves CTS with an
  // inverter in front of a downstream gate that it then does not treat as a clock root: thousands of registers
  // got no clock tree (coralnpu, 8.4k flops behind a second clock gate) and post-CTS hold repair exploded. Clock
  // cells keep their exact cell, the way design-instantiated cells do; CTS owns the clock network.
  absl::flat_hash_set<hhds::Node_class> clock_cone;
  const bool                            published
      = gu::visit_published_clock_drivers(*g, [&](const hhds::Pin_class& p) { clock_cone.insert(p.get_master_node()); });
  if (!published) {
    std::vector<hhds::Pin_class>          work;
    absl::flat_hash_set<hhds::Node_class> visited;
    const auto                            seed_clock = [&](const hhds::Pin_class& p) {
      if (!p.is_invalid() && !p.is_const()) {
        work.push_back(p);
      }
    };
    const auto clock_named = [](std::string_view name) {
      std::string l(name);
      std::transform(l.begin(), l.end(), l.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      return l.find("clk") != std::string::npos || l == "ck";
    };
    for (auto node : g->body().nodes(hhds::Node_order::forward)) {
      const auto op = gu::type_op_of(node);
      if (op == Ntype_op::Sub) {
        auto io = node.get_subnode_io();
        if (!io) {
          continue;
        }
        const std::string tname{io->get_name()};
        if (R.dff_names.contains(tname)) {
          // d=1, clk=2, q=3 (liberty::create_dff_io). A latch cell's enable is not a seed: it is often plain
          // decode logic (a LiteX FSM latch), and a clock gate's latch is reached through the gate it feeds.
          if (!R.latch_names.contains(tname)) {
            seed_clock(driver_of_pid(node, 2));
          }
          continue;
        }
        if (Mio_LibraryReadGateByName(R.mio, const_cast<char*>(tname.c_str()), nullptr) != nullptr) {
          continue;
        }
        for (const auto& id : io->get_input_pin_decls()) {  // a macro / other instance: its clock-named inputs
          if (clock_named(id.name)) {
            seed_clock(driver_of_pid(node, id.port_id));
          }
        }
      } else if (op == Ntype_op::Flop || op == Ntype_op::Fflop) {
        seed_clock(gu::get_driver_of_sink_name(node, "clock_pin"));
      }
    }
    while (!work.empty()) {
      const auto p = work.back();
      work.pop_back();
      const auto node = p.get_master_node();
      if (!visited.insert(node).second) {
        continue;
      }
      const auto op = gu::type_op_of(node);
      if (op == Ntype_op::Sub) {
        auto io = node.get_subnode_io();
        if (!io) {
          continue;
        }
        const std::string tname{io->get_name()};
        if (R.dff_names.contains(tname)
            || Mio_LibraryReadGateByName(R.mio, const_cast<char*>(tname.c_str()), nullptr) == nullptr) {
          continue;  // state or an opaque instance: the cone stops there
        }
        clock_cone.insert(node);
      } else if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch || op == Ntype_op::Memory
                 || !Ntype::is_pin_trackable(op)) {
        continue;
      }
      for (const auto& in_pin : node.inp_sorted_pins()) {  // a gate or wiring glue: keep walking toward the source
        seed_clock(in_pin.get_driver_pin());
      }
    }
  }

  // 1. classify nodes; trackable glue is replayed in a deferral loop.
  std::vector<hhds::Node_class> pending;
  for (auto node : g->body().nodes(hhds::Node_order::forward)) {
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Sub) {
      auto io = node.get_subnode_io();
      if (!io) {
        continue;
      }
      const std::string tname{io->get_name()};
      if (is_tie_def(tname)) {
        auto out = node.try_get_driver_pin(io->get_output_pin_decls().empty() ? 0 : io->get_output_pin_decls().front().port_id);
        if (!out.is_invalid()) {
          trk.add_constant(out, 1);
          auto* cn  = Abc_NtkCreateNode(ntk);
          cn->pData = tname == "_const1_" ? Mio_LibraryReadConst1(R.mio) : Mio_LibraryReadConst0(R.mio);
          auto* net = Abc_NtkCreateNet(ntk);
          Abc_ObjAddFanin(net, cn);
          leaf_net[{out, 0}] = net;
        }
        continue;
      }
      if (R.dff_names.contains(tname)) {
        // d=1, clk=2, q=3 (liberty::create_dff_io)
        Latch l;
        l.node  = node;
        l.q     = node.try_get_driver_pin(3);
        l.d_drv = driver_of_pid(node, 1);
        if (!l.q.is_invalid()) {
          trk.add_scalar(l.q, 1);
        }
        latches.push_back(std::move(l));
        continue;
      }
      if (is_splitter_def(tname)) {
        // output b<k> (pid k+2) = input bit k of `a` (pid 1)
        auto a = driver_of_pid(node, 1);
        if (a.is_invalid()) {
          continue;
        }
        seed(a);
        for (const auto& od : io->get_output_pin_decls()) {
          auto out = node.try_get_driver_pin(od.port_id);
          if (out.is_invalid()) {
            continue;
          }
          const int k = static_cast<int>(od.port_id) - 2;
          trk.add_get_mask(out, a, width_of(a), k, k + 1);
        }
        continue;
      }
      // A Liberty cell the design instantiated (attrs::user_cell) is not the mapper's to redo: SDC and floorplans name
      // it, so it falls through to the opaque-instance path below and survives a remap with its name and pins.
      if (auto* gate = Mio_LibraryReadGateByName(R.mio, const_cast<char*>(tname.c_str()), nullptr);
          gate != nullptr && !node.attr(livehd::attrs::user_cell).has() && !clock_cone.contains(node)) {
        Cell c;
        c.node             = node;
        c.gate             = gate;
        const auto& odecls = io->get_output_pin_decls();
        c.out              = odecls.empty() ? hhds::Pin_class{} : node.try_get_driver_pin(odecls.front().port_id);
        if (c.out.is_invalid()) {
          // A cell with no consumer of its output (dangling): still a node.
          c.out = node.create_driver_pin(odecls.empty() ? hhds::Port_id{1} : odecls.front().port_id);
        }
        trk.add_scalar(c.out, 1);
        cells.push_back(std::move(c));
        continue;
      }
      // An instance of another def (region module, child wrapper, memory,
      // external IP): outputs are opaque sources, inputs are cuts.
      Instance inst;
      inst.node = node;
      inst.def  = tname;
      if (auto it = R.def_idx.find(tname); it != R.def_idx.end()) {
        inst.idx = it->second;
      }
      const int ii = static_cast<int>(d.insts.size());
      d.insts.push_back(inst);
      for (const auto& od : io->get_output_pin_decls()) {
        auto out = node.try_get_driver_pin(od.port_id);
        if (out.is_invalid()) {
          continue;
        }
        mark_opaque(node, out, ii, od.name);
      }
      for (const auto& id : io->get_input_pin_decls()) {
        auto drv = driver_of_pid(node, id.port_id);
        if (drv.is_invalid()) {
          continue;
        }
        const int w = std::max(static_cast<int>(id.bits), 1);
        for (int b = 0; b < w; ++b) {
          Terminal t;
          t.inst      = ii;
          t.inst_port = id.name;
          t.bit       = b;
          cut_ins.push_back({drv, b, t, node.get_sink_pin(id.port_id)});
        }
      }
      continue;
    }
    if (op == Ntype_op::Flop || op == Ntype_op::Latch || op == Ntype_op::Fflop || op == Ntype_op::Memory) {
      // Native state: every output bit is an opaque source; runtime inputs
      // are cuts of unknown load. Memory elaboration metadata stays exact.
      for (const auto& out : driven_pins(node)) {
        mark_opaque(node, out, -1, "");
      }
      for (const auto& in_pin : node.inp_sorted_pins()) {
        const auto in_drv = in_pin.get_driver_pin();
        const auto pid    = in_pin.get_port_id();
        if (op == Ntype_op::Memory) {
          switch (pid % Ntype::Memory_port_stride) {
            case 0 :
            case 2 :
            case 3 :
            case 4 :
            case 12:
            case 13:
            case 14: break;     // address / clock / data / enable / update / reset
            default: continue;  // width, depth, and other compile-time parameters
          }
        }
        if (!d.combinational_cuts && op != Ntype_op::Memory && (pid == 2 || pid == 0 || pid == 1 || pid == 6 || pid == 5)) {
          continue;  // clock / async / initial / posclk / negreset: not a data load
        }
        const int w = width_of(in_drv);
        for (int b = 0; b < w; ++b) {
          cut_ins.push_back({in_drv, b, Terminal{}, in_pin});
        }
      }
      continue;
    }
    if (Ntype::is_pin_trackable(op)) {
      if (node.attr(livehd::attrs::native_comb_boundary).has()) {
        d.depth_complete = false;
        for (const auto& out : driven_pins(node)) {
          mark_opaque(node, out, -1, "");
        }
        for (const auto& in_pin : node.inp_sorted_pins()) {
          const auto in_drv = in_pin.get_driver_pin();
          const int  w      = width_of(in_drv);
          for (int b = 0; b < w; ++b) {
            cut_ins.push_back({in_drv, b, Terminal{}, in_pin});
          }
        }
        continue;
      }
      pending.push_back(node);
      continue;
    }
    if (op == Ntype_op::AttrSet) {
      continue;  // constants resolve through Pin_class::is_const
    }
    d.depth_complete = false;
    // Any other native node (an unmapped operator, a preserved SCC member):
    // an opaque box for the environment.
    for (const auto& out : driven_pins(node)) {
      mark_opaque(node, out, -1, "");
    }
    for (const auto& in_pin : node.inp_sorted_pins()) {
      const auto in_drv = in_pin.get_driver_pin();
      const int  w      = width_of(in_drv);
      for (int b = 0; b < w; ++b) {
        cut_ins.push_back({in_drv, b, Terminal{}, in_pin});
      }
    }
  }

  // 2. the glue, replayed until every operand is known (a preserved cycle
  // through glue alone is not representable: its members become opaque).
  const auto ready = [&](const hhds::Pin_class& p) { return p.is_invalid() || p.is_const() || trk.has_pin(p); };
  while (!pending.empty()) {
    std::vector<hhds::Node_class> deferred;
    bool                          progress = false;
    for (auto& node : pending) {
      const auto op  = gu::type_op_of(node);
      auto       out = node.try_get_driver_pin(0);
      if (out.is_invalid()) {
        progress = true;
        continue;  // nobody reads it
      }
      if (op == Ntype_op::Get_mask || op == Ntype_op::Set_mask || op == Ntype_op::SRA || op == Ntype_op::SHL
          || op == Ntype_op::Sext) {
        auto a = gu::get_driver_of_sink_name(node, "a");
        auto b = gu::get_driver_of_sink_name(node, op == Ntype_op::Get_mask || op == Ntype_op::Set_mask ? "lo" : "b");
        auto v = op == Ntype_op::Set_mask ? gu::get_driver_of_sink_name(node, "value") : hhds::Pin_class{};
        if (a.is_invalid() || b.is_invalid() || !b.is_const()) {
          d.depth_complete = false;
          for (const auto& o : driven_pins(node)) {
            mark_opaque(node, o, -1, "");
          }
          progress = true;
          continue;
        }
        if (!ready(a) || (!v.is_invalid() && !ready(v))) {
          deferred.push_back(node);
          continue;
        }
        seed(a);
        const int a_bits = a.is_const() ? std::max(static_cast<int>(gu::const_of(a).get_signed_bits()), 1) : width_of(a);
        if (a.is_const()) {
          trk.add_constant(a, a_bits);
        }
        const auto& k = gu::const_of(b);
        if (op == Ntype_op::Get_mask) {
          const auto range = gu::bit_range(node);
          I(range);
          trk.add_get_mask(out, a, a_bits, range->first, range->second);
        } else if (op == Ntype_op::Set_mask) {
          if (v.is_const()) {
            const auto range = gu::bit_range(node);
            I(range);
            trk.add_constant(v, range->second - range->first);
          } else {
            seed(v);
          }
          const auto range = gu::bit_range(node);
          I(range);
          trk.add_set_mask(out, a, a_bits, v, range->first, range->second);
        } else if (op == Ntype_op::SRA) {
          trk.add_sra(out, a, a_bits, k);
        } else if (op == Ntype_op::SHL) {
          trk.add_shl(out, a, a_bits, k);
        } else {
          trk.add_sext(out, a, a_bits, k);
        }
        progress = true;
        continue;
      }
      if (op == Ntype_op::Concat) {
        const auto lanes = gu::concat_lanes(node);
        if (lanes.empty() || !gu::concat_lane_violation(lanes).empty()) {
          for (const auto& o : driven_pins(node)) {
            mark_opaque(node, o, -1, "");
          }
          progress = true;
          continue;
        }
        bool ok = true;
        for (const auto& l : lanes) {
          ok = ok && ready(l.value);
        }
        if (!ok) {
          deferred.push_back(node);
          continue;
        }
        std::vector<Pin_tracker<hhds::Pin_class>::Concat_src> srcs;
        for (const auto& l : lanes) {
          if (l.value.is_const()) {
            trk.add_constant(l.value, l.width);
          } else {
            seed(l.value);
          }
          srcs.push_back({l.value, l.value.is_const() ? l.width : width_of(l.value), l.width, l.offset});
        }
        trk.add_concat(out, srcs, gu::concat_total_width(lanes));
        progress = true;
        continue;
      }
      d.depth_complete = false;
      // And/Or glue (packed lane selects in native wiring): an opaque cut is
      // exact enough for a load model.
      for (const auto& o : driven_pins(node)) {
        mark_opaque(node, o, -1, "");
      }
      for (const auto& in_pin : node.inp_sorted_pins()) {
        const auto in_drv = in_pin.get_driver_pin();
        const int  w      = width_of(in_drv);
        for (int b = 0; b < w; ++b) {
          cut_ins.push_back({in_drv, b, Terminal{}, in_pin});
        }
      }
      progress = true;
    }
    if (!progress) {
      d.depth_complete = false;
      for (auto& node : deferred) {  // glue cycle: cut it
        for (const auto& o : driven_pins(node)) {
          mark_opaque(node, o, -1, "");
        }
      }
      break;
    }
    pending.swap(deferred);
  }

  // 3. ABC objects for cells and latches (output nets first, fanins after
  // every leaf exists).
  for (auto& c : cells) {
    c.abc        = Abc_NtkCreateNode(ntk);
    c.abc->pData = c.gate;
    auto* net    = Abc_NtkCreateNet(ntk);
    Abc_ObjAddFanin(net, c.abc);
    leaf_net[{c.out, 0}] = net;
  }
  for (auto& l : latches) {
    auto* bo    = Abc_NtkCreateBo(ntk);
    auto* latch = Abc_NtkCreateLatch(ntk);
    auto* bi    = Abc_NtkCreateBi(ntk);
    Abc_ObjAddFanin(bo, latch);
    Abc_ObjAddFanin(latch, bi);
    Abc_LatchSetInitDc(latch);
    auto* qnet = Abc_NtkCreateNet(ntk);
    Abc_ObjAddFanin(qnet, bo);
    if (!l.q.is_invalid()) {
      leaf_net[{l.q, 0}] = qnet;
    }
    l.bi = bi;
  }
  Abc_Obj_t* const_net[2] = {nullptr, nullptr};
  const auto const_bit    = [&](bool one) -> Abc_Obj_t* {
    auto*& slot = const_net[one ? 1 : 0];
    if (slot == nullptr) {
      auto* cn  = Abc_NtkCreateNode(ntk);
      cn->pData = one ? Mio_LibraryReadConst1(R.mio) : Mio_LibraryReadConst0(R.mio);
      slot      = Abc_NtkCreateNet(ntk);
      Abc_ObjAddFanin(slot, cn);
    }
    return slot;
  };
  // A fresh PI for an external/opaque source bit.
  const auto new_pi = [&](const Pin_key& key, Terminal term) -> Abc_Obj_t* {
    auto* pi  = Abc_NtkCreatePi(ntk);
    auto* net = Abc_NtkCreateNet(ntk);
    Abc_ObjAddFanin(net, pi);
    const auto nm = std::format("__bpi{}", Abc_NtkPiNum(ntk) - 1);
    Abc_ObjAssignName(net, const_cast<char*>(nm.c_str()), nullptr);
    const int idx = Abc_NtkPiNum(ntk) - 1;
    if (term.port >= 0) {
      d.in_pi[{term.port, term.bit}] = idx;
    } else if (term.inst >= 0) {
      d.inst_out_pi[{term.inst, term.inst_port, term.bit}] = idx;
    }
    d.pi.push_back(std::move(term));
    d.pi_leaves.push_back(key);
    leaf_net[key] = net;
    return net;
  };
  // Resolve (driver pin, bit) to the ABC net carrying it.
  const std::function<Abc_Obj_t*(const hhds::Pin_class&, int)> resolve = [&](const hhds::Pin_class& p, int bit) -> Abc_Obj_t* {
    if (p.is_invalid()) {
      return const_bit(false);
    }
    if (p.is_const()) {
      const auto& v = gu::const_of(p);
      return const_bit(v.bit_test(bit));
    }
    hhds::Pin_class leaf = p;
    int             lb   = bit;
    if (trk.has_pin(p)) {
      const auto& pv = trk.get_pin_vector(p);
      if (pv.empty()) {
        return const_bit(false);
      }
      const auto& pos = pv[static_cast<size_t>(std::min<int>(bit, static_cast<int>(pv.size()) - 1))];
      if (pos.pos < 0) {
        ++R.unresolved_bits;
        return const_bit(false);
      }
      leaf = pos.id();
      lb   = pos.pos;
      if (leaf.is_invalid()) {
        return const_bit(false);  // the tracker's zero pin
      }
      if (leaf.is_const()) {
        return const_bit(gu::const_of(leaf).bit_test(lb));
      }
    }
    if (auto it = leaf_net.find({leaf, lb}); it != leaf_net.end()) {
      return it->second;
    }
    Terminal t;
    if (auto it = in_port_of.find(leaf); it != in_port_of.end()) {
      t.port = it->second;
      t.bit  = lb;
      if (lb >= d.in_bits[static_cast<size_t>(t.port)]) {
        return const_bit(false);  // sign/zero fill above the port width
      }
    } else if (auto oi = opaque_inst.find(leaf); oi != opaque_inst.end()) {
      t.inst      = oi->second;
      t.inst_port = opaque_port[leaf];
      t.bit       = lb;
    } else {
      ++R.unresolved_bits;  // a cell output the walk never saw (should not happen)
    }
    return new_pi({leaf, lb}, std::move(t));
  };

  // 4. fanins
  for (auto& c : cells) {
    const auto& pins = R.pin_names(c.gate);
    for (size_t k = 0; k < pins.size(); ++k) {
      auto drv = driver_of_pid(c.node, static_cast<hhds::Port_id>(k + 1));
      Abc_ObjAddFanin(c.abc, resolve(drv, 0));
    }
    const auto id = static_cast<size_t>(Abc_ObjId(c.abc));
    if (d.node_sub.size() <= id) {
      d.node_sub.resize(id + 1);
    }
    d.node_sub[id] = c.node;
  }
  for (auto& l : latches) {
    Abc_ObjAddFanin(l.bi, resolve(l.d_drv, 0));
  }
  // 5. POs: output ports, then the cuts (instance inputs, native sinks).
  for (size_t o = 0; o < d.out_names.size(); ++o) {
    auto opin = g->get_output_pin(d.out_names[o]);
    if (opin.is_invalid()) {
      continue;
    }
    // A graph output pin is a sink: one driver (graph/cell.hpp), which is what
    // the scan-and-break took. An undriven output yields an invalid pin, which
    // `resolve` already handles below exactly as the empty-loop case did.
    const auto drv = opin.get_driver_pin();
    for (int b = 0; b < d.out_bits[o]; ++b) {
      auto* net = resolve(drv, b);
      auto* po  = Abc_NtkCreatePo(ntk);
      Abc_ObjAddFanin(po, net);
      Terminal t;
      t.port                = static_cast<int>(o);
      t.bit                 = b;
      d.out_po[{t.port, b}] = Abc_NtkPoNum(ntk) - 1;
      d.po.push_back(std::move(t));
      d.po_sinks.emplace_back(opin, b);
    }
  }
  for (auto& ci : cut_ins) {
    auto* net = resolve(ci.drv, ci.bit);
    auto* po  = Abc_NtkCreatePo(ntk);
    Abc_ObjAddFanin(po, net);
    if (ci.term.inst >= 0) {
      d.inst_in_po[{ci.term.inst, ci.term.inst_port, ci.term.bit}] = Abc_NtkPoNum(ntk) - 1;
    }
    d.po.push_back(ci.term);
    d.po_sinks.emplace_back(ci.sink, ci.bit);
  }
  if (Abc_NtkPoNum(ntk) == 0) {
    auto* po = Abc_NtkCreatePo(ntk);
    Abc_ObjAddFanin(po, const_bit(false));
    d.po.push_back(Terminal{});
    d.po_sinks.emplace_back(hhds::Pin_class{}, 0);
  }
  d.cells   = static_cast<int>(cells.size());
  d.latches = static_cast<int>(latches.size());
  {
    // Every net of an ABC netlist carries a name (the checker and the
    // logic conversion key on them); the PI nets got theirs above.
    Abc_Obj_t* net = nullptr;
    int        i   = 0;
    Abc_NtkForEachNet(ntk, net, i) {
      (void)Abc_ObjName(net);  // assigns a unique name to a still-unnamed net
    }
  }
  Abc_NtkFinalizeRead(ntk);
  if (!Abc_NtkCheck(ntk)) {
    return false;
  }
  d.imported = true;
  return true;
}

// ---- the join -------------------------------------------------------------

namespace {

// Internal load of PI `pi` of def `d` in fF: what its net drives inside the
// def -- cell pins, DFF D pins, and, recursively, whatever its cut POs feed
// (instance input ports, feed-throughs to the parents).
float pi_load(Refine& R, int di, int pi, std::vector<char>& visiting);

// External load presented to PO `po` of def `d`: over every parent instance,
// the parent's PI load of that instance output bit (the max over parents when
// a def is instantiated in several places); io_load at the top.
float po_ext_load(Refine& R, int di, int po, std::vector<char>& visiting) {
  auto&       d = *R.defs[static_cast<size_t>(di)];
  const auto& t = d.po[static_cast<size_t>(po)];
  if (t.port < 0) {
    return -1.0f;  // an internal cut, not an output port
  }
  float load = -1.0f;
  if (di == R.top) {
    load = R.io_load;
  }
  for (const auto& [pi_idx, inst_idx] : R.parents[static_cast<size_t>(di)]) {
    auto& p  = *R.defs[static_cast<size_t>(pi_idx)];
    auto  it = p.inst_out_pi.find({inst_idx, d.out_names[static_cast<size_t>(t.port)], t.bit});
    if (it == p.inst_out_pi.end()) {
      continue;  // that parent never reads this bit
    }
    load = std::max(load, pi_load(R, pi_idx, it->second, visiting));
  }
  return load;
}

float pi_load(Refine& R, int di, int pi, std::vector<char>& visiting) {
  auto& d = *R.defs[static_cast<size_t>(di)];
  if (!d.imported) {
    return R.typical_cap;
  }
  if (pi < 0 || static_cast<size_t>(pi) >= d.pi_load.size()) {
    return R.typical_cap;
  }
  if (d.pi_load[static_cast<size_t>(pi)] >= 0.0f) {
    return d.pi_load[static_cast<size_t>(pi)];
  }
  const size_t key = static_cast<size_t>(di);
  if (visiting[key] != 0) {
    return R.typical_cap;  // a feed-through cycle: bound it
  }
  visiting[key]   = 1;
  float      load = 0.0f;
  auto*      net  = Abc_ObjFanout0(Abc_NtkPi(d.ntk, pi));
  Abc_Obj_t* fo   = nullptr;
  int        k    = 0;
  Abc_ObjForEachFanout(net, fo, k) {
    if (Abc_ObjIsNode(fo)) {
      load += R.pin_cap(static_cast<Mio_Gate_t*>(fo->pData), Abc_NodeFindFanin(fo, net));
    } else if (Abc_ObjIsBi(fo)) {
      load += R.typical_cap;  // DFF D pin
    } else if (Abc_ObjIsPo(fo)) {
      const int po = d.po_of_obj[static_cast<size_t>(Abc_ObjId(fo))];
      if (po < 0) {
        load += R.typical_cap;
        continue;
      }
      const auto& t = d.po[static_cast<size_t>(po)];
      if (t.port >= 0) {
        const float ext  = po_ext_load(R, di, po, visiting);
        load            += ext >= 0.0f ? ext : 0.0f;
      } else if (t.inst >= 0) {
        const auto& inst = d.insts[static_cast<size_t>(t.inst)];
        if (inst.idx >= 0) {
          auto& c  = *R.defs[static_cast<size_t>(inst.idx)];
          int   ci = -1;
          for (size_t i = 0; i < c.in_names.size(); ++i) {
            if (c.in_names[i] == t.inst_port) {
              ci = static_cast<int>(i);
              break;
            }
          }
          auto it  = ci >= 0 ? c.in_pi.find({ci, t.bit}) : c.in_pi.end();
          load    += it != c.in_pi.end() ? pi_load(R, inst.idx, it->second, visiting) : 0.0f;
        } else {
          load += R.typical_cap;  // an opaque instance (memory, external IP)
        }
      } else {
        load += R.typical_cap;  // native sink
      }
    }
  }
  visiting[key]                      = 0;
  d.pi_load[static_cast<size_t>(pi)] = load;
  return load;
}

// The cell driving PO `po` of def `d` (nullptr: a latch, a constant, an
// unresolvable source), following feed-throughs upstream.
SC_Cell* po_driver(Refine& R, int di, int po, int depth);

SC_Cell* pi_driver(Refine& R, int di, int pi, int depth) {
  auto& d = *R.defs[static_cast<size_t>(di)];
  if (depth > 16) {
    return R.drive_cell;
  }
  const auto& t = d.pi[static_cast<size_t>(pi)];
  if (t.inst >= 0) {
    const auto& inst = d.insts[static_cast<size_t>(t.inst)];
    if (inst.idx < 0) {
      return R.drive_cell;
    }
    auto& c  = *R.defs[static_cast<size_t>(inst.idx)];
    int   co = -1;
    for (size_t i = 0; i < c.out_names.size(); ++i) {
      if (c.out_names[i] == t.inst_port) {
        co = static_cast<int>(i);
        break;
      }
    }
    auto it = co >= 0 ? c.out_po.find({co, t.bit}) : c.out_po.end();
    return it != c.out_po.end() ? po_driver(R, inst.idx, it->second, depth + 1) : R.drive_cell;
  }
  if (t.port >= 0) {
    // Driven from a parent: the first parent that feeds this instance's
    // input bit decides.
    for (const auto& [pi_idx, inst_idx] : R.parents[static_cast<size_t>(di)]) {
      auto& p  = *R.defs[static_cast<size_t>(pi_idx)];
      auto  it = p.inst_in_po.find({inst_idx, d.in_names[static_cast<size_t>(t.port)], t.bit});
      if (it == p.inst_in_po.end()) {
        continue;
      }
      return po_driver(R, pi_idx, it->second, depth + 1);
    }
    return R.drive_cell;  // a primary input of the design
  }
  return R.drive_cell;  // native state / opaque
}

SC_Cell* po_driver(Refine& R, int di, int po, int depth) {
  auto& d = *R.defs[static_cast<size_t>(di)];
  if (!d.imported) {
    return R.drive_cell;
  }
  auto* net = Abc_ObjFanin0(Abc_NtkPo(d.ntk, po));
  auto* drv = Abc_ObjFanin0(net);
  if (drv == nullptr) {
    return nullptr;
  }
  if (Abc_ObjIsNode(drv)) {
    auto* gate = static_cast<Mio_Gate_t*>(drv->pData);
    if (gate == Mio_LibraryReadConst0(R.mio) || gate == Mio_LibraryReadConst1(R.mio)) {
      return nullptr;
    }
    return R.sc_cell(gate);
  }
  if (Abc_ObjIsPi(drv)) {
    const int pi = d.pi_of_obj[static_cast<size_t>(Abc_ObjId(drv))];
    return pi >= 0 ? pi_driver(R, di, pi, depth + 1) : R.drive_cell;
  }
  return R.drive_cell;  // a latch output (a DFF cell) -- the stand-in stands for its Q drive
}

// SCL timing of a mapped logic network under the installed table.
std::optional<std::pair<float, double>> time_ntk(SC_Lib* scl, Abc_Ntk_t* ntk, bool wire_loads = false) {
  if (ntk == nullptr || !Abc_NtkIsMappedLogic(ntk)) {
    return std::nullopt;
  }
  auto*                                   t = ntk->nBarBufs2 > 0 ? Abc_NtkDupDfsNoBarBufs(ntk) : ntk;
  std::optional<std::pair<float, double>> out;
  if (Abc_SclCheckNtk(t, 0)) {
    auto* man = Abc_SclManStart(scl, t, wire_loads, 1, 0.0f, 0);
    out       = std::pair{man->MaxDelay0, static_cast<double>(man->SumArea0)};
    Abc_SclManFree(man);
  }
  if (t != ntk) {
    Abc_NtkDelete(t);
  }
  return out;
}

}  // namespace

uint64_t Abc_backend::refine(hhds::GraphLibrary& outlib, std::string_view top, const synth::Design_ctx& design) {
  if (!base_.boundary || !start_for_design(design) || !scl_lib_ok_ || !scl_timing_ok_) {
    return 0;
  }
  float delay_target = 0.0f;
  {
    char*       end = nullptr;
    const float t   = std::strtof(base_.delay.c_str(), &end);
    if (!base_.delay.empty() && end != base_.delay.c_str() && *end == '\0' && t > 0.0f) {
      delay_target = t;
    }
  }
  if (delay_target <= 0.0f
      && std::none_of(design.region_delay_targets.begin(), design.region_delay_targets.end(), [](const auto& kv) {
           return kv.second > 0;
         })) {
    return 0;  // nothing to size to
  }
  auto*  frame = static_cast<Abc_Frame_t*>(pabc_);
  Refine R(*this, outlib);
  R.frame       = frame;
  R.mio         = static_cast<Mio_Library_t*>(Abc_FrameReadLibGen());
  R.scl         = static_cast<SC_Lib*>(Abc_FrameReadLibScl());
  R.typical_cap = std::max(typical_cap_ff_, 0.0f);
  R.io_load     = base_.io_load >= 0.0f ? base_.io_load : R.typical_cap;
  R.drive_cell  = static_cast<SC_Cell*>(drive_cell_);
  R.pin_names = [this, &outlib](Mio_Gate_t* g) -> const std::vector<std::string>& { return cell_desc_for(outlib, g).input_names; };
  if (R.mio == nullptr || R.scl == nullptr) {
    return 0;
  }
  for (const auto& c : design.dff_ladder) {
    R.dff_names.insert(c.name);
  }
  for (const auto* l : {&design.areset0_ladder, &design.areset1_ladder}) {
    for (const auto& c : *l) {
      R.dff_names.insert(c.name);
    }
  }
  if (design.dff.has_value()) {
    R.dff_names.insert(design.dff->name);
  }
  for (const auto& n : design.latch_cell_names) {
    R.dff_names.insert(n);  // a latch cell: a register-like boundary (d=1, q=3), never a gate
    R.latch_names.insert(n);
  }

  // 1. the defs reachable from top, children after parents does not matter:
  // every def is imported before any environment is read.
  std::vector<std::string> order{std::string{top}};
  R.def_idx.emplace(std::string{top}, 0);
  for (size_t i = 0; i < order.size(); ++i) {
    auto io = outlib.find_io(order[i]);
    auto g  = io ? io->get_graph() : nullptr;
    auto d  = std::make_unique<Imp_def>();
    d->name = order[i];
    d->g    = g.get();
    R.defs.push_back(std::move(d));
    if (!g) {
      continue;
    }
    for (auto n : g->body().nodes(hhds::Node_order::forward)) {
      if (gu::type_op_of(n) != Ntype_op::Sub) {
        continue;
      }
      auto cio = n.get_subnode_io();
      if (!cio) {
        continue;
      }
      const std::string cname{cio->get_name()};
      if (R.def_idx.contains(cname) || is_splitter_def(cname) || is_tie_def(cname) || R.dff_names.contains(cname)
          || Mio_LibraryReadGateByName(R.mio, const_cast<char*>(cname.c_str()), nullptr) != nullptr) {
        continue;
      }
      if (!cio->get_graph()) {
        continue;  // bodyless: external IP / memory model -- opaque
      }
      R.def_idx.emplace(cname, static_cast<int>(order.size()));
      order.push_back(cname);
    }
  }
  R.top = 0;
  // Graphs pinned for the duration (find_io/get_graph hand out shared_ptrs).
  std::vector<std::shared_ptr<hhds::Graph>> pinned;
  for (auto& d : R.defs) {
    if (auto io = outlib.find_io(d->name)) {
      pinned.push_back(io->get_graph());
    }
  }
  // 2. import
  uint64_t imported_cells = 0;
  for (auto& d : R.defs) {
    if (d->g == nullptr) {
      continue;
    }
    if (!import_def(R, *d)) {
      if (d->ntk != nullptr) {
        Abc_NtkDelete(d->ntk);
        d->ntk = nullptr;
      }
      d->imported = false;
      livehd::diag::warn("pass.abc", "boundary-import", "internal")
          .msg(
              "pass.abc boundary: module '{}' could not be re-imported for the exact boundary re-size; its neighbours keep the "
              "estimate",
              d->name)
          .emit();
      continue;
    }
    imported_cells += static_cast<uint64_t>(d->cells);
    d->pi_of_obj.assign(static_cast<size_t>(Abc_NtkObjNumMax(d->ntk)), -1);
    d->po_of_obj.assign(static_cast<size_t>(Abc_NtkObjNumMax(d->ntk)), -1);
    Abc_Obj_t* po = nullptr;
    int        i  = 0;
    Abc_NtkForEachPo(d->ntk, po, i) { d->po_of_obj[static_cast<size_t>(Abc_ObjId(po))] = i; }
    Abc_Obj_t* pi = nullptr;
    Abc_NtkForEachPi(d->ntk, pi, i) { d->pi_of_obj[static_cast<size_t>(Abc_ObjId(pi))] = i; }
  }
  R.parents.assign(R.defs.size(), {});
  for (size_t di = 0; di < R.defs.size(); ++di) {
    auto& d = *R.defs[di];
    for (size_t ii = 0; ii < d.insts.size(); ++ii) {
      if (d.insts[ii].idx >= 0) {
        R.parents[static_cast<size_t>(d.insts[ii].idx)].emplace_back(static_cast<int>(di), static_cast<int>(ii));
      }
    }
  }

  // 3. size every def against its exact environment, in ROUNDS. A round
  // times every def under the current table (loads and drivers off the
  // netlists as they stand, plus the arrivals and downstream delays the
  // previous round propagated), re-sizes it to its budget, and records the
  // arrival at each output driver and the departure (longest path to any
  // endpoint) at each input. Between rounds those travel across the
  // hierarchy: a def input inherits the arrival of the parent-side driver, a
  // def output inherits the departure of every sink it feeds. One round
  // moves the budget one region hop, so a path through k regions needs k
  // rounds; `rounds` bounds it.
  uint64_t          resized  = 0;
  uint64_t          crossing = 0;
  std::vector<char> visiting(R.defs.size(), 0);
  for (auto& d : R.defs) {
    const size_t npi = static_cast<size_t>(d->ntk != nullptr ? Abc_NtkPiNum(d->ntk) : 0);
    const size_t npo = static_cast<size_t>(d->ntk != nullptr ? Abc_NtkPoNum(d->ntk) : 0);
    d->pi_arr.assign(npi, 0.0f);
    d->pi_dept.assign(npi, 0.0f);
    d->po_arr.assign(npo, 0.0f);
    d->po_delay.assign(npo, 0.0f);
  }
  const int rounds = std::max(base_.boundary_rounds, 1);
  for (int round = 0; round < rounds; ++round) {
    for (auto& d : R.defs) {
      d->pi_load.assign(static_cast<size_t>(d->ntk != nullptr ? Abc_NtkPiNum(d->ntk) : 0), -1.0f);
    }
    crossing = 0;
    for (size_t di = 0; di < R.defs.size(); ++di) {
      auto& d = *R.defs[di];
      if (!d.imported) {
        continue;
      }
      if (d.cells == 0) {
        // Pure wiring (a wrapper): arrivals and departures pass straight
        // through; nothing to size.
        for (int i = 0; i < Abc_NtkPoNum(d.ntk); ++i) {
          auto* drv                        = Abc_ObjFanin0(Abc_ObjFanin0(Abc_NtkPo(d.ntk, i)));
          d.po_arr[static_cast<size_t>(i)] = 0.0f;
          if (drv != nullptr && Abc_ObjIsPi(drv)) {
            const int pi = d.pi_of_obj[static_cast<size_t>(Abc_ObjId(drv))];
            if (pi >= 0) {
              d.po_arr[static_cast<size_t>(i)] = d.pi_arr[static_cast<size_t>(pi)];
            }
          }
        }
        for (int i = 0; i < Abc_NtkPiNum(d.ntk); ++i) {
          float      dept = 0.0f;
          auto*      net  = Abc_ObjFanout0(Abc_NtkPi(d.ntk, i));
          Abc_Obj_t* fo   = nullptr;
          int        k    = 0;
          Abc_ObjForEachFanout(net, fo, k) {
            if (Abc_ObjIsPo(fo)) {
              const int po = d.po_of_obj[static_cast<size_t>(Abc_ObjId(fo))];
              if (po >= 0) {
                dept = std::max(dept, d.po_delay[static_cast<size_t>(po)]);
              }
            }
          }
          d.pi_dept[static_cast<size_t>(i)] = dept;
        }
        continue;
      }
      const auto                   target_it = design.region_delay_targets.find(d.name);
      const float                  target    = target_it == design.region_delay_targets.end() ? delay_target : target_it->second;
      const float                  budget    = design.region_budget(target, d.latches > 0);
      const synth::Io_environment* physical_environment = nullptr;
      if (base_.io_boundary_timing && base_.io_feedback) {
        const auto row = base_.io_feedback->rows.find(d.name);
        if (row != base_.io_feedback->rows.end()) {
          physical_environment = row->second.stage.empty() ? &row->second.used : &row->second.placed;
        }
      }
      // Environment for this def.
      Boundary_table table(static_cast<size_t>(Abc_NtkPiNum(d.ntk)), static_cast<size_t>(Abc_NtkPoNum(d.ntk)));
      int            bits = 0;
      for (int i = 0; i < Abc_NtkPiNum(d.ntk); ++i) {
        const auto& t = d.pi[static_cast<size_t>(i)];
        if (t.port < 0 && t.inst < 0) {
          table.set_pi(static_cast<size_t>(i), R.drive_cell, -1.0f);  // native state: the stand-in
          continue;
        }
        float arrival = d.pi_arr[static_cast<size_t>(i)];
        if (physical_environment && t.port >= 0) {
          const auto key = std::format("{}[{}]", d.in_names[t.port], t.bit);
          if (const auto found = physical_environment->inputs.find(key); found != physical_environment->inputs.end()) {
            arrival = found->second;
          }
        }
        table.set_pi(static_cast<size_t>(i), pi_driver(R, static_cast<int>(di), i, 0), arrival);
        ++bits;
      }
      for (int i = 0; i < Abc_NtkPoNum(d.ntk); ++i) {
        const auto& t = d.po[static_cast<size_t>(i)];
        float       load;
        if (t.port >= 0) {
          load = po_ext_load(R, static_cast<int>(di), i, visiting);
          ++bits;
        } else if (t.inst >= 0) {
          // an instance input inside this def: the child's port load
          const auto& inst = d.insts[static_cast<size_t>(t.inst)];
          load             = R.typical_cap;
          if (inst.idx >= 0) {
            auto& c  = *R.defs[static_cast<size_t>(inst.idx)];
            int   ci = -1;
            for (size_t k = 0; k < c.in_names.size(); ++k) {
              if (c.in_names[k] == t.inst_port) {
                ci = static_cast<int>(k);
                break;
              }
            }
            auto it = ci >= 0 ? c.in_pi.find({ci, t.bit}) : c.in_pi.end();
            load    = it != c.in_pi.end() ? pi_load(R, inst.idx, it->second, visiting) : 0.0f;
          }
          ++bits;
        } else {
          load = R.typical_cap;  // native sink (flop din, memory input)
        }
        float departure = d.po_delay[static_cast<size_t>(i)];
        if (physical_environment && t.port >= 0) {
          const auto key = std::format("{}[{}]", d.out_names[t.port], t.bit);
          if (const auto found = physical_environment->required.find(key); found != physical_environment->required.end()) {
            departure = std::max(0., budget - found->second);
          }
        }
        table.set_po(static_cast<size_t>(i), load, departure);
      }
      crossing += static_cast<uint64_t>(bits);

      // The mapped logic network to size, in topological order (the SCL timer
      // walks objects in id order and refuses anything else -- the import
      // created cells in LGraph order). Netlist node -> logic node -> DFS copy
      // through the two pCopy links the conversions leave behind.
      auto* logic0 = base_.io_boundary_timing ? io_logic(d.ntk) : Abc_NtkToLogic(d.ntk);
      if (logic0 == nullptr) {
        continue;
      }
      auto* logic = Abc_NtkDupDfs(logic0);
      struct Pair {
        Abc_Obj_t*       net_obj;
        Abc_Obj_t*       obj;
        hhds::Node_class sub;
      };
      std::vector<Pair> pairs;
      {
        Abc_Obj_t* obj = nullptr;
        int        i   = 0;
        Abc_NtkForEachNode(d.ntk, obj, i) {
          const auto id = static_cast<size_t>(Abc_ObjId(obj));
          if (id < d.node_sub.size() && !d.node_sub[id].is_invalid() && obj->pCopy != nullptr && obj->pCopy->pCopy != nullptr) {
            pairs.push_back({obj, obj->pCopy->pCopy, d.node_sub[id]});
          }
        }
      }
      Abc_NtkDelete(logic0);
      if (logic == nullptr) {
        continue;
      }
      Wire_load_scope wire_scope(base_.io_feedback ? base_.io_feedback->wire(d.name) : synth::Wire_load{}, d.name);
      table.install();
      Abc_FrameReplaceCurrentNetwork(frame, logic);
      const auto before   = time_ntk(R.scl, logic, wire_scope.enabled());
      const int  budget_i = static_cast<int>(std::floor(budget));
      const auto cmd = target > 0 ? std::format("upsize {1}-D {0}; dnsize {1}-D {0}", budget_i, wire_scope.enabled() ? "-c " : "")
                                  : std::string{};
      if (!cmd.empty() && Cmd_CommandExecute(frame, cmd.c_str()) != 0) {
        livehd::diag::warn("pass.abc", "boundary-resize", "internal")
            .msg("pass.abc boundary: ABC sizing failed on module '{}': {}", d.name, cmd)
            .emit();
        table.uninstall();
        continue;
      }
      logic = Abc_FrameReadNtk(frame);
      // Time the sized network and read the port times for the next round:
      // the arrival at each output's driver (without the port's own downstream
      // delay) and the departure at each input (with it).
      struct Boundary_measurement {
        bool   valid = false;
        float  delay = 0;
        double area  = 0;
      };
      auto measure = [&]() {
        Boundary_measurement measured;
        if (Abc_SclCheckNtk(logic, 0)) {
          auto* man      = Abc_SclManStart(R.scl, logic, wire_scope.enabled(), 1, budget, 0);
          // MaxDelay0 is clamped up to the target when the reverse pass runs;
          // the true worst arrival is the priority queue's head.
          measured       = {true, Abc_SclReadMaxDelay(man), static_cast<double>(man->SumArea0)};
          Abc_Obj_t* obj = nullptr;
          int        i   = 0;
          Abc_NtkForEachPo(logic, obj, i) {
            if (i < Abc_NtkPoNum(d.ntk)) {
              d.po_arr[static_cast<size_t>(i)] = Abc_SclObjTimeMax(man, Abc_ObjFanin0(obj));
            }
          }
          Abc_NtkForEachPi(logic, obj, i) {
            if (i < Abc_NtkPiNum(d.ntk)) {
              const auto* dp                    = Abc_SclObjDept(man, obj);
              d.pi_dept[static_cast<size_t>(i)] = std::max(dp->rise, dp->fall);
            }
          }
          Abc_SclManFree(man);
        }
        return measured;
      };
      auto after          = measure();
      bool growth_allowed = true;
      if (base_.io_feedback && base_.io_feedback->admit_physical_rewrite) {
        std::map<uint64_t, std::string> changes;
        for (auto& [nobj, lobj, sub] : pairs) {
          (void)nobj;
          auto*      gate = static_cast<Mio_Gate_t*>(lobj->pData);
          const auto cur  = sub.get_subnode_io();
          if (!gate || !cur || cur->get_name() == std::string_view{Mio_GateReadName(gate)}) {
            continue;
          }
          const auto& nd      = cell_desc_for(outlib, gate);
          const auto& inputs  = cur->get_input_pin_decls();
          const auto& outputs = cur->get_output_pin_decls();
          bool compatible = inputs.size() == nd.input_names.size() && outputs.size() == 1 && outputs.front().name == nd.output_name;
          for (size_t k = 0; compatible && k < inputs.size(); ++k) {
            compatible = inputs[k].name == nd.input_names[k] && inputs[k].port_id == static_cast<hhds::Port_id>(k + 1);
          }
          if (compatible) {
            changes.emplace(sub.get_debug_nid(), nd.name);
          }
        }
        growth_allowed = changes.empty() || base_.io_feedback->admit_physical_rewrite(*d.g, changes);
      }
      if (!growth_allowed || (base_.io_boundary_timing && before && after.valid && after.delay > before->first + 1e-4)) {
        for (auto& pair : pairs) {
          pair.obj->pData = pair.net_obj->pData;
        }
        after = measure();
      }
      table.uninstall();
      // write back
      uint64_t swapped = 0;
      for (auto& [nobj, lobj, sub] : pairs) {
        auto* gate = static_cast<Mio_Gate_t*>(lobj->pData);
        if (gate == nullptr) {
          continue;
        }
        nobj->pData = gate;  // keep the netlist in step for the neighbours' driver lookups
        auto cur    = sub.get_subnode_io();
        if (!cur || cur->get_name() == std::string_view{Mio_GateReadName(gate)}) {
          continue;
        }
        const auto& nd  = cell_desc_for(outlib, gate);
        // Same pins in the same order, or the Sub's existing pin ids would land
        // on the wrong ports.
        const auto& ind = cur->get_input_pin_decls();
        bool        ok  = ind.size() == nd.input_names.size();
        for (size_t k = 0; ok && k < ind.size(); ++k) {
          ok = ind[k].name == nd.input_names[k] && ind[k].port_id == static_cast<hhds::Port_id>(k + 1);
        }
        const auto& outd = cur->get_output_pin_decls();
        ok               = ok && outd.size() == 1 && outd.front().name == nd.output_name;
        if (!ok) {
          continue;
        }
        sub.set_subnode(nd.io);
        if (auto a = sub.attr(hhds::attrs::name); a.has()) {
          const std::string_view old = a.get();
          if (const auto us = old.find('_'); us != std::string_view::npos && old.starts_with("g")) {
            a.set(std::format("{}_{}", old.substr(0, us), nd.name));
          }
        }
        ++swapped;
      }
      resized += swapped;
      for (auto& q : design.rows) {
        if (q.module != d.name) {
          continue;
        }
        q.boundary_bits     = bits;
        q.boundary_resized += static_cast<int>(swapped);
        if (before && round == 0) {
          q.boundary_delay_pre = before->first;
          q.boundary_area_pre  = before->second;
        }
        if (after.valid) {
          q.delay    = after.delay;
          q.area     = after.area;
          q.delay_ps = true;
        }
        if (design.cache != nullptr) {
          design.cache->refresh_qor(d.name, q);  // the cached body is the refined one
        }
        break;
      }
      if (base_.verbose) {
        std::print(
            "[pass.abc] boundary round {}: module '{}': {} crossing bit(s), budget {:.0f} ps, {} -> {}, {} cell(s) re-sized\n",
            round,
            d.name,
            bits,
            budget,
            before ? std::format("{:.1f} ps / {:.2f}", before->first, before->second) : "untimed",
            after.valid ? std::format("{:.1f} ps / {:.2f}", after.delay, after.area) : "untimed",
            swapped);
      }
    }
    if (round + 1 == rounds) {
      break;
    }
    // Propagate the port times across the hierarchy for the next round.
    for (size_t di = 0; di < R.defs.size(); ++di) {
      auto& d = *R.defs[di];
      if (!d.imported) {
        continue;
      }
      for (int i = 0; i < Abc_NtkPiNum(d.ntk); ++i) {
        const auto& t   = d.pi[static_cast<size_t>(i)];
        float       arr = 0.0f;
        if (t.inst >= 0) {
          const auto& inst = d.insts[static_cast<size_t>(t.inst)];
          if (inst.idx >= 0) {
            auto& c  = *R.defs[static_cast<size_t>(inst.idx)];
            int   co = -1;
            for (size_t k = 0; k < c.out_names.size(); ++k) {
              if (c.out_names[k] == t.inst_port) {
                co = static_cast<int>(k);
                break;
              }
            }
            auto it = co >= 0 ? c.out_po.find({co, t.bit}) : c.out_po.end();
            if (it != c.out_po.end()) {
              arr = c.po_arr[static_cast<size_t>(it->second)];
            }
          }
        } else if (t.port >= 0) {
          for (const auto& [pi_idx, inst_idx] : R.parents[di]) {
            auto& p  = *R.defs[static_cast<size_t>(pi_idx)];
            auto  it = p.inst_in_po.find({inst_idx, d.in_names[static_cast<size_t>(t.port)], t.bit});
            if (it != p.inst_in_po.end()) {
              arr = std::max(arr, p.po_arr[static_cast<size_t>(it->second)]);
            }
          }
        }
        d.pi_arr[static_cast<size_t>(i)] = arr;
      }
      for (int i = 0; i < Abc_NtkPoNum(d.ntk); ++i) {
        const auto& t     = d.po[static_cast<size_t>(i)];
        float       delay = 0.0f;
        if (t.inst >= 0) {
          const auto& inst = d.insts[static_cast<size_t>(t.inst)];
          if (inst.idx >= 0) {
            auto& c  = *R.defs[static_cast<size_t>(inst.idx)];
            int   ci = -1;
            for (size_t k = 0; k < c.in_names.size(); ++k) {
              if (c.in_names[k] == t.inst_port) {
                ci = static_cast<int>(k);
                break;
              }
            }
            auto it = ci >= 0 ? c.in_pi.find({ci, t.bit}) : c.in_pi.end();
            if (it != c.in_pi.end()) {
              delay = c.pi_dept[static_cast<size_t>(it->second)];
            }
          }
        } else if (t.port >= 0) {
          for (const auto& [pi_idx, inst_idx] : R.parents[di]) {
            auto& p  = *R.defs[static_cast<size_t>(pi_idx)];
            auto  it = p.inst_out_pi.find({inst_idx, d.out_names[static_cast<size_t>(t.port)], t.bit});
            if (it != p.inst_out_pi.end()) {
              delay = std::max(delay, p.pi_dept[static_cast<size_t>(it->second)]);
            }
          }
        }
        d.po_delay[static_cast<size_t>(i)] = delay;
      }
    }
  }
  for (auto& d : R.defs) {
    if (d->ntk != nullptr) {
      Abc_NtkDelete(d->ntk);
      d->ntk = nullptr;
    }
  }
  std::print("pass.abc boundary: {} module(s) re-imported ({} cells), {} crossing bit(s), {} cell(s) re-sized{}\n",
             R.defs.size(),
             imported_cells,
             crossing,
             resized,
             R.unresolved_bits != 0 ? std::format(", {} unresolved bit(s)", R.unresolved_bits) : std::string{});
  return resized;
}

// Score occurrences, not definitions. Area includes each instantiated mapped
// cell. With a timing target, stitch a temporary ABC network across every
// combinational region boundary and time its actual fanout with Liberty NLDM.
// State outputs/inputs cut paths; the persistent graph is never flattened.
synth::Ware_score Abc_backend::score(hhds::GraphLibrary& outlib, std::string_view top, const synth::Design_ctx& design) {
  const float target = synth::ware_delay_target(base_.delay);
  const bool  timing = std::any_of(design.region_delay_targets.begin(), design.region_delay_targets.end(), [](const auto& kv) {
    return kv.second > 0;
  });
  if (!start_for_design(design) || (timing && (!scl_lib_ok_ || !scl_timing_ok_))) {
    return {};
  }
  // The measured process ceiling (lhd.ram_max_mb) is the only memory refusal.
  const uint64_t memory_entry  = cost::process_footprint_bytes();
  const uint64_t ceiling       = cost::configured_budget_bytes();
  const uint64_t budget        = ceiling > memory_entry ? ceiling - memory_entry : 0;  // headroom left at entry
  // Re-read per sample: the ceiling is the HOST-WIDE allowance, which shrinks while other lhd processes grow.
  const auto     within_budget = [&] {
    const uint64_t now = cost::configured_budget_bytes();
    return now == 0 || cost::process_footprint_bytes() < now;
  };
  uint64_t cells = 0;
  for (const auto& q : design.rows) {
    cells += static_cast<uint64_t>(std::max(q.gates, 0));
  }
  // ABC netlist objects plus per-occurrence DFS arrays. Admission is repeated
  // during import; this estimate avoids allocating an obviously overlarge score.
  if (ceiling && cells > budget / synth::kAbcImportNodeBytes) {
    std::print("[pass.abc] ware: QoR import estimate exceeds memory budget\n");
    return {};
  }
  auto*  frame = static_cast<Abc_Frame_t*>(pabc_);
  Refine R(*this, outlib);
  struct Cleanup {
    Refine& r;
    ~Cleanup() {
      for (auto& d : r.defs) {
        if (d->ntk) {
          Abc_NtkDelete(d->ntk);
        }
      }
    }
  } cleanup{R};
  R.frame       = frame;
  R.mio         = static_cast<Mio_Library_t*>(Abc_FrameReadLibGen());
  R.scl         = static_cast<SC_Lib*>(Abc_FrameReadLibScl());
  R.typical_cap = std::max(typical_cap_ff_, 0.0f);
  R.io_load     = base_.io_load >= 0.0f ? base_.io_load : R.typical_cap;
  R.drive_cell  = static_cast<SC_Cell*>(drive_cell_);
  R.pin_names = [this, &outlib](Mio_Gate_t* g) -> const std::vector<std::string>& { return cell_desc_for(outlib, g).input_names; };
  if (R.mio == nullptr) {
    return {};
  }
  for (const auto& c : design.dff_ladder) {
    R.dff_names.insert(c.name);
  }
  for (const auto* l : {&design.areset0_ladder, &design.areset1_ladder}) {
    for (const auto& c : *l) {
      R.dff_names.insert(c.name);
    }
  }
  if (design.dff.has_value()) {
    R.dff_names.insert(design.dff->name);
  }
  for (const auto& n : design.latch_cell_names) {
    R.dff_names.insert(n);  // a latch cell: a register-like boundary (d=1, q=3), never a gate
    R.latch_names.insert(n);
  }

  // 1. the defs reachable from top, children after parents does not matter:
  // every def is imported before any environment is read.
  std::vector<std::string> order{std::string{top}};
  R.def_idx.emplace(std::string{top}, 0);
  for (size_t i = 0; i < order.size(); ++i) {
    auto io = outlib.find_io(order[i]);
    auto g  = io ? io->get_graph() : nullptr;
    auto d  = std::make_unique<Imp_def>();
    d->name = order[i];
    d->g    = g.get();
    R.defs.push_back(std::move(d));
    if (!g) {
      return {};
    }
    for (auto n : g->body().nodes(hhds::Node_order::forward)) {
      if (gu::type_op_of(n) != Ntype_op::Sub) {
        continue;
      }
      auto cio = n.get_subnode_io();
      if (!cio) {
        continue;
      }
      const std::string cname{cio->get_name()};
      if (R.def_idx.contains(cname) || is_splitter_def(cname) || is_tie_def(cname) || R.dff_names.contains(cname)
          || Mio_LibraryReadGateByName(R.mio, const_cast<char*>(cname.c_str()), nullptr) != nullptr) {
        continue;
      }
      if (!cio->get_graph()) {
        continue;  // bodyless: external IP / memory model -- opaque
      }
      R.def_idx.emplace(cname, static_cast<int>(order.size()));
      order.push_back(cname);
    }
  }
  R.top = 0;
  // Graphs pinned for the duration (find_io/get_graph hand out shared_ptrs).
  std::vector<std::shared_ptr<hhds::Graph>> pinned;
  for (auto& d : R.defs) {
    if (auto io = outlib.find_io(d->name)) {
      pinned.push_back(io->get_graph());
    }
  }
  // 2. import

  for (auto& d : R.defs) {
    if (d->g == nullptr) {
      return {};
    }
    if (!within_budget()) {
      return {};
    }
    if (!import_def(R, *d)) {
      if (d->ntk != nullptr) {
        Abc_NtkDelete(d->ntk);
        d->ntk = nullptr;
      }
      d->imported = false;
      livehd::diag::warn("pass.abc", "boundary-import", "internal")
          .msg(
              "pass.abc boundary: module '{}' could not be re-imported for the exact boundary re-size; its neighbours keep the "
              "estimate",
              d->name)
          .emit();
      return {};
    }

    if (!d->depth_complete) {
      std::print("[pass.abc] ware: module '{}' has opaque combinational logic\n", d->name);
      return {};
    }
    d->pi_of_obj.assign(static_cast<size_t>(Abc_NtkObjNumMax(d->ntk)), -1);
    d->po_of_obj.assign(static_cast<size_t>(Abc_NtkObjNumMax(d->ntk)), -1);
    Abc_Obj_t* po = nullptr;
    int        i  = 0;
    Abc_NtkForEachPo(d->ntk, po, i) { d->po_of_obj[static_cast<size_t>(Abc_ObjId(po))] = i; }
    Abc_Obj_t* pi = nullptr;
    Abc_NtkForEachPi(d->ntk, pi, i) { d->pi_of_obj[static_cast<size_t>(Abc_ObjId(pi))] = i; }
  }
  // Instantiate contexts, not graph bodies. Sharing a definition must not
  // conflate two serial occurrences and create a false combinational cycle.
  struct Context {
    int                     def, parent = -1, instance = -1;
    std::vector<int>        children;
    std::vector<Abc_Obj_t*> mapped;
    std::vector<uint8_t>    state;
  };
  std::vector<Context> contexts;
  contexts.push_back({0, -1, -1, {}, {}, {}});
  for (size_t c = 0; c < contexts.size(); ++c) {
    if (!within_budget()) {
      return {};
    }
    auto& d = *R.defs[contexts[c].def];
    contexts[c].children.assign(d.insts.size(), -1);
    contexts[c].mapped.assign(Abc_NtkObjNumMax(d.ntk), nullptr);
    contexts[c].state.assign(Abc_NtkObjNumMax(d.ntk), 0);
    for (size_t i = 0; i < d.insts.size(); ++i) {
      if (d.insts[i].idx < 0) {
        continue;
      }
      // Recursive hierarchy is not a finite combinational depth problem.
      for (int p = static_cast<int>(c); p >= 0; p = contexts[p].parent) {
        if (contexts[p].def == d.insts[i].idx) {
          return {};
        }
      }
      const int child         = static_cast<int>(contexts.size());
      contexts[c].children[i] = child;
      contexts.push_back({d.insts[i].idx, static_cast<int>(c), static_cast<int>(i), {}, {}, {}});
    }
  }
  synth::Ware_score score;
  for (const auto& c : contexts) {
    Abc_Obj_t* obj = nullptr;
    int        i   = 0;
    Abc_NtkForEachNode(R.defs[c.def]->ntk, obj, i) { score.area += Mio_GateReadArea(static_cast<Mio_Gate_t*>(obj->pData)); }
  }
  if (!timing) {
    score.valid = R.unresolved_bits == 0;
    return score;
  }
  std::unique_ptr<Abc_Ntk_t, decltype(&Abc_NtkDelete)> flat(Abc_NtkAlloc(ABC_NTK_LOGIC, ABC_FUNC_MAP, 1), &Abc_NtkDelete);
  flat->pManFunc = R.mio;
  std::vector<int> owners;
  using Key     = std::pair<int, int>;  // occurrence context, ABC object id
  bool stitched = true;
  auto deps     = [&](Key key) {
    std::vector<Key> result;
    auto&            c   = contexts[key.first];
    auto&            d   = *R.defs[c.def];
    auto*            obj = Abc_NtkObj(d.ntk, key.second);
    if (Abc_ObjIsBo(obj)) {
      return result;  // a register launches a new path
    }
    if (Abc_ObjIsPi(obj)) {
      const auto& t = d.pi[d.pi_of_obj[key.second]];
      if (t.inst >= 0 && c.children[t.inst] >= 0) {
        const int cc    = c.children[t.inst];
        auto&     child = *R.defs[contexts[cc].def];
        auto      p     = std::find(child.out_names.begin(), child.out_names.end(), t.inst_port);
        if (p != child.out_names.end()) {
          auto it = child.out_po.find({static_cast<int>(p - child.out_names.begin()), t.bit});
          if (it != child.out_po.end()) {
            result.emplace_back(cc, Abc_ObjId(Abc_NtkPo(child.ntk, it->second)));
          }
        }
      } else if (t.port >= 0 && c.parent >= 0) {
        auto& parent = *R.defs[contexts[c.parent].def];
        auto  it     = parent.inst_in_po.find({c.instance, d.in_names[t.port], t.bit});
        if (it != parent.inst_in_po.end()) {
          result.emplace_back(c.parent, Abc_ObjId(Abc_NtkPo(parent.ntk, it->second)));
        }
      }
      if (((t.inst >= 0 && c.children[t.inst] >= 0) || (t.port >= 0 && c.parent >= 0)) && result.empty()) {
        stitched = false;
      }
      return result;
    }
    Abc_Obj_t* fi = nullptr;
    int        i  = 0;
    Abc_ObjForEachFanin(obj, fi, i) { result.emplace_back(key.first, Abc_ObjId(fi)); }
    return result;
  };
  struct Frame {
    Key              key;
    std::vector<Key> deps;
    size_t           next = 0;
  };
  size_t score_steps = 0;
  auto   evaluate    = [&](Key root) {
    std::vector<Frame> stack{
        {root, deps(root)}
    };
    while (!stack.empty()) {
      if ((++score_steps % 4096 == 0 && !within_budget()) || !stitched) {
        return false;
      }
      auto& f = stack.back();
      auto& c = contexts[f.key.first];
      if (c.state[f.key.second] == 2) {
        stack.pop_back();
        continue;
      }
      c.state[f.key.second] = 1;
      if (f.next < f.deps.size()) {
        auto  k  = f.deps[f.next];
        auto& dc = contexts[k.first];
        if (dc.state[k.second] == 1) {
          return false;
        }
        if (dc.state[k.second] == 0) {
          stack.push_back({k, deps(k)});
          continue;
        }
        ++f.next;
      } else {
        auto*      obj    = Abc_NtkObj(R.defs[c.def]->ntk, f.key.second);
        Abc_Obj_t* mapped = nullptr;
        if (Abc_ObjIsNode(obj)) {
          mapped        = Abc_NtkCreateNode(flat.get());
          mapped->pData = obj->pData;
          for (auto k : f.deps) {
            Abc_ObjAddFanin(mapped, contexts[k.first].mapped[k.second]);
          }
          owners.resize(Abc_NtkObjNumMax(flat.get()), -1);
          owners[Abc_ObjId(mapped)] = c.def;
        } else if (f.deps.size() == 1) {
          auto k = f.deps.front();
          mapped = contexts[k.first].mapped[k.second];
        } else if (f.deps.empty() && (Abc_ObjIsPi(obj) || Abc_ObjIsBo(obj))) {
          mapped = Abc_NtkCreatePi(flat.get());
        } else {
          return false;  // no guessed values for unresolved wiring
        }
        c.mapped[f.key.second] = mapped;
        c.state[f.key.second]  = 2;
        stack.pop_back();
      }
    }
    return true;
  };
  std::vector<Key> endpoints;
  for (size_t c = 0; c < contexts.size(); ++c) {
    auto&      d   = *R.defs[contexts[c].def];
    Abc_Obj_t* obj = nullptr;
    int        i   = 0;
    Abc_NtkForEachPo(d.ntk, obj, i) {
      const auto& t = d.po[i];
      if ((c == 0 && t.port >= 0) || (t.port < 0 && (t.inst < 0 || contexts[c].children[t.inst] < 0))) {
        endpoints.emplace_back(static_cast<int>(c), Abc_ObjId(obj));
      }
    }
    Abc_NtkForEachCo(d.ntk, obj, i) {
      if (Abc_ObjIsBi(obj)) {
        endpoints.emplace_back(static_cast<int>(c), Abc_ObjId(obj));
      }
    }
  }
  // Include cells outside endpoint cones too: their pin capacitance still
  // loads a shared driver in the actual mapped design.
  for (size_t c = 0; c < contexts.size(); ++c) {
    if (!within_budget()) {
      return {};
    }
    Abc_Obj_t* obj = nullptr;
    int        i   = 0;
    Abc_NtkForEachNode(R.defs[contexts[c].def]->ntk, obj, i) {
      if (!evaluate({static_cast<int>(c), Abc_ObjId(obj)})) {
        return {};
      }
    }
  }
  for (auto k : endpoints) {
    if (!evaluate(k)) {
      std::print("[pass.abc] ware: cyclic or unresolved stitched timing input\n");
      return {};
    }
    auto* po = Abc_NtkCreatePo(flat.get());
    Abc_ObjAddFanin(po, contexts[k.first].mapped[k.second]);
  }
  // Import also retains dangling mapped cells (often unused constants).
  // SCL requires a fanout on every node. Give only those nodes an unloaded
  // artificial sink; it is excluded from endpoint scoring. Keeping them
  // preserves their real input capacitance on any shared upstream driver.
  Abc_Obj_t*              dangling   = nullptr;
  int                     dangling_i = 0;
  std::vector<Abc_Obj_t*> unloaded;
  Abc_NtkForEachNode(flat.get(), dangling, dangling_i) {
    if (Abc_ObjFanoutNum(dangling) == 0) {
      unloaded.push_back(dangling);
    }
  }
  for (auto* node : unloaded) {
    Abc_ObjAddFanin(Abc_NtkCreatePo(flat.get()), node);
  }
  if (endpoints.empty() || !within_budget() || !Abc_SclCheckNtk(flat.get(), 0)) {
    return {};
  }
  Boundary_table table(Abc_NtkPiNum(flat.get()), Abc_NtkPoNum(flat.get()));
  for (int i = 0; i < Abc_NtkPiNum(flat.get()); ++i) {
    table.set_pi(i, R.drive_cell, 0.0f);
  }
  for (size_t i = 0; i < endpoints.size(); ++i) {
    auto       k       = endpoints[i];
    auto&      d       = *R.defs[contexts[k.first].def];
    const int  po      = d.po_of_obj[k.second];
    const bool primary = k.first == 0 && po >= 0 && d.po[po].port >= 0;
    table.set_po(i, primary ? R.io_load : R.typical_cap, 0.0f);
  }
  for (size_t i = endpoints.size(); i < static_cast<size_t>(Abc_NtkPoNum(flat.get())); ++i) {
    table.set_po(i, 0.0f, 0.0f);
  }
  table.install();
  auto*      man   = Abc_SclManStart(R.scl, flat.get(), 0, 1, 0.0f, 0);
  float      worst = 0.0f;
  Abc_Obj_t* obj   = nullptr;
  int        i     = 0;
  Abc_NtkForEachPo(flat.get(), obj, i) {
    if (static_cast<size_t>(i) < endpoints.size()) {
      const float delay = Abc_SclObjTimeMax(man, obj);
      score.delays.push_back(delay);
      worst = std::max(worst, delay);
    }
  }
  // Explore every violating path. If timing already meets the target, retain
  // the worst paths as candidates for further speed improvement.
  const float required = std::min(target, worst);
  Abc_NtkForEachNode(flat.get(), obj, i) {
    const int owner = owners[Abc_ObjId(obj)];
    if (owner >= 0) {
      auto& delay = score.region_path_delay[R.defs[owner]->name];
      delay       = std::max(delay, worst - Abc_SclObjGetSlack(man, obj, worst));
    }
    if (owner >= 0 && Abc_SclObjGetSlack(man, obj, required) <= 0.001f) {
      score.critical_regions.insert(R.defs[owner]->name);
    }
  }
  Abc_SclManFree(man);
  std::sort(score.delays.begin(), score.delays.end(), std::greater<float>{});
  score.valid = R.unresolved_bits == 0;
  if (!score.valid) {
    std::print("[pass.abc] ware: {} unresolved imported bits\n", R.unresolved_bits);
  }
  return score;
}

namespace {
std::string io_bit(const std::string& name, int bit) { return std::format("{}[{}]", name, bit); }
std::string pin_decl(hhds::Pin_class pin, bool input, int bit = -1) {
  auto node = pin.get_master_node();
  if (auto io = node.get_subnode_io()) {
    for (const auto& d : input ? io->get_input_pin_decls() : io->get_output_pin_decls()) {
      if (d.port_id == pin.get_port_id()) {
        return d.bits > 1 && bit >= 0 ? io_bit(d.name, bit) : d.name;
      }
    }
  }
  return std::string(pin.get_pin_name());
}
// The importer cuts at every state/memory boundary; CEC therefore proves the
// complete combinational relation while clock/reset/state instances stay exact.
bool write_io_body(hhds::Graph& source, const Imp_def& imported, const synth::Cell_netlist& net, const synth::Cell_library& cells,
                   const synth::Io_store::Rewrite_admission& admit) {
  if (!net.latches.empty() || net.sources.size() != imported.pi_leaves.size() || net.outputs.size() != imported.po_sinks.size()) {
    throw std::runtime_error("resynthesis changed the mapped region boundary");
  }
  hhds::GraphLibrary    scratch;
  auto*                 source_library = source.get_io()->get_library();
  std::set<std::string> copied;
  const auto            copy = [&](auto&& self, hhds::Graph& graph) -> void {
    const std::string name(graph.get_name());
    if (!copied.insert(name).second) {
      return;
    }
    for (auto n : graph.body().nodes()) {
      if (auto io = n.get_subnode_io()) {
        if (auto child = io->get_graph()) {
          self(self, *child);
        } else {
          partition::resolve_or_clone_subdef(&scratch, n);
        }
      }
    }
    if (!scratch.copy_from(*source_library, name)) {
      throw std::runtime_error("cannot snapshot mapped region");
    }
  };
  copy(copy, source);
  auto                          graph = scratch.find_io(source.get_name())->get_graph();
  std::vector<hhds::Node_class> remove;
  std::set<uint64_t>            mapped_nodes;
  for (auto n : imported.node_sub) {
    if (!n.is_invalid()) {
      mapped_nodes.insert(n.get_debug_nid());
    }
  }
  for (auto n : graph->body().nodes()) {
    const auto op = gu::type_op_of(n);
    const auto io = n.get_subnode_io();
    if (!gu::is_builtin_node(n)
        && (mapped_nodes.contains(n.get_debug_nid()) || Ntype::is_pin_trackable(op)
            || (io && (is_splitter_def(io->get_name()) || is_tie_def(io->get_name()))))) {
      remove.push_back(n);
    }
  }
  std::vector<hhds::Pin_class> signals(net.signals.size());
  const auto                   aliases = net.boundary_buffer_aliases(cells);
  const auto resolve = [&](uint32_t signal) {
    while (aliases.at(signal) != synth::Cell_netlist::kNone) {
      signal = aliases[signal];
    }
    return signals.at(signal);
  };
  for (size_t i = 0; i < net.sources.size(); ++i) {
    auto [pin, bit] = imported.pi_leaves[i];
    auto local      = graph->get_pin(pin.get_class_index());
    if (gu::bits_of(local) > 1 || bit > 0) {
      // Keep remapped netlists structural: this is a bit selection, not an
      // arithmetic shift. The structural Verilog emitter recognizes Get_mask.
      auto select = gu::create_get_mask(*graph, local, bit);
      local       = select.create_driver_pin(0);
      gu::set_bits(local, 1);
      gu::set_unsign(local);
    }
    signals[net.sources[i]] = local;
  }
  const auto            region = source.get_input_node().attr(livehd::attrs::synth_region_id);
  const auto            color  = gu::node_color_of(source.get_input_node());
  std::set<std::string> existing_names, kept_names, blocks, groups;
  std::set<uint64_t>    removed_ids;
  for (auto node : remove) {
    removed_ids.insert(node.get_debug_nid());
  }
  for (auto node : graph->body().nodes()) {
    existing_names.emplace(node.get_name());
    if (!removed_ids.contains(node.get_debug_nid())) {
      kept_names.emplace(node.get_name());
    }
    if (mapped_nodes.contains(node.get_debug_nid())) {
      if (gu::Color_group::has(node)) {
        groups.emplace(gu::Color_group::text(node));
      }
      if (gu::Placement_block::has(node)) {
        blocks.emplace(gu::Placement_block::text(node));
      }
    }
  }
  std::vector<std::string>      final_names(net.cells.size());
  // Create every output before wiring: mapped ABC node IDs need not be sorted.
  std::vector<hhds::Node_class> new_nodes;
  for (size_t i = 0; i < net.cells.size(); ++i) {
    const auto& c    = net.cells[i];
    const auto& type = cells.type(c.type);
    if (c.fanins.empty()) {
      // Mio constants are mapping primitives, not physical Liberty cells.
      signals[c.output] = gu::create_const(*graph, *Dlop::create_integer(type.truth != 0 ? 1 : 0));
      new_nodes.push_back({});
      continue;
    }
    if (aliases[c.output] != synth::Cell_netlist::kNone) {
      new_nodes.push_back({});
      continue;
    }
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(synth::declare_cell(scratch, type).io);
    auto temporary = std::format("__io_tmp_{}", n.get_debug_nid());
    while (existing_names.contains(temporary)) {
      temporary += '_';
    }
    n.set_name(temporary);
    existing_names.insert(temporary);
    auto canonical = std::format("__io_g{}_{}", i, type.name);
    while (kept_names.contains(canonical)) {
      canonical += '_';
    }
    kept_names.insert(canonical);
    final_names[i] = std::move(canonical);
    n.attr(livehd::attrs::color).set(color);
    if (region.has()) {
      n.attr(livehd::attrs::synth_region_id).set(region.get());
    }
    if (groups.size() == 1) {
      gu::Color_group::set(n, *groups.begin());  // one text for the whole region: the table has one entry
    }
    if (blocks.size() == 1) {
      gu::Placement_block::set(n, *blocks.begin());
    }
    signals[c.output] = n.create_driver_pin(type.output);
    gu::set_bits(signals[c.output], 1);
    new_nodes.push_back(n);
  }
  for (size_t i = 0; i < net.cells.size(); ++i) {
    const auto& c    = net.cells[i];
    const auto& type = cells.type(c.type);
    if (new_nodes[i].is_invalid()) {
      continue;
    }
    for (size_t k = 0; k < c.fanins.size(); ++k) {
      new_nodes[i].create_sink_pin(type.inputs[k]).connect_driver(resolve(c.fanins[k]));
    }
  }
  const auto pin_less = [](hhds::Pin_class a, hhds::Pin_class b) { return a.get_debug_pid() < b.get_debug_pid(); };
  std::map<hhds::Pin_class, std::vector<hhds::Pin_class>, decltype(pin_less)> outputs(pin_less);
  for (size_t i = 0; i < imported.po_sinks.size(); ++i) {
    auto [target, bit] = imported.po_sinks[i];
    if (target.is_invalid()) {
      continue;
    }
    auto& bits = outputs[graph->get_pin(target.get_class_index())];
    bits.resize(std::max<size_t>(bits.size(), bit + 1));
    bits[bit] = resolve(net.outputs[i]);
  }
  for (auto& [sink, bits] : outputs) {
    for (const auto& bit : bits) {
      if (bit.is_invalid()) {
        throw std::runtime_error("incomplete resynthesized port bus");
      }
    }
    hhds::Pin_class driver = bits.front();
    if (bits.size() > 1) {
      auto       concat = gu::create_typed_node(*graph, Ntype_op::Concat);
      const auto one    = gu::create_const(*graph, *Dlop::create_integer(1));
      for (size_t b = 0; b < bits.size(); ++b) {
        const auto pid = static_cast<hhds::Port_id>(2 * (bits.size() - 1 - b));
        bits[b].connect_sink(concat.create_sink_pin(pid));
        one.connect_sink(concat.create_sink_pin(pid + 1));
      }
      driver = concat.create_driver_pin(0);
      gu::set_bits(driver, bits.size());
      gu::set_unsign(driver);
    }
    auto old = sink.get_driver_pin();
    if (!old.is_invalid()) {
      sink.del_sink(old);
    }
    sink.connect_driver(driver);
  }
  for (auto node : remove) {
    node.del_node();
  }
  for (size_t i = 0; i < new_nodes.size(); ++i) {
    if (!new_nodes[i].is_invalid()) {
      new_nodes[i].set_name(final_names[i]);
    }
  }
  graph->commit();
  if (admit && !admit(*graph, {})) {
    return false;
  }
  for (auto n : graph->body().nodes()) {
    if (n.get_subnode_io()) {
      partition::resolve_or_clone_subdef(source_library, n);
    }
  }
  if (!source_library->replace_body_from(source.get_name(), *graph)) {
    throw std::runtime_error("cannot publish resynthesized region");
  }
  return true;
}
}  // namespace

synth::Io_decision Abc_backend::io_region(hhds::Graph& graph, const synth::Io_environment& env, const synth::Io_environment& used,
                                          double period, double percent, bool apply, bool bindings_only) {
  synth::Io_decision result;
  result.module                = std::string(graph.get_name());
  const auto             start = std::chrono::steady_clock::now();
  partition::Region_body rb;
  rb.module_name = result.module;
  synth::Region_ctx context(rb, base_);
  // Placement feedback uses the actual SDC period, not the aggressive hint
  // used by initial synthesis. Ask for ten percent headroom on every remap.
  context.budget             = .9 * period;
  result.required_period_ps  = period;
  result.requested_period_ps = context.budget;
  context.timing_requested   = true;
  for (auto node : graph.body().nodes()) {
    (void)node;
    ++context.input_ge;
  }
  const auto mapping       = base_.io_feedback ? base_.io_feedback->mappings.find(result.module)
                                               : std::map<std::string, synth::Io_store::Mapping>::const_iterator{};
  const bool known_mapping = base_.io_feedback && mapping != base_.io_feedback->mappings.end();
  const auto identity      = !bindings_only && base_.io_feedback ? synth::mapped_identity(graph) : std::string{};
  const bool target_failed
      = !identity.empty() && base_.io_feedback->target_failed(result.module, identity, std::numeric_limits<double>::min());
  const bool        target_covered = !identity.empty() && base_.io_feedback->target_covered(result.module, identity, period, env);
  const std::string skip_reason    = target_failed ? "previous synthesis missed target" : "within previous synthesis margin";
  if ((target_failed || target_covered) && apply) {
    result.decision = skip_reason;
    result.seconds  = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return result;
  }
  auto scope = region_scope();
  (void)plan(context);
  if (known_mapping) {
    region_.flow     = mapping->second.flow;
    tool_owned_flow_ = !mapping->second.custom;
  }
  if (this->start(context) == synth::Region_backend::Start::failed || !scl_lib_ok_ || !scl_timing_ok_) {
    result.decision = "no SCL timing library";
    return result;
  }
  auto*  frame = static_cast<Abc_Frame_t*>(pabc_);
  Refine imported(*this, *graph.get_io()->get_library());
  imported.mio       = static_cast<Mio_Library_t*>(Abc_FrameReadLibGen());
  imported.scl       = static_cast<SC_Lib*>(Abc_FrameReadLibScl());
  imported.pin_names = [this, &graph](Mio_Gate_t* gate) -> const std::vector<std::string>& {
    return cell_desc_for(*graph.get_io()->get_library(), gate).input_names;
  };
  Imp_def d;
  d.name               = result.module;
  d.g                  = &graph;
  d.combinational_cuts = true;
  if (!import_def(imported, d)) {
    if (d.ntk) {
      Abc_NtkDelete(d.ntk);
    }
    result.decision = "mapped import unavailable";
    return result;
  }
  const auto free_network = [](Abc_Ntk_t* n) {
    if (n) {
      Abc_NtkDelete(n);
    }
  };
  std::unique_ptr<Abc_Ntk_t, decltype(free_network)> netlist(d.ntk, free_network);
  std::map<Abc_Obj_t*, int>                          pi_index;
  for (int i = 0; i < Abc_NtkPiNum(d.ntk); ++i) {
    pi_index[Abc_NtkPi(d.ntk, i)] = i;
  }
  const auto input_binding = [&](Abc_Obj_t* net, hhds::Pin_class sink, int bit = 0) {
    auto*      driver = Abc_ObjFanin0(net);
    const auto found  = pi_index.find(driver);
    if (found == pi_index.end()) {
      return;
    }
    const auto& term = d.pi[found->second];
    if (term.port >= 0 && !sink.is_invalid()) {
      result.bindings.push_back({io_bit(d.in_names[term.port], term.bit),
                                 std::string(sink.get_master_node().get_name()),
                                 pin_decl(sink, true, bit),
                                 true});
    }
  };
  Abc_Obj_t* object = nullptr;
  int        index  = 0;
  Abc_NtkForEachNode(d.ntk, object, index) {
    if (size_t(Abc_ObjId(object)) >= d.node_sub.size() || d.node_sub[Abc_ObjId(object)].is_invalid()) {
      continue;
    }
    auto        node  = d.node_sub[Abc_ObjId(object)];
    const auto& names = imported.pin_names(static_cast<Mio_Gate_t*>(object->pData));
    for (size_t k = 0; k < names.size(); ++k) {
      input_binding(Abc_ObjFanin(object, k), node.get_sink_pin(names[k]));
    }
  }
  for (int i = 0; i < Abc_NtkPoNum(d.ntk); ++i) {
    auto* net = Abc_ObjFanin0(Abc_NtkPo(d.ntk, i));
    input_binding(net, d.po_sinks[i].first, d.po_sinks[i].second);
    const auto& term = d.po[i];
    if (term.port < 0) {
      continue;
    }
    auto*           driver = Abc_ObjFanin0(net);
    hhds::Pin_class pin;
    int             bit = 0;
    const auto      id  = size_t(Abc_ObjId(driver));
    if (id < d.node_sub.size() && !d.node_sub[id].is_invalid()) {
      auto       n  = d.node_sub[id];
      const auto io = n.get_subnode_io();
      pin           = n.get_driver_pin(io->get_output_pin_decls().front().port_id);
    } else if (const auto it = pi_index.find(driver); it != pi_index.end()) {
      pin = d.pi_leaves[it->second].first;
      bit = d.pi_leaves[it->second].second;
    }
    if (!pin.is_invalid() && !pin.get_master_node().is_input_node()) {
      result.bindings.push_back({io_bit(d.out_names[term.port], term.bit),
                                 std::string(pin.get_master_node().get_name()),
                                 pin_decl(pin, false, bit),
                                 false});
    }
  }
  if (bindings_only) {
    return result;
  }
  auto* converted = io_logic(d.ntk);
  if (!converted) {
    result.decision = "mapped logic conversion unavailable";
    return result;
  }
  std::unique_ptr<Abc_Ntk_t, decltype(free_network)> logic0(converted, free_network);
  auto*                                              logic = Abc_NtkDupDfs(converted);
  if (!logic) {
    result.decision = "mapped logic ordering unavailable";
    return result;
  }
  Boundary_table table(Abc_NtkPiNum(logic), Abc_NtkPoNum(logic));
  for (int i = 0; i < Abc_NtkPiNum(logic); ++i) {
    const auto& term = d.pi[i];
    const auto  key  = term.port >= 0 ? io_bit(d.in_names[term.port], term.bit) : std::string{};
    const auto  it   = env.inputs.find(key);
    table.set_pi(i, drive_cell_, it == env.inputs.end() ? 0 : std::max(0., it->second));
  }
  for (int i = 0; i < Abc_NtkPoNum(logic); ++i) {
    const auto& term = d.po[i];
    const auto  key  = term.port >= 0 ? io_bit(d.out_names[term.port], term.bit) : std::string{};
    const auto  it   = env.required.find(key);
    table.set_po(i, std::max(typical_cap_ff_, 0.f), it == env.required.end() ? 0 : std::max(0., period - it->second));
  }
  table.install();
  Abc_FrameReplaceCurrentNetwork(frame, logic);
  if (!Abc_SclCheckNtk(logic, 0)) {
    result.decision = "SCL network unavailable";
    return result;
  }
  const auto no_wire = time_ntk(imported.scl, logic);
  if (!no_wire) {
    result.decision = "SCL network unavailable";
    return result;
  }
  result.no_wire_delay_ps = no_wire->first;
  Wire_load_scope wire(env.wire, result.module);
  auto*           timing = Abc_SclManStart(imported.scl, logic, wire.enabled(), 1, context.budget, 0);
  result.checked         = true;
  result.wire_delay_ps   = Abc_SclReadMaxDelay(timing);
  result.area            = timing->SumArea0;
  result.gates           = d.cells;
  result.slack_before_ps = period - result.wire_delay_ps;
  result.slack_after_ps  = result.slack_before_ps;
  // Arrival + departure identifies every near-critical boundary bit, avoiding
  // an unrelated port delta triggering a resynthesis of this color.
  const auto threshold   = period * percent / 100;
  for (int i = 0; i < Abc_NtkPiNum(logic); ++i) {
    const auto& term = d.pi[i];
    if (term.port < 0) {
      continue;
    }
    const auto key     = io_bit(d.in_names[term.port], term.bit);
    const auto current = env.inputs.find(key);
    if (current == env.inputs.end()) {
      continue;
    }
    const auto   old   = used.inputs.find(key);
    const double delta = current->second - (old == used.inputs.end() ? 0 : old->second);
    const auto   slack = Abc_SclObjGetSlack(timing, Abc_NtkPi(logic, i), period);
    if ((env.critical_ports ? env.critical_ports->inputs.contains(key) : slack <= threshold) && delta > result.delta_ps) {
      result.delta_ps = delta;
      result.input    = key;
    }
  }
  for (int i = 0; i < Abc_NtkPoNum(logic); ++i) {
    const auto& term = d.po[i];
    if (term.port < 0) {
      continue;
    }
    const auto key     = io_bit(d.out_names[term.port], term.bit);
    const auto current = env.required.find(key);
    if (current == env.required.end()) {
      continue;
    }
    const auto   old   = used.required.find(key);
    const double delta = (old == used.required.end() ? period : old->second) - current->second;
    const auto   slack = period - Abc_SclObjTimeMax(timing, Abc_NtkPo(logic, i));
    if ((env.critical_ports ? env.critical_ports->outputs.contains(key) : slack <= threshold) && delta > result.delta_ps) {
      result.delta_ps = delta;
      result.output   = key;
    }
  }
  Abc_SclManFree(timing);
  result.fired    = env.critical_ports ? percent > 0 && result.delta_ps > threshold
                                       : synth::io_trigger(result.slack_before_ps, result.delta_ps, period, percent);
  result.decision = result.fired ? "would resynthesize" : "not critical or no tightening";
  if (target_failed || target_covered) {
    result.fired    = false;
    result.decision = skip_reason;
  }
  if (result.fired && apply && d.depth_complete) {
    std::unique_ptr<Abc_Ntk_t, decltype(free_network)> before(Abc_NtkDup(logic), free_network);
    Flow_plan                                          flow;
    flow.flow                   = comb_flow();
    flow.budget                 = context.budget;
    flow.ladder                 = tool_owned_flow_;
    flow.wire_loads             = wire.enabled();
    flow.annotate_wire_commands = tool_owned_flow_;
    flow.size_to_budget         = std::format("upsize {}; dnsize {}", budget_flag_, budget_flag_);
    const auto admission = [](std::string_view) {  // the host-wide allowance, re-read per sample
      const auto ceiling = cost::configured_budget_bytes();
      return ceiling == 0 || cost::process_footprint_bytes() <= ceiling;
    };
    const auto mapped        = execute_flow(frame, flow, admission);
    auto*      candidate     = Abc_FrameReadNtk(frame);
    const auto after         = physical_flow_qor(candidate, wire.enabled());
    const bool missed_target = mapped.status == Flow_status::completed && after && after->first > context.budget + 1e-4;
    if (mapped.status != Flow_status::completed || !after || !admission("complete")) {
      result.decision = "mapping refused";
    } else if (after->first >= result.wire_delay_ps - 1e-4) {
      result.decision = "no gain";
    } else {
      // Bounded combinational CEC, matching effort=test; unproven trials stay old.
      std::unique_ptr<Abc_Ntk_t, decltype(free_network)> a(Abc_NtkStrash(before.get(), 0, 1, 0), free_network);
      std::unique_ptr<Abc_Ntk_t, decltype(free_network)> proof_candidate(Abc_NtkDup(candidate), free_network);
      std::unique_ptr<Abc_Ntk_t, decltype(free_network)> b(Abc_NtkStrash(proof_candidate.get(), 0, 1, 0), free_network);
      if (!a || !b || Abc_NtkDarCec(a.get(), b.get(), 1000, 0, 0) != 1) {
        result.decision = "CEC unproven; retained original";
      } else {
        std::unique_ptr<Abc_Ntk_t, decltype(free_network)> mapped_net(Abc_NtkToNetlist(candidate), free_network);
        auto cells = mapped_net ? abc_to_cells(mapped_net.get(), gate_type_, graph.get_name()) : std::nullopt;
        if (!cells) {
          result.decision = "readback unavailable";
        } else {
          if (!write_io_body(
                  graph,
                  d,
                  *cells,
                  cell_library_,
                  base_.io_feedback ? base_.io_feedback->admit_physical_rewrite : synth::Io_store::Rewrite_admission{})) {
            result.decision = "physical growth budget exceeded";
          } else {
            result.accepted       = true;
            result.slack_after_ps = period - after->first;
            result.decision       = "accepted";
            result.area           = after->second;
            result.gates          = cells->cells.size();
          }
        }
      }
    }
    if (missed_target && base_.io_feedback) {
      // Remember completed attempts even when the candidate was rejected.
      // Accepted rewrites attach the failure to the body actually published.
      base_.io_feedback->failed_target(result.module, synth::mapped_identity(graph), context.budget);
    } else if (result.accepted && base_.io_feedback) {
      base_.io_feedback->covered_target(result.module, synth::mapped_identity(graph), period, context.budget, env);
    }
  } else if (result.fired && apply) {
    result.decision = "unsupported native cut; retained original";
  }
  result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  return result;
}

}  // namespace livehd::abc
