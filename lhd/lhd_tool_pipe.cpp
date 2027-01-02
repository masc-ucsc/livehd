// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// lhd tool pipe: contract combinational paths between state occurrences.
#include <algorithm>
#include <format>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "bus_name.hpp"
#include "diag.hpp"
#include "export_file.hpp"
#include "lhd_kernel_internal.hpp"
#include "lhd_tool_inventory.hpp"
#include "memory_view.hpp"
#include "node_util.hpp"

namespace lhd {
namespace {
namespace gu = livehd::graph_util;
using Node = hhds::Occurrence_node;
using Pin = hhds::Occurrence_pin;

Tool_graphs pipe_roots(Options& opts, Result& res) {
  const auto ir = gather_ir_inputs(opts, "tool pipe");
  if (ir.lg_dirs.size() + ir.ln_dirs.size() != 1 || !opts.raw_args.empty()) {
    throw Lhd_error{"usage", "tool pipe needs one lg:DIR or ln:DIR", "e.g. lhd tools pipe lg:design --top cpu"};
  }

  Tool_graphs graphs;
  if (!ir.lg_dirs.empty()) {
    const auto& dir = ir.lg_dirs.front();
    check_lg_input_dir(dir);
    res.inputs.push_back(dir);
    graphs = tool_select_graphs(dir, opts);
  } else {
    // Reuse compile's IR lowering without saving a library or running proofs.
    opts.sets.emplace_back("compile.formal.mode", "none");
    auto design = compile_ir(opts, res, ir, /*need_design=*/true);
    if (res.status != "pass") {
      return {};
    }
    graphs = opts.top.empty() ? std::move(design.graphs) : Tool_graphs{pick_top_graph(design, {}, opts.top, {}, "tool pipe", "lhd.tool")};
  }
  if (graphs.empty()) {
    throw Lhd_error{"config", "tool pipe found no matching module", "check --top"};
  }
  return opts.top.empty() ? tool_roots(graphs) : graphs;
}

struct Member {
  Node node;
  std::string path;
};

struct State {
  std::string path;
  std::vector<Member> members;
};

class States : private Instance_names {
public:
  std::vector<State> collect(const Tool_graphs& roots) {
    // Treat a memory implemented as registers as one state boundary. The
    // occurrence handles retain a non-owning reference to this policy.
    static auto policy
        = [](const hhds::Instance_site& site) { return is_memory_instance(site.base_node()) ? hhds::Instance_action::opaque : hhds::Instance_action::descend; };
    std::vector<Member> members;
    absl::flat_hash_set<std::string> names;
    size_t opaque = 0;
    for (const auto& root : roots) {
      root_ = root.get();
      for (const auto& node : root->occurrences(policy).nodes()) {
        const bool module = gu::type_op_of(node) == Ntype_op::Sub;
        if (module && !is_memory_instance(node.base_node())) {
          opaque += !gu::is_property_marker(node) && !node.get_subnode_graph();
          continue;
        }
        // A combinational array is a Memory cell that holds no state.
        if (!module && (!gu::is_type_register(node) || (gu::type_op_of(node) == Ntype_op::Memory && gu::memory_view(node.base_node()).is_array()))) {
          continue;
        }
        const auto [logical, physical] = path_name(module ? around(node) : steps_of(node.path()));
        const auto leaf = gu::logical_hier_name(gu::default_instance_name(node.base_node()));
        auto path = in_root(logical) + "." + leaf;
        if (!names.insert(path).second) {
          // Two transparent wrappers may have hidden the only distinction.
          const auto base = in_root(physical) + "." + leaf;
          path = base;
          for (size_t i = 2; !names.insert(path).second; ++i) {
            path = std::format("{}#{}", base, i);
          }
        }
        members.push_back({node, std::move(path)});
      }
    }
    if (opaque != 0) {
      livehd::diag::warn("lhd.tool.pipe", "pipe-opaque", "unsupported")
          .msg("The pipeline omits state and paths inside {} {} without a graph body", opaque, opaque == 1 ? "instance" : "instances")
          .hint("for mapped cells, use the lg: or ln: artifact from lhd compile before technology mapping")
          .emit();
    }
    // Match tool register's split-bit convention. Keep the instance path and
    // any outer indices. A whole register already named x owns that name.
    std::vector<State> states;
    absl::flat_hash_map<std::string, size_t> buses;
    for (auto& member : members) {
      const auto piece = livehd::bus_name::parse_register_piece(member.path);
      const auto op = gu::type_op_of(member.node);
      if (piece && !names.contains(piece->base) && op != Ntype_op::Memory && op != Ntype_op::Sub
          && gu::bits_of(member.node.base_node().get_driver_pin(0)) == 1) {
        const auto [it, fresh] = buses.emplace(piece->base, states.size());
        if (fresh) {
          states.push_back({it->first, {}});
        }
        states[it->second].members.push_back(std::move(member));
      } else {
        states.push_back({std::move(member.path), {{member.node, {}}}});
      }
    }
    std::ranges::sort(states, before_in_path, &State::path);
    return states;
  }
};

size_t select_state(const std::vector<State>& states, const std::string& target) {
  const auto suffix = "." + target;
  std::optional<size_t> first, second;
  for (size_t i = 0; i < states.size(); ++i) {
    const auto& state = states[i];
    if (state.path == target || std::ranges::any_of(state.members, [&](const auto& m) { return m.path == target; })) {
      return i;
    }
    if (state.path.ends_with(suffix) || std::ranges::any_of(state.members, [&](const auto& m) { return m.path.ends_with(suffix); })) {
      if (!first) {
        first = i;
      } else {
        second = i;
      }
    }
  }
  if (second) {
    throw Lhd_error{"config", std::format("ambiguous --target '{}'", target),
                    std::format("use a full path, e.g. {} or {}", states[*first].path, states[*second].path)};
  }
  if (!first) {
    throw Lhd_error{"config", std::format("no register or memory matches --target '{}'", target), "omit --target to see all state paths"};
  }
  return *first;
}

// Follow values, addresses and controls such as enables. Dedicated clock and
// reset pins would otherwise make a reset synchronizer a pipeline stage of every register.
bool data_input(const Pin& pin) {
  const auto node = pin.get_master_node();
  const auto op = gu::type_op_of(node);
  const auto pid = pin.get_port_id();
  if (op == Ntype_op::Sub) {  // generated memory module
    for (const auto& decl : node.get_subnode_io()->get_input_pin_decls()) {
      if (decl.port_id == pid) {
        const std::string_view name = decl.name;
        return name != "clk" && !name.contains("_clock_") && name != std::format("memory_{}", Ntype::get_sink_pid(Ntype_op::Memory, "reset"));
      }
    }
    return false;
  }
  if (op == Ntype_op::Memory) {
    return pid % Ntype::Memory_port_stride != Ntype::get_sink_pid(op, "clock_pin") && pid != Ntype::get_sink_pid(op, "reset");
  }
  return pid != Ntype::get_sink_pid(op, "clock_pin") && pid != Ntype::get_sink_pid(op, "reset_pin");
}

struct Pipeline {
  std::vector<State> states;
  size_t prefix_length;
  std::vector<bool> visible;
  std::optional<size_t> focus;
  std::vector<std::vector<size_t>> readers;

