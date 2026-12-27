// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tree_widths.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <span>

#include "attrs.hpp"
#include "design_fanout.hpp"
#include "pass/timing/bind_graph.hpp"
#include "pass/timing/engine.hpp"
#include "stage_times.hpp"

namespace livehd::tmap {
namespace {
namespace fast = timing::fast;
namespace attrs = livehd::attrs;
constexpr uint32_t kNone = fast::no_index;
constexpr float kInf = std::numeric_limits<float>::infinity();

// The widths that are worth a look. A stage of 11 readers is much like one of 10 or 12.
constexpr std::array<uint32_t, 14> kWidths{2, 3, 4, 5, 6, 7, 8, 10, 12, 16, 20, 24, 32, 40};
constexpr size_t kFewReaders = 4;  // a net with less has no use for a tree
constexpr float kPrice = .1F;      // what the area of the smallest buffer has to gain, in delays of an inverter

class Widths {
public:
  Widths(fast::Synth_timing& session, const fast::Fanout_binding& binding, const Match_library& cells, const physical::Unplaced_wire& wire)
      : session_(session)
      , binding_(binding)
      , engine_(session.engine())
      , netlist_(*session.bound().netlist)
      , cells_(cells)
      , wire_(wire)
      , star_(netlist_, wire, session.bound().cell_context)
      , times_(netlist_.types())
      , strengths_(buffer_strengths(netlist_.types(), cells)) {
    if (const float least = strengths_.empty() ? 0 : std::ranges::min(strengths_, {}, &Strength::area).area; least > 0) {
      price_ = kPrice * cells.reference_delay_ps() / least;
    }
  }

  std::vector<Tree_width> plan(const std::vector<uint8_t>& roles, float window, bool limits_only) {
    float period = 0;
    for (const auto& clock : engine_.constraints().clocks) {
      if (std::isfinite(clock.period_ps)) {
        period = std::max(period, clock.period_ps);
      }
    }
    // Like the repeaters: a search that works towards a clock short of the requested one goes on from there, and a path that meets the
    // requested clock is good enough.
    const auto wns = static_cast<float>(engine_.wns());
    const float most = std::min(session_.aimed() ? window * period : 0.F, wns + window * (period - std::min(0.F, wns)));
    std::vector<Tree_width> widths(netlist_.nets());
    for (uint32_t net = 0; net < netlist_.nets(); ++net) {
      const auto driver = netlist_.driver_of(net);
      if (driver == kNone || netlist_.sinks_of(net).size() < kFewReaders || (roles[net] & attrs::signal_clock) || engine_.clock_network(driver)) {
        continue;
      }
      const auto slack = engine_.slack(driver);
      if (!std::isfinite(slack)) {
        continue;
      }
      const bool slow = slack < most, limit = beyond_limits(engine_, netlist_, net);
      if ((limit || (slow && !limits_only)) && read(net)) {
        widths[net] = slow ? fast_tree(limit) : small_tree();
      }
    }
    return widths;
  }

private:
  // The net to look at. One with a wire of its own to a macro, to a port or to a repeater is for those who plan these.
  bool read(uint32_t net) {
    driver_ = netlist_.driver_of(net);
    readers_.clear();
    loads_.clear();
    metal_um_.clear();
    now_ = -kInf;
    max_slew_ = kInf;
    pins_ff_ = 0;
    const auto& contexts = session_.bound().cell_context;
    const auto source = contexts[netlist_.cell_of(driver_)];
    std::map<uint32_t, size_t> inputs;  // of other instances, by input bit
    for (const auto sink : netlist_.sinks_of(net)) {
      const auto cell = netlist_.cell_of(sink);
      if (netlist_.wire_span(cell).front_um > 0 || star_.far(netlist_, sink)) {
        return false;
      }
      const auto bit = contexts[cell] == source ? binding_.entry_of.end() : binding_.entry_of.find(sink);
      const auto load = bit == binding_.entry_of.end() ? loads_.size() : inputs.try_emplace(bit->second, loads_.size()).first->second;
      if (load == loads_.size()) {
        loads_.emplace_back();
      }
      loads_[load].push_back(engine_.slack(sink));
      readers_.push_back(sink);
      now_ = std::max({now_, engine_.arrival(sink, 0, 0), engine_.arrival(sink, 0, 1)});
      max_slew_ = std::min(max_slew_, pin_max_slew(netlist_, sink));
      pins_ff_ += pin_load(engine_, netlist_, sink);
    }
    for (auto& load : loads_) {
      std::ranges::sort(load);
    }
    std::ranges::sort(loads_, {}, [](const Load& load) { return load.front(); });
    return true;
  }

