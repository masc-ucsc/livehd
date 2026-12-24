// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "lhd_synth_lint.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>
#include <optional>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "clock_gate.hpp"
#include "diag.hpp"
#include "file_utils.hpp"
#include "latch_contract.hpp"
#include "lhd.hpp"
#include "lhd_kernel_internal.hpp"
#include "liberty_dff.hpp"
#include "node_util.hpp"
#include "option_text.hpp"
#include "rapidjson/document.h"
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
  bool clock_gate;
  uint64_t gate_min_bits;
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
  const auto number = [](std::string_view value) {
    uint64_t parsed = 0;
    std::from_chars(value.data(), value.data() + value.size(), parsed);
    return parsed;
  };
  const auto integer = [&](std::string_view flag) { return number(lint_value(opts, flag)); };
  Settings s;
  s.combloop = boolean("combloop.enable");
  s.clock_gate = boolean("clock_gate.enable");
  s.gate_min_bits = number(synth_set(opts, "clock.gate_min_bits", kDefaultClockGateMinBits));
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
  size_t writes = 0;
  size_t fixed_reads = 0;
  size_t fixed_writes = 0;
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
      result.writes += write;
      const auto address = sink.get_driver_pin();
      if (is_const(address) && !gu::const_of(address).has_unknowns()) {
        if (write) {
          ++result.fixed_writes;
        } else {
          ++result.fixed_reads;
        }
      }
    }
  }
  return result;
}

