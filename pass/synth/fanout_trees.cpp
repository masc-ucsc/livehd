// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "fanout_trees.hpp"

#include <algorithm>

#include "iassert.hpp"

namespace livehd::synth {

namespace {
// One reader of a signal: a cell fanin slot, or the data pin of a latch (slot is then unused).
struct Load {
  bool latch = false;
  uint32_t owner = 0;
  uint32_t slot = 0;
};
}  // namespace

Fanout_tree_stats realize_fanout_trees(Cell_netlist& net, const Cell_library& library, uint32_t max_fanout, std::span<const uint8_t> exempt_sources) {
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
  absl::flat_hash_map<uint32_t, std::vector<Load>> loads;
  for (uint32_t s = 0; s < signal_count; ++s) {
    if (counts[s] > max_fanout) {
      loads[s].reserve(counts[s]);
    }
  }
  if (loads.empty()) {
    return stats;
  }
  if (net.first_fanout_buffer == Cell_netlist::kNone) {
    net.first_fanout_buffer = static_cast<uint32_t>(net.cells.size());
  }
  for (uint32_t c = 0; c < net.cells.size(); ++c) {
    for (uint32_t k = 0; k < net.cells[c].fanins.size(); ++k) {
      if (const auto s = net.cells[c].fanins[k]; s != Cell_netlist::kNone && counts[s] > max_fanout) {
        loads[s].push_back({false, c, k});
      }
    }
  }
  for (uint32_t l = 0; l < net.latches.size(); ++l) {
    if (const auto s = net.latches[l].d; s != Cell_netlist::kNone && counts[s] > max_fanout) {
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
  std::vector<uint32_t> ready;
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
  const auto urgency = [&](const Load& load) { return load.latch ? 0U : tail[load.owner] + 1; };
  const auto add_buffer = [&](uint32_t input) {
    const auto output = static_cast<uint32_t>(net.signals.size());
    const auto index = static_cast<uint32_t>(net.cells.size());
    net.signals.push_back({Cell_netlist::Kind::cell, index});
    net.cells.push_back({*buffer, {input}, output});
    ++stats.buffers;
    return output;
  };
  // Deal `sinks` (most urgent first) out under `source` in at most `depth` buffer levels. With room to spare the most
  // urgent sinks read `source` itself and the rest share the remaining slots: the tree is no deeper than the balanced
  // one, and its critical sinks see fewer stages.
  struct Job {
    uint32_t source;
    size_t first, last;  // a range of the sorted loads
    uint32_t depth;      // buffer levels allowed below `source`
  };
  std::vector<Job> jobs;
  for (uint32_t root = 0; root < signal_count; ++root) {
    if (counts[root] <= max_fanout) {
      continue;
    }
    auto sinks = std::move(loads.at(root));
    std::stable_sort(sinks.begin(), sinks.end(), [&](const Load& a, const Load& b) { return urgency(a) > urgency(b); });
    uint32_t depth = 0;
    for (size_t n = sinks.size(); n > max_fanout; n = 1 + (n - 1) / max_fanout) {
      ++depth;
    }
    ++stats.nets;
    stats.levels = std::max(stats.levels, depth);
    jobs.push_back({root, 0, sinks.size(), depth});
    while (!jobs.empty()) {
      const auto job = jobs.back();
      jobs.pop_back();
      const size_t count = job.last - job.first;
      if (count <= max_fanout || job.depth == 0) {
        for (size_t i = job.first; i < job.last; ++i) {
          repoint(sinks[i], job.source);
        }
        continue;
      }
      // One buffer below reaches `below` sinks in the levels left. Keep k sinks on the source and give the other
      // max_fanout - k slots to buffers: the largest k with k + (max_fanout - k) * below >= count.
      const size_t slots = max_fanout;
      size_t below = slots;
      for (uint32_t i = 1; i < job.depth && below < count; ++i) {
        below = below > count / slots ? count : below * slots;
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
          jobs.push_back({add_buffer(job.source), at, at + share, job.depth - 1});
        }
        at += share;
      }
    }
  }
  return stats;
}

}  // namespace livehd::synth
