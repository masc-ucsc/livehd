// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "lhd_synth_lint.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "diag.hpp"
#include "file_utils.hpp"
#include "latch_contract.hpp"
#include "lhd.hpp"
#include "lhd_kernel_internal.hpp"
#include "node_util.hpp"
#include "option_text.hpp"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "str_tools.hpp"

namespace lhd {
namespace {
namespace gu = livehd::graph_util;
using Writer = rapidjson::Writer<rapidjson::StringBuffer>;
using Pin = hhds::Pin_class;
using Node = hhds::Node_class;
using Span = livehd::diag::Span;

// The `synth.lint.<check>.*` options (kSynthSetOptions holds the defaults; check_known_set_passes validated the values).
struct Settings {
  bool combloop;
  bool fanout;
  uint64_t fanout_edges;
  uint64_t fanout_very_high_edges;
  bool multiport;
  uint64_t multiport_ports;
  uint64_t multiport_bits;
  uint64_t multiport_heavy_ports;
  bool memsize;
  uint64_t memsize_entries;
  uint64_t memsize_wide_bits;
  uint64_t memsize_wide_entries;
  bool memreset;
  uint64_t memreset_bits;
  uint64_t memreset_width;
  uint64_t memreset_max_ports;
};

std::string lint_value(const Options& opts, std::string_view flag) {
  const auto name = std::format("lint.{}", flag);
  const auto it = std::ranges::find_if(kSynthSetOptions, [&](const auto& o) { return o.name == name; });
  return synth_set(opts, name, it == std::end(kSynthSetOptions) ? std::string_view{} : it->default_value);
}

Settings settings_of(const Options& opts) {
  const auto boolean = [&](std::string_view flag) { return str_tools::parse_bool(lint_value(opts, flag)).value_or(true); };
  const auto integer = [&](std::string_view flag) {
    const auto value = lint_value(opts, flag);
    uint64_t parsed = 0;
    std::from_chars(value.data(), value.data() + value.size(), parsed);
    return parsed;
  };
  Settings s;
  s.combloop = boolean("combloop.enable");
  s.fanout = boolean("fanout.enable");
  s.fanout_edges = integer("fanout.edges");
  s.fanout_very_high_edges = integer("fanout.very_high_edges");
  s.multiport = boolean("multiport.enable");
  s.multiport_ports = integer("multiport.ports");
  s.multiport_bits = integer("multiport.bits");
  s.multiport_heavy_ports = integer("multiport.heavy_ports");
  s.memsize = boolean("memsize.enable");
  s.memsize_entries = integer("memsize.entries");
  s.memsize_wide_bits = integer("memsize.wide_bits");
  s.memsize_wide_entries = integer("memsize.wide_entries");
  s.memreset = boolean("memreset.enable");
  s.memreset_bits = integer("memreset.bits");
  s.memreset_width = integer("memreset.width");
  s.memreset_max_ports = integer("memreset.max_ports");
  return s;
}

bool has_location(const Span& span) { return !span.file.empty() && span.start_line.has_value(); }

void field(Writer& json, const char* key, std::string_view value) {
  json.Key(key);
  json.String(value.data(), static_cast<rapidjson::SizeType>(value.size()));
}

void begin_issue(Writer& json, std::string_view code, std::string_view message, std::string_view suggestion, const Span& span, std::string_view module,
                 bool use_location = false) {
  json.StartObject();
  field(json, "code", code);
  field(json, "message", message);
  field(json, "suggestion", suggestion);
  if (!module.empty()) {
    field(json, "module", module);
  }
  if (has_location(span)) {
    field(json, "location", std::format("{}:{}", span.file, *span.start_line));
    field(json, "file", span.file);
    json.Key("line");
    json.Uint(*span.start_line);
    if (use_location) {
      field(json, "location_kind", "use");
    }
  } else {
    json.Key("location");
    json.Null();
  }
}

int64_t memory_dimension(const Node& node, std::string_view name) {
  const auto driver = gu::get_driver_of_sink_name(node, name);
  if (!driver.is_invalid() && driver.is_const()) {
    const auto& value = gu::const_of(driver);
    if (value.is_just_i64() && !value.has_unknowns()) {
      return value.to_just_i64();
    }
  }
  return 0;
}

struct Memory_ports {
  size_t ports = 0;        // read and write ports, without the reset writes
  size_t reset_ports = 0;  // per-entry reset writes
  bool reset = false;      // the contents have a reset value
};

// A register-array reset writes every entry through its own write port: a constant
// value at a constant address, enabled by the reset (`if (rst) for (...) mem[i] <= 0;`,
// sync or async). Those ports are the reset, not accesses, so they are no port of the
// array; they, or a driven `reset` pin, mean the contents have a reset value.
template <typename Is_control>
Memory_ports memory_ports(const Node& node, Is_control&& is_control) {
  constexpr auto stride = Ntype::Memory_port_stride;
  const auto addr = Ntype::get_sink_pid(Ntype_op::Memory, "addr"), din = Ntype::get_sink_pid(Ntype_op::Memory, "din"),
             enable = Ntype::get_sink_pid(Ntype_op::Memory, "enable"), rdport = Ntype::get_sink_pid(Ntype_op::Memory, "rdport");
  const auto driver_of = [&](hhds::Port_id pid) {
    const auto sink = node.try_get_sink_pin(pid);
    return sink.is_invalid() ? Pin{} : sink.get_driver_pin();
  };
  const auto is_const = [](const Pin& pin) { return !pin.is_invalid() && pin.is_const(); };
  // The reset itself, or a reset folded with another clear (`rst || flush`).
  const auto resets = [&](const Pin& pin) {
    if (pin.is_invalid() || pin.is_const()) {
      return false;
    }
    if (is_control(pin)) {
      return true;
    }
    const auto src = pin.get_master_node();
    if (gu::type_op_of(src) != Ntype_op::Or) {
      return false;
    }
    for (auto sink : src.inp_sorted_pins()) {
      for (auto driver : sink.get_driver_pins()) {
        if (!driver.is_const() && is_control(driver)) {
          return true;
        }
      }
    }
    return false;
  };
  Memory_ports result;
  result.reset = resets(driver_of(Ntype::get_sink_pid(Ntype_op::Memory, "reset")));
  for (auto sink : node.inp_sorted_pins()) {
    const auto pid = sink.get_port_id();
    if (pid % stride != addr) {
      continue;
    }
    const auto base = pid - addr;
    const auto kind = driver_of(base + rdport);
    const bool write = pid < Ntype::Memory_readall_pid && is_const(kind) && gu::const_of(kind).is_just_i64()
                       && gu::const_of(kind).to_just_i64() == Ntype::Memory_rdport_write;
    if (write && is_const(sink.get_driver_pin()) && is_const(driver_of(base + din)) && resets(driver_of(base + enable))) {
      ++result.reset_ports;
      result.reset = true;
    } else {
      ++result.ports;
    }
  }
  return result;
}

template <typename Is_control>
void check_memory(Writer& json, const Settings& settings, const Node& node, std::string_view module, Is_control&& is_control) {
  const auto [ports, reset_ports, reset] = memory_ports(node, is_control);
  const auto width = memory_dimension(node, "bits"), entries = memory_dimension(node, "size");
  const auto uwidth = static_cast<uint64_t>(std::max<int64_t>(width, 0)), uentries = static_cast<uint64_t>(std::max<int64_t>(entries, 0));
  // A small array is cheap as flops whatever its port count; an unknown size is still checked.
  const bool multiported
      = settings.multiport && ports > settings.multiport_ports && (uwidth == 0 || uentries == 0 || uwidth * uentries > settings.multiport_bits);
  const bool large
      = settings.memsize && width > 0 && uentries > (uwidth >= settings.memsize_wide_bits ? settings.memsize_wide_entries : settings.memsize_entries);
  // An SRAM has one or two ports and no reset: a reset value on a large array
  // makes the whole array flops or latches.
  const bool flops_by_reset = settings.memreset && reset && uwidth > settings.memreset_width && uentries > 0 && uwidth * uentries > settings.memreset_bits
                              && ports >= 1 && ports <= settings.memreset_max_ports;
  if (!multiported && !large && !flops_by_reset) {
    return;
  }
  const auto span = gu::source_span_of(node);
  const auto name = gu::has_name(node) ? std::string(gu::node_name_of(node)) : gu::default_instance_name(node);
  if (multiported) {
    const bool heavy = ports > settings.multiport_heavy_ports;
    begin_issue(json, heavy ? "heavily-multiported-memory" : "multiported-memory",
                std::format("{} memory '{}' has {} ports", heavy ? "Heavily multiported" : "Multiported", name, ports),
                "Check whether accesses can share a port or be split across banks", span, module);
    field(json, "node", name);
    json.Key("ports");
    json.Uint64(ports);
    json.Key("entries");
    json.Int64(entries);
    json.Key("width_bits");
    json.Int64(width);
    json.EndObject();
  }
  if (flops_by_reset) {
    begin_issue(json, "large-memory-reset",
                std::format("Large memory '{}' ({} entries of {} bits, {} bits) has a reset value, which forces flops/latches instead of an SRAM", name,
                            entries, width, width * entries),
                "Keep the reset out of the data array: reset a separate single-bit (valid) array instead, so the data can be an SRAM", span, module);
    field(json, "node", name);
    json.Key("entries");
    json.Int64(entries);
    json.Key("width_bits");
    json.Int64(width);
    json.Key("ports");
    json.Uint64(ports);
    json.Key("reset_ports");
    json.Uint64(reset_ports);
    json.EndObject();
  }
  if (large) {
    begin_issue(json, "large-memory", std::format("Large memory '{}' has {} entries of {} bits", name, entries, width),
                "Consider banking the memory based on its access pattern", span, module);
    field(json, "node", name);
    json.Key("entries");
    json.Int64(entries);
    json.Key("width_bits");
    json.Int64(width);
    json.EndObject();
  }
}

void check_fanout(Writer& json, const Settings& settings, const Pin& driver, std::string_view module) {
  const auto edges = driver.out_edges().size();
  if (!settings.fanout || edges <= settings.fanout_edges) {
    return;
  }
  const bool input = gu::is_graph_input_pin(driver);
  auto span = input ? Span{} : gu::source_span_of(driver.get_master_node());
  const bool use_location = !has_location(span);
  if (use_location) {
    for (const auto& edge : driver.out_edges()) {
      span = gu::source_span_of(edge.sink.get_master_node());
      if (has_location(span)) {
        break;
      }
    }
  }
  const auto name = gu::wire_name(driver);
  const bool very_high = edges > settings.fanout_very_high_edges;
  begin_issue(json, very_high ? "very-high-fanout" : "high-fanout",
              std::format("{} signal '{}' drives {} destination edges", very_high ? "Very high fanout" : "High fanout", name, edges),
              "Consider replicating the driver or partitioning load groups for a buffer tree", span, module, use_location);
  field(json, "node", name);
  json.Key("destination_edges");
  json.Uint64(edges);
  json.EndObject();
}

// A synchronous reset leaves no structural mark: the front end folds it into the
// flops' din/enable logic (`din = d & !rst`, `en = t | rst`) instead of reset_pin.
// Recognize it like the LEC reset harness does, by the canonical reset-name token
// test, on a 1-bit module port or register (the last component of a flattened
// instance path such as `fabric.rg_reset`).
bool reset_named_port_or_register(const Pin& pin) {
  if (pin.is_invalid() || gu::bits_of(pin) != 1) {
    return false;
  }
  if (!gu::is_graph_input_pin(pin)) {
    const auto op = gu::type_op_of(pin.get_master_node());
    if (op != Ntype_op::Flop && op != Ntype_op::Fflop && op != Ntype_op::Latch) {
      return false;
    }
  }
  const auto name = gu::pin_name_of(pin);
  const auto dot = name.rfind('.');
  return !name.empty() && str_tools::is_reset_like_name(dot == std::string_view::npos ? name : name.substr(dot + 1));
}

// The 1-bit inversion of a control net (`!rst`, `rst == 0`, `rst ^ 1`) carries the
// same control: the folded reset logic reads it once per register.
template <typename Fn>
void for_each_inversion(const Pin& control, Fn&& fn) {
  for (const auto& edge : control.out_edges()) {
    const auto node = edge.sink.get_master_node();
    const auto op = gu::type_op_of(node);
    if (op != Ntype_op::Not && op != Ntype_op::EQ && op != Ntype_op::Xor) {
      continue;
    }
    bool only_constants = true;
    for (auto sink : node.inp_sorted_pins()) {
      for (auto driver : sink.get_driver_pins()) {
        only_constants = only_constants && (driver == control || driver.is_const());
      }
    }
    if (!only_constants) {
      continue;
    }
    for (auto out : node.out_sorted_pins()) {
      if (gu::bits_of(out) == 1) {
        fn(out);
      }
    }
  }
}

void check_graphs(Writer& json, const Settings& settings, std::span<const hhds::Graph* const> roots) {
  std::vector<const hhds::Graph*> definitions(roots.begin(), roots.end());
  absl::flat_hash_set<const hhds::Graph*> seen(roots.begin(), roots.end());
  absl::flat_hash_map<const hhds::Graph*, std::vector<Node>> callers;
  // Pin equality is local to its graph (it compares only the pin id), so key by graph too: otherwise the
  // same port of two modules (every module's input `reset` at one port id) is one entry.
  using Pin_key = std::pair<const hhds::Graph*, Pin>;
  const auto key_of = [](const Pin& pin) { return Pin_key{pin.get_graph(), pin}; };
  absl::flat_hash_set<Pin_key> controls;
  std::vector<Pin> pending;
  const auto mark = [&](const Pin& pin) {
    if (!pin.is_invalid() && !pin.is_const() && controls.insert(key_of(pin)).second) {
      pending.push_back(pin);
    }
  };
  for (size_t i = 0; i < definitions.size(); ++i) {
    const auto* graph = definitions[i];
    for (auto pin : graph->get_input_node().out_sorted_pins()) {
      if (reset_named_port_or_register(pin)) {
        mark(pin);
      }
    }
    for (const auto node : graph->body().nodes()) {
      const auto op = gu::type_op_of(node);
      if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
        for (auto pin : node.out_sorted_pins()) {
          if (reset_named_port_or_register(pin)) {
            mark(pin);
          }
        }
      }
      if (op == Ntype_op::Sub) {
        if (const auto callee = node.get_subnode_graph()) {
          callers[callee.get()].push_back(node);
          if (seen.insert(callee.get()).second) {
            definitions.push_back(callee.get());
          }
        }
      } else if (op == Ntype_op::Memory) {
        gu::for_each_memory_clock_driver(node, mark);
        mark(gu::get_driver_of_sink_name(node, "reset"));
      } else if (op == Ntype_op::Clock_cell) {
        mark(gu::get_driver_of_sink_name(node, "clk_ref"));
      } else if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
        mark(gu::get_driver_of_sink_name(node, "clock_pin"));
        mark(gu::get_driver_of_sink_name(node, "reset_pin"));
      }
    }
  }
  // Carry clock and reset identity across transparent wiring and instance ports.
  for (size_t i = 0; i < pending.size(); ++i) {
    const auto pin = pending[i];
    const auto root = livehd::latch_contract::control_root(pin).net;
    if (!root.is_invalid() && !root.is_const() && gu::bits_of(root) == 1) {
      mark(root);
    }
    if (gu::bits_of(pin) == 1) {
      for_each_inversion(pin, mark);
    }
    if (gu::is_graph_input_pin(pin)) {
      if (const auto it = callers.find(pin.get_graph()); it != callers.end()) {
        for (const auto& caller : it->second) {
          const auto sink = caller.try_get_sink_pin(pin.get_port_id());
          if (!sink.is_invalid()) {
            mark(sink.get_driver_pin());
          }
        }
      }
    } else if (const auto node = pin.get_master_node(); gu::type_op_of(node) == Ntype_op::Sub) {
      if (const auto callee = node.get_subnode_graph()) {
        const auto sink = callee->get_output_node().try_get_sink_pin(pin.get_port_id());
        if (!sink.is_invalid()) {
          mark(sink.get_driver_pin());
        }
      }
    }
  }
  for (const auto* graph : definitions) {
    const auto module = graph->get_name();
    const auto scan_drivers = [&](const Node& node) {
      for (const auto driver : node.out_sorted_pins()) {
        if (!controls.contains(key_of(driver)) && !(gu::signal_roles_of(driver) & (livehd::attrs::signal_clock | livehd::attrs::signal_reset))) {
          check_fanout(json, settings, driver, module);
        }
      }
    };
    scan_drivers(graph->get_input_node());
    for (const auto node : graph->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Memory) {
        check_memory(json, settings, node, module,
                     [&](const Pin& pin) { return controls.contains(key_of(pin)) || (gu::signal_roles_of(pin) & livehd::attrs::signal_reset); });
      }
      scan_drivers(node);
    }
  }
}
}  // namespace

