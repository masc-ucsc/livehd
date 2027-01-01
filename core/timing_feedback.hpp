// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <algorithm>
#include <cmath>
#include <concepts>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "critical_path.hpp"
#include "interned_name.hpp"

namespace livehd::physical {
struct Parasitics;
}
namespace livehd::timing {
class Critical_targets;
// In-process physical timing feedback. Reports are optional consumers of this
// data, never the transport between timing and placement/repair.
struct Feedback {
  struct Pin_index {
    // Sorted, unique physical identities. Feedbacks of several netlists live at the same time, each with its own index, and
    // nearly all their pins are the same: a label is two pointers to shared names, never a copy of its text.
    std::vector<Pin_label> labels;
    template <class Label>
    size_t find(const Label& label) const {
      const std::conditional_t<std::same_as<Label, Pin_label>, const Pin_label&, std::string_view> name = label;
      const auto it = std::lower_bound(labels.begin(), labels.end(), name);
      return it != labels.end() && *it == name ? size_t(it - labels.begin()) : labels.size();
    }
  };
  struct Rank_pin {
    double slack = std::numeric_limits<double>::infinity();
    bool clock = false;
    float period = 0, criticality = -1.f, capacitance_ff = 0;
  };
  struct Net_layout : Pin_index {
    std::vector<size_t> net_offsets, net_pins;
  };
  template <class Row, class Layout = Pin_index>
  struct Pin_rows {
    std::shared_ptr<const Layout> layout;
    std::vector<Row> values;
    template <class Label>
    const Row* find(const Label& label) const {
      if (!layout) {
        return nullptr;
      }
      const auto i = layout->find(label);
      return i < values.size() ? &values[i] : nullptr;
    }
  };
  struct Ranking : Pin_rows<Rank_pin, Net_layout> {
    using Pin = Rank_pin;
    using Layout = Net_layout;
    std::shared_ptr<const physical::Parasitics> parasitics;
  };
  struct Pin {
    std::optional<double> arrival, required, slew, load_ff, slack, capacitance_ff;
    unsigned violations = 0;
    double electrical_excess = 0;
    bool clock = false;
    std::optional<double> hold_slack{};  // MIN-corner slack, in time_unit_ps units
    float criticality = -1.f;
    float period = 0;  // the clock period `slack` is measured against (slack units); 0: unknown
  };
  struct Detailed_pins : Pin_rows<Pin> {
    // User-provided: clang would otherwise judge the NSDMI below while Feedback is incomplete (CWG 1397)
    // and delete Feedback's implicit default constructor.
    Detailed_pins() : excluded_count(0) {}
    // Names arriving individually from a report or a provisional waveform are bound
    // to the same numeric rows. Fixed-topology producers share their immutable layout.
    std::map<std::string, size_t, std::less<>> names;
    template <class Label>
    size_t row(const Label& label) const {
      if (layout) {
        return layout->find(label);
      }
      const auto it = names.find(label);
      return it == names.end() ? values.size() : it->second;
    }
    // Filtering a snapshot must not alter the shared identity or another
    // snapshot. Allocate the exclusion bits only when a pin is removed.
    std::vector<bool> excluded;
    size_t excluded_count;
    bool contains(size_t i) const { return i < values.size() && (excluded.empty() || !excluded[i]); }
    void erase(size_t i) {
      if (!contains(i)) {
        return;
      }
      if (excluded.empty()) {
        excluded.resize(values.size());
      }
      excluded[i] = true;
      ++excluded_count;
    }
  };
  using Port_drives = std::map<std::string, std::pair<Name, Name>, std::less<>>;
  std::shared_ptr<const Port_drives> port_drives;  // resolved SDC driving cell and output pin
  double time_unit_ps = 1000;
  // The smallest clock period of the design in the slack's unit; 0: unknown. A pin's own `period` wins.
  double clock_period = 0;
  std::variant<Detailed_pins, Ranking> pin_rows;
  const Ranking* ranking() const { return std::get_if<Ranking>(&pin_rows); }
  Ranking& make_ranking() { return pin_rows.emplace<Ranking>(); }
  Detailed_pins& make_detailed() { return pin_rows.emplace<Detailed_pins>(); }
  Detailed_pins* detailed() { return std::get_if<Detailed_pins>(&pin_rows); }
  const Detailed_pins* detailed() const { return std::get_if<Detailed_pins>(&pin_rows); }

