// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "inou/lefdef/physical.hpp"
#include "legroute.hpp"
#include "rapidjson/document.h"

namespace livehd::placement {

// The record of difficulties of a work directory, `place_difficulties.json`: what every run struggled with, and what to
// change the next time. The flow writes `runs` and `difficulties`. An entry of `adjustments` is a set of options with a
// status, so that a person or an agent can add one, edit one or switch one off; the flow only changes its own entries.
// The next run reads the file before anything looks at the options. README.md, "The record of difficulties", has the
// format and the rules. Decisions use counts only, never elapsed time.
class Difficulties {
public:
  using Settings = std::vector<std::pair<std::string, std::string>>;  // option name, value
  enum Stage : uint8_t { global_placement, global_route, detailed_route };

  // A place where the run needed more than there was. All lengths are in microns.
  struct Difficulty {
    std::string kind, unit;
    std::optional<physical::Rect> box = {};
    double need = 0, have = 0;  // at the worst place
    unsigned places = 1;        // merged gcells, nets or findings
    double excess = 0;          // summed over the places, as a share of what there was
    std::vector<std::string> nets = {}, colors = {};
    std::vector<int> tiles = {};  // of the grid on which the places were found: row * columns + column
    physical::Rect worst = {};    // the worst place, and the macros or die edges on both sides of it
    std::string where = {};
    std::array<std::string, 2> between = {};
    char axis = 0;  // 'x' or 'y' when `gap` is a channel that is too narrow
    double gap = 0;
    std::string text() const;  // "between a (left) and b (right), 13.30 um apart: 61 tracks for 48"
  };
  struct Sample {
    double overflow, wires;
  };
  // The color of a component of the frame, by its index.
  using Color_of = std::function<std::string(size_t)>;

  // What only the caller knows about the command and its options.
  struct Rules {
    std::string design;  // another design is another command
    // What a value stands for, because a file counts by its content. Empty for an option that changes no result.
    std::function<std::string(const std::string& name, const std::string& value)> meaning;
    std::function<std::string(const Settings&)> refusal;  // why no run can take these options, empty when one can
  };

  explicit Difficulties(std::filesystem::path file, Rules rules = {}) : file_(std::move(file)), rules_(std::move(rules)) {}

  // The options to add to those `given`, none of which changes. Active adjustments always apply. When the last run of
  // these settings failed, the first proposal that has not failed on top of them is added.
  Settings choose(const Settings& given);
  // The adjustments of the last run, for a run that goes on behind its placement. With other options it is a new run.
  Settings repeat(const Settings& given);
  // The record of this run is still written, but no adjustment is followed.
  void ignore(const Settings& given) {
    given_ = given;
    followed_ = false;
  }

  // From here on a stop is a difficulty of the placement.
  void begin() { started_ = true; }
  // What the flow measured, in this order. All but solved() write the file.
  // `history` ends at the sample that the solve returned. With synth.place.spread, `padded` cells had more room there.
  void solved(std::span<const Sample> history, double stop_overflow, std::optional<unsigned> padded = {});
  // `rounds` of the gate, 0 for a later check of the same placement. `routes` are the global routes of the judged plan.
  void planned(const physical::Floorplan& frame, const physical::Technology& tech, const Legroute_plan_report& plan, bool failed, unsigned rounds,
               const Color_of& color, const gcell::Hints* routes);
  // `places`: an `open` for each open net, a `rule` for each finding, and as `rip_up` where most searches failed.
  void routed(const physical::Floorplan& frame, const physical::Technology& tech, std::vector<Difficulty> places, const std::string& stats, bool failed,
              const Color_of& color);
  void stopped(std::string_view why);
  // The command has ended. A run that never gets here stays `unfinished`.
  void close();

  // For the end of a failed run: how much fell short, where that is written and what the next run tries. Else empty.
  std::string advice();
  // Whether this run failed and the next one of the same command has something to try.
  bool waiting();

  // The places of a plan that need more than they have, for any caller: neighbors of one kind merged, named by the macros
  // beside them, the worst first. Writes nothing.
  static std::vector<Difficulty> places(const physical::Floorplan& frame, const physical::Technology& tech, const Legroute_plan_report& plan);

private:
  // The options that a run of the given command adds.
  struct Start {
    Settings active, options;  // of the active adjustments, and with the proposal
    std::vector<int> applied;  // the numbers of these adjustments
    int failed = 0;            // the last run with the active ones, when it failed
    bool trial = false;        // the last of `applied` is a proposal to try against that run
  };
  struct Tiles;
  rapidjson::Document load();
  void save(bool finished = false);
  Start pick(const rapidjson::Document& doc);
  Settings with(const rapidjson::Value& adjustment, const Settings& to);
  std::string recipe(const Settings& added) const;
  const rapidjson::Value* last_run(const rapidjson::Document& doc, const Settings& added) const;
  void keep(Stage stage, std::vector<Difficulty> found, const physical::Floorplan& frame, const Tiles& tiles, const Color_of& color);
  void propose();

  struct Proposal {
    Settings options;
    std::string reason;
    std::vector<std::string> kinds;  // of the difficulties that it answers
  };
  std::filesystem::path file_;
  Rules rules_;
  std::set<int> refused_;  // adjustments that the log has named
  bool broken_ = false;    // the file cannot be read: kept aside when a new one is written
  bool followed_ = true, started_ = false;
  Settings given_, added_;
  std::vector<int> applied_;         // adjustments of this run
  int run_ = 0, against_ = 0;        // this run, and the failed run that the last adjustment has to beat
  std::string status_ = "proposed";  // that adjustment as this run left it. A person may change it meanwhile
  std::array<bool, 3> measured_{};
  std::array<std::vector<Difficulty>, 3> found_;
  Stage stage_ = global_placement;
  std::optional<bool> failed_;
  std::string why_;
  std::map<std::string, double> effort_, result_, more_;  // more_: places that are not listed, by kind
  std::vector<Proposal> proposals_;                       // in the order in which the next runs try them
  std::optional<double> stop_at_;                         // overflow at which the wires were still short
  double pitch_ = 0;
  double widest_ = 0;                                     // channel between the macros that the next run may ask for
  bool core_full_ = false;                                // most of the core is over its sites
  bool no_cell_ = false;                                  // no cell has a color of synth.place.spread
};

}  // namespace livehd::placement
