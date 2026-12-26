// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "fanout_trees.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <tuple>

#include "absl/container/flat_hash_map.h"

#include "iassert.hpp"

namespace livehd::synth {

namespace {
// One reader of a signal: a cell fanin slot, or the data pin of a latch (slot is then unused).
struct Load {
  bool latch = false;
  uint32_t owner = 0;
  uint32_t slot = 0;
};

// The delay model of a tree: a cell's delay is a line over its load, and the slower edge of a loaded driver slows its
// readers too, so a load counts this many times.
constexpr float kSlew = 1.5F;
// A tree root may take a drive strength with this many times its input capacitance.
constexpr float kRootGrow = 4;
// A net under the count cap gets a tree (or a stronger root) only when the model gains this share of the fastest
// buffer's unloaded delay: below that a buffer costs about what it saves.
constexpr float kMinGain = 0.5F;
// A root is copied, each copy reading the root's inputs and driving a share of its loads, only when one copy is no
// larger than this many times the buffer the tree would use.
constexpr float kCopyArea = 1.5F;
// A net on a path within this share of the slowest one of the region gets the fastest tree.
constexpr float kWindow = .1F;

// The wire of a net of a region by the number of its loads, as the design timing estimates it.
class Net_wires {
  struct Row {
    float ff = 0;     // of the metal, on the driver
    float ps = 0;     // of the way to a load, for the metal behind it
    float ps_ff = 0;  // and for each fF of the pins
  };
  std::vector<Row> rows_;

public:
  Net_wires(const Tree_context& context, double area, size_t cells, uint32_t loads) : rows_(loads + 1) {
    if (!context.wire || !context.wire->active() || cells == 0) {
      return;
    }
    const auto& w = *context.wire;
    const double region = area * context.area_um2, cell = region / static_cast<double>(cells);
    for (size_t n = 1; n <= loads; ++n) {
      double um = w.length(n, cell * static_cast<double>(n + 1));
      if (w.color) {
        um = std::max(um, physical::color_wire_length(n, region, cell, w.utilization, physical::Net_reach::color));
      }
      um = w.metal_um(um, n);
      const double ff = um * w.cap_ff_um, kohm = w.way_resistance(um / w.sharing.ways(n), n) / 1000;
      rows_[n] = {static_cast<float>(ff), static_cast<float>(kohm * w.sharing.metal_behind(ff, n)),
                  static_cast<float>(kohm * w.sharing.pins_behind(1. / static_cast<double>(n), 1))};
    }
  }
  [[nodiscard]] float ff(size_t loads) const { return rows_[loads].ff; }
  // Of a stage with this drive, until its loads switch.
  [[nodiscard]] float stage(float slope, size_t loads, float pins_ff) const {
    const auto& row = rows_[loads];
    return kSlew * (slope * (pins_ff + row.ff) + row.ps + row.ps_ff * pins_ff);
  }
};

// A region in the delay model of its trees.
struct Region_times {
  std::vector<float> arrival;  // when each signal switches, before the wait for its loads
  float worst = 0;             // when the last register or region output has its value
};

// `known`: the times of the region with every tree as fast as it gets. A net with time to spare then takes a small tree. `measured`: the
// times of the result.
Fanout_tree_stats build_trees(Cell_netlist& net, const Cell_library& library, uint32_t max_fanout, std::span<const uint8_t> exempt_sources, bool cap_only,
                              std::span<const uint32_t> root_caps, const Tree_context& context, const Region_times* known, Region_times* measured) {
  Fanout_tree_stats stats;
  if (max_fanout < 2) {
    return stats;
  }
  I(exempt_sources.empty() || exempt_sources.size() == net.sources.size());
  // The backend's tree buffer, else the smallest one (the first listed wins a tie, like the inverting-twin choice).
  std::optional<uint32_t> buffer = library.fanout_buffer();
  for (uint32_t id = 0; !library.fanout_buffer() && id < library.size(); ++id) {
    if (library.is_identity(id) && (!buffer || library.type(id).area < library.type(*buffer).area)) {
      buffer = id;
    }
  }
  if (!buffer) {
    return stats;
  }
  const size_t signal_count = net.signals.size();
  // The loads a root may take itself: its share of the cap when the net also feeds other regions.
  const auto root_cap
      = [&](uint32_t signal) -> size_t { return signal < root_caps.size() && root_caps[signal] != 0 ? std::min(root_caps[signal], max_fanout) : max_fanout; };
  // Allocate per-pin storage only for signals that will actually get a tree.
  auto remaining = net.cell_readers();
  auto counts = remaining;
  for (const auto& latch : net.latches) {
    if (latch.d != Cell_netlist::kNone) {
      ++counts[latch.d];
    }
  }
  for (size_t i = 0; i < exempt_sources.size(); ++i) {
    if (exempt_sources[i]) {
      counts[net.sources[i]] = 0;
    }
  }
  // With the library's electrical view a tree is shaped and sized by delay, and a net under the count cap is looked at
  // too when its load alone costs its driver a buffer's worth of delay.
  const bool loaded = library.has_tree_drives();
  const float typical_ff = loaded ? library.tree_stage_load_ff() / static_cast<float>(max_fanout) : 0;
  const auto input_ff = [&](uint32_t type) {
    const float cap = library.tree_drive(type).input_ff;
    return cap > 0 ? cap : typical_ff;
  };
  // A region input has no cell here: the library's median cell stands in for it.
  const auto slope_of = [&](uint32_t signal) {
    if (net.signals[signal].kind != Cell_netlist::Kind::cell) {
      return net.signals[signal].kind == Cell_netlist::Kind::latch && context.register_slope > 0 ? context.register_slope : library.tree_typical_slope();
    }
    const float slope = library.tree_drive(net.cells[net.signals[signal].index].type).slope;
    return slope > 0 ? slope : library.tree_typical_slope();
  };
  const auto& buffers = library.tree_choices(false);
  // A placement that follows carries a tree as one virtual buffer: no inverter there.
  const Cell_library::Tree_choices empty;
  const auto& inverters = cap_only ? empty : library.tree_choices(true);
  const float fastest_ps = loaded ? library.tree_drive(buffers.fastest).unloaded_ps : 0;
  // An extrapolated unloaded delay may be negative. Allow this much credit per remaining level in the search bounds.
  const float credit = std::min({0.f, fastest_ps, inverters.ids.empty() ? 0.f : library.tree_drive(inverters.fastest).unloaded_ps});
  std::vector<uint8_t> ideal(signal_count, 0);  // a primary input drives any load at no cost
  for (size_t i = 0; i < exempt_sources.size(); ++i) {
    ideal[net.sources[i]] = exempt_sources[i];
  }
  std::vector<uint8_t> is_output(signal_count, 0);  // read by the region boundary: its polarity is not the tree's to change
  for (const auto s : net.outputs) {
    if (s != Cell_netlist::kNone) {
      is_output[s] = 1;
    }
  }
  std::vector<uint8_t> treed(signal_count, 0);
  double area = 0;
  for (const auto& cell : net.cells) {
    area += library.type(cell.type).area;
  }
  // One ps of a region of area A and delay D is worth 2A/D under area x delay^2.
  const double registers = static_cast<double>(net.latches.size()) * context.register_area;
  const float ps_per_area = known && known->worst > 0 && area > 0 ? known->worst / static_cast<float>(2 * (area + registers)) : 0;
  const Net_wires wires(loaded ? context : Tree_context{}, area, net.cells.size(), max_fanout);
  bool any = false;
  std::vector<float> load_ff(loaded ? signal_count : 0, 0);
  if (loaded) {
    for (const auto& cell : net.cells) {
      for (const auto s : cell.fanins) {
        if (s != Cell_netlist::kNone) {
          load_ff[s] += input_ff(cell.type);
        }
      }
    }
    for (const auto& latch : net.latches) {
      if (latch.d != Cell_netlist::kNone) {
        load_ff[latch.d] += typical_ff;
      }
    }
    for (uint32_t s = 0; s < signal_count; ++s) {
      treed[s] = counts[s] > root_cap(s) || (!cap_only && counts[s] >= 2 && wires.stage(slope_of(s), counts[s], load_ff[s]) > kMinGain * fastest_ps);
      any |= treed[s] != 0;
    }
  } else {
    for (uint32_t s = 0; s < signal_count; ++s) {
      treed[s] = counts[s] > root_cap(s);
      any |= treed[s] != 0;
    }
  }
  if (!any) {
    return stats;
  }
  absl::flat_hash_map<uint32_t, std::vector<Load>> loads;
  for (uint32_t s = 0; s < signal_count; ++s) {
    if (treed[s]) {
      loads[s].reserve(counts[s]);
    }
  }
  if (net.first_fanout_buffer == Cell_netlist::kNone) {
    net.first_fanout_buffer = static_cast<uint32_t>(net.cells.size());
  }
  for (uint32_t c = 0; c < net.cells.size(); ++c) {
    for (uint32_t k = 0; k < net.cells[c].fanins.size(); ++k) {
      if (const auto s = net.cells[c].fanins[k]; s != Cell_netlist::kNone && treed[s]) {
        loads[s].push_back({false, c, k});
      }
    }
  }
  for (uint32_t l = 0; l < net.latches.size(); ++l) {
    if (const auto s = net.latches[l].d; s != Cell_netlist::kNone && treed[s]) {
      loads[s].push_back({true, l, 0});
    }
  }
  const auto repoint = [&](const Load& load, uint32_t signal) {
    if (load.latch) {
      net.latches[load.owner].d = signal;
    } else {
      net.cells[load.owner].fanins[load.slot] = signal;
    }
  };
  // How far each cell is from a register or region output, in cells: the structural stand-in for a sink's required
  // time (there is no timer here). A load with a long way to go is critical; one that ends at a register is not.
  const size_t cell_count = net.cells.size();
  std::vector<uint32_t> tail(cell_count, 0);
  std::vector<uint32_t> ready, walk;
  for (uint32_t c = 0; c < cell_count; ++c) {
    if (remaining[net.cells[c].output] == 0) {
      ready.push_back(c);
    }
  }
  // Walk backwards from endpoints. This visits each pin once even when thousands
  // of readers share a driver, and needs no fanout lists for narrow nets.
  while (!ready.empty()) {
    const auto reader = ready.back();
    ready.pop_back();
    walk.push_back(reader);
    for (const auto input : net.cells[reader].fanins) {
      if (input == Cell_netlist::kNone || net.signals[input].kind != Cell_netlist::Kind::cell) {
        continue;
      }
      const auto driver = net.signals[input].index;
      tail[driver] = std::max(tail[driver], tail[reader] + 1);
      if (--remaining[input] == 0) {
        ready.push_back(driver);
      }
    }
  }
  std::vector<float> to_go(cell_count, 0);    // of a cell: from its inputs to the end of its longest path
  std::vector<float> after(signal_count, 0);  // of a net: the longest of its readers
  // An output that is due early has that much more ahead of it than the last one.
  const bool dated
      = loaded && context.arrival.size() == net.sources.size() + net.latches.size() && context.required.size() == net.outputs.size() + net.latches.size();
  const float horizon = dated ? *std::ranges::max_element(context.required) : 0;
  const auto early = [&](size_t output) { return dated ? horizon - context.required[output] : 0; };
  for (size_t i = 0; i < net.outputs.size(); ++i) {
    if (net.outputs[i] != Cell_netlist::kNone) {
      after[net.outputs[i]] = std::max(after[net.outputs[i]], early(i));
    }
  }
  const auto boundary = after;  // of the region outputs alone: they read the root of a tree
  for (size_t i = 0; i < net.latches.size(); ++i) {
    if (net.latches[i].d != Cell_netlist::kNone) {
      after[net.latches[i].d] = std::max(after[net.latches[i].d], early(net.outputs.size() + i));
    }
  }
  const float step = fastest_ps > 0 ? kMinGain * fastest_ps : 1;  // loads that are due this close together stay in the order of the netlist
  const auto urgency = [&](const Load& load) -> uint32_t {
    if (!loaded) {
      return load.latch ? 0 : tail[load.owner] + 1;
    }
    return static_cast<uint32_t>(std::max(0.F, std::ceil((load.latch ? early(net.outputs.size() + load.owner) : to_go[load.owner]) / step)));
  };
  const auto add_buffer = [&](uint32_t input, uint32_t type) {
    const auto output = static_cast<uint32_t>(net.signals.size());
    const auto index = static_cast<uint32_t>(net.cells.size());
    net.signals.push_back({Cell_netlist::Kind::cell, index});
    net.cells.push_back({type, {input}, output});
    ++stats.buffers;
    stats.inverters += library.is_inverter(type) ? 1U : 0U;
    return output;
  };
  // By count alone: deal `sinks` (most urgent first) out under `source` in at most `depth` levels of `type` buffers.
  // With room to spare the most urgent sinks read `source` itself and the rest share the remaining slots: the tree is
  // no deeper than the balanced one, and its critical sinks see fewer stages.
  struct Job {
    uint32_t source;
    size_t first, last;  // a range of the sorted loads
    uint32_t depth;      // buffer levels allowed below `source`
    size_t slots;        // loads `source` may take: the root's share, max_fanout below it
  };
  std::vector<Job> jobs;
  const auto count_tree = [&](const std::vector<Load>& sinks, uint32_t source, size_t first, size_t last, uint32_t type, size_t top) {
    uint32_t depth = 0;
    for (size_t n = last - first; n > top; n = 1 + (n - 1) / max_fanout) {
      ++depth;
    }
    jobs.push_back({source, first, last, depth, top});
    while (!jobs.empty()) {
      const auto job = jobs.back();
      jobs.pop_back();
      const size_t count = job.last - job.first;
      if (count <= job.slots || job.depth == 0) {
        for (size_t i = job.first; i < job.last; ++i) {
          repoint(sinks[i], job.source);
        }
        continue;
      }
      // One buffer below reaches `below` sinks in the levels left. Keep k sinks on the source and give the other
      // slots - k slots to buffers: the largest k with k + (slots - k) * below >= count.
      const size_t slots = job.slots;
      const size_t fan = max_fanout;
      size_t below = fan;
      for (uint32_t i = 1; i < job.depth && below < count; ++i) {
        below = below > count / fan ? count : below * fan;
      }
      // Each branch replaces one direct slot and supplies up to below - 1 extra loads.
      const size_t branches = 1 + (count - slots - 1) / (below - 1);
      const size_t direct = slots - branches;
      for (size_t i = 0; i < direct; ++i) {
        repoint(sinks[job.first + i], job.source);
      }
      size_t at = job.first + direct;
      for (size_t b = 0; b < branches; ++b) {
        const size_t share = 1 + (job.last - at - 1) / (branches - b);  // round up the even split
        if (share == 1) {
          repoint(sinks[at], job.source);  // a lone sink needs no buffer of its own
        } else {
          jobs.push_back({add_buffer(job.source, type), at, at + share, job.depth - 1, max_fanout});
        }
        at += share;
      }
    }
    return depth;
  };
  // By delay. A source of a given slope reads a range of the sorted loads in one of three ways: directly; through one
  // level of cells, with the most urgent loads kept on the source; or through a few cells that each get a tree of
  // their own. Each way is scored by how late its worst load is, where a load with more logic after it is due earlier
  // by a fast buffer's delay per cell, and the best one is built.
  //
  // The cells of a level are buffers or inverters, one family: a source is `odd` when it carries the complement of the
  // net (it is behind an odd number of inverters, or it is a root replaced by its complement cell), and a load may
  // only read an even one. So an even source reaches its loads directly, through buffers, or through inverters over an
  // odd tree; an odd one through a level of inverters (no load stays on it), or through cells over a tree of the
  // parity they leave. Which chain wins is the library's call: two inverter levels cost two stages where two buffer
  // levels cost four, and a library with slow inverters keeps its buffers.
  struct Plan {
    enum class Kind : uint8_t { none, direct, level, funnel };
    Kind kind = Kind::none;
    float late = std::numeric_limits<float>::infinity();
    float cost = std::numeric_limits<float>::infinity();  // `late`, and the delay that the area is worth
    float area = 0;                                       // of all the cells under the source
    uint32_t keep = 0;   // loads left on the source
    uint32_t count = 0;  // cells under the source
    uint32_t type = 0;   // of those cells: a buffer or an inverter
  };
  struct Stage {
    uint32_t source;
    float slope;
    size_t first, last;
    uint32_t allow;  // tree levels this range may still use
    uint32_t level;
    bool odd;        // `source` carries the complement
    uint32_t times;  // sources that take the same plan
  };
  std::vector<Stage> stages;
  std::vector<float> prefix;  // of the sorted loads: capacitance before each
  std::vector<float> due;     // of the sorted loads: how much earlier than a register input each is needed
  float behind = 0;           // of the net load_tree() looked at last: from its driver to the end of the longest path
  std::vector<std::pair<uint32_t, uint32_t>> copied_at;  // its copies, with the cell they copy
  const auto load_tree = [&](const std::vector<Load>& sinks, uint32_t root) -> std::optional<uint32_t> {
    const size_t cap = max_fanout;      // loads a tree cell may take
    const size_t top = root_cap(root);  // loads the root (and each copy of it) may take
    prefix.assign(sinks.size() + 1, 0);
    due.assign(sinks.size(), 0);
    for (size_t i = 0; i < sinks.size(); ++i) {
      prefix[i + 1] = prefix[i] + (sinks[i].latch ? typical_ff : input_ff(net.cells[sinks[i].owner].type));
      due[i] = static_cast<float>(urgency(sinks[i])) * step;
    }
    const auto ceil_div = [](size_t a, size_t b) { return (a + b - 1) / b; };
    // All strengths at a funnel ask about the same child range, always with the full cap. Cache its delay by
    // slope slot in the buffer or inverter list, so a different parent slope needs one lookup for the whole range.
    // The prefix loads and due times change at the next root.
    struct Below {
      float late = std::numeric_limits<float>::quiet_NaN(), area = 0;
    };
    absl::flat_hash_map<std::tuple<size_t, size_t, uint32_t, bool, bool, uint32_t>, std::vector<Below>> delays;
    constexpr float kNever = -std::numeric_limits<float>::infinity();
    const float outside = dated && is_output[root] ? boundary[root] : kNever;  // due time of the region output on the root
    // The root may have only a share of the fanout slots. Every child gets the full cap. `tap`: the due time of what else reads the source.
    // `times`: how many sources get this plan. The delay counts once, their cells each time.
    const auto plan = [&](auto&& self, float slope, size_t first, size_t last, uint32_t allow, bool odd, size_t slots, float tap, uint32_t times) -> Plan {
      Plan best;
      const float weight = ps_per_area * static_cast<float>(times);
      const auto take = [&](Plan::Kind kind, float late, float cells, size_t keep, size_t count, uint32_t type) {
        if (const float cost = late + weight * cells; cost < best.cost) {
          best = {kind, late, cost, cells, static_cast<uint32_t>(keep), static_cast<uint32_t>(count), type};
        }
      };
      const size_t n = last - first;
      const float total = prefix[last] - prefix[first];
      if (!odd && n <= slots) {
        take(Plan::Kind::direct, wires.stage(slope, n, total) + std::max(due[first], tap), 0, 0, 0, 0);
      }
      if (allow == 0 || n < (odd ? 1U : 2U)) {
        return best;
      }
      // One level: buffers under an even source, inverters under an odd one (each may then hold a single load).
      const auto& level_cells = odd ? inverters : buffers;
      const auto area_of = [&](uint32_t id) { return static_cast<float>(library.type(id).area); };
      const auto least_area = [&](const auto& choices) { return choices.by_area.empty() ? 0 : area_of(choices.by_area.front()); };
      for (size_t keep = 0; keep <= (odd ? 0 : std::min(slots - 1, n - 2)); ++keep) {
        const float kept = prefix[first + keep] - prefix[first];
        if (keep > 0 && wires.stage(slope, keep, kept) + due[first] >= best.cost) {
          break;  // the loads left on the source alone are too late, and more of them only later
        }
        const size_t rest = n - keep;
        const size_t least = ceil_div(rest, cap);
        if (keep + least > slots) {
          break;
        }
        // The fewest branches the cap allows are seldom the best ones. With more of them each is faster and the source slower.
        const size_t most = odd ? std::min(slots, rest) : std::min(slots - keep, rest / 2);
        const float lightest = level_cells.ids.empty() ? 0 : library.tree_drive(level_cells.ids.front()).input_ff;
        for (size_t count = least; count <= most; ++count) {
          const float cells = weight * static_cast<float>(count) * least_area(level_cells);
          if (wires.stage(slope, keep + count, kept + static_cast<float>(count) * lightest) + due[first] + (keep ? 0 : credit) + cells >= best.cost) {
            break;
          }
          const size_t share = ceil_div(rest, count);  // the first branch holds the most urgent loads
          const float branch = std::max(prefix[first + keep + share] - prefix[first + keep], (total - kept) / static_cast<float>(count));
          const auto delay = [&](const Cell_library::Tree_drive& drive) {
            const float at_source = wires.stage(slope, keep + count, kept + static_cast<float>(count) * drive.input_ff);
            const float late = at_source + drive.unloaded_ps + wires.stage(drive.slope, share, branch) + due[first + keep];
            return std::max(late, at_source + (keep ? std::max(due[first], tap) : tap));
          };
          const auto consider
              = [&](size_t, uint32_t id) { take(Plan::Kind::level, delay(library.tree_drive(id)), static_cast<float>(count) * area_of(id), keep, count, id); };
          level_cells.search([&](const auto& bound) { return delay(bound) + cells < best.cost; }, consider);
        }
      }
      // More loads than one level reaches, or a source too weak for a level: a few cells, each with its own tree. Cells
      // that leave an odd tree below are the first half of an inverter pair, and an even source then keeps its most urgent
      // loads as a level does (a few counts of them: each is a tree of its own to plan).
      for (const bool flip : {false, true}) {
        const auto& choices = flip ? inverters : buffers;
        if (choices.ids.empty()) {
          continue;
        }
        const bool below_odd = odd != flip;
        for (size_t keep = 0; allow >= 2 && keep + 2 <= n && keep < slots; keep = keep < 4 ? keep + 1 : keep + keep / 2) {
          if (keep > 0 && (odd || !below_odd)) {
            break;
          }
          const float kept = prefix[first + keep] - prefix[first];
          if (keep > 0 && wires.stage(slope, keep, kept) + due[first] >= best.cost) {
            break;
          }
          const size_t rest = n - keep;
          for (size_t count = 1; keep + count <= slots && rest >= 2 * count; count *= 2) {
            const size_t share = ceil_div(rest, count);
            const auto arrival
                = [&](const Cell_library::Tree_drive& drive) { return wires.stage(slope, keep + count, kept + static_cast<float>(count) * drive.input_ff); };
            const float earliest = due[first + keep] + static_cast<float>(allow) * credit + weight * static_cast<float>(count) * least_area(choices);
            const auto each = times * static_cast<uint32_t>(count);
            std::span<Below> cached;
            const auto consider = [&](size_t i, uint32_t id) {
              const auto& drive = library.tree_drive(id);
              const float at_source = arrival(drive);
              if (at_source + drive.unloaded_ps + earliest >= best.cost) {
                return;
              }
              if (cached.empty()) {
                const auto key = std::tuple{first + keep, share, allow, below_odd, flip, ps_per_area > 0 ? each : 1};
                // Recursion can rehash the map. The vector's storage stays put and is never resized.
                cached = delays.try_emplace(key, choices.slopes).first->second;
              }
              auto& below = cached[choices.slope_slot[i]];
              if (std::isnan(below.late)) {
                const auto child = self(self, drive.slope, first + keep, first + keep + share, allow - 1, below_odd, cap, kNever, each);
                below = {child.late, child.area};
              }
              const float late = std::max(at_source + drive.unloaded_ps + below.late, at_source + (keep ? std::max(due[first], tap) : tap));
              take(Plan::Kind::funnel, late, static_cast<float>(count) * (area_of(id) + below.area), keep, count, id);
            };
            choices.search([&](const auto& bound) { return arrival(bound) + bound.unloaded_ps + earliest < best.cost; }, consider);
          }
        }
      }
      return best;
    };
    // The smallest buffers side by side that have every load in time.
    const auto small = [&](float slope, float limit) -> Plan {
      Plan best;
      auto least_area = std::numeric_limits<double>::infinity();
      const size_t n = sinks.size();
      const double smallest = library.type(buffers.by_area.front()).area;
      for (size_t keep = 0; keep <= std::min(top - 1, n - 2); ++keep) {
        const float kept = prefix[keep];
        if (keep > 0 && wires.stage(slope, keep, kept) + due[0] > limit) {
          break;
        }
        const size_t rest = n - keep;
        for (size_t count = ceil_div(rest, cap); keep + count <= top && 2 * count <= rest && static_cast<double>(count) * smallest < least_area; ++count) {
          const size_t share = ceil_div(rest, count);
          const float branch = std::max(prefix[keep + share] - kept, (prefix[n] - kept) / static_cast<float>(count));
          for (const auto id : buffers.by_area) {
            const double cells = static_cast<double>(count) * library.type(id).area;
            if (cells >= least_area) {
              break;
            }
            const auto& drive = library.tree_drive(id);
            const float at_source = wires.stage(slope, keep + count, kept + static_cast<float>(count) * drive.input_ff);
            const float late = std::max(at_source + drive.unloaded_ps + wires.stage(drive.slope, share, branch) + due[keep],
                                        at_source + (keep ? std::max(due[0], outside) : outside));
            if (late <= limit) {
              best = {Plan::Kind::level, late, late, static_cast<float>(cells), static_cast<uint32_t>(keep), static_cast<uint32_t>(count), id};
              least_area = cells;
              break;
            }
          }
        }
      }
      return best;
    };
    // One level more than the count alone needs.
    uint32_t allow = 2;
    for (size_t n = sinks.size(); n > top; n = ceil_div(n, cap)) {
      ++allow;
    }
    // The root as it is, and as each drive strength of its function that its own drivers can afford.
    const bool cell_root = net.signals[root].kind == Cell_netlist::Kind::cell;
    const uint32_t root_type = cell_root ? net.cells[net.signals[root].index].type : 0;
    float feed_slope = 0;  // of the slowest driver of the root's inputs
    if (cell_root) {
      for (const auto s : net.cells[net.signals[root].index].fanins) {
        if (s != Cell_netlist::kNone && (s >= signal_count || !ideal[s])) {
          feed_slope = std::max(feed_slope, slope_of(s));
        }
      }
    }
    // Another root: its own delay, the wait of its drivers and its area, against those of the present one.
    const auto instead = [&](Plan& other, uint32_t id, float delay, uint32_t copies = 1) {
      other.late += delay;
      other.cost += delay + ps_per_area * static_cast<float>(static_cast<double>(copies) * library.type(id).area - library.type(root_type).area);
    };
    Plan best = plan(plan, slope_of(root), 0, sinks.size(), allow, false, top, outside, 1);
    uint32_t best_type = root_type;
    bool best_odd = false;
    const float as_is = sinks.size() <= top ? wires.stage(slope_of(root), sinks.size(), prefix[sinks.size()]) + std::max(due[0], outside)
                                            : std::numeric_limits<float>::infinity();
    if (cell_root && library.tree_drive(root_type).slope > 0) {
      const auto& mine = library.tree_drive(root_type);
      for (const auto id : library.tree_sizes(root_type)) {
        const auto& drive = library.tree_drive(id);
        if (id == root_type || drive.slope >= mine.slope || drive.input_ff > kRootGrow * mine.input_ff) {
          continue;
        }
        auto other = plan(plan, drive.slope, 0, sinks.size(), allow, false, top, outside, 1);
        instead(other, id, drive.unloaded_ps - mine.unloaded_ps + kSlew * feed_slope * std::max(0.0F, drive.input_ff - mine.input_ff));
        if (other.cost < best.cost) {
          best = other;
          best_type = id;
        }
      }
      // The root as its complement cell (AND2 -> NAND2, a buffer -> an inverter) over an odd tree: the inverters of the
      // tree's first level do the work of the root's own output stage. A region output reads the root as it is.
      if (const auto twin = library.inverting_twin(root_type); twin && !inverters.ids.empty() && !is_output[root]) {
        for (const auto id : library.tree_sizes(*twin)) {
          const auto& drive = library.tree_drive(id);
          if (drive.input_ff > kRootGrow * mine.input_ff) {
            continue;
          }
          auto other = plan(plan, drive.slope, 0, sinks.size(), allow, true, top, kNever, 1);
          instead(other, id, drive.unloaded_ps - mine.unloaded_ps + kSlew * feed_slope * std::max(0.0F, drive.input_ff - mine.input_ff));
          if (other.cost < best.cost) {
            best = other;
            best_type = id;
            best_odd = true;
          }
        }
      }
    }
    // Copies of the root instead of cells under it: each copy loads the root's own drivers (a primary input does not
    // care) and takes an even share of the loads, most urgent first. Worth it for a small cell, when it beats what
    // would be built without it by what a tree must gain.
    size_t copies = 1;
    if (!cap_only && cell_root && library.tree_drive(root_type).slope > 0 && best.kind != Plan::Kind::none) {
      const auto& mine = library.tree_drive(root_type);
      const auto& fanins = net.cells[net.signals[root].index].fanins;
      // The buffer the tree would use: the best plan's, else (no cell, or inverters) the fastest one.
      const bool buffered = best.kind != Plan::Kind::direct && library.is_identity(best.type);
      const uint32_t reference = buffered ? best.type : buffers.fastest;
      // An input that is not a tree root still to be built must stay under the cap with the copies on it.
      size_t room = cap;
      for (const auto s : fanins) {
        if (s != Cell_netlist::kNone && s >= signal_count) {
          room = 1;  // a buffer of a tree already built
        } else if (s != Cell_netlist::kNone && !ideal[s] && !treed[s]) {
          const size_t fanin_cap = root_cap(s);
          room = std::min<size_t>(room, counts[s] >= fanin_cap ? 1 : 1 + fanin_cap - counts[s]);
        }
      }
      // The fewest copies that come within that same gain of the best number of them.
      struct Copied {
        Plan plan;
        size_t copies;
        uint32_t type;
      };
      std::vector<Copied> tried;
      // What the copies must beat: the best tree, or the net as it is when that tree does not gain enough to be built.
      float least = (best.cost <= as_is - kMinGain * fastest_ps ? best.cost : as_is) - kMinGain * fastest_ps;
      for (const auto id : library.tree_sizes(root_type)) {
        const auto& drive = library.tree_drive(id);
        if (drive.slope > mine.slope || drive.input_ff > kRootGrow * mine.input_ff || library.type(id).area > kCopyArea * library.type(reference).area) {
          continue;
        }
        for (size_t m = 2; m <= std::min({room, cap, sinks.size() / 2}); ++m) {
          const float extra
              = drive.unloaded_ps - mine.unloaded_ps
                + kSlew * feed_slope * std::max(0.0F, static_cast<float>(m) * drive.input_ff - mine.input_ff + static_cast<float>(m - 1) * wires.ff(1));
          if (due[0] + static_cast<float>(allow) * credit + extra > least) {
            break;  // the root's own drivers lose more with every copy
          }
          auto other = plan(plan, drive.slope, 0, ceil_div(sinks.size(), m), allow, false, top, outside, static_cast<uint32_t>(m));
          instead(other, id, extra, static_cast<uint32_t>(m));
          if (other.cost <= least) {
            tried.push_back({other, m, id});
            least = std::min(least, other.cost);
          }
        }
      }
      Plan copied = best;
      for (const auto& t : tried) {
        if (t.plan.cost <= least + kMinGain * fastest_ps && (copies == 1 || t.copies < copies || (t.copies == copies && t.plan.cost < copied.cost))) {
          copied = t.plan;
          copies = t.copies;
          best_type = t.type;
        }
      }
      if (copies > 1) {
        best = copied;
        best_odd = false;
      }
    }
    if (best.kind == Plan::Kind::none) {
      behind = due.front() + static_cast<float>(allow) * fastest_ps;
      return count_tree(sinks, root, 0, sinks.size(), *buffer, top);
    }
    if (!(best.cost <= as_is - kMinGain * fastest_ps)) {
      behind = as_is;
      return std::nullopt;  // under the cap, and nothing gains enough
    }
    float spare = 0;
    if (known && known->worst > 0) {
      // Half of the time to spare: the nets ahead of this one and the sizes of the cells take theirs from the rest.
      const float available = std::max((1 - kWindow) * known->worst, horizon) - known->arrival[root];
      if (const float limit = best.late + .5F * (available - best.late); limit > best.late) {
        if (as_is <= limit) {
          behind = as_is;
          return std::nullopt;
        }
        if (const auto cheap = small(slope_of(root), limit); cheap.kind != Plan::Kind::none) {
          best = cheap;
          best_type = root_type;
          best_odd = false;
          copies = 1;
          spare = limit - best.late;
        }
      }
    }
    behind = best.late;
    if (best_type != root_type) {
      for (const auto s : net.cells[net.signals[root].index].fanins) {
        if (s != Cell_netlist::kNone && s < signal_count) {
          load_ff[s] += input_ff(best_type) - input_ff(root_type);
        }
      }
      net.cells[net.signals[root].index].type = best_type;
      ++(best_odd ? stats.complemented : stats.resized);
    }
    const auto direct = [&](uint32_t source, size_t first, size_t last) {
      for (size_t i = first; i < last; ++i) {
        repoint(sinks[i], source);
      }
    };
    uint32_t levels = 0;
    {
      // The root keeps the most urgent share; each copy is a new cell on the root's inputs, and a load of every input
      // whose own tree is still to be built.
      const auto original = net.signals[root].index;
      size_t at = sinks.size();
      for (size_t c = copies; c-- > 1;) {
        const size_t share = (at + c) / (c + 1);  // an even split
        const auto output = static_cast<uint32_t>(net.signals.size());
        const auto index = static_cast<uint32_t>(net.cells.size());
        net.signals.push_back({Cell_netlist::Kind::cell, index});
        net.cells.push_back({best_type, net.cells[original].fanins, output});
        tail.resize(net.cells.size(), 0);
        tail[index] = tail[original];
        to_go.resize(net.cells.size(), 0);
        copied_at.push_back({index, original});
        for (uint32_t k = 0; k < net.cells[index].fanins.size(); ++k) {
          if (const auto s = net.cells[index].fanins[k]; s != Cell_netlist::kNone && s < signal_count) {
            ++counts[s];
            load_ff[s] += input_ff(best_type);
            if (treed[s]) {
              loads[s].push_back({false, index, k});
            }
          }
        }
        ++stats.copies;
        stages.push_back({output, slope_of(output), at - share, at, allow, 0, false, static_cast<uint32_t>(copies)});
        at -= share;
      }
      stages.push_back({root, slope_of(root), 0, at, allow, 0, best_odd, static_cast<uint32_t>(copies)});
    }
    bool first_stage = copies == 1;
    while (!stages.empty()) {
      const auto job = stages.back();
      stages.pop_back();
      auto chosen = first_stage ? best
                                : plan(plan, job.slope, job.first, job.last, job.allow, job.odd, job.level == 0 ? top : cap,
                                       job.source == root ? outside : kNever, job.times);
      first_stage = false;
      levels = std::max(levels, job.level);
      if (job.odd && (chosen.kind == Plan::Kind::direct || chosen.kind == Plan::Kind::none)) {
        // No plan reaches this share in the levels left (the scored share was the larger first one): the fewest
        // inverters that restore the polarity.
        chosen = {Plan::Kind::level, 0, 0, 0, 0, static_cast<uint32_t>(ceil_div(job.last - job.first, cap)), inverters.ids.front()};
      }
      if (chosen.kind == Plan::Kind::direct || chosen.kind == Plan::Kind::none) {
        direct(job.source, job.first, job.last);
        continue;
      }
      const auto& drive = library.tree_drive(chosen.type);
      const bool flips = library.is_inverter(chosen.type);
      if (chosen.kind == Plan::Kind::funnel) {
        direct(job.source, job.first, job.first + chosen.keep);
        size_t at = job.first + chosen.keep;
        for (size_t g = 0; g < chosen.count; ++g) {
          const size_t share = 1 + (job.last - at - 1) / (chosen.count - g);
          stages.push_back(
              {add_buffer(job.source, chosen.type), drive.slope, at, at + share, job.allow - 1, job.level + 1, job.odd != flips, job.times * chosen.count});
          at += share;
        }
        continue;
      }
      I(job.odd == flips);  // a level ends at the loads
      direct(job.source, job.first, job.first + chosen.keep);
      levels = std::max(levels, job.level + 1);
      size_t at = job.first + chosen.keep;
      float bound = 0;  // how late the first branch is below the source: no later branch needs to beat it
      for (size_t b = 0; b < chosen.count; ++b) {
        const size_t share = 1 + (job.last - at - 1) / (chosen.count - b);
        if (share == 1 && !job.odd) {
          direct(job.source, at, at + 1);  // a lone load needs no buffer of its own
          ++at;
          continue;
        }
        const float load = prefix[at + share] - prefix[at];
        uint32_t type = chosen.type;
        if (b == 0) {
          bound = drive.unloaded_ps + wires.stage(drive.slope, share, load) + due[at] + spare;
        } else {
          // The smallest cell of the level's kind that loads the source no more and is no later than the first branch.
          for (const auto id : (flips ? inverters : buffers).by_area) {
            if (library.type(id).area >= library.type(type).area) {
              break;
            }
            const auto& other = library.tree_drive(id);
            if (other.input_ff <= drive.input_ff && other.unloaded_ps + wires.stage(other.slope, share, load) + due[at] <= bound) {
              type = id;
              break;
            }
          }
        }
        direct(add_buffer(job.source, type), at, at + share);
        at += share;
      }
    }
    return levels;
  };
  // Readers before their drivers: a root that is copied adds loads to its own inputs, whose trees come later. A cell
  // has more logic after it than any cell that reads it.
  std::vector<uint32_t> order;
  for (uint32_t root = 0; root < signal_count; ++root) {
    if (treed[root]) {
      order.push_back(root);
    }
  }
  const auto rank = [&](uint32_t signal) {
    return net.signals[signal].kind == Cell_netlist::Kind::cell ? tail[net.signals[signal].index] : std::numeric_limits<uint32_t>::max();
  };
  std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return rank(a) < rank(b); });
  const auto build = [&](uint32_t root) {
    auto sinks = std::move(loads.at(root));
    std::stable_sort(sinks.begin(), sinks.end(), [&](const Load& a, const Load& b) { return urgency(a) > urgency(b); });
    const std::optional<uint32_t> levels = loaded ? load_tree(sinks, root) : count_tree(sinks, root, 0, sinks.size(), *buffer, root_cap(root));
    if (levels) {
      ++stats.nets;
      stats.levels = std::max(stats.levels, *levels);
    }
  };
  if (loaded) {
    std::vector<uint8_t> built(signal_count, 0);
    for (const auto c : walk) {
      const auto s = net.cells[c].output;
      const auto before = net.cells[c].type;
      if (treed[s]) {
        copied_at.clear();
        build(s);
        built[s] = 1;
      } else {
        behind = wires.stage(slope_of(s), counts[s], load_ff[s]) + after[s];
      }
      // The tree charges a stronger root for its own delay already.
      to_go[c] = library.tree_drive(before).unloaded_ps + behind;
      for (const auto& [copy, original] : copied_at) {
        to_go[copy] = to_go[original];
      }
      for (const auto input : net.cells[c].fanins) {
        if (input != Cell_netlist::kNone && input < signal_count) {
          after[input] = std::max(after[input], to_go[c]);
        }
      }
    }
    std::erase_if(order, [&](uint32_t root) { return built[root] != 0; });
  }
  for (const auto root : order) {
    build(root);
  }
  if (measured && loaded) {
    const auto n = net.signals.size();
    std::vector<float> pins(n, 0);
    std::vector<uint32_t> readers(n, 0), pending(net.cells.size(), 0), first(n + 1, 0), ready_cells;
    for (const auto& cell : net.cells) {
      for (const auto s : cell.fanins) {
        if (s != Cell_netlist::kNone) {
          pins[s] += input_ff(cell.type);
          ++readers[s];
        }
      }
    }
    for (size_t i = 0; i < n; ++i) {
      first[i + 1] = first[i] + readers[i];
    }
    std::vector<uint32_t> reader(first[n]), at(first.begin(), first.end() - 1);
    for (uint32_t c = 0; c < net.cells.size(); ++c) {
      for (const auto s : net.cells[c].fanins) {
        if (s != Cell_netlist::kNone) {
          reader[at[s]++] = c;
          ++pending[c];
        }
      }
      if (!pending[c]) {
        ready_cells.push_back(c);
      }
    }
    for (const auto& latch : net.latches) {
      if (latch.d != Cell_netlist::kNone) {
        pins[latch.d] += typical_ff;
        ++readers[latch.d];
      }
    }
    auto& arrival = measured->arrival;
    arrival.assign(n, 0);
    for (size_t i = 0; dated && i < context.arrival.size(); ++i) {
      arrival[i < net.sources.size() ? net.sources[i] : net.latches[i - net.sources.size()].q] = context.arrival[i];
    }
    const auto loaded_at = [&](uint32_t s) {
      return arrival[s] + (s < signal_count && ideal[s] ? 0 : wires.stage(slope_of(s), std::min<size_t>(readers[s], max_fanout), pins[s]));
    };
    const auto reached = [&](uint32_t s) {
      const auto when = loaded_at(s);
      for (auto i = first[s]; i < first[s + 1]; ++i) {
        const auto c = reader[i];
        const auto out = net.cells[c].output;
        arrival[out] = std::max(arrival[out], when);
        if (--pending[c] == 0) {
          ready_cells.push_back(c);
        }
      }
    };
    for (uint32_t s = 0; s < n; ++s) {
      if (net.signals[s].kind != Cell_netlist::Kind::cell) {
        reached(s);
      }
    }
    while (!ready_cells.empty()) {
      const auto c = ready_cells.back();
      ready_cells.pop_back();
      const auto out = net.cells[c].output;
      arrival[out] += library.tree_drive(net.cells[c].type).unloaded_ps;
      reached(out);
    }
    for (size_t i = 0; i < net.outputs.size() + net.latches.size(); ++i) {
      const auto s = i < net.outputs.size() ? net.outputs[i] : net.latches[i - net.outputs.size()].d;
      if (s != Cell_netlist::kNone) {
        measured->worst = std::max(measured->worst, loaded_at(s) + early(i));
      }
    }
  }
  return stats;
}
}  // namespace

Fanout_tree_stats realize_fanout_trees(Cell_netlist& net, const Cell_library& library, uint32_t max_fanout, std::span<const uint8_t> exempt_sources,
                                       bool cap_only, std::span<const uint32_t> root_caps, const Tree_context& context) {
  Region_times times;
  if (library.has_tree_drives() && !cap_only) {
    auto fastest = net;
    build_trees(fastest, library, max_fanout, exempt_sources, cap_only, root_caps, context, nullptr, &times);
  }
  return build_trees(net, library, max_fanout, exempt_sources, cap_only, root_caps, context, times.arrival.empty() ? nullptr : &times, nullptr);
}

}  // namespace livehd::synth
