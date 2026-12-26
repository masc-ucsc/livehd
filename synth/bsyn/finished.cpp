// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "finished.hpp"

#include <algorithm>
#include <format>
#include <iomanip>
#include <sstream>
#include <tuple>

#include "core/file_utils.hpp"
#include "core/hash_util.hpp"
#include "core/worker_pool.hpp"
#include "cross_wires.hpp"
#include "diag.hpp"
#include "graph_library_singleton.hpp"
#include "kept_logic.hpp"
#include "node_util.hpp"
#include "pass/semdiff/semdiff.hpp"

namespace livehd::bsyn {
namespace fs = std::filesystem;
using Library = hhds::GraphLibrary;
using Names = Finished::Names;
using Modules = Finished::Modules;

namespace {
constexpr std::string_view kIndex = "modules.txt";

std::optional<std::string> digest_of(hhds::Graph& graph) {
  const auto digest = semdiff::canonical_digest(&graph, {}, semdiff::Sub_fold::interface);
  if (!digest.valid) {
    return {};
  }
  // Whole-body replacement also replaces the mapping and routing protections,
  // which are deliberately outside the logical digest.
  auto key = std::format("{:016x}{:016x}", digest.h0, digest.h1);
  const bool pins = graph.has_attr(attrs::preroute_net_exclude) || graph.has_attr(attrs::signal_roles) || graph.has_attr(attrs::pcrs_clock_driver);
  if (pins || graph.has_attr(attrs::user_cell) || graph.has_attr(attrs::preroute_exclude)) {
    auto marks = hash_util::kFnv1a64_offset;
    const auto visit = [&](const hhds::Node_class& node) {
      const auto record = [&](uint64_t flags, uint64_t port) {
        if (flags) {
          marks = hash_util::combine64(marks, node.get_debug_nid());
          marks = hash_util::fnv1a64(node.get_name(), marks);
          marks = hash_util::combine64(hash_util::combine64(marks, port), flags);
        }
      };
      record(node.attr(attrs::user_cell).has() | (node.attr(attrs::preroute_exclude).has() << 1), 0);
      if (pins) {
        for (const auto& pin : node.out_sorted_pins()) {
          record(graph_util::signal_roles_of(pin) | (graph_util::preroute_net_excluded(pin) << 8) | (graph_util::is_published_clock_driver(pin) << 9),
                 uint64_t{1} + pin.get_port_id());
        }
      }
    };
    visit(graph.get_input_node());
    for (const auto node : graph.body().nodes()) {
      visit(node);
    }
    if (marks != hash_util::kFnv1a64_offset) {
      key += std::format("-{:016x}", marks);
    }
  }
  return key;
}

// The modules of a directory with netlists.
struct Row {
  Finished::Logic logic;
  std::string netlist;  // a digest of the one in the directory
};
using Rows = std::map<std::string, Row, std::less<>>;

// The checksum of modules.txt covers the index alone. Check each body before
// installing it or using its wiring as evidence for an edit across modules.
std::shared_ptr<hhds::Graph> verified(Library& library, const std::string& name, const Row& row) {
  const auto io = library.find_io(name);
  if (row.netlist.empty() || !io || !io->has_graph()) {
    return {};
  }
  try {
    auto graph = io->get_graph();
    if (graph && digest_of(*graph) == row.netlist) {
      return graph;
    }
  } catch (const std::runtime_error&) {
    // HHDS may first read the body here.
  }
  return {};
}

std::optional<Rows> read_index(const fs::path& directory, std::string_view identity) {
  const auto text = directory.empty() ? std::nullopt : file_utils::read_file((directory / kIndex).string());
  const auto end = text ? text->find('\n') : std::string::npos;
  if (end == std::string::npos) {
    return {};
  }
  const auto lines = text->substr(end + 1);
  if (text->substr(0, end) != std::format("{} {:016x}", identity, hash_util::fnv1a64(lines))) {
    return {};
  }
  Rows result;
  std::istringstream in(lines);
  std::string name;
  Row row;
  while (in >> std::quoted(name) >> std::quoted(row.logic.mapped) >> row.logic.edits >> row.logic.group >> std::quoted(row.netlist)) {
    result.insert_or_assign(name, row);
  }
  return result;
}

bool load(Library& library, const fs::path& directory) {
  try {
    library.load(directory.string());
    return true;
  } catch (const std::runtime_error&) {
    return false;
  }
}

// Reuse saved bodies only if they still match the index. Otherwise a mismatched
// body would survive every subsequent save with the same mapping.
void write(const fs::path& directory, std::string_view identity, Library& library, std::string_view top, Rows rows) {
  if (directory.empty()) {
    return;
  }
  // Writers share a staging directory and read from the previous generation.
  file_utils::File_lock writer;
  std::string why;
  if (!writer.open(directory.string() + ".write.lock", why) || !writer.exclusive()) {
    diag::warn("pass.tmap", "finished-netlists", "io").msg("cannot lock {}", directory.string()).emit();
    return;
  }
  auto before = read_index(directory, identity).value_or(Rows{});
  Library next;  // saving moves the source positions of a library into its shared table
  if (!before.empty() && !load(next, directory)) {
    before.clear();
  }
  Names reached{std::string(top)};
  std::vector<std::string> pending(reached.begin(), reached.end());
  while (!pending.empty()) {
    const auto name = std::move(pending.back());
    pending.pop_back();
    const auto io = library.find_io(name);
    if (!io) {
      continue;
    }
    const auto graph = io->has_graph() ? io->get_graph() : nullptr;
    if (!graph) {
      if (!next.find_io(name)) {
        declare_module(next, *io);
      }
      continue;
    }
    const auto here = rows.find(name), there = before.find(name);
    const bool same = here != rows.end() && there != before.end() && !here->second.netlist.empty() && here->second.netlist == there->second.netlist
                      && here->second.logic.same_netlist(there->second.logic) && verified(next, name, there->second);
    if (const auto known = same ? next.find_io(name) : nullptr; (!known || !same_ports(*known, *io)) && !next.copy_from(library, name)) {
      return;
    }
    for (const auto node : graph->body().nodes()) {
      if (const auto child = node.get_subnode_io(); child && reached.emplace(child->get_name()).second) {
        pending.emplace_back(child->get_name());
      }
    }
  }
  for (const auto gid : next.all_gids()) {
    if (const auto io = next.find_io(gid); io && !reached.contains(io->get_name())) {
      next.delete_graphio(io);
    }
  }
  std::ostringstream lines;
  for (const auto& [name, row] : rows) {
    if (const auto io = next.find_io(name); io && io->has_graph()) {
      lines << std::quoted(name) << ' ' << std::quoted(row.logic.mapped) << ' ' << row.logic.edits << ' ' << row.logic.group << ' '
            << std::quoted(row.netlist) << '\n';
    }
  }
  // The index names the netlists beside it. Without one the directory counts as empty, so no crash can pair it with others.
  const auto fresh = fs::path(directory.string() + ".new");
  std::error_code ec;
  fs::remove_all(fresh, ec);
  next.save(fresh.string());
  const auto error
      = file_utils::write_file_atomic((fresh / kIndex).string(), std::format("{} {:016x}\n{}", identity, hash_util::fnv1a64(lines.str()), lines.str()));
  if (!error) {
    fs::remove_all(directory, ec);
    fs::rename(fresh, directory, ec);
  }
  if (error || ec) {
    diag::warn("pass.tmap", "finished-netlists", "io").msg("cannot write {}", directory.string()).emit();
  }
}

using Children = std::map<std::string, std::vector<std::shared_ptr<hhds::GraphIO>>, std::less<>>;
// What each module instantiates.
Children children_of(Library& library, const auto& wanted) {
  Children result;
  for (const auto gid : library.all_gids()) {
    const auto io = library.find_io(gid);
    if (!io || !io->has_graph() || !wanted(io->get_name())) {
      continue;
    }
    std::set<hhds::Gid> seen;
    auto& children = result[std::string(io->get_name())];
    for (const auto node : io->get_graph()->body().nodes()) {
      if (auto child = node.get_subnode_io(); child && seen.insert(child->get_gid()).second) {
        children.push_back(std::move(child));
      }
    }
  }
  return result;
}

// Give the netlists to `library`. A cell that it has not used yet is declared.
Names take(Library& library, const Library& from, const Names& modules, const Children& children) {
  Names result;
  for (const auto& name : modules) {
    for (const auto& child : children.at(name)) {
      if (!library.find_io(child->get_name())) {
        declare_module(library, *child);
      }
    }
    const auto recorded = from.find_io(name);
    if (same_ports(*recorded, *library.find_io(name)) ? library.replace_body_from(name, *recorded->get_graph()) : library.copy_from(from, name)) {
      result.insert(name);
    }
  }
  return result;
}
// What tells a module besides its name: its ports, and the registers, memories and instances in it.
Names landmarks(hhds::Graph& graph, const Cell_functions& functions) {
  Names result;
  for (const auto* ports : {&graph.get_io()->get_input_pin_decls(), &graph.get_io()->get_output_pin_decls()}) {
    for (const auto& port : *ports) {
      result.insert("port " + port.name);
    }
  }
  for (const auto node : graph.body().nodes()) {
    const auto io = node.get_subnode_io();
    if (!node.get_name().empty() && !(io && functions.find(io->get_name()).second)) {
      result.emplace(node.get_name());
    }
  }
  return result;
}
}  // namespace

Modules Finished::digests(Library& library) {
  Modules result;
  for (const auto gid : library.all_gids()) {
    if (!library.has_graph(gid)) {
      continue;
    }
    const auto graph = library.get_graph(gid);
    // An unknown module must still count towards the size of the design.
    result.emplace(graph->get_name(), Logic{.mapped = digest_of(*graph).value_or("")});
  }
  return result;
}

void Finished::crossed(Modules& mapped, const Crossings& edits) {
  for (const auto& [name, crossing] : edits) {
    auto& logic = mapped[name];
    std::tie(logic.edits, logic.group) = crossing;
  }
}

std::optional<Modules> Finished::unchanged(const Modules& now) const {
  const auto rows = read_index(directory_, identity_);
  if (!rows) {
    return {};
  }
  Modules result;
  for (const auto& [name, row] : *rows) {
    if (const auto at = now.find(name); at != now.end() && at->second.same_netlist(row.logic) && at->second.edits == row.logic.edits) {
      result.emplace(name, row.logic);
    }
  }
  return result;
}

Names Finished::restore(Library& library, const Modules& modules) const {
  Library saved;
  const auto rows = modules.empty() ? std::nullopt : read_index(directory_, identity_);
  if (!rows || !load(saved, directory_)) {
    return {};
  }
  Names fitting;
  for (const auto& [name, logic] : modules) {
    const auto from = saved.find_io(name), to = library.find_io(name);
    const auto row = rows->find(name);
    if (row != rows->end() && row->second.logic.same_netlist(logic) && row->second.logic.edits == logic.edits && row->second.logic.group == logic.group
        && from && to && to->has_graph()
        && same_ports(*from, *to) && verified(saved, name, row->second)) {
      fitting.insert(name);
    }
  }
  const auto children = children_of(saved, [&](std::string_view name) { return fitting.contains(name); });
  std::erase_if(fitting, [&](const auto& name) {
    return !std::ranges::all_of(children.at(name), [&](const auto& child) {
      const auto here = library.find_io(child->get_name());
      return here ? same_ports(*child, *here) : !child->has_graph();
    });
  });
  std::set<uint64_t> broken;  // the groups with a module that stays as it is
  // A changed member is already absent from the caller's unchanged set.
  for (const auto& [name, row] : *rows) {
    if (row.logic.group && !fitting.contains(name)) {
      broken.insert(row.logic.group);
    }
  }
  std::erase_if(fitting, [&](const auto& name) { return broken.contains(modules.find(name)->second.group); });
  return take(library, saved, fitting, children);
}

Finished::Carried Finished::carry(Library& library, Modules& mapped, const tmap::Match_library& cells,
                                  std::span<const std::vector<liberty::Dff_cell>> registers, unsigned threads) const {
  const auto rows = read_index(directory_, identity_);
  Library finished, before;
  if (!rows || !load(finished, directory_)) {
    return {};
  }
  const auto mapper_rows = read_index(mapper_, kIndex);
  const bool parts = mapper_rows && load(before, mapper_);
  const auto group_of = [&](std::string_view name) {
    const auto at = rows->find(name);
    return at == rows->end() ? uint64_t{0} : at->second.logic.group;
  };
  const auto graph_in = [](Library& from, std::string_view name) {
    const auto io = from.find_io(name);
    return io && io->has_graph() ? io->get_graph() : nullptr;
  };
  // The netlist of the last run that the mapper left for the finished one.
  const auto mapped_before = [&](const std::string& name) {
    const auto at = parts ? mapper_rows->find(name) : Rows::const_iterator{};
    return parts && at != mapper_rows->end() && at->second.logic.same_netlist(rows->at(name).logic) ? verified(before, name, at->second) : nullptr;
  };

  // The modules that come back as a whole.
  Names whole;
  std::map<uint64_t, Names> groups;
  for (const auto& [name, row] : *rows) {
    const auto now = mapped.find(name);
    if (now != mapped.end() && now->second.same_netlist(row.logic) && graph_in(library, name) && verified(finished, name, row)) {
      whole.insert(name);
    }
    if (row.logic.group) {
      groups[row.logic.group].insert(name);
    }
  }
  const auto complete = [&](uint64_t group) { return !group || std::ranges::all_of(groups.at(group), [&](const auto& name) { return whole.contains(name); }); };
  const auto children = children_of(finished, [&](std::string_view name) { return whole.contains(name); });
  const auto fits = [&](const std::string& name) {
    const auto group = group_of(name);
    return complete(group) && (group || same_ports(*finished.find_io(name), *library.find_io(name)))
           && std::ranges::all_of(children.at(name), [&](const auto& child) {
                if (whole.contains(child->get_name())) {
                  return true;
                }
                const auto here = library.find_io(child->get_name());
                return !group_of(child->get_name()) && (here ? same_ports(*child, *here) : !child->has_graph());
              });
  };
  // The modules around those of a group have the wires of its edits. One that this run changed can get them again.
  const Cell_functions functions(cells);
  std::map<std::string, Names, std::less<>> users;  // of the modules in groups
  for (const auto& [name, inside] : children_of(library, [](std::string_view) { return true; })) {
    for (const auto& child : inside) {
      if (group_of(child->get_name())) {
        users[std::string(child->get_name())].insert(name);
      }
    }
  }
  std::map<std::pair<uint64_t, std::string>, std::optional<Cross_wires>> wires;
  const auto rewired = [&](uint64_t group, const std::string& name) {
    const auto [at, fresh] = wires.try_emplace({group, name});
    if (fresh && rows->contains(name)) {
      const auto now = graph_in(library, name), old = mapped_before(name), done = verified(finished, name, rows->at(name));
      if (now && old && done) {
        at->second = Cross_wires::find(*now, *old, *done, groups.at(group), functions);
      }
    }
    return at->second.has_value();
  };
  for (bool again = true; again;) {
    again = std::erase_if(whole, [&](const auto& name) { return !fits(name); }) > 0;
    for (const auto& [group, members] : groups) {
      const auto keeps = [&](const std::string& user) { return members.contains(user) || whole.contains(user) || rewired(group, user); };
      if (complete(group) && !std::ranges::all_of(members, [&](const auto& name) { return std::ranges::all_of(users[name], keeps); })) {
        std::erase_if(whole, [&](const auto& name) { return members.contains(name); });
        again = true;
      }
    }
  }
  Carried result;
  result.part.modules = take(library, finished, whole, children);
  if (result.part.modules != whole) {
    throw std::runtime_error("cannot take back a netlist of the last run");
  }
  for (const auto& name : whole) {
    mapped.insert_or_assign(name, rows->at(name).logic);
  }
  for (const auto& [at, made] : wires) {
    const auto& [group, user] = at;
    if (made && complete(group) && !whole.contains(user)) {
      made->connect();
      auto& edits = mapped[user].edits;
      edits = hash_util::fnv1a64(std::format("{:x} {:x} {}", edits, rows->at(user).logic.edits, group));
    }
  }

  // Of the others, what the last run made of the same logic.
  struct Part {
    std::string name;
    std::shared_ptr<hhds::Graph> now, mapped, finished;
    std::optional<Kept_logic> kept;
  };
  std::vector<Part> work, renamed;
  const auto part_of = [&](const std::string& name, const std::string& last) {
    return Part{.name = name, .now = graph_in(library, name), .mapped = mapped_before(last), .finished = verified(finished, last, rows->at(last)), .kept = {}};
  };
  for (const auto& [name, logic] : mapped) {
    if (!whole.contains(name)) {
      auto part = rows->contains(name) ? part_of(name, name) : Part{.name = name, .now = graph_in(library, name), .mapped = {}, .finished = {}, .kept = {}};
      (part.now && part.mapped && part.finished ? work : renamed).push_back(std::move(part));
    }
  }
  // A color goes by one of its registers or outputs. An edit that takes this one away gives it another name.
  std::vector<std::string> gone;
  std::map<std::string, std::vector<size_t>, std::less<>> places;  // of the registers and ports of these
  for (const auto& [name, row] : *rows) {
    if (const auto graph = mapped.contains(name) ? nullptr : mapped_before(name)) {
      for (auto& mark : landmarks(*graph, functions)) {
        places[std::move(mark)].push_back(gone.size());
      }
      gone.push_back(name);
    }
  }
  for (auto& part : renamed) {
    std::map<size_t, size_t> common;
    for (const auto& mark : part.now ? landmarks(*part.now, functions) : Names{}) {
      if (const auto at = places.find(mark); at != places.end()) {
        for (const auto place : at->second) {
          ++common[place];
        }
      }
    }
    if (const auto best = std::ranges::max_element(common, {}, [](const auto& entry) { return entry.second; }); best != common.end()) {
      if (auto found = part_of(part.name, gone[best->first]); found.mapped && found.finished) {
        work.push_back(std::move(found));
      }
    }
  }
  for (const auto& part : work) {
    for (const auto node : part.finished->body().nodes()) {
      if (const auto child = node.get_subnode_io(); child && !child->has_graph() && !library.find_io(child->get_name())) {
        declare_module(library, *child);
      }
    }
  }
  parallel_for_each(work.size(), std::min<size_t>(threads, work.size()), [&] {
    return [&](size_t i) {
      auto& part = work[i];
      part.kept = keep_logic(library, *part.now, *part.mapped, *part.finished, functions, registers);
    };
  });
  std::map<std::string, size_t, std::less<>> cells_of;
  for (const auto& [name, logic] : mapped) {
    if (const auto graph = graph_in(library, name)) {
      auto& count = cells_of[name];
      for (const auto node : graph->body().nodes()) {
        const auto type = node.get_subnode_io();
        count += type && !type->has_graph();
      }
      result.cells += count;
      result.fresh += whole.contains(name) ? 0 : count;
    }
  }
  for (auto& part : work) {
    if (part.kept) {
      result.kept += part.kept->kept;
      result.fresh -= cells_of.at(part.name) - part.kept->fresh;
      result.part.cells.emplace(part.name, std::move(part.kept->settled));
    }
  }
  return result;
}

void Finished::save(Library& library, std::string_view top, const Modules& mapped) const {
  if (directory_.empty()) {
    return;
  }
  Rows rows;
  const auto netlists = digests(library);
  for (const auto& [name, logic] : mapped) {
    const auto now = netlists.find(name);
    rows.emplace(name, Row{.logic = logic, .netlist = now == netlists.end() ? std::string{} : now->second.mapped});
  }
  write(directory_, identity_, library, top, std::move(rows));
}

void Finished::save_mapper(const fs::path& directory, Library& library, std::string_view top, const Modules& mapped) {
  Rows rows;
  for (const auto& [name, logic] : mapped) {
    rows.emplace(name, Row{.logic = {.mapped = logic.mapped}, .netlist = logic.mapped});
  }
  write(directory, kIndex, library, top, std::move(rows));
}

}  // namespace livehd::bsyn
