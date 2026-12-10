// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "lhd_synth_lint.hpp"

#include <algorithm>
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
#include "node_util.hpp"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

namespace lhd {
namespace {
namespace gu = livehd::graph_util;
using Writer = rapidjson::Writer<rapidjson::StringBuffer>;
using Pin = hhds::Pin_class;
using Node = hhds::Node_class;
using Span = livehd::diag::Span;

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

void check_memory(Writer& json, const Node& node, std::string_view module) {
  size_t ports = 0;
  const auto addr = Ntype::get_sink_pid(Ntype_op::Memory, "addr");
  for (auto sink : node.inp_sorted_pins()) {
    ports += sink.get_port_id() % Ntype::Memory_port_stride == addr;
  }
  const auto width = memory_dimension(node, "bits"), entries = memory_dimension(node, "size");
  const bool large = width > 0 && entries > (width > 63 ? 512 : 2048);
  if (ports <= 1 && !large) {
    return;
  }
  const auto span = gu::source_span_of(node);
  const auto name = gu::has_name(node) ? std::string(gu::node_name_of(node)) : gu::default_instance_name(node);
  if (ports > 1) {
    const bool heavy = ports > 3;
    begin_issue(json, heavy ? "heavily-multiported-memory" : "multiported-memory",
                std::format("{} memory '{}' has {} ports", heavy ? "Heavily multiported" : "Multiported", name, ports),
                "Check whether accesses can share a port or be split across banks", span, module);
    field(json, "node", name);
    json.Key("ports");
    json.Uint64(ports);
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

void check_fanout(Writer& json, const Pin& driver, std::string_view module) {
  const auto edges = driver.out_edges().size();
  if (edges <= 32) {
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
  const bool very_high = edges > 128;
  begin_issue(json, very_high ? "very-high-fanout" : "high-fanout",
              std::format("{} signal '{}' drives {} destination edges", very_high ? "Very high fanout" : "High fanout", name, edges),
              "Consider replicating the driver or partitioning load groups for a buffer tree", span, module, use_location);
  field(json, "node", name);
  json.Key("destination_edges");
  json.Uint64(edges);
  json.EndObject();
}

void check_graphs(Writer& json, std::span<const hhds::Graph* const> roots) {
  std::vector<const hhds::Graph*> definitions(roots.begin(), roots.end());
  absl::flat_hash_set<const hhds::Graph*> seen(roots.begin(), roots.end());
  absl::flat_hash_map<const hhds::Graph*, std::vector<Node>> callers;
  absl::flat_hash_set<Pin> controls;
  std::vector<Pin> pending;
  const auto mark = [&](const Pin& pin) {
    if (!pin.is_invalid() && !pin.is_const() && controls.insert(pin).second) {
      pending.push_back(pin);
    }
  };
  for (size_t i = 0; i < definitions.size(); ++i) {
    const auto* graph = definitions[i];
    for (const auto node : graph->body().nodes()) {
      const auto op = gu::type_op_of(node);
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
        if (!controls.contains(driver) && !(gu::signal_roles_of(driver) & (livehd::attrs::signal_clock | livehd::attrs::signal_reset))) {
          check_fanout(json, driver, module);
        }
      }
    };
    scan_drivers(graph->get_input_node());
    for (const auto node : graph->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Memory) {
        check_memory(json, node, module);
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
    if (diagnostic.code != "comb-loop" && diagnostic.code != "comb-loop-through-loop") {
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
    check_graphs(json, roots);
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
