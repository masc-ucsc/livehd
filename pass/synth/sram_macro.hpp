// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "hhds/graph.hpp"

namespace livehd::physical {
class Signal_metal_rules;
}

namespace livehd::synth {

// synth.memory=sram: an inferred memory kept native (see build_memory_modules) becomes a generated SRAM
// macro instead of a `cgen_memory_*` RTL instance, whatever its port count: the module that
// enclosed the memory is replaced by a body-less cell with the same pins, and a Liberty and a LEF
// view of it are generated for the timers and the placer, exactly as for an explicit fakeram cell.
//
// The macro is the memory, not a model of it: reads are combinational from the address when the
// memory's read port is asynchronous (the registered output the source puts after it stays a
// flop) and clocked when the port is synchronous; a write lands on the clock edge, per `wensize`
// lane. Same-edge write/write and write/read collisions are the macro's contract, as for every
// SRAM macro, so a memory whose forwarding matrix is not all zero stays native.
//
// The physical model is analytic, in the manner of bsg_fakeram: constant access/setup/hold
// times, area proportional to the bits and to the port count, pins spread over the four edges.
// The timing, area and electrical numbers are multiples of the Liberty's technology proxy
// (scale_to_technology, which `lhd synth` always applies).
struct Sram_tech {
  double um2_per_bit = 0.49;  // macro area per stored bit
  double port_growth = 0.25;  // extra area per port beyond two, as a fraction
  double aspect = 1.5;        // height / width the macro aims for
  double min_dim_um = 6.221;
  double snap_w_um = 0.19;
  double snap_h_um = 1.4;
  double lr_pitch_um = 0.048;  // pin pitch on the left/right edges
  double tb_pitch_um = 0.036;
  double lr_len_um = 0.072;
  double lr_width_um = 0.024;
  double tb_len_um = 0.054;
  double tb_width_um = 0.018;
  std::string lr_layer = "M4";
  std::string tb_layer = "M3";
  std::string supply_layer = "M4";
  bool supply_vertical = false;                                    // rails along the supply layer's preferred direction (they cross the grid above)
  std::vector<std::string> obs_layers = {"M1", "M2", "M3", "M4"};  // blocked over the whole macro body
  double supply_width_um = 0.096;
  double supply_pitch_um = 0.768;
  double supply_inset_um = 0.216;
  int64_t dbu = 1000;
  int64_t grid = 1;  // manufacturing grid in DBU
  std::shared_ptr<const physical::Signal_metal_rules> metal;
  double clk_to_q_ns = 0.218;  // a clocked read; also an address-to-data delay for an asynchronous one
  double setup_ns = 0.05;
  double hold_ns = 0.05;
  double min_period_ns = 0.157;
  double pin_cap_pf = 0.005;
  double clk_cap_pf = 0.025;
  double voltage = 0.7;
  uint64_t min_bits = 0;  // a memory with fewer bits stays for the caller (flops or native)
};

// Scale area, delay and pin capacitances from the smallest inverter and its FO4 delay (liberty::tech_proxy).
struct Sram_proxy_ratios {
  static constexpr double area_not_per_bit = 11;  // NOT areas per stored bit
  static constexpr double access_fo4 = 18;
  static constexpr double setup_fo4 = 4;
  static constexpr double hold_fo4 = 4;
  static constexpr double min_period_fo4 = 13;
  static constexpr double pin_cin = 7;  // NOT input capacitances per data/address pin
  static constexpr double clk_cin = 36;
};
// Set every proxy-derived field of `tech` from the Liberty's NOT (area in Liberty area units, FO4 in
// ps, C_in in fF) and nom_voltage. A non-positive fo4_ps/cin_ff leaves the timing/capacitance
// fields as they are (the caller says why); geometry (pitches, layers, snaps) is not touched.
void scale_to_technology(Sram_tech& tech, double not_area, double fo4_ps, double cin_ff, std::optional<double> voltage);

// Why no generated macro can realize `mem` (forwarding between ports, power-on contents, a
// whole-array update/reset or read, a loader image, an unknown size), or empty when one can.
// `drop_contents` (synth.drop_init) allows power-on contents in an array the design writes. A ROM keeps them.
[[nodiscard]] std::string sram_macro_refusal(const hhds::Node_class& mem, bool drop_contents = false);

// Remove the power-on contents of `mem` if nothing else keeps it from being a macro. False if they stay.
bool drop_contents_for_macro(const hhds::Node_class& mem);

// Check on the source graph, before the mapper can lower a large unsupported array.
[[nodiscard]] std::string check_sram_arrays(const hhds::Graph& graph, uint64_t min_bits, bool drop_contents = false);

struct Sram_macro {
  std::string name;
  uint64_t bits = 0, size = 0;
  int read_ports = 0, write_ports = 0;
  double width_um = 0, height_um = 0;
  // The runtime ports that can require a rising edge. Empty if the clock cannot be gated.
  std::vector<std::string> clock_enables;
};

struct Sram_result {
  std::vector<Sram_macro> macros;
  std::vector<std::pair<std::string, std::string>> kept;       // module, why it stayed a native instance
  std::vector<std::pair<std::string, std::string>> liberties;  // macro name, its library group (one file each: OpenSTA reads one library per file)
  std::string lef;
};

// Give every memory of `graphs` that becomes a macro a module of its own, and append the modules to `graphs`. Returns the memories
// that stay a node of their graph, with the reason.
std::vector<std::pair<std::string, std::string>> enclose_memories(std::vector<std::shared_ptr<hhds::Graph>>& graphs, uint64_t min_bits);

// Convert every native memory module (attrs::memory_module) in `graphs` and drop its body.
// The caller owns writing result.liberty / result.lef and handing them to the timers and the placer.
[[nodiscard]] Sram_result macro_memories(const std::vector<std::shared_ptr<hhds::Graph>>& graphs, const Sram_tech& tech);

// Module name and Liberty view of the macros that macro_memories would make of the memory modules in `graphs`, to time a netlist
// that still has their bodies. Changes nothing.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> memory_views(const std::vector<std::shared_ptr<hhds::Graph>>& graphs, const Sram_tech& tech);

}  // namespace livehd::synth