template <typename Is_control>
void check_memory(Writer& json, const Settings& settings, const Node& node, std::string_view module, Is_control&& is_control) {
  const auto [ports, writes, fixed_reads, fixed_writes, reset_ports, reset] = memory_ports(node, is_control);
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
    const auto reads = ports - writes;
    // A generated register bank can have thousands of constant-index uses. These
    // are graph accesses, not a requirement for as many independent SRAM ports.
    const auto suggestion = fixed_reads + fixed_writes == ports
                                ? "All addresses are fixed. Check repeated reads of the same entry and parallel register updates before inferring a memory"
                            : writes > 1 ? "Check whether writes are mutually exclusive before sharing a port. Preserve write priority on address collisions"
                            : reads > 1  ? "Check for shared read addresses before replicating the array or banking independent reads"
                                         : "Check whether the target memory supports concurrent reads and writes and the required read-during-write behavior";
    begin_issue(json, heavy ? "heavily-multiported-memory" : "multiported-memory",
                std::format("{} memory '{}' has {} ports ({} read, {} write)", heavy ? "Heavily multiported" : "Multiported", name, ports, reads, writes),
                suggestion, span, module);
    json.Key("read_ports");
    json.Uint64(reads);
    json.Key("write_ports");
    json.Uint64(writes);
    json.Key("fixed_address_reads");
    json.Uint64(fixed_reads);
    json.Key("fixed_address_writes");
    json.Uint64(fixed_writes);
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

// One finding per definition. A register on a port clock is covered only if every
// caller gates that port. Keep the results local to this lint run and graph.
using Callers = absl::flat_hash_map<const hhds::Graph*, std::vector<Node>>;
using Pin_key = std::pair<const hhds::Graph*, Pin>;
struct Clock_gating {
  const Options& opts;
  const Callers& callers;
  absl::flat_hash_map<const hhds::Graph*, livehd::latch_contract::Design_clocks> clocks;
  absl::flat_hash_map<Pin_key, bool> gated, dynamic;
  std::optional<std::vector<livehd::liberty::Icg_cell>> library;  // read when the first clock leaves a cell without a body

  enum class Signal { Clock, Enable };

  bool usable(const Pin& pin, Signal signal) {
    if (pin.is_invalid() || pin.is_const()) {
      return false;
    }
    auto& cache = signal == Signal::Clock ? gated : dynamic;
    const Pin_key key{pin.get_graph(), pin};
    // A recursive or unresolved clock connection cannot establish coverage.
    const auto [it, fresh] = cache.try_emplace(key, false);
    if (!fresh) {
      return it->second;
    }
    const bool result = inspect(pin, signal);
    cache[key] = result;  // recursion may have grown the table
    return result;
  }

  bool inspect(const Pin& pin, Signal signal) {
    namespace lc = livehd::latch_contract;
    const auto root = lc::control_root(pin, /*stop_at_clock_cell=*/true).net;
    if (root.is_invalid() || root.is_const()) {
      return false;
    }
    if (gu::is_graph_input_pin(root)) {
      const auto parents = callers.find(root.get_graph());
      if (parents == callers.end()) {
        return signal == Signal::Enable;
      }
      return std::ranges::all_of(parents->second, [&](const Node& instance) {
        const auto sink = instance.try_get_sink_pin(root.get_port_id());
        return !sink.is_invalid() && usable(sink.get_driver_pin(), signal);
      });
    }
    if (signal == Signal::Enable) {
      return true;
    }
    const auto& domain = clocks.try_emplace(root.get_graph(), root.get_graph()).first->second;
    if (const auto cone = lc::clock_op_of(root, domain)) {
      // Both required and optional enables count, including those of upstream cells.
      return std::ranges::any_of(cone->enables, [&](const Pin& en) { return usable(en, Signal::Enable); }) || usable(cone->clock, Signal::Clock);
    }
    // A gate with an internal enable expression (e.g. enable | scanmode)
    // cannot re-root that expression in the caller. Inspect its body instead.
    const auto node = root.get_master_node();
    if (gu::type_op_of(node) == Ntype_op::Sub) {
      if (const auto body = node.get_subnode_graph()) {
        const auto out = body->get_output_node().try_get_sink_pin(root.get_port_id());
        if (const auto inner = out.is_invalid() ? Pin{} : out.get_driver_pin(); !inner.is_invalid()) {
          return usable(inner, Signal::Clock);
        }
      }
      return library_gate(node, root);
    }
    return false;
  }

  // A Liberty clock gate instantiated by name has no body. The library names its pins.
  bool library_gate(const Node& instance, const Pin& out) {
    const auto io = instance.get_subnode_io();
    if (!io) {
      return false;
    }
    if (!library) {
      library.emplace();
      try {
        *library = livehd::liberty::scan_icg_cells(resolve_liberty(opts));
      } catch (const Lhd_error&) {  // mapping reports a missing or unreadable library
      } catch (const std::exception&) {
      }
    }
    const auto cell = std::ranges::find(*library, io->get_name(), &livehd::liberty::Icg_cell::name);
    if (cell == library->end() || !io->has_output(cell->out_pin) || io->get_output_port_id(cell->out_pin) != out.get_port_id()) {
      return false;
    }
    const auto driver = [&](const std::string& name) {
      const auto sink = name.empty() || !io->has_input(name) ? Pin{} : instance.try_get_sink_pin(io->get_input_port_id(name));
      return sink.is_invalid() ? Pin{} : sink.get_driver_pin();
    };
    // A test pin tied high holds the gate open.
    const auto test = driver(cell->test_pin);
    const bool open = !test.is_invalid() && test.is_const() && !test.is_known_false();
    return (!open && usable(driver(cell->en_pin), Signal::Enable)) || usable(driver(cell->clk_pin), Signal::Clock);
  }
};

void check_clock_gate(Writer& json, const Settings& settings, Clock_gating& gating, const Node& node, std::string_view module) {
  const auto q = node.get_driver_pin(0);
  const auto width = gu::bits_of(q);
  if (width <= 0 || static_cast<uint64_t>(width) <= settings.gate_min_bits) {
    return;
  }
  using Signal = Clock_gating::Signal;
  if (gating.usable(gu::get_driver_of_sink_name(node, "clock_pin"), Signal::Clock)) {
    return;
  }
  std::string_view reason;
  const auto terms = livehd::clock_gate::inferable_enable_terms(node, reason);
  if (std::ranges::any_of(terms, [&](const Pin& term) { return gating.usable(term, Signal::Enable); })) {
    return;
  }
  const auto name = gu::wire_name(q);
  const bool edge = reason == "unsupported-edge";
  const auto message = edge ? "uses a clock edge that automatic gating cannot handle" : "has no usable clock-gating enable";
  const auto suggestion = edge ? "Review gating at the clock source with a gate compatible with this edge"
                               : "If the register can hold its value, guard its write or supply a required or optional enable on its clock gate";
  begin_issue(json, "missing-clock-gate", std::format("Register '{}' ({} bits) {}", name, width, message), suggestion, gu::source_span_of(node), module);
  field(json, "reason", reason.empty() ? "constant-enable" : reason);
  field(json, "node", name);
  json.Key("width_bits");
  json.Uint64(width);
  json.Key("gate_min_bits");
  json.Uint64(settings.gate_min_bits);
  json.EndObject();
}

void check_graphs(Writer& json, const Options& opts, const Settings& settings, std::span<const hhds::Graph* const> roots) {
  std::vector<const hhds::Graph*> definitions(roots.begin(), roots.end());
  absl::flat_hash_set<const hhds::Graph*> seen(roots.begin(), roots.end());
  Callers callers;
  // Pin equality is local to its graph (it compares only the pin id), so key by graph too: otherwise the
  // same port of two modules (every module's input `reset` at one port id) is one entry.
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
  Clock_gating gating{opts, callers, {}, {}, {}, {}};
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
      const auto op = gu::type_op_of(node);
      if (settings.clock_gate && (op == Ntype_op::Flop || op == Ntype_op::Fflop)) {
        check_clock_gate(json, settings, gating, node, module);
      } else if (op == Ntype_op::Memory) {
        check_memory(json, settings, node, module,
                     [&](const Pin& pin) { return controls.contains(key_of(pin)) || (gu::signal_roles_of(pin) & livehd::attrs::signal_reset); });
      }
      scan_drivers(node);
    }
  }
}

