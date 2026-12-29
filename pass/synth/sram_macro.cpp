// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sram_macro.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

#include "diag.hpp"
#include "graph/attrs.hpp"
#include "graph/cell.hpp"
#include "memory_module.hpp"
#include "node_util.hpp"
#include "sram_layout.hpp"
#include "synth_policy.hpp"

namespace gu = livehd::graph_util;

namespace livehd::synth {
namespace {

struct Pin {
  std::string name;
  hhds::Port_id id = 0;
  uint32_t bits = 1;
  bool unsign = true;
  bool input = true;
};

// What the enclosing module's Memory says; absent fields keep the values of a plain 1R1W array.
struct Shape {
  uint64_t bits = 0, size = 0, wensize = 1;
  std::vector<bool> read_sync;  // per read port, in port order
  int writes = 0;
  bool gateable_clock = true;
  bool contents = false;  // powers on to something other than zero
  std::string refuse;  // why the memory has no macro realization
};

// `drop_contents` (synth.drop_init) ignores the power-on contents of an array the design writes. One that nothing
// writes is a ROM, whose contents are its function.
Shape shape_of(const hhds::Node_class& memory, bool drop_contents = false) {
  Shape s;
  const std::optional<hhds::Node_class> mem = memory;
  if (gu::memory_image_of(memory)) {
    s.refuse = "loader image";
    return s;
  }
  std::map<int, int> rdport;  // port block -> 0 write, 1 async read, 2 sync read
  std::set<int> disabled;     // port blocks whose enable is a constant 0
  for (const auto& in_pin : mem->inp_sorted_pins()) {
    const auto drv = in_pin.get_driver_pin();
    const int pid = static_cast<int>(in_pin.get_port_id()), off = pid % Ntype::Memory_port_stride;
    const auto cst = [&]() -> std::optional<int64_t> {
      if (drv.is_invalid() || !drv.is_const() || gu::const_of(drv).has_unknowns() || !gu::const_of(drv).is_integer()) {
        return std::nullopt;
      }
      return gu::const_of(drv).to_just_i64();
    };
    switch (off) {
      case 1: s.bits = static_cast<uint64_t>(cst().value_or(0)); break;
      case 9: s.size = static_cast<uint64_t>(cst().value_or(0)); break;
      case 8: s.wensize = static_cast<uint64_t>(std::max<int64_t>(cst().value_or(1), 1)); break;
      case 4:
        if (cst() == 0) {
          disabled.insert(pid / Ntype::Memory_port_stride);
        }
        break;
      case 5:
        if (cst().value_or(1) != 0) {
          s.refuse = "forwarding between ports";
        }
        break;
      case 6 : s.gateable_clock &= cst() == 1; break;
      case 10: {
        const auto kind = cst();
        s.gateable_clock &= kind == Ntype::Memory_rdport_write || kind == Ntype::Memory_rdport_async || kind == Ntype::Memory_rdport_sync;
        rdport[pid / Ntype::Memory_port_stride] = static_cast<int>(kind.value_or(Ntype::Memory_rdport_async));
        break;
      }
      case 11: s.contents = !cst() || *cst() != 0; break;
      case 12:
      case 14: s.refuse = "whole-array update or reset"; break;
      case 7:
        if (cst().value_or(0) == Ntype::Memory_type_array) {
          s.refuse = "combinational array";
        }
        break;
      default: break;
    }
  }
  for (const auto& out_pin : mem->out_sorted_pins()) {
    if (out_pin.get_port_id() == Ntype::Memory_readall_pid) {
      s.refuse = "whole-array read";
    }
  }
  bool written = false;
  for (const auto& [block, kind] : rdport) {
    if (kind == 0) {
      ++s.writes;
      written |= !disabled.contains(block);
    } else {
      s.read_sync.push_back(kind == Ntype::Memory_rdport_sync);
    }
  }
  if (s.refuse.empty() && s.contents && !(drop_contents && written)) {
    s.refuse = "power-on contents";
  }
  if (s.refuse.empty() && (s.bits == 0 || s.size == 0)) {
    s.refuse = "unknown width or depth";
  }
  return s;
}

// "rd_addr_3" -> role "rd_addr", port 3
std::pair<std::string, int> role_of(const std::string& name) {
  const auto cut = name.rfind('_');
  if (cut == std::string::npos || cut + 1 >= name.size() || !std::isdigit(static_cast<unsigned char>(name[cut + 1]))) {
    return {name, -1};
  }
  return {name.substr(0, cut), std::atoi(name.c_str() + cut + 1)};
}

struct Geometry {
  double w, h;
};

std::string lef_of(const std::string& name, const std::vector<Pin>& pins, const Sram_layout& plan, const Sram_tech& t) {
  int decimals = 3;
  for (int64_t scale = 1000; scale % t.dbu; scale *= 10) {
    if (++decimals > 9) {
      throw std::invalid_argument("SRAM database units have no exact decimal representation");
    }
  }
  const auto um = [&](double v) { return std::format("{:.{}f}", v / t.dbu, decimals); };
  const auto rect_text = [&](const physical::Rect& r) { return std::format("{} {} {} {}", um(r.xl), um(r.yl), um(r.xh), um(r.yh)); };
  std::string out
      = std::format("MACRO {}\n  FOREIGN {} 0 0 ;\n  SYMMETRY X Y R90 ;\n  SIZE {} BY {} ;\n  CLASS BLOCK ;\n", name, name, um(plan.width), um(plan.height));
  size_t lr = 0, tb = 0;
  const auto emit = [&](const std::string& pin, bool input, const std::string& layer, const std::string& rect, bool clock = false) {
    out += std::format(
        "  PIN {}\n    DIRECTION {} ;\n    USE {} ;\n    SHAPE ABUTMENT ;\n    PORT\n      LAYER {} ;\n      RECT {} ;\n    "
        "END\n  END {}\n",
        pin, input ? "INPUT" : "OUTPUT", clock ? "CLOCK" : "SIGNAL", layer, rect, pin);
  };
  for (const auto& p : pins) {
    const bool clock = p.input && p.name.starts_with("clk");
    for (uint32_t b = 0; b < p.bits; ++b) {
      const auto pname = p.bits > 1 ? std::format("{}[{}]", p.name, b) : p.name;
      if (p.input && !clock) {
        emit(pname, true, t.lr_layer, rect_text(plan.lr.at(lr++)));
      } else {
        emit(pname, p.input, t.tb_layer, rect_text(plan.tb.at(tb++)), clock);
      }
    }
  }
  for (const char* rail : {"VSS", "VDD"}) {
    const bool vdd = std::string(rail) == "VDD";
    out += std::format("  PIN {}\n    DIRECTION INOUT ;\n    USE {} ;\n    PORT\n      LAYER {} ;\n", rail, vdd ? "POWER" : "GROUND", t.supply_layer);
    for (const auto& rect : plan.supplies[vdd]) {
      out += std::format("      RECT {} ;\n", rect_text(rect));
    }
    out += std::format("    END\n  END {}\n", rail);
  }
  out += "  OBS\n";
  for (const auto& layer : t.obs_layers) {
    out += std::format("    LAYER {} ;\n    RECT 0 0 {} {} ;\n", layer, um(plan.width), um(plan.height));
  }
  out += std::format("  END\nEND {}\n\n", name);
  return out;
}

std::string table(const std::string& tpl, double v) {
  return std::format(
      "(\"{}\") {{\n                index_1 (\"0.009, 0.227\");\n                index_2 (\"0.005, 0.5\");\n                values "
      "( \\\n                  \"{:.3f}, {:.3f}\", \\\n                  \"{:.3f}, {:.3f}\" \\\n                )\n            }}",
      tpl, v, v, v, v);
}

std::string liberty_of(const std::string& name, const std::vector<Pin>& pins, const Shape& s, const Geometry& g, const Sram_tech& t,
                       const std::map<std::string, bool>& sync_out) {
  const uint32_t aw = static_cast<uint32_t>(std::max<uint64_t>(1, static_cast<uint64_t>(std::ceil(std::log2(static_cast<double>(s.size))))));
  std::string o;
  o += std::format(
      "library({}) {{\n    technology (cmos);\n    delay_model : table_lookup;\n    revision : 1.0;\n    comment : \"generated "
      "SRAM macro (synth.memory=sram)\";\n"
      "    time_unit : \"1ns\";\n    voltage_unit : \"1V\";\n    current_unit : \"1uA\";\n    leakage_power_unit : \"1uW\";\n    "
      "nom_process : 1;\n"
      "    nom_temperature : 25.000;\n    nom_voltage : {};\n    capacitive_load_unit (1,pf);\n    pulling_resistance_unit : "
      "\"1kohm\";\n"
      "    operating_conditions(tt_1.0_25.0) {{\n        process : 1;\n        temperature : 25.000;\n        voltage : {};\n      "
      "  tree_type : balanced_tree;\n    }}\n"
      "    default_cell_leakage_power : 0;\n    default_fanout_load : 1;\n    default_inout_pin_cap : 0.0;\n    "
      "default_input_pin_cap : 0.0;\n    default_output_pin_cap : 0.0;\n"
      "    default_max_transition : 0.227;\n    default_operating_conditions : tt_1.0_25.0;\n    default_leakage_power_density : "
      "0.0;\n"
      "    slew_derate_from_library : 1.000;\n    slew_lower_threshold_pct_fall : 20.000;\n    slew_upper_threshold_pct_fall : "
      "80.000;\n"
      "    slew_lower_threshold_pct_rise : 20.000;\n    slew_upper_threshold_pct_rise : 80.000;\n    input_threshold_pct_fall : "
      "50.000;\n"
      "    input_threshold_pct_rise : 50.000;\n    output_threshold_pct_fall : 50.000;\n    output_threshold_pct_rise : 50.000;\n",
      name, t.voltage, t.voltage);
  o += std::format(
      "    lu_table_template({0}_delay) {{\n        variable_1 : input_net_transition;\n        variable_2 : "
      "total_output_net_capacitance;\n"
      "            index_1 (\"1000, 1001\");\n            index_2 (\"1000, 1001\");\n    }}\n"
      "    lu_table_template({0}_slew) {{\n        variable_1 : total_output_net_capacitance;\n            index_1 (\"1000, "
      "1001\");\n    }}\n"
      "    lu_table_template({0}_constraint) {{\n        variable_1 : related_pin_transition;\n        variable_2 : "
      "constrained_pin_transition;\n"
      "            index_1 (\"1000, 1001\");\n            index_2 (\"1000, 1001\");\n    }}\n",
      name);
  std::set<uint32_t> widths;
  for (const auto& p : pins) {
    if (p.bits > 1) {
      widths.insert(p.bits);
    }
  }
  for (const auto w : widths) {
    o += std::format(
        "    type ({0}_b{1}) {{\n        base_type : array ;\n        data_type : bit ;\n        bit_width : {1};\n        "
        "bit_from : {2};\n        bit_to : 0 ;\n        downto : true ;\n    }}\n",
        name, w, w - 1);
  }
  o += std::format(
      "cell({}) {{\n    area : {:.3f};\n    interface_timing : true;\n    memory() {{\n        type : ram;\n        address_width "
      ": {};\n        word_width : {};\n    }}\n",
      name, g.w * g.h, aw, s.bits);
  const auto head = [&](const Pin& p) {
    return std::format("    {}({}) {{\n", p.bits > 1 ? "bus" : "pin", p.name)
           + (p.bits > 1 ? std::format("        bus_type : {}_b{};\n", name, p.bits) : std::string{});
  };
  const auto constraint = [&](const char* type) {
    std::string c = std::format("        timing() {{\n            related_pin : clk;\n            timing_type : {} ;\n", type);
    for (const char* edge : {"rise_constraint", "fall_constraint"}) {
      c += std::format(
          "            {}({}_constraint) {{\n                index_1 (\"0.009, 0.227\");\n                index_2 (\"0.009, "
          "0.227\");\n"
          "                values ( \\\n                  \"{:.3f}, {:.3f}\", \\\n                  \"{:.3f}, {:.3f}\" \\\n        "
          "        )\n            }}\n",
          edge, name, std::string(type) == "setup_rising" ? t.setup_ns : t.hold_ns, std::string(type) == "setup_rising" ? t.setup_ns : t.hold_ns,
          std::string(type) == "setup_rising" ? t.setup_ns : t.hold_ns, std::string(type) == "setup_rising" ? t.setup_ns : t.hold_ns);
    }
    return c + "        }\n";
  };
  // the read port an async output belongs to: its address pin is the one whose arcs reach it
  for (const auto& p : pins) {
    const auto [role, port] = role_of(p.name);
    if (p.input && p.name.starts_with("clk")) {
      o += head(p)
           + std::format("        direction : input;\n        capacitance : {};\n        clock : true;\n        min_period : {} ;\n    }}\n", t.clk_cap_pf,
                         t.min_period_ns);
    } else if (p.input) {
      const bool comb_read = (role == "rd_addr" || role == "rd_enable") && port >= 0
                             && !(static_cast<size_t>(port) < s.read_sync.size() && s.read_sync[static_cast<size_t>(port)]);
      o += head(p) + std::format("        direction : input;\n        capacitance : {};\n", t.pin_cap_pf);
      if (!comb_read) {
        o += constraint("setup_rising") + constraint("hold_rising");
      }
      o += "    }\n";
    } else {
      const bool sync = sync_out.at(p.name);
      o += head(p)
           + std::format(
               "        direction : output;\n        max_capacitance : 0.5;\n        memory_read() {{\n            address : "
               "rd_addr_{};\n        }}\n",
               port);
      const auto arc = [&](const std::string& related, const char* type) {
        std::string a = std::format("        timing() {{\n            related_pin : \"{}\" ;\n", related);
        if (type) {
          a += std::format("            timing_type : {};\n", type);
        }
        a += "            timing_sense : non_unate;\n";
        for (const char* edge : {"cell_rise", "cell_fall"}) {
          a += std::format("            {}{}\n", edge, table(name + "_delay", t.clk_to_q_ns));
        }
        for (const char* edge : {"rise_transition", "fall_transition"}) {
          a += std::format(
              "            {}({}_slew) {{\n                index_1 (\"0.005, 0.5\");\n                values (\"0.009, 0.227\")\n  "
              "          }}\n",
              edge, name);
        }
        return a + "        }\n";
      };
      if (sync) {
        o += arc("clk", "rising_edge");
      } else {
        std::string related;
        for (const auto& q : pins) {
          if (q.input && q.name == std::format("rd_addr_{}", port)) {
            for (uint32_t b = 0; b < q.bits; ++b) {
              related += (related.empty() ? "" : " ") + (q.bits > 1 ? std::format("{}[{}]", q.name, b) : q.name);
            }
          }
        }
        o += arc(related, nullptr);
      }
      o += "    }\n";
    }
  }
  return o + "}\n}\n";
}

Shape shape_of_module(const hhds::Graph& g) {
  std::optional<hhds::Node_class> mem;
  for (const auto node : g.body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Memory) {
      if (mem) {
        Shape s;
        s.refuse = "several memories in one module";
        return s;
      }
      mem = node;
    }
  }
  if (!mem) {
    Shape s;
    s.refuse = "no memory in the module";
    return s;
  }
  return shape_of(*mem);
}

struct Model {
  std::string kept;  // why the module has no macro
  Shape shape;
  std::vector<Pin> pins;
  // read ports are numbered in port order: rd_dout_<k> is the k-th read, sync or not
  std::map<std::string, bool> sync_out;
  Sram_layout plan;
  Geometry size{};
};

// The macro of a memory module. Nothing for one that was lowered to registers.
std::optional<Model> model_of(hhds::Graph& graph, const Sram_tech& tech) {
  Model model;
  model.shape = shape_of_module(graph);
  const auto& shape = model.shape;
  if (shape.refuse == "no memory in the module") {
    return std::nullopt;
  }
  const auto io = graph.get_io();
  if (!shape.refuse.empty()) {
    model.kept = shape.refuse;
  } else if (shape.bits * shape.size < tech.min_bits) {
    model.kept = "below synth.memory.max_bits";
  } else if (io == nullptr) {
    model.kept = "no interface";
  }
  if (!model.kept.empty()) {
    return model;
  }
  for (const auto& d : io->get_input_pin_decls()) {
    model.pins.push_back({d.name, d.port_id, std::max<uint32_t>(d.bits, 1), d.unsign, true});
  }
  for (const auto& d : io->get_output_pin_decls()) {
    model.pins.push_back({d.name, d.port_id, std::max<uint32_t>(d.bits, 1), d.unsign, false});
  }
  bool ok = true;
  size_t in_bits = 0, out_bits = 0, clocks = 0;
  for (const auto& p : model.pins) {
    if (p.input) {
      if (p.name.starts_with("clk")) {
        clocks += p.bits;
      } else {
        in_bits += p.bits;
      }
      continue;
    }
    const auto [role, port] = role_of(p.name);
    if (role != "rd_dout" || port < 0 || static_cast<size_t>(port) >= shape.read_sync.size()) {
      ok = false;
      break;
    }
    model.sync_out[p.name] = shape.read_sync[static_cast<size_t>(port)];
    out_bits += p.bits;
  }
  if (!ok || clocks != 1) {
    model.kept = "unexpected interface";
    return model;
  }
  const auto stored = static_cast<double>(shape.bits) * shape.size;
  const auto area = stored * tech.um2_per_bit * (1.0 + tech.port_growth * std::max(0, static_cast<int>(shape.read_sync.size()) + shape.writes - 2));
  try {
    model.plan = plan_sram(tech, area, in_bits, out_bits + clocks);
  } catch (const std::invalid_argument& ex) {
    throw std::invalid_argument(std::format("SRAM {}: {}", graph.get_name(), ex.what()));
  }
  model.size = {static_cast<double>(model.plan.width) / tech.dbu, static_cast<double>(model.plan.height) / tech.dbu};
  return model;
}

}  // namespace