  struct Tree {
    uint32_t width = 0, gate = 0;
    float slack = 0, area = 0;  // of the most urgent reader, and of the buffers
    bool legal = true;          // within the limits of the library
  };
  // The trees for the net, and only the legal ones if there are any.
  std::vector<Tree> trees() {
    std::vector<Tree> all;
    const Net_driver from(engine_, netlist_, driver_);
    const auto design_limit = engine_.constraints().max_fanout;
    for (const auto width : kWidths) {
      if (width >= readers_.size() || (design_limit > 0 && width > design_limit)) {
        break;
      }
      for (const auto& buffer : strengths_) {
        if (const auto limit = cells_.gate(buffer.gate).max_fanout; limit && width > *limit) {
          continue;
        }
        if (const auto tree = tree_of(from, width, buffer); std::isfinite(tree.slack)) {
          all.push_back(tree);
        }
      }
    }
    if (std::ranges::any_of(all, &Tree::legal)) {
      std::erase_if(all, [](const Tree& tree) { return !tree.legal; });
    }
    return all;
  }
  Tree tree_of(const Net_driver& from, uint32_t width, const Strength& buffer) {
    const float pin = pins_ff_ / static_cast<float>(readers_.size());
    Tree tree{width, buffer.gate, kInf, 0, true};
    // The edges at the loads of a stage that a buffer drives, or without `in` the driver.
    const auto stage = [&](const Edges* in, Split split) {
      const auto wire = net(split.buffers + split.readers, static_cast<float>(split.buffers) * buffer.cap + static_cast<float>(split.readers) * pin);
      tree.legal = tree.legal && wire.load_ff <= (in ? buffer.max_load : from.max_load());
      const auto out = times_.along(in ? times_.through(buffer, *in, wire.load_ff) : from.with(wire.load_ff), wire.tau_ps);
      tree.legal = tree.legal && out.slowest() <= std::min(buffer.max_slew, max_slew_);
      return out;
    };
    const auto reach = [&](const Edges& at, float slack) { tree.slack = std::min(tree.slack, slack - (at.latest() - now_)); };
    size_t buffers = 0;
    // Level by level, as the tree is built: the driver keeps the most urgent loads, as many as it has room for next to its buffers. An
    // input of another instance is one load, whatever is behind it, and takes the room of its readers, at most a whole stage. What a
    // stage has left but is too little for the next load stays empty.
    const auto room = [&](const Load& load) { return std::min<size_t>(load.size(), width); };
    size_t left = 0, kept = 0;
    for (const auto& load : loads_) {
      if (const auto free = (width - left % width) % width; free < room(load)) {
        left += free;
      }
      left += room(load);
    }
    auto split = split_of(left, width);
    auto at = stage(nullptr, split);
    for (size_t free = split.readers; kept < loads_.size() && room(loads_[kept]) <= free; ++kept) {
      free -= room(loads_[kept]);
    }
    const auto root = at;
    for (size_t drivers = 1; split.buffers;) {
      drivers *= split.buffers;
      buffers += drivers;
      left = (left - split.readers + split.buffers - 1) / split.buffers;
      split = split_of(left, width);
      at = stage(&at, split);
    }
    for (size_t i = 0; i < loads_.size(); ++i) {
      const auto& load = loads_[i];
      auto e = i < kept ? root : at;
      reach(e, load.front());
      // With more readers than a stage the instance needs buffers of its own for them.
      size_t behind = 0;
      auto inside = split_of(load.size(), width);
      for (size_t drivers = 1, more = load.size(); inside.buffers;) {
        drivers *= inside.buffers;
        buffers += drivers;
        behind += drivers == inside.buffers ? inside.readers : 0;
        more = (more - inside.readers + inside.buffers - 1) / inside.buffers;
        inside = split_of(more, width);
        e = stage(&e, inside);
        reach(e, load[std::min(behind, load.size() - 1)]);
      }
    }
    tree.area = static_cast<float>(buffers) * buffer.area;
    return tree;
  }
  // What a stage with room for `width` loads does with more: buffers for them, and readers in the room that is left.
  struct Split {
    size_t buffers = 0, readers = 0;
  };
  static Split split_of(size_t loads, uint32_t width) {
    const size_t buffers = loads <= width ? 0 : std::min<size_t>(width, (loads + width - 1) / width);
    return {buffers, std::min(loads, width - buffers)};
  }