void publish(const Options& opts, Result& result, const std::string& path, std::string_view bytes) {
  std::error_code error;
  std::filesystem::create_directories(opts.workdir, error);
  if (!error) {
    error = livehd::file_utils::write_file_atomic(path, bytes);
  }
  if (error) {
    livehd::diag::warn(opts.command == "compile" ? "lhd.compile" : "lhd.synth", "lint-write", "io")
        .msg("could not write '{}': {}", path, error.message())
        .emit();
  } else if (std::ranges::find(result.outputs, path) == result.outputs.end()) {
    result.outputs.push_back(path);
  }
}

void timing_hint(Writer& json, const rapidjson::Value& design) {
  const auto module = design.HasMember("module") && design["module"].IsString() ? design["module"].GetString() : "";
  const auto incomplete = [&](const char* key) { return design.HasMember(key) && design[key].IsBool() && !design[key].GetBool(); };
  const auto present = [&](const char* key) { return design.HasMember(key) && design[key].IsUint64() && design[key].GetUint64() != 0; };
  const bool native = present("native_state_nodes");
  const bool unclocked = present("unclocked_flops");
  const bool partial = design.HasMember("setup_summary") && design["setup_summary"].IsObject() && design["setup_summary"].HasMember("frequency_status")
                       && design["setup_summary"]["frequency_status"] == "incomplete_mapping";
  if (native || unclocked || partial || incomplete("constraints_complete") || incomplete("timing_cells_complete")) {
    begin_issue(json, "incomplete-timing", "Timing coverage is incomplete. The measured path may omit critical logic",
                unclocked || incomplete("constraints_complete") ? "Review unsupported constraints and clock bindings before comparing frequencies"
                : native ? "Check for unmapped state and power-on values. Preserve initialization with compatible cells or a verified power-on reset"
                         : "Check missing cell arcs and undriven pins before comparing frequencies",
                {}, module);
    for (const auto key : {"native_state_nodes", "opaque_logic_nodes", "unclocked_flops", "unsupported"}) {
      if (design.HasMember(key)) {
        json.Key(key);
        design[key].Accept(json);
      }
    }
    json.EndObject();
    return;
  }
  if (!design.HasMember("setup_summary") || !design["setup_summary"].IsObject()) {
    return;
  }
  const auto& summary = design["setup_summary"];
  if (!summary.HasMember("worst_setup") || !summary["worst_setup"].IsObject()) {
    return;
  }
  const auto& worst = summary["worst_setup"];
  if (!worst.HasMember("slack_ps") || !worst["slack_ps"].IsNumber() || worst["slack_ps"].GetDouble() >= 0 || !worst.HasMember("endpoint")
      || !worst["endpoint"].IsString()) {
    return;
  }
  const auto slack = worst["slack_ps"].GetDouble();
  const auto endpoint = worst["endpoint"].GetString();
  begin_issue(json, "setup-violation", std::format("Setup at '{}' misses by {:.2f} ps", endpoint, -slack),
              "Inspect the largest delay increments on the path in synth/timing.json. Compare load and logic depth before changing the driver", {}, module);
  field(json, "endpoint", endpoint);
  json.Key("slack_ps");
  json.Double(slack);
  if (summary.HasMember("shortest_periods_ps")) {
    json.Key("shortest_periods_ps");
    summary["shortest_periods_ps"].Accept(json);
  }
  if (worst.HasMember("path") && worst["path"].IsArray() && !worst["path"].Empty()) {
    const auto& first = worst["path"][0];
    if (first.IsObject() && first.HasMember("pin") && first["pin"].IsString()) {
      field(json, "startpoint", first["pin"].GetString());
    }
    // The mapped path counts actual sinks, unlike graph lint's word-level edges.
    const rapidjson::Value* peak = nullptr;
    for (const auto& point : worst["path"].GetArray()) {
      if (point.IsObject() && point.HasMember("pin") && point["pin"].IsString() && point.HasMember("fanout") && point["fanout"].IsUint64()
          && (!peak || point["fanout"].GetUint64() > (*peak)["fanout"].GetUint64())) {
        peak = &point;
      }
    }
    if (peak) {
      field(json, "peak_fanout_pin", (*peak)["pin"].GetString());
      json.Key("peak_fanout");
      json.Uint64((*peak)["fanout"].GetUint64());
    }
  }
  json.EndObject();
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
    check_graphs(json, opts, settings, roots);
  }
  json.EndArray();
  json.EndObject();
  const std::string_view bytes(buffer.GetString(), buffer.GetSize());
  publish(opts, result, path, bytes);
  // Replace any timing findings from an earlier run even if mapping fails or stops here.
  publish(opts, result, (std::filesystem::path(opts.workdir) / "hints.json").string(), bytes);
}

