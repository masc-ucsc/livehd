// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "critical_path.hpp"
#include "physical_rc.hpp"

namespace livehd::timing {
// Transient edits on top of the last fully evaluated physical state of a
// persistent incremental timer. Every edit is recorded; rollback(mark) undoes
// the edits made after mark (LIFO), and the owner discards any edits still
// pending before its next full evaluation. Pins are physical labels
// ("inst:PIN" or a port bit), times are ps and capacitances fF.
class Whatif {
public:
  virtual ~Whatif() = default;
  [[nodiscard]] virtual size_t mark() const = 0;
  virtual void rollback(size_t mark) = 0;
  // Same-interface master swap of an existing or what-if instance.
  virtual void resize(const std::string& instance, const std::string& master) = 0;
  // A new, still unconnected instance; connect it with set_net.
  virtual void add_cell(const std::string& instance, const std::string& master) = 0;
  // Make net.nodes (pins) exactly the members of the net driven by net.driver and
  // attach its wire RC. A sink moved away from another net leaves that net's RC
  // stale: set_net that net in the same edit too, unless it has no sink left.
  virtual void set_net(const physical::Rc_net& net) = 0;
  // While a group is open the edits are one change: nothing between them is timed.
  virtual void group_edits(bool) {}
  class Group {
    Whatif& timer;

  public:
    explicit Group(Whatif& of) : timer(of) { timer.group_edits(true); }
    Group(const Group&) = delete;
    Group& operator=(const Group&) = delete;
    ~Group() { timer.group_edits(false); }
  };
  // On: an edited net gets the virtual buffer tree that the next full evaluation plans for it. Off: it keeps the one it has.
  virtual void replan_trees(bool) {}
  // What the edits have cost so far, in pins and arcs timed. It is the same in every run. 0: not counted.
  [[nodiscard]] virtual uint64_t work() const { return 0; }

  struct Pin_timing {
    std::optional<double> slack, arrival, required, slew;
    std::optional<double> hold_slack{};  // MIN-corner slack in ps
  };
  // Setup (MAX) values; worst over rise/fall.
  virtual double wns() = 0;  // worst endpoint slack (may be positive)
  virtual double tns() = 0;  // sum of negative endpoint slacks, worst check per endpoint
  virtual Pin_timing pin(const std::string& label) = 0;
  virtual std::optional<double> setup_slack(const std::string& label) { return pin(label).slack; }  // without the work for the hold slack
  virtual std::optional<double> load(const std::string& driver) = 0;                           // driven net load incl. wire
  virtual std::vector<std::pair<std::string, double>> failing_endpoints(double below_ps) = 0;  // ascending slack
  // How far the endpoints with less slack than the limit are below it, as a negative total: tns() is tns_below(0).
  virtual double tns_below(double limit_ps) {
    double total = 0;
    for (const auto& [endpoint, slack] : failing_endpoints(limit_ps)) {
      total += slack - limit_ps;
    }
    return total;
  }
  // One worst setup check per constrained endpoint. A path can be unresolved
  // when the available arrival provenance ties or belongs to a different corner.
  using Setup_visitor
      = std::function<void(const std::string& endpoint, double slack_ps, const std::string& capture_clock, const std::vector<std::string>& path)>;
  // A checkpoint is numeric timing state for a freshly spawned, single-threaded owner.
  // An empty value asks the placement supervisor to replay this timer configuration.
  virtual std::string frozen_checkpoint() const { return {}; }
  virtual bool visit_setup_paths(const Setup_visitor&) { return false; }
  // The worst setup path to one endpoint with the pending edits, from the clock pin of its launch; empty when unresolved.
  virtual std::vector<std::string> setup_path(const std::string& endpoint) {
    std::vector<std::string> found;
    visit_setup_paths([&](const std::string& label, double, const std::string&, const std::vector<std::string>& path) {
      if (label == endpoint) {
        found = path;
      }
    });
    return found;
  }
  struct Setup_analysis {
    std::string engine;
    std::vector<std::string> corners;
    std::map<std::string, double> periods_ps;
    std::vector<std::string> constraint_issues;
    // True when changing the one clock period shifts every measured setup requirement by the same amount.
    bool full_cycle = false;
  };
  virtual Setup_analysis setup_analysis() { return {}; }
  // Liberty slew/capacitance/fanout checks of these pins exactly as the full
  // evaluation counts them: {violations, normalized excess}.
  virtual std::pair<unsigned, double> electrical(const std::vector<std::string>& labels) = 0;
  // Liberty model queries, no state change: worst delay and output slew of the
  // from->to arc at the given input slew and output load; input pin capacitance.
  virtual std::optional<std::pair<double, double>> arc(const std::string& master, const std::string& from, const std::string& to, double slew_ps,
                                                       double load_ff) = 0;
  virtual std::optional<double> pin_capacitance(const std::string& master, const std::string& pin) = 0;
  // Shortest constrained clock period (ps); 0 without clocks.
  virtual double clock_period() = 0;
  // The critical path delay with the pending edits (critical_path.hpp), ps. A timer that knows which clock captures the worst path
  // takes the period of that one.
  virtual double critical_path() { return critical_path_delay(clock_period(), wns()); }
};
}  // namespace livehd::timing
