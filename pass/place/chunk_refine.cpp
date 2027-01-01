// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "chunk_refine.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <stdexcept>
#include <tuple>

#include "chunk_slots.hpp"
#include "core/diag.hpp"
#include "core/job_manager.hpp"
#include "core/worker_pool.hpp"
#include "fnv1a.hpp"
#include "quadratic_seed.hpp"

namespace livehd::placement {
namespace dp = DreamPlace::native;
namespace {
uint64_t mix(uint64_t key, uint64_t x) { return (key ^ x) * 1099511628211ULL; }
uint64_t number(uint64_t key, double x) { return mix(key, std::bit_cast<uint64_t>(x)); }
uint64_t text(uint64_t key, std::string_view s) { return hash_util::fnv1a64(s, mix(key, s.size())); }
using Point = std::array<double, 2>;
struct Local_net {
  int net;
  std::vector<int> pins;
  std::optional<Point> port;
};

// Retain coordinates only. The local netlist, contact positions and obstacles
// are identical across every trial and can be much larger than the coordinates.
bool learn_home(dp::Design& local, dp::Options options, Chunk_learning learning, Chunk_refine_decision& decision) {
  options.legalize = options.macro_only_legalize = decision.macro_seeds > 1;
  options.macro_snap = options.legalize && learning.snap;
  options.filler_max_count = std::max(local.num_movable, 4 * options.bins_x * options.bins_y);
  const auto initial_x = local.node_x, initial_y = local.node_y;
  std::vector<double> best_x, best_y;
  double best = std::numeric_limits<double>::infinity();
  // One local relaxation round keeps even large homes inexpensive. Score only
  // after GP, accounting for a wire reduction bought by piling cells together.
  for (unsigned trial = 0; trial < 4 && decision.trials < learning.trials; ++trial) {
    const bool relax = trial & 1, spread = trial & 2;
    if (relax && !learning.quadratic_rounds) {
      continue;
    }
    auto probe = options;
    if (spread) {
      probe.initial_density_weight *= 2;
    }
    local.node_x = initial_x;
    local.node_y = initial_y;
    if (relax) {
      quadratic_seed(local, 1, true);
    }
    ++decision.trials;
    try {
      dp::place(local, probe);
    } catch (const std::invalid_argument& error) {
      // A legal physical body can have a halo wider than this home.
      if (std::string_view(error.what()).find("does not fit core") != std::string_view::npos) {
        return false;
      }
      throw;
    } catch (const std::runtime_error& error) {
      const std::string_view why(error.what());
      if (why.find("fit") != why.npos || why.find("legaliz") != why.npos) {
        continue;
      }
      throw;
    }
    const double overflow = dp::density_overflow(local, probe.bins_x, probe.bins_y, probe.target_density);
    const double score = dp::detail::density_price(dp::hpwl(local), std::max(0., overflow - probe.stop_overflow), probe.stop_overflow);
    if (score < best) {
      best = score;
      best_x = local.node_x;
      best_y = local.node_y;
      decision.selected = spread ? (relax ? "quadratic-spread" : "spread") : (relax ? "quadratic" : "control");
    }
  }
  if (decision.selected.empty()) {
    return false;
  }
  local.node_x = std::move(best_x);
  local.node_y = std::move(best_y);
  return true;
}
}  // namespace
namespace {
constexpr char kSeedMagic[8] = {'L', 'H', 'C', 'S', 'E', 'E', 'D', '1'};
constexpr uint32_t kSeedMaxCount = 1u << 24;  // a sanity bound for a damaged file, far above any plan
template <class T>
void put_raw(std::string& out, const T& v) {
  out.append(reinterpret_cast<const char*>(&v), sizeof(T));
}
struct Reader {
  const std::string& data;
  size_t at = 0;
  template <class T>
  bool get(T& v) {
    if (at + sizeof(T) > data.size()) {
      return false;
    }
    std::memcpy(&v, data.data() + at, sizeof(T));
    at += sizeof(T);
    return true;
  }
  bool text(std::string& out) {
    uint32_t n = 0;
    if (!get(n) || n > (1u << 20) || at + n > data.size()) {
      return false;
    }
    out.assign(data.data() + at, n);
    at += n;
    return true;
  }
};
}  // namespace

Chunk_seed_store::Mode Chunk_seed_store::parse_mode(std::string_view text) {
  if (text.empty() || text == "off" || text == "false") {
    return Mode::off;
  }
  if (text == "exact") {
    return Mode::exact;
  }
  if (text == "translate") {
    return Mode::translate;
  }
  throw std::invalid_argument("synth.place.chunk.seed_cache must be off, exact or translate");
}

Chunk_seed_store::Chunk_seed_store(std::string dir, Mode mode) : dir_(std::move(dir)), mode_(mode) {
  if (!enabled()) {
    return;
  }
  std::FILE* f = std::fopen((std::filesystem::path(dir_) / "chunk_seeds.bin").c_str(), "rb");
  if (!f) {
    return;
  }
  std::string data;
  char buf[1 << 16];
  for (size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) {
    data.append(buf, n);
  }
  std::fclose(f);
  Reader in{data};
  char magic[8];
  uint32_t count = 0;
  if (!in.get(magic) || std::memcmp(magic, kSeedMagic, sizeof(magic)) != 0 || !in.get(count) || count > kSeedMaxCount) {
    return;  // not ours, or from another version: start empty
  }
  std::map<Key, Entry> loaded;
  for (uint32_t i = 0; i < count; ++i) {
    std::string partition, implementation;
    uint64_t key = 0;
    Entry e;
    uint32_t n = 0;
    if (!in.text(partition) || !in.text(implementation) || !in.get(key) || !in.get(e.shape) || !in.get(e.ports) || !in.get(e.w) || !in.get(e.h) || !in.get(n)
        || n > (1u << 28) || in.at + size_t(n) * sizeof(double) * 2 > data.size()) {
      return;  // truncated: ignore the whole file rather than half of it
    }
    e.xy.resize(n);
    for (auto& p : e.xy) {
      in.get(p[0]);
      in.get(p[1]);
    }
    loaded.emplace(Key{std::move(partition), std::move(implementation), key}, std::move(e));
  }
  entries_ = std::move(loaded);
}

const Chunk_seed_store::Entry* Chunk_seed_store::find(std::string_view partition, std::string_view implementation, uint64_t key) const {
  const auto found = entries_.find(Key{std::string(partition), std::string(implementation), key});
  return found == entries_.end() ? nullptr : &found->second;
}

void Chunk_seed_store::put(std::string_view partition, std::string_view implementation, uint64_t key, Entry entry) {
  entries_[Key{std::string(partition), std::string(implementation), key}] = std::move(entry);
  dirty_ = true;
}

bool Chunk_seed_store::save() {
  if (!enabled()) {
    return false;
  }
  std::string out(kSeedMagic, sizeof(kSeedMagic));
  put_raw(out, uint32_t(entries_.size()));
  for (const auto& [key, e] : entries_) {
    for (const auto* text : {&std::get<0>(key), &std::get<1>(key)}) {
      put_raw(out, uint32_t(text->size()));
      out += *text;
    }
    put_raw(out, std::get<2>(key));
    put_raw(out, e.shape);
    put_raw(out, e.ports);
    put_raw(out, e.w);
    put_raw(out, e.h);
    put_raw(out, uint32_t(e.xy.size()));
    for (const auto& p : e.xy) {
      put_raw(out, p[0]);
      put_raw(out, p[1]);
    }
  }
  std::error_code ec;
  std::filesystem::create_directories(dir_, ec);
  const auto path = std::filesystem::path(dir_) / "chunk_seeds.bin";
  const auto temp = std::filesystem::path(dir_) / "chunk_seeds.bin.tmp";
  std::FILE* f = std::fopen(temp.c_str(), "wb");
  if (!f) {
    return false;
  }
  const bool wrote = std::fwrite(out.data(), 1, out.size(), f) == out.size();
  const bool closed = std::fclose(f) == 0;
  if (!wrote || !closed) {
    std::filesystem::remove(temp, ec);
    return false;
  }
  std::filesystem::rename(temp, path, ec);
  if (ec) {
    return false;
  }
  dirty_ = false;
  return true;
}

Chunk_refine_stats refine_chunk_seeds(dp::Design& d, const Chunk_model& model, const Chunk_plan& plan, std::span<const int> owners,
                                      std::span<const std::string> names, int iterations, int threads,
                                      const std::function<void(size_t, Chunk_job&)>& export_job, std::optional<size_t> only, Chunk_seed_store* store,
                                      const std::function<void(std::string_view, int)>& progress, Chunk_learning learning) {
  Chunk_refine_stats stats;
  if (!export_job && (plan.chunks.size() < 2 || iterations <= 0)) {
    return stats;
  }
  std::vector<std::vector<int>> nodes(plan.chunks.size());
  std::vector<std::vector<Local_net>> nets(plan.chunks.size());
  std::vector<int> idx(owners.size(), -1), home(owners.size(), -1);
  const bool learn = !export_job && learning.trials >= 2;
  if (!export_job && (learning.trials == 1 || learning.trials > 4 || (learn && !learning.flops.empty() && learning.flops.size() != owners.size()))) {
    throw std::invalid_argument("invalid local placement learning budget or flop mask");
  }
  std::vector<int> macro_count(plan.chunks.size());
  const bool macro_only = learn && learning.macro_only;
  std::vector<uint8_t> active(plan.chunks.size(), true);
  std::vector<Point> learned_xy;
  auto flop = [&](int i) { return learn && !learning.flops.empty() && learning.flops[i]; };
  auto movable = [&](int i) {
    const auto& object = model.objects[owners[i]];
    if (learn) {
      return !d.legalization_fixed(i) && (!object.macro || macro_count[home[i]] > 1);
    }
    return (export_job && object.worker_memory) || (i < d.num_movable && (export_job || !object.macro));
  };
  for (size_t i = 0; i < owners.size(); ++i) {
    if (owners[i] >= 0) {
      home[i] = plan.home[owners[i]];
      if (!only || size_t(home[i]) == *only) {
        nodes[home[i]].push_back(i);
        if (learn && model.objects[owners[i]].macro) {
          macro_count[home[i]] += !d.legalization_fixed(i);
        }
      }
    }
  }
  std::vector<std::map<size_t, Point>> planned_ports(plan.chunks.size());
  std::vector<size_t> selected;
  for (size_t j = 0; j < plan.chunks.size(); ++j) {
    if (only && j != *only) {
      continue;
    }
    if (macro_only) {
      // Fixed obstacles constrain every solve but offer no arrangement choice.
      stats.decisions.push_back({.id = plan.chunks[j].id, .action = "skipped"});
      if (macro_count[j] < Chunk_learning::min_macros) {
        active[j] = false;
        continue;
      }
    }
    selected.push_back(j);
    for (const auto& port : plan.chunks[j].ports) {
      planned_ports[j].emplace(port.net_index, port.xy);
    }
  }
  if (selected.empty()) {
    return stats;
  }
  // Keep the report in plan order, including zero-trial homes.
  const auto record = [&](size_t j, const Chunk_refine_decision& decision) {
    if (macro_only) {
      stats.decisions[only ? 0 : j] = decision;
    } else {
      stats.decisions.push_back(decision);
    }
  };
  // Each worker excludes the other owner's half of every shared strip. Choose
  // complementary halves from their centers once, so even a ring cannot award
  // the same area to two independent local detailed solves.
  std::vector<std::vector<Chunk_box>> excluded(plan.chunks.size());
  for (const auto& e : plan.overlaps) {
    const auto& a = plan.chunks[e.a].box;
    const auto& b = plan.chunks[e.b].box;
    std::array delta{a[0] + a[2] - b[0] - b[2], a[1] + a[3] - b[1] - b[3]};
    int k = std::abs(delta[0]) >= std::abs(delta[1]) ? 0 : 1;
    auto lo = e.box, hi = e.box;
    lo[k + 2] = hi[k] = (e.box[k] + e.box[k + 2]) * .5;
    excluded[e.a].push_back(delta[k] <= 0 ? hi : lo);
    excluded[e.b].push_back(delta[k] <= 0 ? lo : hi);
  }
  std::vector<int> obstacles;
  for (size_t i = 0; i < d.node_x.size(); ++i) {
    if (d.node_size_x[i] > 0 && d.node_size_y[i] > 0
        && (i >= static_cast<size_t>(d.num_movable) || (i < owners.size() && owners[i] >= 0 && model.objects[owners[i]].macro))) {
      obstacles.push_back(i);
    }
  }
  // With reverse pin incidence, build and release one owner's net fragments at a time.
  // Older physical views without the reverse index retain the single linear traversal.
  const bool indexed = d.flat_node2pin_start.size() == d.node_x.size() + 1 && d.pin2net.size() == d.pin2node.size();
  std::function<void()> flush;
  auto partition_nets = [&](std::optional<size_t> owner) {
    std::vector<int> incident;

    if (owner && indexed) {
      for (int node : nodes.at(*owner)) {
        for (int j = d.flat_node2pin_start[node]; j < d.flat_node2pin_start[node + 1]; ++j) {
          incident.push_back(d.pin2net[d.flat_node2pin[j]]);
        }
      }
      std::sort(incident.begin(), incident.end());
      incident.erase(std::unique(incident.begin(), incident.end()), incident.end());
    }
    const auto net_count = owner && indexed ? incident.size() : d.flat_net2pin_start.size() - 1;
    for (size_t k_net = 0; k_net < net_count; ++k_net) {
      const size_t n = owner && indexed ? size_t(incident[k_net]) : k_net;
      if (!d.net_mask.empty() && !d.net_mask[n]) {
        continue;
      }
      std::map<int, std::vector<int>> split;
      Point sum{};
      size_t count = 0;
      for (int j = d.flat_net2pin_start[n]; j < d.flat_net2pin_start[n + 1]; ++j) {
        int pin = d.flat_net2pin[j], i = d.pin2node[pin];
        // Pins in a skipped home still contribute to the exterior centroid.
        if (i < int(home.size()) && home[i] >= 0 && (owner ? size_t(home[i]) == *owner : active[home[i]])) {
          split[home[i]].push_back(pin);
        }
        // An unplanned cut in an indexed, non-learning pass uses the updated
        // exterior, as in a one-worker solve. Finish an earlier owner first.
        if (owner && indexed && !learn && i < int(home.size()) && home[i] >= 0 && size_t(home[i]) < *owner && !planned_ports[*owner].contains(n)) {
          flush();
        }
        sum[0] += d.node_x[i] + d.pin_offset_x[pin];
        sum[1] += d.node_y[i] + d.pin_offset_y[pin];
        ++count;
      }
      for (auto& [cid, pins] : split) {
        std::optional<Point> port;
        if (auto it = planned_ports[cid].find(n); it != planned_ports[cid].end()) {
          port = it->second;
        } else if (pins.size() != count) {
          auto ext = sum;
          for (int pin : pins) {
            int i = d.pin2node[pin];
            ext[0] -= d.node_x[i] + d.pin_offset_x[pin];
            ext[1] -= d.node_y[i] + d.pin_offset_y[pin];
          }
          const auto& b = plan.chunks[cid].box;
          Point xy{};
          for (int k = 0; k < 2; ++k) {
            xy[k] = std::clamp(ext[k] / (count - pins.size()), b[k], b[k + 2]);
          }
          std::array<double, 4> gap{xy[0] - b[0], xy[1] - b[1], b[2] - xy[0], b[3] - xy[1]};
          auto side = std::min_element(gap.begin(), gap.end()) - gap.begin();
          xy[side % 2] = b[side];
          port = plan.chunks[cid].project_port(xy);
        }
        if (pins.size() > 1 || port) {
          nets[cid].push_back({int(n), std::move(pins), port});
        }
      }
    }
  };
  if (!indexed) {
    partition_nets(only);
  }
  struct Seed {
    uint64_t context;
    std::vector<Point> xy;
  };
  using Family = std::tuple<std::string, std::string, uint64_t>;
  std::map<Family, Seed> representatives;
  struct Solve {
    size_t j;
    dp::Design local;
    Chunk_refine_decision decision;
    Family family;
    uint64_t context, port_context;
    bool have_seed, seed_fits;
  };
  // Keep cache access, callbacks and updates to the parent in plan order.
  // Only the self-contained local designs go to workers. A serial solver
  // build can still place independent homes concurrently.
  std::vector<Job_slot> slots;
  if (!only && !progress && !export_job) {
    auto& jobs = Job_manager::global();
    const auto count = std::min<size_t>(selected.size(), jobs.ceiling());
    // Whole placement probes share this job class and predict their memory per
    // node. Report homes in the same unit, or one home prices a probe out.
    uint64_t bytes = 0, units = 1;
    for (size_t j : selected) {
      bytes = std::max(bytes, plan.chunks[j].bytes);
      units = std::max<uint64_t>(units, nodes[j].size());
    }
    slots = jobs.try_batch(Job_class::place_explore, count, units, bytes, 0);
  }
  std::vector<Solve> batch;
  batch.reserve(std::max<size_t>(1, slots.size()));
  std::vector<size_t> pending;
  pending.reserve(batch.capacity());
  flush = [&] {
    if (batch.empty()) {
      return;
    }
    pending.clear();
    for (size_t k = 0; k < batch.size(); ++k) {
      if (!batch[k].seed_fits) {
        pending.push_back(k);
      }
    }
    const auto solve = [&](size_t k) {
      auto& [j, local, decision, family, context, port_context, have_seed, seed_fits] = batch[k];
      const auto& c = plan.chunks[j];
      local.build_maps();
      dp::Options opts;
      opts.max_iterations = std::min(!have_seed ? 24 : 8, iterations);
      opts.min_iterations = std::min(opts.min_iterations, opts.max_iterations);
      opts.target_density = c.density;
      // A dependency or a cache hit can leave just one home in an admitted batch.
      // Its solver still has a reservation for only one CPU.
      opts.num_threads = slots.empty() ? threads : 1;
      opts.bins_x = opts.bins_y = 8;
      opts.legalize = opts.detailed_place = false;
      if (progress) {
        opts.interact_interval = 4;
        opts.interact = [&](const dp::InteractView& view) {
          progress(c.id, view.iteration);
          return dp::InteractUpdate{};
        };
      }
      try {
        if (!decision.macro_seeds && !decision.flop_seeds) {
          dp::place(local, opts);
        } else if (!learn_home(local, opts, learning, decision)) {
          decision.action = "deferred";
          return;
        }
      } catch (const std::runtime_error& error) {
        auto why = std::string_view(error.what());
        if (why.find("fit") == why.npos) {
          throw;
        }
        decision.action = "deferred";
        return;
      }
      decision.action = have_seed ? "refined" : "solved";
    };
    stats.peak_batch = std::max(stats.peak_batch, pending.size());
    if (pending.size() == 1) {
      solve(pending.front());
    } else if (!pending.empty()) {
      run_workers(pending.size(), [&](size_t k) {
        slots[k].attach();
        solve(pending[k]);
        slots[k].detach();
      });
    }
    for (auto& [j, local, decision, family, context, port_context, have_seed, seed_fits] : batch) {
      const auto& c = plan.chunks[j];
      const auto b = c.worker_box();
      const double w = b[2] - b[0], h = b[3] - b[1];
      const auto& ids = nodes[j];
      const auto key = std::get<2>(family);
      const auto full_context = number(context, port_context);
      if (decision.action == "deferred") {
        ++stats.deferred;
        record(j, decision);
        continue;
      }
      if (!seed_fits) {
        if (decision.action == "solved") {
          ++stats.solved;
          if (!model.objects[owners[ids.front()]].module.empty()) {
            Seed seed{full_context, {}};
            for (int i = 0; i < local.num_movable; ++i) {
              seed.xy.push_back({local.node_x[i] / w, local.node_y[i] / h});
            }
            representatives.emplace(family, std::move(seed));
          }
        } else {
          ++stats.refined;
          stats.persisted += decision.stored;
        }
        if (store && store->enabled()) {
          Chunk_seed_store::Entry entry;
          entry.shape = context;
          entry.ports = port_context;
          entry.w = w;
          entry.h = h;
          for (int i = 0; i < local.num_movable; ++i) {
            entry.xy.push_back({local.node_x[i] / w, local.node_y[i] / h});
          }
          store->put(c.partition, c.implementation, key, std::move(entry));
        }
      } else {
        ++stats.reused;
        stats.persisted += decision.stored;
        decision.action = "reused";
      }
      record(j, decision);
      for (int i = 0; i < local.num_movable; ++i) {
        if (decision.macro_seeds || decision.flop_seeds) {
          if (!local.node_macro[i] && !flop(ids[i])) {
            continue;
          }
          stats.learned.push_back(ids[i]);
          learned_xy.push_back({local.node_x[i] + b[0], local.node_y[i] + b[1]});
          continue;
        }
        d.node_x[ids[i]] = local.node_x[i] + b[0];
        d.node_y[ids[i]] = local.node_y[i] + b[1];
      }
    }
    batch.clear();
  };
  for (size_t j : selected) {
    const auto& c = plan.chunks[j];
    if (progress) {
      progress(c.id, 0);
    }
    const auto b = c.worker_box();
    excluded[j].insert(excluded[j].end(), c.exclusions.begin(), c.exclusions.end());
    const double w = b[2] - b[0], h = b[3] - b[1];
    auto& ids = nodes[j];
    if (learn && macro_count[j] < 2 && std::ranges::none_of(ids, [&](int i) { return movable(i) && flop(i); })) {
      continue;  // No seed to learn. Leave the ordinary cells to the parent quadratic solve.
    }
    std::sort(ids.begin(), ids.end(), [&](int i, int k) {
      if (movable(i) != movable(k)) {
        return movable(i);
      }
      return std::tie(names[i], i) < std::tie(names[k], k);
    });
    if (!export_job && (ids.empty() || !movable(ids.front()))) {
      continue;
    }
    Chunk_job job;
    Chunk_refine_decision decision{.id = c.id};
    auto& local = job.physical;
    local.layout = {0, 0, w, h, d.layout.site_width, d.layout.row_height};
    // `context` is the local problem (shape); `port_context` is where the boundary contacts of the cut nets are.
    uint64_t key = 14695981039346656037ULL, context = number(number(number(key, w), h), c.density), port_context = 0;
    context = number(context, c.shared_dbu2);
    auto add = [&](double x, double y, double sx, double sy, bool macro) {
      local.node_x.push_back(x);
      local.node_y.push_back(y);
      local.node_size_x.push_back(sx);
      local.node_size_y.push_back(sy);
      local.node_macro.push_back(macro);
    };
    bool multirow = false;
    for (int i : ids) {
      idx[i] = int(local.node_x.size());
      const double sx = d.node_size_x[i], sy = d.node_size_y[i];
      if (movable(i)) {
        add(d.node_x[i] - b[0], d.node_y[i] - b[1], sx, sy, model.objects[owners[i]].macro);
        if (learn) {
          decision.macro_seeds += local.node_macro.back();
          decision.flop_seeds += flop(i) && !local.node_macro.back();
          key = mix(mix(key, flop(i)), local.node_macro.back());
        }
        if (export_job) {
          job.names.push_back(names[i]);
          job.source_nodes.push_back(i);
        }
      } else {
        // Keep the true intersection; a remote fixed cell is just a boundary contact.
        double x = std::clamp(d.node_x[i] - b[0], 0., w), y = std::clamp(d.node_y[i] - b[1], 0., h);
        double dx = std::clamp(d.node_x[i] + sx - b[0], 0., w) - x, dy = std::clamp(d.node_y[i] + sy - b[1], 0., h) - y;
        add(x, y, dx > 0 && dy > 0 ? dx : 0, dx > 0 && dy > 0 ? dy : 0, model.objects[owners[i]].macro);
      }
      local.num_movable += movable(i);
      multirow |= movable(i) && !model.objects[owners[i]].macro && sy > d.layout.row_height + 1e-6;
      key = text(key, names[i]);
      key = number(number(mix(key, movable(i)), sx), sy);
      context = number(context, plan.density[owners[i]]);
      if (!movable(i)) {
        context = number(context, local.node_x.back());
        context = number(context, local.node_y.back());
      }
    }
    for (const auto& strip : excluded[j]) {
      double x = strip[0] - b[0], y = strip[1] - b[1], sx = strip[2] - strip[0], sy = strip[3] - strip[1];
      add(x, y, sx, sy, true);
      for (double v : {x, y, sx, sy}) {
        context = number(context, v);
      }
    }
    for (int i : obstacles) {
      // Owned nodes are already present exactly once in local, including
      // the movable macros. Only the outside bodies can add obstacles.
      if (static_cast<size_t>(i) < home.size() && (home[i] == int(j) || (!plan.fine_tiles.empty() && home[i] >= 0))) {
        // A neighboring tile is already fully blocked. Charging its
        // macros again distorts the density and leaks sibling poses.
        continue;
      }
      const double xl = std::max(b[0], d.node_x[i]), yl = std::max(b[1], d.node_y[i]);
      const double xh = std::min(b[2], d.node_x[i] + d.node_size_x[i]), yh = std::min(b[3], d.node_y[i] + d.node_size_y[i]);
      if (xl < xh && yl < yh) {
        add(xl - b[0], yl - b[1], xh - xl, yh - yl, true);
        for (double coord : {xl - b[0], yl - b[1], xh - xl, yh - yl}) {
          context = number(context, coord);
        }
      }
    }
    if (indexed) {
      partition_nets(j);
    }
    for (const auto& part : nets[j]) {
      uint64_t edge = 0;
      auto pin = [&](int i, double x, double y) {
        local.flat_net2pin.push_back(local.pin2node.size());
        local.pin2node.push_back(i);
        local.pin_offset_x.push_back(x);
        local.pin_offset_y.push_back(y);
      };
      for (int pp : part.pins) {
        int orig = d.pin2node[pp], i = idx[orig];
        double dx = d.pin_offset_x[pp], dy = d.pin_offset_y[pp];
        if (!movable(orig)) {
          dx = std::clamp(d.node_x[orig] + dx - b[0], 0., w) - local.node_x[i];
          dy = std::clamp(d.node_y[orig] + dy - b[1], 0., h) - local.node_y[i];
          context = number(number(context, dx), dy);
        }
        pin(i, dx, dy);
        if (export_job) {
          job.source_pins.push_back(pp);
        }
        edge += number(number(mix(2166136261U, i), d.pin_offset_x[pp]), d.pin_offset_y[pp]);
      }
      if (export_job) {
        job.parent_nets.push_back(part.net);
      }
      if (part.port) {
        if (export_job) {
          job.boundary_nets.push_back(local.net_weights.size());
          job.original_nets.push_back(part.net);
        }
        int i = local.node_x.size();
        double px = (*part.port)[0] - b[0], py = (*part.port)[1] - b[1];
        add(px, py, 0, 0, false);
        pin(i, 0, 0);
        if (export_job) {
          job.source_pins.push_back(-1);
        }
        context += edge;  // that this net reaches the boundary is structure; where its contact sits is not
        port_context += number(number(edge, px), py);
      }
      key += mix(edge, part.pins.size());
      local.net_weights.push_back(export_job && !d.net_weights.empty() ? d.net_weights[part.net] : 1);
      local.flat_net2pin_start.push_back(local.pin2node.size());
    }
    std::vector<Local_net>().swap(nets[j]);
    const bool compare = decision.macro_seeds || decision.flop_seeds;
    if (export_job || decision.macro_seeds) {
      // Carry the physical halos of any macros released in the local frame.
      for (auto [dst, src] : {
               std::pair{&local.node_halo_x, &d.node_halo_x},
               std::pair{&local.node_halo_y, &d.node_halo_y}
      }) {
        if (!src->empty()) {
          dst->resize(local.node_x.size());
          for (int i = 0; i < local.num_movable; ++i) {
            (*dst)[i] = (*src)[ids[i]];
            if (compare) {
              context = number(context, (*dst)[i]);
            }
          }
        }
      }
    }
    if (export_job) {
      job.multirow = multirow;
      export_job(j, job);
      continue;
    }
    if (compare) {
      key = mix(mix(mix(key, learning.trials), learning.snap), learning.quadratic_rounds);
      if (decision.macro_seeds && learning.snap && !d.node_snap_class.empty()) {
        local.node_snap_class.resize(local.node_x.size(), -1);
        for (int i = 0; i < local.num_movable; ++i) {
          local.node_snap_class[i] = d.node_snap_class[ids[i]];
          context = mix(context, local.node_snap_class[i]);
        }
      }
    }
    auto family = std::tuple{c.partition, c.implementation, key};
    // A sibling may consume a seed written by an earlier solve in this batch.
    if (std::ranges::any_of(batch, [&](const Solve& queued) { return queued.family == family; })) {
      flush();
    }
    auto cached = representatives.find(family);
    // A repeated module finds its sibling's placement in this run; otherwise the persistent store may hold this very
    // chunk's last placement, whatever the plan was when it was made.
    const Chunk_seed_store::Entry* stored = nullptr;
    if (cached == representatives.end() && store && store->enabled()) {
      stored = store->find(c.partition, c.implementation, key);
      if (stored && stored->xy.size() != size_t(local.num_movable)) {
        stored = nullptr;
      }
    }
    const bool have_seed = cached != representatives.end() || stored;
    if (cached != representatives.end()) {
      for (int i = 0; i < local.num_movable; ++i) {
        local.node_x[i] = std::clamp(cached->second.xy[i][0] * w, 0., std::max(0., w - local.node_size_x[i]));
        local.node_y[i] = std::clamp(cached->second.xy[i][1] * h, 0., std::max(0., h - local.node_size_y[i]));
      }
    } else if (stored) {
      for (int i = 0; i < local.num_movable; ++i) {
        local.node_x[i] = std::clamp(stored->xy[i][0] * w, 0., std::max(0., w - local.node_size_x[i]));
        local.node_y[i] = std::clamp(stored->xy[i][1] * h, 0., std::max(0., h - local.node_size_y[i]));
      }
    }
    const uint64_t full_context = number(context, port_context);
    decision.stored = stored != nullptr;
    if (cached != representatives.end()) {
      decision.shape_same = decision.ports_same = cached->second.context == full_context;
    } else if (stored) {
      decision.shape_same = stored->shape == context;
      decision.ports_same = stored->ports == port_context;
    }
    const bool seed_fits = cached != representatives.end()
                               ? cached->second.context == full_context
                               : stored && stored->shape == context && (stored->ports == port_context || store->mode() == Chunk_seed_store::Mode::translate);
    batch.push_back({j, std::move(local), std::move(decision), std::move(family), context, port_context, have_seed, seed_fits});
    if (batch.size() >= slots.size()) {
      flush();
    }
  }
  flush();
  // A cut without an explicit port projects the exterior pin centroid onto
  // the home boundary. Freeze that exterior, and any intersecting obstacles,
  // until all independently solved homes have chosen their seeds.
  for (size_t k = 0; k < stats.learned.size(); ++k) {
    const auto i = stats.learned[k];
    d.node_x[i] = learned_xy[k][0];
    d.node_y[i] = learned_xy[k][1];
  }
  if (store && store->dirty()) {
    store->save();
  }
  return stats;
}

Chunk_placement_error::Chunk_placement_error(std::string_view home, std::string_view reason)
    : std::runtime_error(std::format("chunk {}: {}. Rerun fp_plan with a different chunk partition.", home, reason)) {}

dp::Result Chunk_macro_plan::place(dp::Design& parent, const dp::Options& control, const std::function<void(const dp::Design&)>& observe_gp) {
  dp::Result result;
  result.initial_hpwl = dp::hpwl(parent);
  result.converged = true;
  result.legal = control.legalize && !control.macro_only_legalize;
  // No worker sees a sibling's new pose. Publish only after the last successful solve.
  auto x = parent.node_x, y = parent.node_y;
  auto gp_x = observe_gp ? x : std::vector<double>{}, gp_y = observe_gp ? y : std::vector<double>{};
  std::vector<int> local_index(parent.num_movable, -1);
  auto& jobs = Job_manager::global();
  uint64_t bytes = 0, units = 1;
  for (const auto& c : plan.chunks) {
    bytes = std::max(bytes, c.bytes);
    uint64_t count = 0;
    for (int i : c.objects) {
      count += model.objects[i].cells;
    }
    units = std::max(units, count);
  }
  auto slots = jobs.try_batch(Job_class::place_explore, std::min<size_t>(jobs.ceiling(), plan.chunks.size()), units, bytes, plan.budget);
  const auto width = std::max<size_t>(slots.size(), 1);
  peak_batch = 0;
  struct Task {
    size_t home;
    Chunk_job job;
    dp::Result metrics;
  };
  std::vector<Task> batch;
  batch.reserve(width);
  const auto solve = [&](Task& task) {
    auto& [j, job, r] = task;
    auto& local = job.physical;
    const auto& home = plan.chunks[j];
    const auto box = home.worker_box();
    const auto& nodes = job.source_nodes;
    auto project = [&](auto& dst, const auto& src, auto empty) {
      if (!src.empty()) {
        dst.assign(local.node_x.size(), empty);
        for (int i = 0; i < local.num_movable; ++i) {
          dst[i] = src[nodes[i]];
        }
      }
    };
    project(local.node_align_class, parent.node_align_class, -1);
    project(local.node_snap_class, parent.node_snap_class, -1);
    project(local.node_legalize_fixed, parent.node_legalize_fixed, 0);
    project(local.node_legalize_weights, parent.node_legalize_weights, 1.);
    project(local.node_blocked_capacity_h, parent.node_blocked_capacity_h, 0.);
    project(local.node_blocked_capacity_v, parent.node_blocked_capacity_v, 0.);
    local.build_maps();
    // A fresh control has no parent-indexed timing, GUI, routing or legalization callbacks.
    dp::Options o;
    o.num_threads = slots.empty() ? control.num_threads : 1;
    o.seed = control.seed;
    o.max_iterations = control.max_iterations;
    o.min_iterations = std::min(control.min_iterations, o.max_iterations);
    o.schedule_iterations = control.schedule_iterations;
    o.target_density = home.density;
    o.stop_overflow = control.stop_overflow;
    o.add_fillers = control.add_fillers;
    o.initial_density_weight = control.initial_density_weight;
    o.scale_macro_density = control.scale_macro_density;
    o.exact_macro_density = control.exact_macro_density;
    o.exact_cell_density = control.exact_cell_density;
    o.adaptive_density = control.adaptive_density;
    o.macro_overlap_weight = control.macro_overlap_weight;
    o.macro_jitter = control.macro_jitter;
    o.bins_x = control.bins_x;
    o.bins_y = control.bins_y;
    o.dynamic_bins = control.dynamic_bins;
    o.bin_max = control.bin_max;
    o.filler_max_count = std::max(local.num_movable, 4 * std::min(1024, o.bins_x) * std::min(1024, o.bins_y));
    // The parent classes can be master IDs. Preserve the strip-based
    // pairing in that case. Treating all members of a master as a single
    // alignment group can pull a whole bank onto one line.
    o.macro_align_weight = control.macro_align_weight;
    o.macro_align_global = control.macro_align_global;
    o.macro_align_sigma = control.macro_align_sigma;
    o.macro_align_start = control.macro_align_start;
    o.macro_align_full = control.macro_align_full;
    o.macro_align_overlap_boost = control.macro_align_overlap_boost;
    o.macro_align_nearest = control.macro_align_nearest;
    o.macro_snap = control.macro_snap;
    o.macro_snap_regular = control.macro_snap_regular;
    o.macro_snap_options = control.macro_snap_options;
    o.macro_snap_tolerance = control.macro_snap_tolerance;
    o.macro_snap_weight = control.macro_snap_weight;
    o.fixed_macro_overlap_weight = control.fixed_macro_overlap_weight;
    o.legalize = control.legalize;
    o.macro_only_legalize = control.macro_only_legalize;
    o.detailed_place = control.detailed_place && !o.macro_only_legalize;
    o.hold_overflow = control.hold_overflow;
    o.fillers_in_whitespace = control.fillers_in_whitespace;
    o.wirelength_gamma_start = control.wirelength_gamma_start;
    o.wirelength_gamma_end = control.wirelength_gamma_end;
    o.max_step = control.max_step;
    auto gather = [&](const dp::Design& pose, auto& xs, auto& ys) {
      for (int i = 0; i < local.num_movable; ++i) {
        xs[nodes[i]] = box[0] + pose.node_x[i];
        ys[nodes[i]] = box[1] + pose.node_y[i];
      }
    };
    if (observe_gp || !plan.fine_tiles.empty()) {
      o.before_legalize = [&](dp::Design& pose) {
        if (observe_gp) {
          gather(pose, gp_x, gp_y);
        }
        if (plan.fine_tiles.empty()) {
          return;
        }
        // Legalize the GP targets against the known feasible padded
        // reservations. Internal fine-tile edges disappear on a merge,
        // while the worker's exclusions remain hard obstacles.
        std::vector<int> macros;
        std::vector<Macro_slot> bank;
        for (int i = 0; i < pose.num_movable; ++i) {
          if (pose.node_macro[i]) {
            if (pose.legalization_fixed(i)) {
              return;  // A held placement must use the native fixed obstacles.
            }
            macros.push_back(i);
            const int object = owners[nodes[i]];
            bank.push_back({
                plan.seeds[object], {box[0] + pose.node_x[i] + .5 * pose.node_size_x[i], box[1] + pose.node_y[i] + .5 * pose.node_size_y[i]}
            });
          }
        }
        fit_macro_slots(bank, box, plan.pitch, home.exclusions);
        for (size_t k = 0; k < macros.size(); ++k) {
          const auto i = macros[k];
          const auto& s = bank[k].box;
          pose.node_x[i] = s[0] - box[0] + (pose.node_halo_x.empty() ? 0. : pose.node_halo_x[i]);
          pose.node_y[i] = s[1] - box[1] + (pose.node_halo_y.empty() ? 0. : pose.node_halo_y[i]);
        }
      };
    }
    try {
      r = dp::place(local, o);
    } catch (const std::runtime_error& error) {
      throw Chunk_placement_error(home.id, error.what());
    }
    if (o.legalize && !o.macro_only_legalize && !r.legal) {
      throw Chunk_placement_error(home.id, "no legal cell placement");
    }
    gather(local, x, y);
  };
  const auto reduce = [&](const dp::Result& r) {
    result.iterations = std::max(result.iterations, r.iterations);
    result.overflow = std::max(result.overflow, r.overflow);
    result.overflow_floor = std::max(result.overflow_floor, r.overflow_floor);
    result.global_placement_seconds += r.global_placement_seconds;
    result.detailed_placement_seconds += r.detailed_placement_seconds;
    result.alignment.macro_legalization_seconds += r.alignment.macro_legalization_seconds;
    result.alignment.cell_legalization_seconds += r.alignment.cell_legalization_seconds;
    result.converged &= r.converged;
    result.legal &= r.legal;
  };
  const auto flush = [&] {
    peak_batch = std::max(peak_batch, batch.size());
    if (batch.size() == 1) {
      solve(batch.front());
    } else if (!batch.empty()) {
      run_workers(batch.size(), [&](size_t k) {
        slots[k].attach();
        solve(batch[k]);
        slots[k].detach();
      });
    }
    for (const auto& task : batch) {
      diag::info("pass.place", "chunk-macro", "progress")
          .msg("macro_plan chunk {} movable {} iterations {} overflow {:.4f}", plan.chunks[task.home].id, task.job.physical.num_movable,
               task.metrics.iterations, task.metrics.overflow)
          .emit();
      reduce(task.metrics);
    }
    batch.clear();
  };
  // Build one bounded batch at a time. The projection is serial, the
  // solvers write disjoint node sets and only the coordinator reduces.
  const auto submit = [&](size_t j, Chunk_job& job) {
    if (!job.physical.num_movable) {
      return;
    }
    if (!parent.pair_anchors.empty()) {
      for (int i = 0; i < job.physical.num_movable; ++i) {
        local_index.at(job.source_nodes[i]) = i;
      }
      for (const auto& pair : parent.pair_anchors) {
        if (pair.first >= parent.num_movable || pair.second >= parent.num_movable) {
          continue;
        }
        const int a = local_index[pair.first], b = local_index[pair.second];
        if (a >= 0 && b >= 0) {
          job.physical.pair_anchors.push_back({a, b, pair.weight});
        }
      }
      for (int i : job.source_nodes) {
        local_index[i] = -1;
      }
    }
    batch.push_back({j, std::move(job), {}});
    if (batch.size() == width) {
      flush();
    }
  };
  refine_chunk_seeds(parent, model, plan, owners, names, control.max_iterations, control.num_threads, submit);
  flush();
  slots.clear();
  if (observe_gp) {
    parent.node_x.swap(gp_x);
    parent.node_y.swap(gp_y);
    observe_gp(parent);
    parent.node_x.swap(gp_x);
    parent.node_y.swap(gp_y);
  }
  parent.node_x.swap(x);
  parent.node_y.swap(y);
  try {
    if (control.legalize && control.after_macro_legalize) {
      control.after_macro_legalize(parent);
    }
    result.hpwl = dp::hpwl(parent);
  } catch (...) {
    parent.node_x.swap(x);
    parent.node_y.swap(y);
    throw;
  }
  return result;
}
}  // namespace livehd::placement