  struct Stage {
    float load_ff = 0, tau_ps = 0;
  };
  // A net of the tree with so many readers.
  Stage net(size_t readers, float pins_ff) {
    if (metal_um_.size() <= readers) {
      metal_um_.resize(readers + 1, -1);
    }
    auto& um = metal_um_[readers];
    if (um < 0) {
      um = star_.metal(netlist_, driver_, std::span(readers_).first(readers)).tree_um;
    }
    const auto& sharing = wire_.sharing;
    const double metal = um * wire_.cap_ff_um, kohm = wire_.way_resistance(um / sharing.ways(readers), readers) / 1000;
    return {static_cast<float>(metal + pins_ff),
            static_cast<float>(kohm * (sharing.metal_behind(metal, readers) + sharing.pins_behind(pins_ff / static_cast<float>(readers), pins_ff)))};
  }

  // For the most slack, less what the buffers have to gain for their area.
  Tree_width fast_tree(bool limit) {
    const auto all = trees();
    if (all.empty()) {
      return {};
    }
    const auto worth = [&](const Tree& tree) { return tree.slack - price_ * tree.area; };
    const auto best = std::ranges::max(all, {}, worth);
    return worth(best) > loads_.front().front() || limit ? Tree_width{best.width, best.gate} : Tree_width{};
  }
  // Only a limit of the library is at stake.
  Tree_width small_tree() {
    const auto all = trees();
    if (all.empty()) {
      return {};
    }
    const auto pick = std::ranges::min(all, {}, &Tree::area);
    return pick.legal ? Tree_width{pick.width, pick.gate} : Tree_width{};
  }

  using Load = std::vector<float>;  // the slacks of its readers, in order: more than one behind an input of another instance

  const fast::Synth_timing& session_;
  const fast::Fanout_binding& binding_;
  fast::Engine& engine_;
  const fast::Netlist& netlist_;
  const Match_library& cells_;
  const physical::Unplaced_wire& wire_;
  fast::Star_estimate star_;
  Stage_times times_;
  std::vector<Strength> strengths_;
  float price_ = 0;  // ps for each um2
  // Of the net it looks at.
  uint32_t driver_ = kNone;
  std::vector<uint32_t> readers_;
  std::vector<Load> loads_;       // the most urgent first
  std::vector<double> metal_um_;  // of a stage with so many readers. Negative: not known yet
  float now_ = 0, max_slew_ = 0, pins_ff_ = 0;
};
}  // namespace

std::vector<Tree_width> tree_widths(fast::Synth_timing& session, const fast::Fanout_binding& binding, const Match_library& cells,
                                    const physical::Unplaced_wire& wire, float window, bool limits_only) {
  if (!wire.active() || wire.places || !(wire.res_ohm_um > 0) || !(wire.cap_ff_um > 0) || !cells.timed() || !cells.buffer()) {
    return {};
  }
  return Widths(session, binding, cells, wire)
      .plan(fanout_roles(session.bound(), binding, cells, gates_of(session.bound().netlist->types(), cells)), window, limits_only);
}

}  // namespace livehd::tmap
