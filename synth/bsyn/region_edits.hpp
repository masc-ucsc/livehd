// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>

namespace livehd::bsyn {

// How much of a design has other logic than a recorded search saw, over all runs since. A region counts by the size of its
// logic, and once however often it is edited: work on one module does not add up to a new design.
class Region_edits {
public:
  using Names = std::set<std::string, std::less<>>;

  // A region of this run. `changed`: its logic is not the one of the last run.
  void add(std::string_view region, uint64_t size, bool changed) {
    const auto logic = size + 1;  // wiring too is an edit
    if (sizes_.emplace(region, logic).second) {
      all_ += logic;
      if (changed) {
        changed_.emplace(region);
      }
    }
  }
  // The regions that changed since the last run.
  [[nodiscard]] const Names& changed() const { return changed_; }

  struct Since {
    Names regions;
    uint64_t logic = 0, all = 0;
    // What the search found still holds.
    [[nodiscard]] bool few() const { return logic <= all / 4; }
    [[nodiscard]] double percent() const { return all ? 100. * static_cast<double>(logic) / static_cast<double>(all) : 0; }
  };
  // `before`: what had changed since the search when the last run ended. A region that is gone does not count.
  [[nodiscard]] Since since(const Names& before) const {
    Since result{.regions = changed_, .all = all_};
    for (const auto& region : before) {
      if (sizes_.contains(region)) {
        result.regions.insert(region);
      }
    }
    for (const auto& region : result.regions) {
      result.logic += sizes_.find(region)->second;
    }
    return result;
  }

private:
  std::map<std::string, uint64_t, std::less<>> sizes_;
  Names changed_;
  uint64_t all_ = 0;
};

}  // namespace livehd::bsyn