std::string sram_macro_refusal(const hhds::Node_class& mem, bool drop_contents) { return shape_of(mem, drop_contents).refuse; }

bool drop_contents_for_macro(const hhds::Node_class& mem) {
  if (sram_macro_refusal(mem).empty() || !sram_macro_refusal(mem, true).empty()) {
    return false;
  }
  for (const auto& in_pin : mem.inp_sorted_pins()) {
    if (in_pin.get_port_id() % Ntype::Memory_port_stride == 11) {
      in_pin.del_sink();
      return true;
    }
  }
  return false;
}

std::string check_sram_arrays(const hhds::Graph& graph, uint64_t min_bits, bool drop_contents) {
  std::string errors;
  for (const auto mem : graph.body().nodes()) {
    if (gu::type_op_of(mem) != Ntype_op::Memory) {
      continue;
    }
    auto shape = shape_of(mem, drop_contents);
    if (shape.bits && shape.size && min_bits && shape.size <= (min_bits - 1) / shape.bits) {
      continue;
    }
    if (const auto policy = mem.attr(attrs::synth_policy); policy.has() && synth_attr::get(synth_attr::read(policy.get()), "memory", "auto") == "flops") {
      shape.refuse = "explicit flop implementation";
    }
    if (!shape.refuse.empty()) {
      errors += std::format("memory {}.{} ({} x {}) cannot become an SRAM: {}\n", graph.get_name(), gu::default_instance_name(mem), shape.size, shape.bits,
                            shape.refuse);
    }
  }
  return errors;
}

