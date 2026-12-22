// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <string>
#include <vector>

namespace lhd {
struct Options;
struct Pyrope_source {
  std::string unit, path, bytes;
};
struct Pyrope_edge {
  std::string importer, spelling, target;
};
struct Pyrope_closure {
  std::vector<Pyrope_source> sources;
  std::vector<Pyrope_edge> edges;
};
Pyrope_closure discover_pyrope(const std::vector<std::string>& seeds);
int run_pyrope_migration(const Options& opts);
}  // namespace lhd
