// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "engine.hpp"
#include "hhds/graph.hpp"

namespace livehd::timing {

using Critical_target_policy = fast::Critical_target_policy;

struct Critical_target {
  hhds::Definition_index node;
  uint32_t instance_id = 0;
  uint32_t rank = 0;
  float score = 0;
  float slack_ps = 0;
  bool mffc_root = false;
  size_t relation = 0;  // One-based index of the winning setup relation in the timing evaluation.
  [[nodiscard]] bool violating() const { return slack_ps < 0; }
};

namespace fast {
struct Bound_graph;
}

// Sizing consumes a ranking sequentially. Only callers doing random lookups
// need the occurrence, name and pin indices of Critical_targets.
class Critical_ranking {
public:
  [[nodiscard]] std::span<const Critical_target> cells() const { return cells_; }
  [[nodiscard]] size_t population() const { return population_; }
  [[nodiscard]] size_t candidates() const { return candidates_; }

protected:
  std::vector<Critical_target> cells_;
  size_t population_ = 0, candidates_ = 0;
};

class Critical_targets : public Critical_ranking {
public:
  [[nodiscard]] std::string_view instance_name(const Critical_target& cell) const { return names_.at(cell.instance_id); }
  [[nodiscard]] const Critical_target* find(const hhds::Node_class& cell) const;
  [[nodiscard]] const Critical_target* find(const hhds::Occurrence_node& cell) const;
  [[nodiscard]] const Critical_target* find(std::string_view name) const;
  // Negative outside the window. Zero is a qualifying cutoff tie.
  [[nodiscard]] float pin_score(const hhds::Pin_class& sink) const;
  [[nodiscard]] float pin_score(const hhds::Occurrence_pin& sink) const;
  [[nodiscard]] size_t relations() const { return relations_; }
  [[nodiscard]] bool approximate() const { return approximate_; }

private:
  using Key = std::tuple<uint32_t, hhds::Gid, hhds::Nid>;
  using Step = std::tuple<uint32_t, hhds::Gid, hhds::Nid, std::optional<uint64_t>>;
  [[nodiscard]] uint32_t context(const hhds::Occurrence_path& path, hhds::Definition_index leaf) const;
  [[nodiscard]] const Critical_target* find(uint32_t context, hhds::Definition_index cell) const;
  [[nodiscard]] float pin_score(uint32_t context, hhds::Definition_index pin) const;
  hhds::Gid root_ = hhds::Gid_invalid;
  std::map<Step, uint32_t> contexts_;
  std::vector<std::string> names_;
  std::map<Key, uint32_t> by_node_;
  std::map<std::string, uint32_t, std::less<>> by_name_;
  std::map<Key, float> pins_;
  size_t relations_ = 0;
  bool approximate_ = false;

  static Critical_targets collect(const fast::Engine&, const fast::Bound_graph&, Critical_target_policy, bool index);
  friend Critical_ranking rank_critical_cells(const fast::Engine&, const fast::Bound_graph&, Critical_target_policy);
  friend Critical_targets select_critical_targets(const fast::Engine&, const fast::Bound_graph&, Critical_target_policy);
};

// The engine has settled the matching binding under the given window before this reduction.
Critical_ranking rank_critical_cells(const fast::Engine& engine, const fast::Bound_graph& bound, Critical_target_policy policy);
Critical_targets select_critical_targets(const fast::Engine& engine, const fast::Bound_graph& bound, Critical_target_policy policy);

}  // namespace livehd::timing
