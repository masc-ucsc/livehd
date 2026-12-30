// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Test support: small Liberty libraries as text and an evaluator of mapped netlists.
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "mapper.hpp"
#include "match_library.hpp"

namespace livehd::tmap::test {

inline std::string cell(const std::string& name, double area, const std::vector<std::string>& pins, const std::string& function) {
  std::string text = "  cell(" + name + ") {\n    area : " + std::to_string(area) + ";\n";
  for (const auto& pin : pins) {
    text += "    pin(" + pin + ") { direction : input; capacitance : 1; }\n";
  }
  text += "    pin(Y) { direction : output; function : \"" + function + "\"; }\n  }\n";
  return text;
}

// Untimed: every pin has unit delay.
inline std::string rich_library() {
  return "library(rich) {\n" + cell("INV", 1, {"A"}, "!A") + cell("BUF", 1.5, {"A"}, "A") + cell("NAND2", 2, {"A", "B"}, "!(A&B)")
         + cell("NAND2_BIG", 4, {"A", "B"}, "!(A&B)") + cell("NOR2", 2, {"A", "B"}, "!(A|B)") + cell("AND2", 3, {"A", "B"}, "A&B")
         + cell("XOR2", 4, {"A", "B"}, "A^B") + cell("AOI21", 3, {"A1", "A2", "B"}, "!((A1&A2)|B)") + cell("MUX2", 5, {"A", "B", "S"}, "(S&B)|(!S&A)")
         + cell("NAND4", 4, {"A", "B", "C", "D"}, "!(A&B&C&D)") + "}\n";
}
// No mux cell: a select needs a cell that reads it in both phases (Match_library::tied).
inline std::string compound_library() {
  return "library(compound) {\n" + cell("INV", 1, {"A"}, "!A") + cell("NAND2", 2, {"A", "B"}, "!(A&B)") + cell("NOR2", 2, {"A", "B"}, "!(A|B)")
         + cell("AO22", 4, {"A1", "A2", "B1", "B2"}, "(A1&A2)|(B1&B2)") + cell("AOI22", 3, {"A1", "A2", "B1", "B2"}, "!((A1&A2)|(B1&B2))")
         + cell("OAI22", 3, {"A1", "A2", "B1", "B2"}, "!((A1|A2)&(B1|B2))") + cell("AO221", 5, {"A1", "A2", "B1", "B2", "C"}, "(A1&A2)|(B1&B2)|C") + "}\n";
}
inline std::string nand_library() { return "library(nand) {\n" + cell("INV", 1, {"A"}, "!A") + cell("NAND2", 2, {"A", "B"}, "!(A&B)") + "}\n"; }

inline Match_library library_of(const std::string& text) {
  const auto cells = liberty::scan_comb_cells_text(text, kMaxGatePins);
  std::string why;
  auto library = Match_library::build(cells, nullptr, why);
  if (!library) {
    throw std::runtime_error("test library: " + why);
  }
  return std::move(*library);
}

// A timed cell: the delay from pin i is base[i] + slope * load (ps, fF) at any input slew, the output slew 5 ps. An output that
// falls takes `fall` ps more. Without a sense any edge of an input causes any edge of the output.
inline std::string timed_cell(const std::string& name, double area, double cap, const std::vector<std::string>& pins, const std::vector<double>& base,
                              double slope, const std::string& function, double fall = 0, const std::string& sense = {}) {
  std::string text = "  cell(" + name + ") {\n    area : " + std::to_string(area) + ";\n";
  for (const auto& pin : pins) {
    text += "    pin(" + pin + ") { direction : input; capacitance : " + std::to_string(cap) + "; }\n";
  }
  text += "    pin(Y) { direction : output; function : \"" + function + "\";\n";
  for (size_t i = 0; i < pins.size(); ++i) {
    text += "      timing() { related_pin : \"" + pins[i] + "\";" + (sense.empty() ? "" : " timing_sense : " + sense + ";") + "\n";
    for (const char* edge : {"cell_rise", "cell_fall"}) {
      const auto at = base[i] + (edge == std::string_view("cell_fall") ? fall : 0);
      const auto row = std::to_string(at) + ", " + std::to_string(at + 100 * slope);
      text += std::string("        ") + edge + "(t) { values(\"" + row + "\", \"" + row + "\"); }\n";
    }
    for (const char* edge : {"rise_transition", "fall_transition"}) {
      text += std::string("        ") + edge + "(t) { values(\"5, 5\", \"5, 5\"); }\n";
    }
    text += "      }\n";
  }
  return text + "    }\n  }\n";
}
// Three inverters and two NAND2 (pin A is 20 ps faster than pin B): a size up halves the load slope and doubles
// the area and the pin capacitance. `unit_ps`: a slower technology, where every delay is that many times longer.
inline std::string sized_library(int unit_ps = 1) {
  std::string text = "library(sized) {\n  delay_model : table_lookup;\n  time_unit : \"" + std::to_string(unit_ps)
                     + "ps\";\n  capacitive_load_unit (1,ff);\n"
        "  lu_table_template(t) {\n    variable_1 : input_net_transition;\n"
        "    variable_2 : total_output_net_capacitance;\n    index_1 (\"1, 100\");\n    index_2 (\"0, 100\");\n  }\n";
  text += timed_cell("INVx1", 1, 1, {"A"}, {10}, 4, "!A") + timed_cell("INVx2", 2, 2, {"A"}, {10}, 2, "!A") + timed_cell("INVx4", 4, 4, {"A"}, {10}, 1, "!A")
          + timed_cell("BUFx1", 2, 1, {"A"}, {20}, 4, "A") + timed_cell("NAND2x1", 2, 1, {"A", "B"}, {10, 30}, 4, "!(A&B)")
          + timed_cell("NAND2x2", 4, 2, {"A", "B"}, {10, 30}, 2, "!(A&B)");
  return text + "}\n";
}
inline Match_library timed_library_of(const std::string& text) {
  const auto cells = liberty::scan_comb_cells_text(text, kMaxGatePins);
  const auto timing = liberty::timing::parse(text);
  std::string why;
  auto library = Match_library::build(cells, &timing, why);
  if (!library) {
    throw std::runtime_error("test library: " + why);
  }
  return std::move(*library);
}

// 64 assignments at a time: `sources[i]` holds the 64 values of source i (the inputs, then the latch outputs).
// Returns the outputs, then the latch inputs. An undriven one reads 0.
inline std::vector<uint64_t> simulate(const synth::Cell_netlist& net, const synth::Cell_library& lib, const std::vector<uint64_t>& sources) {
  using Cells = synth::Cell_netlist;
  std::vector<uint64_t> value(net.signals.size(), 0);
  std::vector<uint8_t> known(net.signals.size(), 0);
  for (size_t i = 0; i < net.sources.size(); ++i) {
    value[net.sources[i]] = sources[i];
    known[net.sources[i]] = 1;
  }
  for (size_t k = 0; k < net.latches.size(); ++k) {
    value[net.latches[k].q] = sources[net.sources.size() + k];
    known[net.latches[k].q] = 1;
  }
  const auto eval = [&](auto&& self, uint32_t signal) -> uint64_t {
    if (signal == Cells::kNone) {
      return 0;
    }
    if (known[signal]) {
      return value[signal];
    }
    const auto& cell = net.cells[net.signals[signal].index];
    const auto& type = lib.type(cell.type);
    std::vector<uint64_t> in;
    for (const auto f : cell.fanins) {
      in.push_back(self(self, f));
    }
    uint64_t out = 0;
    for (unsigned bit = 0; bit < 64; ++bit) {
      unsigned x = 0;
      for (size_t p = 0; p < in.size(); ++p) {
        x |= static_cast<unsigned>((in[p] >> bit) & 1U) << p;
      }
      out |= uint64_t{type.evaluate(x)} << bit;
    }
    value[signal] = out;
    known[signal] = 1;
    return out;
  };
  std::vector<uint64_t> result;
  for (const auto s : net.outputs) {
    result.push_back(eval(eval, s));
  }
  for (const auto& latch : net.latches) {
    result.push_back(eval(eval, latch.d));
  }
  return result;
}

inline std::vector<uint64_t> simulate(const Subject& g, const std::vector<uint64_t>& sources) {
  std::vector<uint64_t> value(g.nodes.size(), 0);
  for (size_t i = 0; i < g.sources.size(); ++i) {
    value[g.sources[i]] = sources[i];
  }
  const auto of = [&](uint32_t lit) { return value[lit >> 1U] ^ ((lit & 1U) ? ~uint64_t{0} : 0); };
  for (size_t n = 1; n < g.nodes.size(); ++n) {
    const auto& node = g.nodes[n];
    if (node.kind == Subject::Kind::and2) {
      value[n] = of(node.in[0]) & of(node.in[1]);
    } else if (node.kind == Subject::Kind::xor2) {
      value[n] = of(node.in[0]) ^ of(node.in[1]);
    }
  }
  std::vector<uint64_t> result;
  for (const auto out : g.outputs) {
    result.push_back(out == Subject::kUndriven ? 0 : of(out));
  }
  return result;
}

}  // namespace livehd::tmap::test