  template <std::same_as<Pin_label> Label>
  Pin& pin(const Label& label) {
    return pin(label.str());
  }
  Pin& pin(std::string_view name) {
    auto& table = std::get<Detailed_pins>(pin_rows);
    if (table.layout) {
      return at_pin(name);
    }
    auto [it, fresh] = table.names.try_emplace(std::string(name), table.values.size());
    if (fresh) {
      try {
        if (!table.excluded.empty()) {
          table.excluded.push_back(false);
        }
        table.values.emplace_back();
      } catch (...) {
        table.excluded.resize(std::min(table.values.size(), table.excluded.size()));
        table.names.erase(it);
        throw;
      }
    } else if (!table.contains(it->second)) {
      table.excluded[it->second] = false;
      --table.excluded_count;
      table.values[it->second] = {};
    }
    return table.values[it->second];
  }
  double delay = 0, area = 0, electrical_excess = 0;
  unsigned violations = 0;
  bool electrical_pin_feedback = false;
  std::string source_report;  // optional external-report provenance only
  std::optional<double> wns, tns, hold_wns;
  // Clock pins in physical label order. The same register can move to a
  // different branch but must retain its source and active edge. A macro can
  // have several independently clocked ports.
  struct Clock_binding {
    Pin_label pin;
    Name source;
    bool falling;
  };
  using Clock_bindings = std::vector<Clock_binding>;
  std::shared_ptr<const Clock_bindings> clocks;
  [[nodiscard]] const Clock_binding* lost_clock(const Feedback& next) const {
    if (!clocks || clocks == next.clocks || clocks->empty()) {
      return nullptr;
    }
    size_t i = 0;
    for (const auto& was : *clocks) {
      if (!next.clocks) {
        return &was;
      }
      const auto& now = *next.clocks;
      while (i < now.size() && now[i].pin < was.pin) {
        ++i;
      }
      if (i == now.size() || now[i].pin != was.pin || now[i].source != was.source || now[i].falling != was.falling) {
        return &was;
      }
    }
    return nullptr;
  }
  bool single_corner = false;
  unsigned hold_violations = 0;
  double hold_tns = 0;
  // A single set of cell delays only estimates hold. Charge incremental
  // negative slack to the setup or area gain. Never buy a missing check.
  [[nodiscard]] bool trades_hold_for_gain(const Feedback& next) const {
    if (!single_corner || !next.single_corner || !hold_wns || !(*hold_wns < 0) || !next.hold_wns || !std::isfinite(*next.hold_wns) || !wns || !next.wns
        || !std::isfinite(*wns) || !std::isfinite(*next.wns)) {
      return false;
    }
    const double period = std::max(clock_period, clock_period - *wns);
    if (!(period > 0)) {
      return false;
    }
    const double gain = (std::min(0., *next.wns) - std::min(0., *wns)) / period;
    const double saved = area > 0 && next.area > 0 ? (area - next.area) / area : 0;
    const double loss = (std::min(0., *hold_wns) - std::min(0., *next.hold_wns)) / period;
    const double total = (hold_tns - next.hold_tns) / (period * std::max(1u, hold_violations));
    // The local sizer allows at most 5% of a path for an estimated early
    // check. Use the same limit when confirming the whole batch.
    return loss <= .05 && 2 * gain + saved > .1 * std::max({0., loss, total});
  }
  std::vector<std::string> path;
  // Detailed routing with unequal setup budgets. The period-limiting
  // check can be outside the absolute slack window used for WNS repair.
  struct Period_limit {
    double needed_ps, target_ps;
    std::vector<std::string> path;
  };
  std::optional<Period_limit> period_limit;
  // Approximate path ordering only; no sign-off WNS, electrical or pin-time
  // breakdown is present. Consumers may use pin slacks to rank net weights.
  bool ranking_only = false;
  std::shared_ptr<const Critical_targets> critical_targets;
  // The critical path delay (critical_path.hpp) in ps. The end of the worst path knows the clock that captures it, and otherwise it is
  // the fastest clock. Without a clock it is the longest delay of the design. A ranking has no worst slack: who reads it gives the least
  // one of its pins.
  double critical_path_ps(double least_slack = std::numeric_limits<double>::infinity()) const {
    const auto* end = path.empty() ? nullptr : find_label(path.back());
    const double period = end && end->period > 0 ? end->period : clock_period;
    return critical_path_delay(period, wns.value_or(least_slack), delay) * time_unit_ps;
  }
  // The worst setup slack is better than it was `before` by at least this share of the critical path delay.
  bool gained_setup(const Feedback& before, double share) const {
    return wns && before.wns && (*wns - *before.wns) * before.time_unit_ps >= share * before.critical_path_ps();
  }
  size_t pin_count() const {
    const auto* table = detailed();
    return table ? table->values.size() - table->excluded_count : 0;
  }
  bool has_pins() const { return pin_count() != 0; }
  template <class Label>
  const Pin* find_label(const Label& label) const {
    if (const auto* table = detailed()) {
      const auto i = table->row(label);
      if (table->contains(i)) {
        return &table->values[i];
      }
    }
    return nullptr;
  }
  template <class Label>
  const Pin& at_pin(const Label& name) const {
    if (const auto* pin = find_label(name)) {
      return *pin;
    }
    throw std::out_of_range("timing feedback pin not found: " + std::string(name));
  }
  template <class Label>
  Pin& at_pin(const Label& name) {
    return const_cast<Pin&>(static_cast<const Feedback&>(*this).at_pin(name));
  }
  template <class Label>
  void erase_pin(const Label& name) {
    if (auto* rank = std::get_if<Ranking>(&pin_rows)) {
      if (rank->layout) {
        const auto i = rank->layout->find(name);
        if (i < rank->values.size()) {
          rank->values[i] = {};
        }
      }
    } else {
      auto& table = std::get<Detailed_pins>(pin_rows);
      table.erase(table.row(name));
    }
  }
  template <class Fn>
  void for_each_pin(Fn&& fn) const {
    const auto* table = detailed();
    if (!table) {
      return;
    }
    if (table->layout) {
      for (size_t i = 0; i < table->values.size(); ++i) {
        if (table->contains(i)) {
          fn(table->layout->labels[i], table->values[i]);
        }
      }
    } else {
      for (const auto& [name, i] : table->names) {
        if (table->contains(i)) {
          fn(name, table->values[i]);
        }
      }
    }
  }
  template <class Label>
  std::optional<Ranking::Pin> find_rank(const Label& label) const {
    if (const auto* rank = ranking()) {
      if (const auto* value = rank->find(label)) {
        return *value;
      }
    } else if (const auto* value = find_label(label)) {
      return Ranking::Pin{value->slack.value_or(std::numeric_limits<double>::infinity()), value->clock, value->period, value->criticality,
                          static_cast<float>(value->capacitance_ff.value_or(0))};
    }
    return {};
  }
  Ranking::Pin pin_rank(const std::string& instance, const std::string& pin) const {
    if (!ranking() && !has_pins()) {
      return {};
    }
    auto rank = find_rank(Pin_label(instance, pin));
    if (!rank && instance != "PIN") {
      rank = find_rank(instance + "/" + pin);
    }
    return rank.value_or(Ranking::Pin{});
  }
  bool is_clock_pin(const std::string& instance, const std::string& pin) const { return pin_rank(instance, pin).clock; }
  std::optional<double> cell_slack(const std::string& instance) const {
    const auto prefix = instance + ":";
    std::optional<double> slack;
    const auto include = [&](double value, bool clock) {
      if (!clock && std::isfinite(value)) {
        slack = slack ? std::min(*slack, value) : value;
      }
    };
    if (const auto* rank = ranking()) {
      if (!rank->layout) {
        return {};
      }
      const auto& labels = rank->layout->labels;
      for (auto it = std::lower_bound(labels.begin(), labels.end(), prefix); it != labels.end() && it->starts_with(prefix); ++it) {
        const auto i = size_t(it - labels.begin());
        if (i >= rank->values.size()) {
          break;
        }
        const auto& value = rank->values[i];
        include(value.slack, value.clock);
      }
    } else if (const auto* table = detailed(); table->layout) {
      const auto& labels = table->layout->labels;
      for (auto it = std::lower_bound(labels.begin(), labels.end(), prefix); it != labels.end() && it->starts_with(prefix); ++it) {
        const auto i = size_t(it - labels.begin());
        if (table->contains(i) && table->values[i].slack) {
          include(*table->values[i].slack, table->values[i].clock);
        }
      }
    } else {
      for (auto it = table->names.lower_bound(prefix); it != table->names.end() && it->first.starts_with(prefix); ++it) {
        const auto& value = table->values[it->second];
        if (table->contains(it->second) && value.slack) {
          include(*value.slack, value.clock);
        }
      }
    }
    return slack;
  }
  // Physical connection lookup: a top port (instance "PIN") is keyed by its
  // name; an instance pin by "inst:pin", else the "inst/pin" spelling.
  const Pin* find_pin(const std::string& instance, const std::string& pin) const {
    auto* value = find_label(instance == "PIN" ? pin : instance + ":" + pin);
    if (!value && instance != "PIN") {
      value = find_label(instance + "/" + pin);
    }
    return value;
  }
};
}  // namespace livehd::timing