void scale_to_technology(Sram_tech& tech, double not_area, double fo4_ps, double cin_ff, std::optional<double> voltage) {
  using R = Sram_proxy_ratios;
  if (not_area > 0) {
    tech.um2_per_bit = R::area_not_per_bit * not_area;
  }
  if (fo4_ps > 0) {
    tech.clk_to_q_ns = R::access_fo4 * fo4_ps / 1000;
    tech.setup_ns = R::setup_fo4 * fo4_ps / 1000;
    tech.hold_ns = R::hold_fo4 * fo4_ps / 1000;
    tech.min_period_ns = R::min_period_fo4 * fo4_ps / 1000;
  }
  if (cin_ff > 0) {
    tech.pin_cap_pf = R::pin_cin * cin_ff / 1000;
    tech.clk_cap_pf = R::clk_cin * cin_ff / 1000;
  }
  if (voltage && *voltage > 0) {
    tech.voltage = *voltage;
  }
}

std::vector<std::pair<std::string, std::string>> enclose_memories(std::vector<std::shared_ptr<hhds::Graph>>& graphs, uint64_t min_bits) {
  std::vector<std::pair<std::string, std::string>> kept;
  for (size_t at = 0, given = graphs.size(); at < given; ++at) {
    const auto graph = graphs[at];
    if (!graph || graph->get_input_node().attr(attrs::memory_module).has()) {
      continue;
    }
    std::vector<hhds::Node_class> memories;
    for (const auto node : graph->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Memory) {
        memories.push_back(node);
      }
    }
    for (const auto& mem : memories) {
      const auto shape = shape_of(mem);
      if (!shape.refuse.empty() || shape.bits * shape.size < min_bits) {
        kept.emplace_back(std::string(graph->get_name()) + "/" + std::string(gu::default_instance_name(mem)),
                          shape.refuse.empty() ? "below synth.memory.max_bits" : shape.refuse);
        continue;
      }
      graphs.push_back(enclose_native_memory(*graph, mem));
    }
  }
  return kept;
}

