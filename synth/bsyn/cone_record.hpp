// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "backseed.hpp"
#include "clock_aim.hpp"
#include "region_edits.hpp"

namespace livehd::bsyn {

// Ends the name of a mapping that was tried once more, with the better of two requests for each region.
inline constexpr std::string_view kMixed = "_mixed";

// What the last run with a workdir worked towards and asked of each region.
//
// The requests of a region follow the times of the whole design. Any edit moves those: sizing answers it with other sizes
// all over the design. A run that asked for exactly what it measures would map and size every color again. So a region
// whose own logic is unchanged keeps its earlier request, and a group of joined colors stays joined. Its cells then come
// from the cache, and the recorded sizes still apply. Only a boundary time that moved by more than the timing window
// says that the design around the region is another one.
class Cone_record {
public:
  // Reads `file` if it was written for `identity`, the design. A run with another Liberty or option has records of its own
  // (switch_records). A region that another clock gives another budget does not come from the cache, so it counts as changed (start).
  // Without a file it remembers nothing.
  explicit Cone_record(std::string file = {}, std::string_view identity = {});

  // The seeds of the first mapping: a region that did not come from the cache has new logic.
  void start(const synth::Backsynth_seeds& first);
  // The regions that have new logic since the last run.
  [[nodiscard]] const Region_edits& edits() const { return edits_; }

  // Clock_aim::move, where an aim close to the one the last run had after `stage` stays there.
  bool move(Clock_aim& aim, std::string_view stage, const timing::fast::Clock_reaches& reached, double fraction, bool enlist);

  // What to ask for in the mapping `name`, given what the design measures now. `window` is the share of the target that a
  // boundary time may move by, and `inverter_ps` the unit of these times. Of several calls for one mapping the last one counts.
  std::shared_ptr<const synth::Cone_plan> settle(std::string_view name, std::shared_ptr<const synth::Cone_plan> plan, double window, double inverter_ps);

  // The regions that the last run joined in the mapping `name`, by group: along slow paths, and to save area. Then the regions
  // whose logic is new since that run. All by the regions of `mapped`, which can have joined some of the first mapping.
  struct Joined {
    std::vector<std::vector<std::string>> groups, spare;
    std::set<std::string, std::less<>> changed;
  };
  // None when the last run did not get to that mapping.
  [[nodiscard]] std::optional<Joined> joined(std::string_view name, const synth::Backsynth_seeds& mapped) const;

  // Of the last call of settle(): the regions and groups, and how many keep an earlier request.
  struct Settled {
    size_t all = 0, kept = 0;
  };
  [[nodiscard]] Settled settled() const { return settled_; }

  // The mapping that the last run published, by the names given to settle(): the one of the whole design, and the cover on
  // top of it that maps some regions again. The mappings before them only led there, so the next run starts from these.
  struct Lead {
    std::string setting;                                       // digest of the options and constraints it was found for
    std::string rest, cover;                                   // empty: the first mapping, and no cover
    std::string delay;                                         // the budget of the regions without a measured time
    timing::fast::Clock_periods at_rest, at_search, at_cover;  // the aims while these were mapped, and before the covers
    std::map<std::string, uint32_t, std::less<>> forms;        // the form that each region of the cover ended with
    Region_edits::Names edited;                                // regions with new logic since the search that found it
    // How that search ended the design, with the steps after it. None: it left no finished netlists.
    struct End {
      timing::fast::Clock_periods aims;  // while the last step worked on it
      float worst = 0, period = 0;       // its setup slack under these aims, and the shortest period
      unsigned pass = 1;                 // of the cell rounds, the last one
      bool area = false;                 // the search was for area
      // The design with an edit in it ends with this slack: about as fast. The record stays, so small losses do not add up.
      [[nodiscard]] bool holds(float now) const { return now >= 0 || (worst < 0 && worst - now <= kNoise * (period - worst)); }
      static constexpr float kNoise = .005F;  // of the delay
    };
    std::optional<End> end;
  };
  void lead(Lead lead) { now_.lead = std::move(lead); }
  void ended(Lead::End end) {
    if (now_.lead) {
      now_.lead->end = std::move(end);
    }
  }
  // None when too much of the design is new. That is known after start().
  [[nodiscard]] std::optional<Lead> lead(std::string_view setting) const;
  // What has new logic since the search that found it.
  [[nodiscard]] Region_edits::Since edited() const { return edits_.since(last_.lead ? last_.lead->edited : Region_edits::Names{}); }
  // This run starts from it, so it asks for nothing in the mappings before. Their requests stay for the next search.
  void resumed(const synth::Backsynth_seeds& first);
  // Whether the last run left one, and whether it was found for this setting.
  [[nodiscard]] bool has_lead() const { return last_.lead.has_value(); }
  [[nodiscard]] bool has_lead(std::string_view setting) const { return has_lead() && last_.lead->setting == setting; }
  // The requests of the last run in the mapping `name`, of the whole design or of a cover on `rest`. A region with new logic
  // keeps its request: under another name, when the edit gave it other registers, it takes the one of the region it replaces.
  std::shared_ptr<const synth::Cone_plan> repeat(std::string_view name, const synth::Backsynth_seeds& mapped);
  std::shared_ptr<const synth::Cone_plan> repeat_cover(std::string_view name, const synth::Backsynth_seeds& mapped);

  void save() const;

private:
  // Source pins change with every edit. The time of a group is recorded at a port of one of its regions, and the bit. Its
  // regions are those of the first mapping: whatever was joined before, the next run starts from that one.
  using Port = std::tuple<std::string, std::string, int>;
  struct Group {
    std::vector<std::string> members;
    float target = 0, price = 0;
    bool spare = false;
    std::map<Port, uint32_t> late;
    std::map<Port, int32_t> due;
    std::map<std::string, int32_t, std::less<>> registers;
  };
  struct Mapping {
    std::map<std::string, synth::Cone_choice, std::less<>> regions;
    std::vector<Group> groups;
  };
  struct Run {
    std::map<std::string, timing::fast::Clock_periods, std::less<>> aims;
    std::map<std::string, Mapping, std::less<>> mappings;
    std::optional<Lead> lead;
  };
  using Names = std::map<std::string, std::string, std::less<>>;
  // The mapping `name` of the last run, in the names that this one gives to the regions. new_names: of those that changed theirs.
  Mapping renamed(std::string_view name, const synth::Backsynth_seeds& mapped, Names* new_names = nullptr) const;
  static std::optional<Run> parse(const std::string& text);
  static std::string print(const Run& run);

  std::string file_, identity_;
  Region_edits edits_;
  std::map<std::string, synth::Backsynth_seeds::Place> first_;  // the regions of the first mapping
  Settled settled_;
  Run last_, now_, skipped_;
};

}  // namespace livehd::bsyn
