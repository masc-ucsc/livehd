// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <limits>
#include <map>
#include <set>

#include "absl/container/flat_hash_map.h"
#include "backsynth.hpp"
#include "cone_record.hpp"
#include "pass/timing/bind_graph.hpp"

namespace livehd::bsyn {
namespace fast = timing::fast;

struct Endpoint {
  float setup, hold;
  std::vector<float> arrivals, required;
  float budget_ps = 0;  // setup relation for the worst launch group and transition
  bool operator==(const Endpoint&) const = default;
};
struct Score {
  float worst, total;
  double area = 0, electrical = 0, wire_cap_ff = 0;
  double buffer_area = 0;
  // One smallest buffer for each gate over a transition or capacitance limit: what tree realization adds to repair it.
  // Not part of `area`, which only counts what the netlist or its virtual trees hold.
  double repair_area = 0;
  double priced_area() const { return area + repair_area; }
  // The limiting setup check supplies a delay scale when clocks do not share a period.
  float limiting_budget() const;
  size_t buffer_count = 0, trees = 0;
  std::map<std::string, Endpoint> endpoints;
  std::map<std::string, float> loads;
  size_t over = 0, excess = 0, violations = 0, cuts = 0, unresolved = 0, unsupported = 0, unclocked = 0;
  float max_arrival = 0;  // final cell search guards the reported maximum as well as setup slack
  // The winning cover can leave one already late pin for subsequent edits.
  // Store its identity rather than its slack, which changes with the aim.
  std::optional<std::string> deferred_pin{};
  bool operator==(const Score&) const = default;
};
// Setup floor before the independent spacing allowance, also used to explain a rejected generator. Never above the slack that
// the endpoint has in `ref`, and never above zero.
float setup_floor(const Endpoint& endpoint, const Score& ref, const Score& next, const Options& options);
bool accept(const Score& seed, const Score& current, const Score& next, const Score& seed_stretched, const Score& current_stretched, const Options& options,
            std::string* reason = nullptr);
// A whole-cover alternative can leave one late endpoint for the next round.
bool improves_cover(const Score& base, const Score& incumbent, const Score& next, const Options& options, std::optional<std::string>* deferred = nullptr);
bool better(const Score& a, const Score& b);
bool prefer_cover(const Score& candidate, const Score& incumbent, double period_ps, const Options& options);
// Whether an edit that grows the design may be kept for the worst slack it gains. Before the constraint is met worst
// slack decides. Past it, slack is worth what the cover ranking gives it: the growth has to pay in
// area x delay^exponent, the delay being the period minus the worst slack. Without one period, or with a ranking
// on timing alone, worst slack decides there too.
bool growth_pays(float worst, double area, float next_worst, double next_area, double period_ps, const Options& options);

// The logarithm of area x delay^exponent for the cell rounds. The delay is the period minus the worst slack, plus the
// mean miss of the endpoints that failed at the start: a gain on one of many tied paths counts for its share.
double trade_cost(float worst, float total, double area, const Options& options);
// Whether a cell round may exchange area and delay: worst and total slack hold on a design that fails setup, and a design
// that meets it still does.
bool trade_pays(float worst, float total, double area, float next_worst, float next_total, double next_area, const Options& options);

struct Edit;
struct Cover_selection {
  Score base;
  std::optional<Score> winner;
  unsigned calls = 0;
  // Already prepared for timing. Only needed when the first cover lost.
  std::unique_ptr<hhds::GraphLibrary> original;
};

class Timer {
public:
  Timer(hhds::Graph& top, const fast::Report_inputs& inputs, const tmap::Match_library& lib, const Options& limits, Stats& stats);
  using Rank = std::pair<float, float>;
  // At the current area scale. Only a subsequent full measurement can
  // authorize publication at the final scale.
  std::optional<Rank> split_rank(uint32_t cell, std::span<const uint32_t> moved, double area);
  enum class Loads { record, defer };
  Score measure(hhds::Graph& top, double scale_area = 0, Loads loads = Loads::record);
  // The wire spacing of a design of `area`: its length over the one of the reference. Areas within `Options::respace`
  // of the reference keep the wires as they are. A design that grows by one gate does not move every other one, and an
  // edit then times only the paths it touches. The search charges the area itself (Options::price_copies).
  double spread(double area) const;
  // The capacitance and delay factors of the wires in the bound graph.
  std::pair<double, double> spacing() const { return {scale, scale * (1 + options.quadratic * (scale - 1))}; }
  double spaced() const { return scale; }
  // How fast each clock of the bound graph can be, on its wires as they are.
  fast::Clock_reaches clock_reach();
  // Time the bound graph with its wires spaced for exactly this factor.
  Score respace(double factor, Loads loads = Loads::defer);
  void each_endpoint(const std::function<void(uint32_t, const std::string&)>& visit) const;
  // Materialize the load snapshot before rebinding to a spacing control.
  // The readers the export check allows each net: a reset net has its own cap. `clocks` gets the clock nets, which take
  // no load here.
  std::vector<uint32_t> net_limits(std::vector<uint8_t>* clocks = nullptr) const;
  // Nets that readers in other colors share under the crossing rule of the export check (Fanout_audit::broken): `remote`
  // of them may stay as they are. Without `always` the rule only starts with a buffer or an inverter among the readers.
  struct Crossing {
    size_t remote;
    bool always;
  };
  absl::flat_hash_map<uint32_t, Crossing> crossings() const;
  [[nodiscard]] float shortest_period();  // of the clocks setup is checked against
  // Net indices are local to one binding. Compare the instance and output pin across edits.
  using Drivers = std::set<std::pair<std::string, std::string>>;
  Drivers broken_drivers() const;
  std::vector<uint32_t> new_fanout_violations(const Drivers& before, hhds::Graph* candidate = nullptr) const;
  void record_loads(Score& score);
  const fast::Report_inputs& in;
  const tmap::Match_library& cells;
  const Options& options;
  Stats& stats;
  fast::Fanout_binding fanout;
  fast::Synth_timing timing;
  bool reload_models = false;
  std::vector<uint32_t> gate;
  Score initial;
  std::optional<Geometry> geometry;

private:
  Score capture(Loads loads = Loads::record);
  void index_gates();
  void space(fast::Wire_model& wires) const;
  double reference = 0, reference_buffer_area = 0, scale = 1, repair_buffer_area = 0;
};

// Reuse one parsed timing library across covers. Keep the baseline for
// spacing controls and the last graph alive for as long as it is bound.
class Cover_search {
  using Library = hhds::GraphLibrary;
  // retired: the graph bound before the current trial, alive until the new binding succeeds.
  std::unique_ptr<Library> baseline, bound, retired;
  std::string top;
  fast::Report_inputs inputs;
  std::shared_ptr<const tmap::Match_library> cells;
  Options limits;
  Stats stats;
  Timer timer;
  std::optional<Score> winner;
  // The regions on failing paths of `library`, which the timer holds, that `applied` does not already map this way.
  std::shared_ptr<synth::Cone_plan> failing_cones(Library& library, float worst, const synth::Cone_plan& available, bool cleanup,
                                                  const synth::Cone_plan& applied, double window_percent);
  std::shared_ptr<synth::Cone_plan> critical_cones(const synth::Cone_plan& available, bool cleanup);
  // `together`: regions with the same value will be mapped as one, so their outputs only wait for readers elsewhere.
  void add_arrivals(Library& library, synth::Cone_plan& plan, const std::map<std::string, const void*, std::less<>>& together = {});
  // The least slack of any cell output in each region, in the netlist of `library` that was timed last.
  std::map<std::string, float, std::less<>> worst_slacks(const synth::Backsynth_seeds& mapped, const Library& library);
  // The regions of the `retired` netlist on paths slower than `before`, the slowest ones of the baseline.
  std::set<std::string, std::less<>> late_regions(const synth::Backsynth_seeds& seeds, const timing::fast::Clock_reaches& before);
  // From the logic of one region to that of another, on paths within a timing window of the slowest one that miss their clock.
  // Least slack first.
  struct Crossing {
    float slack;
    const std::string *from, *to;  // names in Backsynth_seeds::places
  };
  std::vector<Crossing> critical_crossings(const synth::Backsynth_seeds& mapped);
  // Small colors keep an edit local and let every path choose its forms, but logic that two of them need is built twice. This
  // joins those with the most in common, except where `rest` joined a slow path, and on the slowest paths of a design that
  // misses its clock.
  std::vector<std::vector<std::string>> join_spare(const synth::Backsynth_seeds& mapped, const synth::Cone_plan* rest, size_t limit,
                                                   const std::optional<Cone_record::Joined>& last);
  // Ask for the regions of each group as one, with the times that the design measures around them.
  void join(const synth::Backsynth_seeds& mapped, const std::vector<std::vector<std::string>>& groups, double fraction, bool spare, synth::Cone_plan& rest);
  float longest_period();                             // of the clocks setup is checked against
  float price_of_a_ps(float period, int bits) const;  // in area under area x delay^2, rounded to `bits` binary digits

public:
  Cover_search(std::unique_ptr<Library> base, std::string name, fast::Report_inputs in, std::shared_ptr<const tmap::Match_library> lib, Options options);
  Cover_search(const Cover_search&) = delete;
  Cover_search& operator=(const Cover_search&) = delete;
  const Score& initial() const { return timer.initial; }
  // Every clock passes with this share of its period to spare.
  bool relaxed_setup(double window);
  // Call before consider(), while the baseline is bound. Null means that the
  // critical paths could not be attributed to the original partition.
  struct Cone_trials {
    std::shared_ptr<const synth::Cone_plan> critical, alternate, late;
    std::string alternate_name;
    bool cleanup_first = false;
    unsigned prefix = 0, reverse = 0, clean = 0;
  };
  Cone_trials cone_trials(const synth::Cone_plan& available, bool balanced, bool widen_late = false);
  // The same regions with a delay target of `fraction` of the longest clock period, the required time of each output and
  // the price of a ps, so that each picks its own form among the ones `available` allows. Null without a clock.
  std::shared_ptr<const synth::Cone_plan> clocked(const synth::Cone_plan& plan, const synth::Cone_plan& available, double fraction);
  const Score& leading() const { return winner ? *winner : timer.initial; }
  // Whether a design with this area and delay, the shortest period less the worst slack, would beat the leading cover.
  bool would_lead(double delay, double area);
  // How fast each clock of the leading cover can be.
  fast::Clock_reaches clock_reach();
  // Go on with setup checked against these periods (Report_inputs::setup_periods): time the baseline and the leading
  // cover again. Neither this nor clock_reach() spends the budget of the trials.
  void work_towards(fast::Clock_periods periods);
  float shortest_period() { return timer.shortest_period(); }
  // The share of the period that logic on slow paths aims at. While the design works towards longer periods than the requested
  // ones this is `share`. A requested clock within reach needs no more than the timing window: speed beyond it only costs area.
  double path_share(double share) const;
  // A plan with every region of the baseline in `rest`: the times measured there and the form it has. Mapped so, a region
  // spends the delay the design has to spare around it, and the ones on the critical paths stay fast. `mapped` has the
  // seeds of the baseline.
  std::shared_ptr<const synth::Cone_plan> whole_design(const synth::Backsynth_seeds& mapped);
  // A plan that maps the regions the slowest paths cross between as one, least slack first, while a group stays within
  // `limit` subject nodes. A group gets the times measured at its ports and `fraction` of the longest period, like
  // clocked(). Away from those paths colors join as in spare_time(), and every other region keeps its request. Null when
  // nothing joins.
  // With what the `last` run joined, those groups stay. Only a changed region, or one that was in a group with it, joins others.
  std::shared_ptr<const synth::Cone_plan> join_critical(const synth::Backsynth_seeds& mapped, double fraction, size_t limit,
                                                        const std::optional<Cone_record::Joined>& last = {});
  float inverter_ps() const { return cells->reference_delay_ps(); }  // the unit of the times in a plan
  // A plan where every region that more time could make smaller may slow each output down by `share` of the slack it has in the
  // baseline. The others keep their form, and what a slow path joined keeps its request. Null when no output can wait. With a
  // `limit`, colors also join the ones they have the most in common with, up to that many subject nodes. When the design misses
  // its clock, only those with a timing window to spare do. `last`: as in join_critical.
  std::shared_ptr<const synth::Cone_plan> spare_time(const synth::Backsynth_seeds& mapped, double share, size_t limit = 0,
                                                     const std::optional<Cone_record::Joined>& last = {});
  // Compare another mapping of the whole design with the baseline, before any trial: area x delay^exponent, with the
  // shortest clocks both pass as the delay. A baseline that passes its clocks only loses to a smaller design that does too, or
  // that is so little late that the steps after this one make up for it.
  // The baseline stays. When the other one wins, open a new search on it.
  struct Rival {
    bool wins = false;
    double area = 0;    // over the one of the baseline
    double period = 0;  // the same for the clock that loses the most, or gains the least among the ones the baseline misses
    std::string refusal;
    std::set<std::string, std::less<>> late;  // the regions of the other mapping on paths slower than any path of the baseline
  };
  // `seeds`: of the other mapping, to find its late regions.
  Rival compare(std::unique_ptr<Library> other, const synth::Backsynth_seeds* seeds = nullptr);
  // The plan of a mapping in which the `late` regions go back to the request they have in `lead`, the mapping it was measured
  // on. `seeds` are its own. `budget`: of the regions that have no measured times there. Null when that changes nothing.
  static std::shared_ptr<const synth::Cone_plan> keep_lead(const synth::Cone_plan& plan, const synth::Backsynth_seeds& lead,
                                                           const synth::Backsynth_seeds& seeds, const std::set<std::string, std::less<>>& late, double budget);
  // Joining regions can change the names of generated SRAM masters.
  void include_macro(std::string_view name, std::string_view liberty);
  // Source colors to specialize before extraction, including all parts of a joined region.
  static std::set<std::pair<std::string, int>> arithmetic_colors(const synth::Cone_plan& paths, const synth::Backsynth_seeds& seeds);
  // Remeasure a winning mapping before selecting arithmetic for its new slow paths.
  std::shared_ptr<const synth::Cone_plan> arithmetic_paths(const synth::Cone_plan& available);
  // After a win: the regions that fail now, with the times measured now, beside the ones already `applied`. `mapped` has
  // the seeds of the leading cover. `worst_only` takes the regions of the worst paths alone.
  std::shared_ptr<const synth::Cone_plan> refresh(const synth::Cone_plan& available, const synth::Cone_plan& applied, const synth::Backsynth_seeds& mapped,
                                                  double fraction, bool worst_only);
  // Two baseline calls plus one trial, a spacing control and publication.
  static unsigned minimum_calls(bool virtual_data) { return virtual_data ? 8 : 6; }
  // wires: what Trial times, see consider.
  enum class Wires { scaled, nominal, local };  // local cone rounds use scaled wires and can unlock further timing edits
  // Reserve the worst case for earlier independent covers awaiting scoring.
  bool can_try(Wires wires = Wires::scaled, size_t preceding = 0) const;
  // A block a physical generator built: the worst slack through any of its occurrences.
  struct Block {
    float slack = std::numeric_limits<float>::infinity();
    bool storage = false;
    bool critical = false;  // any occurrence in its setup relation’s timing window
    // Tightest interval between an external input arrival and an external
    // output requirement, paired within one occurrence and launch group.
    float window_ps = std::numeric_limits<float>::infinity();
    float arrival_ps = 0, required_ps = 0;
  };
  // Before the first trial, treat the native combinational logic as one block.
  struct Logic_cost {
    double area, window_ps;
  };
  std::optional<Logic_cost> native_logic();
  struct Trial {
    float wns, tns;
    double area;
    bool keep;
    std::string reason;
    bool coverage = false;                  // refused for its endpoint set, which no other plan of the same generator changes
    std::map<std::string, Block> blocks{};  // by the key of the generator's plan
    double repair_area = 0;                 // Score::repair_area, not included in area
    bool compare_after_sizing = false;      // a passing alternative that lost on the initial area estimate
  };
  // The area scale credits a smaller cover with shorter wires, which ranks covers of one design. Wires::nominal also
  // times the candidate with the wires of the base, as the report does, for a cover that mostly gives back area: hold
  // is compared there, since a shorter input wire alone moves it, and a base that meets its constraints has no slack to
  // gain, so the smaller cover that still meets them with those wires is better.
  // Optionally retain the displaced score for a final comparison after sizing.
  Trial consider(std::unique_ptr<Library> candidate, Wires wires = Wires::scaled, std::optional<Score>* displaced = nullptr);
  void restore(std::optional<Score> previous) { winner = std::move(previous); }
  // Call right after consider() kept the cover of `applied`. The paths that fail now can cross regions the first
  // selection left out, since they were not near the worst path then: `applied` plus those, or null when the worst path
  // holds none.
  std::shared_ptr<const synth::Cone_plan> follow_up(const synth::Cone_plan& available, const synth::Cone_plan& applied);
  Cover_selection finish() &&;
};
}  // namespace livehd::bsyn
