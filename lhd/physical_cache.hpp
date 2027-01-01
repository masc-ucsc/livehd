// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace lhd {

std::string physical_design_digest(const std::filesystem::path& compiled);
std::string physical_file_digest(const std::filesystem::path& path);

// One verified point of a running core search. Its files are private to
// this invocation and live only until the next winner or the end of search.
class Routed_trial {
public:
  explicit Routed_trial(const std::filesystem::path& workdir);
  ~Routed_trial();
  Routed_trial(const Routed_trial&) = delete;
  Routed_trial& operator=(const Routed_trial&) = delete;

  void save(bool steps, const std::vector<std::string>& outputs);
  void restore() const;

private:
  std::filesystem::path workdir_, staging_;
  std::vector<std::filesystem::path> trees_, files_;
};

// One completed physical generation: repaired color bodies, inter-color
// buffers, placement/RC attributes and their final boundary feedback travel
// together. A partial/edited input falls back to ordinary region mapping.
// Never authorize replay by overwriting the old mapper's IO environment.
class Physical_cache {
public:
  Physical_cache(std::filesystem::path directory, std::filesystem::path compiled, std::string descriptor,
                 std::vector<std::string> dependencies);
  // A dependency that the flow makes from the design (the LEF and Liberty of
  // its generated memories); add it before restore and publish. It belongs to
  // the design: a changed one refuses a replay, but not the placement hint.
  void add_dependency(std::string path) { generated_.push_back(std::move(path)); }
  // A native mapping may have updated the cover before the placement hit.
  // Restore the measurements and cover of the winning placement together.
  bool restore(const std::filesystem::path& net, const std::filesystem::path& place, const std::filesystem::path& route = {},
               const std::filesystem::path& record = {});
  // A changed design cannot replay the repaired generation, but matching
  // technology/options may reuse its verified DEF as movable coordinate hints.
  // No graph, constraints, timing, or placement certification is restored.
  // Optionally return the verified native clock report from the same generation.
  std::filesystem::path placement_hint(std::filesystem::path* clock_report = nullptr) const;
  void publish(const std::filesystem::path& net, const std::filesystem::path& place, const std::filesystem::path& route = {},
               const std::filesystem::path& record = {});
  const std::string&    reason() const { return reason_; }

private:
  std::filesystem::path    directory_, compiled_;
  std::string              descriptor_, reason_;
  std::vector<std::string> dependencies_, generated_;
};

}  // namespace lhd
