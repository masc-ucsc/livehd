
// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "eprp_var.hpp"

#include <algorithm>
#include <format>
#include <iostream>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>

#include "absl/strings/str_split.h"
#include "diag.hpp"

void Eprp_var::add(const std::shared_ptr<hhds::Graph>& graph) {
  if (graph && std::find(graphs.begin(), graphs.end(), graph) == graphs.end()) {
    graphs.push_back(graph);
  }
}

void Eprp_var::add(const std::shared_ptr<Lnast>& lnast) { lnasts.emplace_back(lnast); }

void Eprp_var::add(std::string_view name, std::string_view value) {
  if (name == "files") {
    for (const auto& v : absl::StrSplit(value, ',')) {
      std::string v_str(v);
      if (access(v_str.c_str(), R_OK) == -1) {
        livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                           .code = "missing-file",
                                                           .category = "io",
                                                           .pass = "cli",
                                                           .message = std::format("input file `{}` is not accessible", v_str),
                                                           .hint = "check the path and the `files:` argument"});
        throw std::runtime_error("not valid file");
      }
    }
  } else if (name == "path" || name == "src_path") {
    std::string path(value);
    if (access(path.c_str(), R_OK) == -1) {
      mkdir(path.c_str(), 0755);
      if (access(path.c_str(), R_OK) == -1) {
        livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                           .code = "missing-path",
                                                           .category = "io",
                                                           .pass = "cli",
                                                           .message = std::format("path `{}` is not accessible and could not be created", path),
                                                           .hint = "check the `path:`/`src_path:` argument and permissions"});
        // The diagnostic above IS the report. A second copy on stdout would only
        // land in the step log (the kernel captures fd 1 per pass), unseen.
        throw std::runtime_error("not valid file");
      }
    }
  }

  dict[name] = value;
}

std::string_view Eprp_var::get(std::string_view name, std::string_view default_value) const {
  const auto& elem = dict.find(name);
  if (elem == dict.end()) {
    return default_value;
  }
  return elem->second;
}

std::string_view Eprp_var::get_stage(std::string_view name, std::string_view default_value) const {
  const auto& elem = stage_dict.find(name);
  if (elem == stage_dict.end()) {
    return default_value;
  }
  return elem->second;
}
