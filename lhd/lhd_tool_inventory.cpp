// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// What the state inventories (`lhd tool memory`, `lhd tool register`) share:
// the input, the instance names and the table.
#include "lhd_tool_inventory.hpp"

#include <filesystem>
#include <format>

#include "graph_library_singleton.hpp"
#include "lhd_kernel_internal.hpp"
#include "node_util.hpp"

namespace lhd {
namespace fs = std::filesystem;
namespace gu = livehd::graph_util;

Instance_names::Steps Instance_names::steps_of(const hhds::Occurrence_path& path) {
  const auto steps = path.steps();
  return {steps.begin(), steps.end()};
}
Instance_names::Steps Instance_names::around(const hhds::Occurrence_node& node) {
  auto steps = steps_of(node.path());
  steps.pop_back();
  return steps;
}

const Instance_names::Site& Instance_names::site_of(const hhds::Occurrence_step& step) {
  const auto [it, fresh] = sites_.try_emplace({step.subnode.gid, static_cast<uint64_t>(step.subnode.value)});
  if (fresh) {
    auto& site = it->second;
    const auto parent = root_->get_io()->get_library()->get_graph(step.subnode.gid);
    site.node = parent->get_node(hhds::Class_index{step.subnode.value});
    site.logical = gu::logical_hier_name(gu::node_name_of(site.node), true);
    site.physical = gu::default_instance_name(site.node);
    if (step.ordinal) {
      for (const auto& other : parent->body().nodes()) {
        if (other.get_debug_nid() >= site.node.get_debug_nid()) {
          break;
        }
        if (const auto loop = other.subnode_loop()) {
          site.first_ordinal += loop->count;
        }
      }
    }
  }
  return it->second;
}

std::pair<std::string, std::string> Instance_names::path_name(const Steps& steps) {
  std::pair<std::string, std::string> path;
  const auto append = [](std::string& to, const std::string& component) {
    if (!component.empty()) {
      to += (to.empty() ? "" : ".") + component;
    }
  };
  for (const auto& step : steps) {
    const auto& site = site_of(step);
    const auto copy = step.ordinal ? std::format("__li{}", site.first_ordinal + *step.ordinal) : std::string{};
    append(path.first, site.logical + copy);
    append(path.second, site.physical + copy);
  }
  return path;
}

std::string Instance_names::in_root(std::string_view below) const {
  return below.empty() ? std::string(root_->get_name()) : std::format("{}.{}", root_->get_name(), below);
}

std::string Instance_names::net_name(const hhds::Occurrence_pin& pin) {
  const auto base = pin.base_pin();
  if (base.is_const()) {
    return gu::const_of(base).to_pyrope();
  }
  // The path of an instance's own pin ends at the instance.
  const bool instance = !gu::is_graph_input_pin(base) && gu::type_op_of(base.get_master_node()) == Ntype_op::Sub;
  const auto [logical, physical] = path_name(steps_of(pin.path()));
  if (instance) {
    const auto io = base.get_master_node().get_subnode_io();
    std::string port = std::format("p{}", base.get_port_id());
    if (io) {
      for (const auto& decl : io->get_output_pin_decls()) {
        if (decl.port_id == base.get_port_id()) {
          port = decl.name;
        }
      }
    }
    return in_root(std::format("{}.{}", logical.empty() ? physical : logical, port));
  }
  return in_root(logical.empty() ? gu::wire_name(base) : std::format("{}.{}", logical, gu::wire_name(base)));
}

std::vector<State_record::Scope> Instance_names::scopes_of(const Steps& steps, const hhds::Graph* innermost, const std::string& name) {
  std::vector<State_record::Scope> scopes{
      {innermost, name}
  };
  auto library = root_->get_io()->get_library();
  std::string inner = name;
  for (auto step = steps.rbegin(); step != steps.rend(); ++step) {
    const auto& component = path_name({*step}).first;
    if (!component.empty()) {
      inner = component + "." + inner;
    }
    scopes.push_back({library->get_graph(step->subnode.gid).get(), inner});
  }
  return scopes;
}

int Instance_names::level_of(const Steps& steps) {
  int level = 0;
  for (const auto& step : steps) {
    level += step.ordinal || !site_of(step).logical.empty();
  }
  return level;
}

std::optional<int64_t> Instance_names::loop_index(const hhds::Occurrence_pin& pin) {
  if (!gu::is_graph_input_pin(pin.base_pin())) {
    return std::nullopt;
  }
  const auto steps = steps_of(pin.path());
  if (steps.empty() || !steps.back().ordinal) {
    return std::nullopt;
  }
  const auto loop = site_of(steps.back()).node.subnode_loop();
  return loop && loop->index_input && *loop->index_input == pin.get_port_id() ? std::optional{loop->index_at(*steps.back().ordinal)} : std::nullopt;
}

bool is_memory_instance(const hhds::Node_class& site) {
  const auto body = site.get_subnode_gid() == hhds::Gid_invalid ? nullptr : site.get_subnode_graph();
  return body && body->get_input_node().attr(livehd::attrs::memory_module).has();
}

Tool_graphs tool_roots(const Tool_graphs& graphs) {
  std::set<hhds::Gid> children;
  for (const auto& graph : graphs) {
    for (const auto& node : graph->body().nodes()) {
      if (node.get_subnode_gid() != hhds::Gid_invalid && node.get_subnode_gid() != graph->get_gid()) {
        children.insert(node.get_subnode_gid());
      }
    }
  }
  Tool_graphs roots;
  for (const auto& graph : graphs) {
    if (!children.contains(graph->get_gid())) {
      roots.push_back(graph);
    }
  }
  std::ranges::sort(roots, {}, [](const auto& graph) { return std::string(graph->get_name()); });
  return roots;
}

Tool_graphs load_cell_models(const Options& opts) {
  Tool_graphs models;
  for (const auto& lib : opts.libs) {
    if (lib.kind != "lg") {
      throw Lhd_error{"usage", std::format("tool --lib expects lg:DIR, got '{}:'", lib.kind),
                      "the cell-model library, e.g. --lib lg:models (`lhd pass liberty gensim cells.lib --emit-dir lg:models`)"};
    }
    if (!fs::is_directory(lib.path)) {
      throw Lhd_error{"missing_file", std::format("tool --lib not found: {}", lib.path), ""};
    }
    auto& library = livehd::Hhds_graph_library::instance(lib.path);
    for (const hhds::Gid id : library.all_gids()) {
      if (auto graph = library.get_graph(id)) {
        models.push_back(std::move(graph));
      }
    }
  }
  return models;
}

namespace {
Tool_graphs compiled_graphs(Options& opts, Result& res, const std::vector<std::string>& files) {
  Options compile = opts;
  compile.files = files;
  compile.language = files.empty() || !files.front().ends_with(".prp") ? "verilog" : "pyrope";
  for (const auto& file : files) {
    if (file.ends_with(".prp") != (compile.language == "pyrope")) {
      throw Lhd_error{"usage", "cannot mix pyrope and verilog sources", "compile one side to lg: first"};
    }
  }
  // An inventory proves nothing about the design.
  compile.sets.emplace_back("compile.formal.mode", "none");
  auto design = compile_sources(compile, res, gather_ir_inputs(compile, "tool"), /*need_design=*/true);
  opts.workdir = compile.workdir;
  opts.workdir_scratch = compile.workdir_scratch;
  Tool_graphs graphs;
  for (const auto& graph : design.graphs) {
    if (graph) {
      graphs.push_back(graph);
    }
  }
  if (opts.top.empty()) {
    return graphs;
  }
  std::vector<std::string> names;
  for (const auto& graph : graphs) {
    names.emplace_back(graph->get_name());
  }
  const auto top = resolve_top_name(names, opts.top, "lhd.tool");
  std::erase_if(graphs, [&](const auto& graph) { return graph->get_name() != top; });
  return graphs;
}
}  // namespace

Tool_input tool_inventory_input(Options& opts, Result& res, const std::vector<std::string>& args, std::string_view verb, const Tool_fields& fields) {
  std::vector<std::string> dirs, files;
  Tool_input input;
  for (const auto& arg : args) {
    const auto separator = arg.find_first_of(":=<>~");
    const bool filter = separator != std::string::npos && fields.known(std::string_view{arg}.substr(0, separator));
    const auto kind = filter ? std::string{} : tool_input_kind(arg);
    if (kind == "lg") {
      dirs.push_back(arg.substr(arg.find(':') + 1));
    } else if (kind == "src") {
      const auto scheme = arg.starts_with("verilog:") || arg.starts_with("pyrope:") ? arg.find(':') + 1 : 0;
      files.push_back(arg.substr(scheme));
    } else if (kind == "ln") {
      throw Lhd_error{"usage", std::format("tool {} reads an lg: library or .prp/.v/.sv sources", verb), "compile the ln: units with --emit-dir lg:DIR first"};
    } else {
      input.filters.push_back(parse_tool_filter(arg, fields));
    }
  }
  for (const auto& in : opts.ins) {
    if (in.kind == "lg") {
      dirs.push_back(in.path);
    }
  }
  const bool sources = !files.empty() || !opts.raw_args.empty();
  if (sources == !dirs.empty() || dirs.size() > 1) {
    throw Lhd_error{"usage", std::format("tool {} takes one lg: library or one set of sources", verb),
                    std::format("e.g. `lhd tool {0} lg:dir --top m` or `lhd tool {0} x.prp`", verb)};
  }

  Tool_graphs graphs;
  if (sources) {
    graphs = compiled_graphs(opts, res, files);
    if (res.status != "pass") {
      return input;
    }
  } else {
    check_lg_input_dir(dirs.front());
    graphs = tool_select_graphs(dirs.front(), opts);
  }
  if (graphs.empty()) {
    throw Lhd_error{"config", "no matching module", "check --top"};
  }
  input.roots = opts.top.empty() ? tool_roots(graphs) : graphs;
  return input;
}

std::string site_text(const std::string& file, uint64_t line, uint64_t column) {
  return column == 0 ? std::format("{}:{}", file, line) : std::format("{}:{}:{}", file, line, column);
}

std::string span_text(const hhds::Source_span& span) {
  return span.file.empty() || !span.start_line ? std::string{} : site_text(span.file, *span.start_line, span.start_col.value_or(0));
}

bool before_in_path(std::string_view a, std::string_view b) {
  const auto digits = [](std::string_view text) { return std::min(text.find_first_not_of("0123456789"), text.size()); };
  while (!a.empty() && !b.empty()) {
    const auto na = digits(a), nb = digits(b);
    if (na != 0 && nb != 0) {
      if (na != nb || a.substr(0, na) != b.substr(0, nb)) {
        return na != nb ? na < nb : a.substr(0, na) < b.substr(0, nb);
      }
      a.remove_prefix(na);
      b.remove_prefix(nb);
      continue;
    }
    if (a.front() != b.front()) {
      return a.front() < b.front();
    }
    a.remove_prefix(1);
    b.remove_prefix(1);
  }
  return a.size() < b.size();
}

std::string tool_table(const std::vector<std::vector<std::string>>& rows, std::string_view align, const std::vector<std::string>& details) {
  std::string out;
  std::vector<size_t> widths(rows.front().size());
  for (const auto& row : rows) {
    for (size_t i = 0; i < row.size(); ++i) {
      widths[i] = std::max(widths[i], row[i].size());
    }
  }
  for (size_t i = 0; i < rows.size(); ++i) {
    std::string line;
    for (size_t c = 0; c < rows[i].size(); ++c) {
      line += align[c] == '>' ? std::format("{:>{}}  ", rows[i][c], widths[c]) : std::format("{:<{}}  ", rows[i][c], widths[c]);
    }
    line.erase(line.find_last_not_of(' ') + 1);
    out += line + '\n';
    if (i != 0 && !details.empty()) {
      out += details[i - 1];
    }
  }
  return out;
}
}  // namespace lhd
