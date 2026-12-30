// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "graph_library_singleton.hpp"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"

namespace livehd {

namespace {

std::mutex& registry_mu() {
  static std::mutex m;
  return m;
}

absl::flat_hash_map<std::string, std::unique_ptr<hhds::GraphLibrary>>& registry() {
  static absl::flat_hash_map<std::string, std::unique_ptr<hhds::GraphLibrary>> r;
  return r;
}

std::unique_ptr<hhds::GraphLibrary> load_library(const std::string& key) {
  auto lib = std::make_unique<hhds::GraphLibrary>();
  std::error_code ec;
  if (std::filesystem::exists(std::filesystem::path{key} / "library.txt", ec) && !ec) {
    lib->load(key);
  }
  return lib;
}

}  // namespace

std::string Hhds_graph_library::canonical_path(std::string_view path) {
  std::error_code ec;
  auto abs = std::filesystem::absolute(std::filesystem::path{std::string{path}}, ec);
  if (ec) {
    return std::string{path};
  }
  auto normalized = abs.lexically_normal();
  // lexically_normal preserves a trailing separator (including one from /./).
  // A directory must have one registry key regardless of that spelling.
  while (normalized != normalized.root_path() && normalized.filename().empty()) {
    normalized = normalized.parent_path();
  }
  return normalized.string();
}

hhds::GraphLibrary& Hhds_graph_library::instance(std::string_view path) {
  auto key = canonical_path(path);

  std::lock_guard<std::mutex> guard(registry_mu());
  auto& r = registry();
  auto it = r.find(key);
  if (it != r.end()) {
    if (!it->second) {
      it->second = load_library(key);
    }
    return *it->second;
  }

  auto lib = load_library(key);

  auto* raw = lib.get();
  r.emplace(key, std::move(lib));
  return *raw;
}

Hhds_graph_library::Scoped_instance::Scoped_instance(std::string_view path, Load load) : key_(canonical_path(path)) {
  std::lock_guard<std::mutex> guard(registry_mu());
  auto& r = registry();
  if (r.contains(key_)) {
    throw std::logic_error("cannot scope an already registered graph library: " + key_);
  }
  r.emplace(key_, load == Load::now ? load_library(key_) : nullptr);
}

Hhds_graph_library::Scoped_instance::~Scoped_instance() {
  std::unique_ptr<hhds::GraphLibrary> released;
  {
    std::lock_guard<std::mutex> guard(registry_mu());
    auto& r = registry();
    auto it = r.find(key_);
    if (it != r.end()) {
      released = std::move(it->second);
      r.erase(it);
    }
  }
  // Destroy graph bodies outside the registry lock.
}

void Hhds_graph_library::save(std::string_view path) {
  auto key = canonical_path(path);

  std::lock_guard<std::mutex> guard(registry_mu());
  auto& r = registry();
  auto it = r.find(key);
  if (it == r.end() || !it->second) {
    return;
  }
  std::error_code ec;
  std::filesystem::create_directories(key, ec);
  it->second->save(key);
}

size_t Hhds_graph_library::registered_instances() {
  std::lock_guard<std::mutex> guard(registry_mu());
  return registry().size();
}

void declare_module(hhds::GraphLibrary& dst, const hhds::GraphIO& io) {
  auto decl = dst.create_io(io.get_name());
  for (const auto& d : io.get_input_pin_decls()) {
    decl->add_input(d.name, d.port_id, d.loop_break);
    decl->set_bits(d.name, d.bits);
    decl->set_unsign(d.name, d.unsign);
  }
  for (const auto& d : io.get_output_pin_decls()) {
    decl->add_output(d.name, d.port_id, d.loop_break);
    decl->set_bits(d.name, d.bits);
    decl->set_unsign(d.name, d.unsign);
  }
}

bool same_ports(const hhds::GraphIO& a, const hhds::GraphIO& b) {
  const auto same = [](const auto& x, const auto& y) {
    return std::ranges::equal(x, y, [](const auto& p, const auto& q) {
      return p.name == q.name && p.port_id == q.port_id && p.loop_break == q.loop_break && p.bits == q.bits && p.unsign == q.unsign;
    });
  };
  return same(a.get_input_pin_decls(), b.get_input_pin_decls()) && same(a.get_output_pin_decls(), b.get_output_pin_decls());
}

bool copy_with_callees(hhds::GraphLibrary& dst, hhds::GraphLibrary& src, std::string_view name) {
  const auto root = src.find_io(name);
  if (!root) {
    return false;
  }
  std::vector<std::string> pending{std::string(name)};
  absl::flat_hash_set<hhds::Gid> scheduled{root->get_gid()};
  while (!pending.empty()) {
    const auto module = std::move(pending.back());
    pending.pop_back();
    const auto io = src.find_io(module);
    if (!io) {
      continue;  // a callee src itself lacks: nothing to copy
    }
    if (!io->has_graph()) {
      if (!dst.find_io(module)) {
        declare_module(dst, *io);
      }
      continue;
    }
    if ((module == name || !dst.find_io(module)) && !dst.copy_from(src, module)) {
      return false;
    }
    const auto body = io->get_graph();
    if (!body) {
      continue;
    }
    for (const auto n : body->body().nodes()) {
      if (const auto sio = n.get_subnode_io(); sio && scheduled.insert(sio->get_gid()).second) {
        pending.emplace_back(sio->get_name());
      }
    }
  }
  return true;
}

std::shared_ptr<hhds::Graph> copy_with_callees(hhds::GraphLibrary& dst, const hhds::Graph& src) {
  const auto io = src.get_io();
  auto* source = io ? io->get_library() : nullptr;
  if (source == nullptr || source == &dst) {
    return {};
  }
  const auto name = src.get_name();
  if (!copy_with_callees(dst, *source, name)) {
    return {};
  }
  return dst.find_io(name)->get_graph();
}

}  // namespace livehd