  explicit Pipeline(const Tool_graphs& roots, const Options& opts)
      : states(States{}.collect(roots))
      , prefix_length(roots.size() == 1 ? roots.front()->get_name().size() + 1 : 0)
      , visible(states.size(), opts.tool_target.empty())
      , readers(states.size()) {
    absl::flat_hash_map<Node, size_t> ids;
    ids.reserve(states.size());
    for (size_t i = 0; i < states.size(); ++i) {
      for (const auto& member : states[i].members) {
        ids.emplace(member.node, i);
      }
    }
    // HHDS crosses instance boundaries and visits each pin once per cone.
    // Stop at the first state, including feedback into the seed itself.
    const auto walk = [&](size_t id, bool forward, std::vector<size_t>& next) {
      std::vector<Pin> seeds;
      for (const auto& member : states[id].members) {
        for (const auto& pin : forward ? member.node.out_sorted_pins() : member.node.inp_sorted_pins()) {
          if (forward || data_input(pin)) {
            seeds.push_back(pin);
          }
        }
      }
      auto visit = [&](const Pin&, const hhds::Occurrence_edge& edge) {
        using enum hhds::Walk_control;
        const auto& far = forward ? edge.sink : edge.driver;
        if (far.is_const()) {
          return prune;
        }
        const auto other = far.get_master_node();
        const auto op = gu::type_op_of(other);
        // A Memory that is not in ids is a combinational array.
        if (Ntype::is_comb(op) || (op == Ntype_op::Memory && !ids.contains(other))) {
          return follow;
        }
        return ids.contains(other) && (!forward || data_input(far)) ? yield_and_cut : prune;
      };
      const auto direction = forward ? hhds::Direction::forward : hhds::Direction::backward;
      for (const auto& pin : hhds::ReachablePinRange(std::move(seeds), {.direction = direction, .visit = visit})) {
        const auto other = ids.at(pin.get_master_node());
        // In a full walk each destination arrives in order. Even a wide
        // bus adds a single entry per reader, without a tree per edge.
        auto& row = readers[forward ? id : other];
        const auto dst = forward ? other : id;
        if (row.empty() || row.back() != dst) {
          row.push_back(dst);
        }
        if (!visible[other]) {
          visible[other] = true;
          next.push_back(other);
        }
      }
    };

    std::vector<size_t> next;
    if (opts.tool_target.empty()) {
      // Each destination's fanin suffices for the whole design.
      for (size_t i = 0; i < states.size(); ++i) {
        walk(i, false, next);
      }
      return;
    }
    focus = select_state(states, opts.tool_target);
    visible[*focus] = true;
    std::vector<size_t> level{*focus};
    const long depth = opts.tool_depth < 0 ? 1 : opts.tool_depth;
    for (long hop = 0; hop < depth && !level.empty(); ++hop) {
      next.clear();
      for (const auto id : level) {
        walk(id, false, next);
        walk(id, true, next);
      }
      level.swap(next);
    }
    // A focused walk may discover the same edge from both ends.
    for (auto& row : readers) {
      std::ranges::sort(row);
      row.erase(std::unique(row.begin(), row.end()), row.end());
    }
  }