void write_synth_lint(const Options& opts, Result& result, std::span<const hhds::Graph* const> roots) {
  if (opts.workdir.empty() || opts.workdir_scratch) {
    return;
  }
  const auto path = (std::filesystem::path(opts.workdir) / "lint.json").string();
  const auto settings = settings_of(opts);
  rapidjson::StringBuffer buffer;
  Writer json(buffer);
  json.StartObject();
  json.Key("schema_version");
  json.Uint(1);
  json.Key("graph_checks_complete");
  json.Bool(!roots.empty());
  json.Key("issues");
  json.StartArray();
  for (const auto& diagnostic : livehd::diag::sink().records()) {
    if (!settings.combloop || (diagnostic.code != "comb-loop" && diagnostic.code != "comb-loop-through-loop")) {
      continue;
    }
    const auto attr = [&](std::string_view key) -> std::string_view {
      const auto it = std::ranges::find(diagnostic.attrs, key, &std::pair<std::string, std::string>::first);
      return it == diagnostic.attrs.end() ? std::string_view{} : it->second;
    };
    begin_issue(json, diagnostic.code, diagnostic.message, diagnostic.hint, diagnostic.span, attr("module"));
    const auto loop = attr("loop");
    if (!loop.empty()) {
      field(json, "loop", loop);
    }
    json.EndObject();
  }
  if (!roots.empty()) {
    check_graphs(json, settings, roots);
  }
  json.EndArray();
  json.EndObject();
  std::error_code error;
  std::filesystem::create_directories(opts.workdir, error);
  if (!error) {
    error = livehd::file_utils::write_file_atomic(path, std::string_view(buffer.GetString(), buffer.GetSize()));
  }
  if (error) {
    livehd::diag::warn(opts.command == "compile" ? "lhd.compile" : "lhd.synth", "lint-write", "io")
        .msg("could not write '{}': {}", path, error.message())
        .emit();
  } else if (std::ranges::find(result.outputs, path) == result.outputs.end()) {
    result.outputs.push_back(path);
  }
}
}  // namespace lhd