void write_synth_hints(const Options& opts, Result& result, const rapidjson::Value* sta) {
  const auto dir = std::filesystem::path(opts.workdir);
  const auto lint_path = (dir / "lint.json").string();
  if (std::ranges::find(result.outputs, lint_path) == result.outputs.end()) {
    return;
  }
  const auto bytes = livehd::file_utils::read_file(lint_path);
  rapidjson::Document lint;
  if (!bytes || lint.Parse(bytes->c_str()).HasParseError() || !lint.IsObject() || !lint.HasMember("issues") || !lint["issues"].IsArray()
      || !lint.HasMember("graph_checks_complete") || !lint["graph_checks_complete"].IsBool()) {
    return;
  }
  rapidjson::StringBuffer buffer;
  Writer json(buffer);
  // The lint report with timing issues ahead of its own: every other field is kept as it is.
  json.StartObject();
  for (const auto& member : lint.GetObject()) {
    json.Key(member.name.GetString(), member.name.GetStringLength());
    if (member.name != "issues") {
      member.value.Accept(json);
      continue;
    }
    json.StartArray();
    // Timing coverage and the worst endpoint take precedence over potentially thousands of graph findings.
    if (sta && sta->IsObject() && sta->HasMember("designs") && (*sta)["designs"].IsArray()) {
      for (const auto& design : (*sta)["designs"].GetArray()) {
        if (design.IsObject()) {
          timing_hint(json, design);
        }
      }
    }
    for (const auto& issue : member.value.GetArray()) {
      issue.Accept(json);
    }
    json.EndArray();
  }
  json.EndObject();
  publish(opts, result, (dir / "hints.json").string(), {buffer.GetString(), buffer.GetSize()});
}
}  // namespace lhd