  void write(std::ostream& out) const;
};

std::string quoted_dot(std::string_view text) {
  std::string result = "\"";
  for (const char c : text) {
    if (c == '"' || c == '\\') {
      result += '\\';
    }
    result += c == '\n' || c == '\r' ? ' ' : c;
  }
  return result + '"';
}

void Pipeline::write(std::ostream& out) const {
  out << "digraph pipeline {\n  rankdir=LR;\n  node [shape=box, style=filled, fillcolor=\"#eef4fa\"];\n";
  std::vector<std::string> ids(states.size());
  for (size_t i = 0; i < states.size(); ++i) {
    if (!visible[i]) {
      continue;
    }
    const auto& [path, members] = states[i];
    const auto op = gu::type_op_of(members.front().node);
    const bool memory = op == Ntype_op::Memory || op == Ntype_op::Sub;
    std::string src;
    for (const auto& member : members) {
      src = span_text(gu::source_span_of(member.node.base_node()));
      if (!src.empty()) {
        break;
      }
    }
    ids[i] = quoted_dot(path);
    out << "  " << ids[i] << " [label=" << quoted_dot(std::string_view{path}.substr(prefix_length))
        << ", kind=" << quoted_dot(memory ? "memory" : Ntype::get_name(op)) << ", src=" << quoted_dot(src)
        << ", tooltip=" << quoted_dot(src.empty() ? path : path + "  " + src);
    if (memory) {
      out << ", shape=cylinder, fillcolor=\"#def4eb\"";
    }
    if (focus == i) {
      out << ", color=\"#bb5800\", penwidth=2.5";
    }
    out << "];\n";
  }
  for (size_t from = 0; from < readers.size(); ++from) {
    for (const auto to : readers[from]) {
      out << "  " << ids[from] << " -> " << ids[to] << ";\n";
    }
  }
  out << "}\n";
}
}  // namespace

void tool_pipe(Options& opts, Result& res) {
  if (!opts.libs.empty()) {
    throw Lhd_error{"usage", "tool pipe does not load --lib cell models", "use the lg: or ln: artifact from lhd compile before technology mapping"};
  }
  if (!opts.tool_kinds.empty()) {
    throw Lhd_error{"usage", "tool pipe expects a state name for --target", "use tool tree to list instances by kind"};
  }
  if (opts.tool_target.empty() && opts.tool_depth >= 0) {
    throw Lhd_error{"usage", "tool pipe needs --target NAME with --depth", "select one register or memory by name or hierarchical path"};
  }
  const auto roots = pipe_roots(opts, res);
  if (res.status != "pass") {
    return;
  }
  const Pipeline pipeline(roots, opts);
  if (const auto* file = find_slot(opts.emits, "graphviz")) {
    if (auto ec = stream_export_file(file->path, [&](std::ostream& out) { pipeline.write(out); })) {
      throw Lhd_error{"config", std::format("cannot write {}: {}", file->path, ec.message()), ""};
    }
    res.outputs.push_back(file->path);
  } else {
    pipeline.write(std::cout);
    if (!std::cout.flush()) {
      throw Lhd_error{"config", "cannot write pipeline graph to stdout", ""};
    }
  }
}
}  // namespace lhd
