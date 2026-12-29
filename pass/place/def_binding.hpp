// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>

#include "node_util.hpp"

namespace livehd::placement {
// DEF readers retain backslash escapes, while graph names can be backtick
// identifiers. Compare semantic names only at the external-floorplan boundary;
// retain the original graph spelling everywhere else (including timing).
class Def_name_binding {
  std::map<std::string, std::string, std::less<>> exact_, semantic_, folded_;

public:
  static std::string decode_def(std::string_view text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
      if (text[i] == '\\' && i + 1 < text.size()) {
        ++i;
      }
      out += text[i];
    }
    return out;
  }
  // Letters and digits only, one '_' for whatever separates them.
  static std::string fold_separators(std::string_view text) {
    std::string out;
    for (const char ch : text) {
      if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
        out += ch;
      } else if (!out.empty() && out.back() != '_') {
        out += '_';
      }
    }
    if (!out.empty() && out.back() == '_') {
      out.pop_back();
    }
    return out;
  }
  void add(std::string_view graph_name) {
    if (const auto at = exact_.lower_bound(graph_name); at == exact_.end() || at->first != graph_name) {
      exact_.emplace_hint(at, graph_name, graph_name);
    }
    auto name = graph_util::logical_hier_name(graph_name, true);
    const auto [it, added] = semantic_.try_emplace(std::move(name), graph_name);
    if (!added && it->second != graph_name) {
      it->second.clear();
    }
  }
  std::string resolve(std::string_view def_name) const {
    if (const auto it = exact_.find(def_name); it != exact_.end()) {
      return it->second;
    }
    const auto decoded = decode_def(def_name);
    if (const auto it = semantic_.find(decoded); it != semantic_.end()) {
      if (it->second.empty()) {
        throw std::invalid_argument("ambiguous DEF name binding: " + std::string(def_name));
      }
      return it->second;
    }
    return std::string(def_name);  // caller diagnoses unmatched fixed objects
  }
  // Tools flatten a generate scope differently (`a[0].b`, `a[0]/b`, `a_0_b`). For the few objects registered here a
  // name that differs only in its separators also binds, when exactly one object has it.
  void add_folded(std::string_view graph_name) {
    const auto [it, added] = folded_.try_emplace(fold_separators(graph_util::logical_hier_name(graph_name, true)), graph_name);
    if (!added && it->second != graph_name) {
      it->second.clear();
    }
  }
  std::string resolve_folded(std::string_view def_name) const {
    auto name = resolve(def_name);
    if (exact_.contains(name)) {
      return name;
    }
    const auto it = folded_.find(fold_separators(def_name));
    return it == folded_.end() || it->second.empty() ? name : it->second;
  }
};
}  // namespace livehd::placement
