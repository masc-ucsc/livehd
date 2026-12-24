// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "finished.hpp"

#include <algorithm>
#include <format>
#include <iomanip>
#include <sstream>
#include <vector>

#include "core/file_utils.hpp"
#include "core/fnv1a.hpp"
#include "diag.hpp"
#include "graph_library_singleton.hpp"
#include "pass/semdiff/semdiff.hpp"

namespace livehd::bsyn {
namespace fs = std::filesystem;

namespace {
constexpr std::string_view kIndex = "modules.txt";

std::optional<std::string> digest_of(hhds::Graph& graph) {
  const auto digest = semdiff::canonical_digest(&graph, {}, semdiff::Sub_fold::interface);
  return digest.valid ? std::optional(std::format("{:016x}{:016x}", digest.h0, digest.h1)) : std::nullopt;
}
}  // namespace

Finished::Digests Finished::digests(hhds::GraphLibrary& library) {
  Digests result;
  for (const auto gid : library.all_gids()) {
    if (!library.has_graph(gid)) {
      continue;
    }
    const auto graph = library.get_graph(gid);
    if (auto digest = digest_of(*graph)) {
      result.emplace(graph->get_name(), *std::move(digest));
    }
  }
  return result;
}

void Finished::crossed(Digests& mapped, const Names& modules, hhds::GraphLibrary& library) {
  for (const auto& name : modules) {
    const auto at = mapped.find(name);
    if (at == mapped.end()) {
      continue;
    }
    const auto io = library.find_io(name);
    if (const auto digest = io && io->has_graph() ? digest_of(*io->get_graph()) : std::nullopt) {
      at->second = "crossed:" + *digest;  // never equal to one of the mapper
    } else {
      mapped.erase(at);
    }
  }
}

std::optional<Finished::Names> Finished::unchanged(const Digests& mapped) const {
  const auto text = directory_.empty() ? std::nullopt : file_utils::read_file((directory_ / kIndex).string());
  const auto end = text ? text->find('\n') : std::string::npos;
  if (end == std::string::npos) {
    return {};
  }
  const auto rows = text->substr(end + 1);
  if (text->substr(0, end) != std::format("{} {:016x}", identity_, hash_util::fnv1a64(rows))) {
    return {};
  }
  Names result;
  std::istringstream in(rows);
  std::string name, digest;
  while (in >> std::quoted(name) >> digest) {
    if (const auto now = mapped.find(name); now != mapped.end() && now->second == digest) {
      result.insert(name);
    }
  }
  return result;
}

Finished::Names Finished::restore(hhds::GraphLibrary& library, const Names& modules) const {
  if (modules.empty()) {
    return {};
  }
  hhds::GraphLibrary saved;
  try {
    saved.load(directory_.string());
  } catch (const std::runtime_error&) {
    return {};
  }
  Names result;
  for (const auto& name : modules) {
    const auto from = saved.find_io(name), to = library.find_io(name);
    if (!from || !to || !from->has_graph() || !to->has_graph() || !same_ports(*from, *to)) {
      continue;
    }
    const auto graph = from->get_graph();
    std::map<std::string, std::shared_ptr<hhds::GraphIO>, std::less<>> missing;
    bool fits = true;
    for (const auto node : graph->body().nodes()) {
      const auto child = node.get_subnode_io();
      if (!child) {
        continue;
      }
      if (const auto here = library.find_io(child->get_name())) {
        fits &= same_ports(*child, *here);
      } else if (child->has_graph()) {
        fits = false;
      } else {
        missing.emplace(child->get_name(), child);
      }
    }
    if (!fits) {
      continue;
    }
    for (const auto& [cell, io] : missing) {
      declare_module(library, *io);
    }
    if (library.replace_body_from(name, *graph)) {
      result.insert(name);
    }
  }
  return result;
}

void Finished::save(hhds::GraphLibrary& library, std::string_view top, const Digests& mapped) const {
  if (directory_.empty()) {
    return;
  }
  // The index names the netlists beside it. Without one the directory counts as empty, so no crash can pair it with others.
  const auto fresh = fs::path(directory_.string() + ".new");
  std::error_code ec;
  fs::remove_all(fresh, ec);
  hhds::GraphLibrary copy;  // saving moves the source positions of a library into its shared table
  if (!copy_with_callees(copy, library, top)) {
    return;
  }
  copy.save(fresh.string());
  std::ostringstream rows;
  for (const auto& [name, digest] : mapped) {
    if (const auto io = copy.find_io(name); io && io->has_graph()) {
      rows << std::quoted(name) << ' ' << digest << '\n';
    }
  }
  const auto error
      = file_utils::write_file_atomic((fresh / kIndex).string(), std::format("{} {:016x}\n{}", identity_, hash_util::fnv1a64(rows.str()), rows.str()));
  if (!error) {
    fs::remove_all(directory_, ec);
    fs::rename(fresh, directory_, ec);
  }
  if (error || ec) {
    diag::warn("pass.tmap", "finished-netlists", "io").msg("cannot write {}", directory_.string()).emit();
  }
}

}  // namespace livehd::bsyn