Sram_result macro_memories(const std::vector<std::shared_ptr<hhds::Graph>>& input, const Sram_tech& tech) {
  Sram_result result;
  std::set<std::string> done;
  auto graphs = input;
  result.kept = enclose_memories(graphs, tech.min_bits);
  for (const auto& graph : graphs) {
    if (!graph || !graph->get_input_node().attr(attrs::memory_module).has()) {
      continue;
    }
    const std::string name{graph->get_name()};
    if (!done.insert(name).second) {
      continue;
    }
    const auto model = model_of(*graph, tech);
    if (!model) {
      continue;
    }
    if (!model->kept.empty()) {
      result.kept.emplace_back(name, model->kept);
      continue;
    }
    const auto& [kept, shape, pins, sync_out, plan, size] = *model;
    const int rd = static_cast<int>(shape.read_sync.size());
    result.liberties.emplace_back(name, liberty_of(name, pins, shape, size, tech, sync_out));
    result.lef += lef_of(name, pins, plan, tech);
    auto& macro = result.macros.emplace_back(Sram_macro{name, shape.bits, shape.size, rd, shape.writes, size.w, size.h, {}});
    // Capture port timing before deleting the body. Async reads remain live with the clock stopped.
    if (shape.gateable_clock) {
      for (int w = 0; w < shape.writes; ++w) {
        macro.clock_enables.push_back(std::format("wr_enable_{}", w));
      }
      for (int r = 0; r < rd; ++r) {
        if (shape.read_sync[r]) {
          macro.clock_enables.push_back(std::format("rd_enable_{}", r));
        }
      }
    }

    // the module becomes the macro: no body, the same pins; a synchronous read is a registered boundary
    const auto io = graph->get_io();
    auto* lib = io->get_library();
    lib->delete_graph(io->get_gid());
    for (const auto& p : pins) {
      if (p.input) {
        continue;
      }
      io->delete_output(p.name);
      io->add_output(p.name, p.id, sync_out.at(p.name));
      io->set_bits(p.name, p.bits);
      io->set_unsign(p.name, p.unsign);
    }
  }
  return result;
}

std::vector<std::pair<std::string, std::string>> memory_views(const std::vector<std::shared_ptr<hhds::Graph>>& graphs, const Sram_tech& tech) {
  std::vector<std::pair<std::string, std::string>> views;
  std::set<std::string> done;
  for (const auto& graph : graphs) {
    if (!graph || !graph->get_input_node().attr(attrs::memory_module).has() || !done.emplace(graph->get_name()).second) {
      continue;
    }
    if (const auto model = model_of(*graph, tech); model && model->kept.empty()) {
      std::string name{graph->get_name()};
      auto view = liberty_of(name, model->pins, model->shape, model->size, tech, model->sync_out);
      views.emplace_back(std::move(name), std::move(view));
    }
  }
  return views;
}

}  // namespace livehd::synth
