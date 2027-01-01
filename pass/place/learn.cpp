// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <bit>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "bank_plan.hpp"
#include "core/job_manager.hpp"
#include "core/worker_pool.hpp"
#include "place_internal.hpp"
#include "repair.hpp"
#include "repair_internal.hpp"
#include "work_budget.hpp"

namespace livehd::placement {
// The physical member index belongs to a single control. A local key has
// no coordinates, graph-local IDs, or dependence on unrelated colors.
void place_impl::Density_study::identify(const View& v, const Options& options, const Chunk_model& model, std::span<const int> owner) {
  const auto& d = v.design;
  const auto field = [](uint64_t h, std::string_view part) { return hash_text(part, hash_util::combine64(h, part.size())); };
  const auto tech = hash_text(std::format("color-density-v2:{}:{}:{}:{}:{}", options.technology().content_hash, options.legroute_options.route_layers,
                                          options.chunk_route_layers, options.route_layer_adjustment, options.density));
  keys.assign(model.objects.size(), 0);
  for (size_t i = 0; i < keys.size(); ++i) {
    const auto& obj = model.objects[i];
    if (!obj.macro && !obj.fixed && obj.id != "__ties" && obj.area > 0) {
      keys[i] = field(tech, obj.id);
    }
  }
  for (size_t i = 0; i < owner.size(); ++i) {
    const int index = owner[i];
    if (index < 0 || !keys[index]) {
      continue;
    }
    const auto& c = v.cells[i];
    auto& key = keys[index];
    key = hash_util::combine64(key, field(field(0, c.name.view()), c.macro.view()));
  }
  // Include the directed external endpoints of every incident net. Walk
  // high-fanout nets only twice, regardless of the number of colors hit.
  // The first endpoint is the driver. Sink ordering is immaterial.
  std::vector<uint64_t> endpoints;
  for (size_t n = 0; n + 1 < d.flat_net2pin_start.size(); ++n) {
    if (!d.net_mask.empty() && !d.net_mask[n]) {
      continue;
    }
    const int start = d.flat_net2pin_start[n], end = d.flat_net2pin_start[n + 1];
    if (start == end) {
      continue;
    }
    endpoints.clear();
    for (int j = start; j < end; ++j) {
      const auto& pin = v.pins[d.flat_net2pin[j]];
      endpoints.push_back(field(field(0, pin.instance.view()), pin.pin.view()));
    }
    std::sort(endpoints.begin() + 1, endpoints.end());
    uint64_t net = endpoints.size();
    for (auto endpoint : endpoints) {
      net = hash_util::combine64(net, endpoint);
    }
    for (int j = start; j < end; ++j) {
      const size_t node = d.pin2node[d.flat_net2pin[j]];
      if (node < owner.size() && owner[node] >= 0 && keys[owner[node]]) {
        auto& key = keys[owner[node]];
        key = hash_util::combine64(key, net);
      }
    }
  }
}

void place_impl::Density_study::collect(const View& v, const Options& options, const Chunk_model& model, const Chunk_plan& plan, std::span<const int> owner) {
  if (keys.empty()) {
    identify(v, options, model, owner);
  }
  colors.resize(model.objects.size());
  for (size_t i = 0; i < colors.size(); ++i) {
    const auto& obj = model.objects[i];
    if (!obj.macro && !obj.fixed && obj.id != "__ties" && obj.area > 0) {
      colors[i] = {obj.id, plan.chunks.at(plan.home[i]).id, obj.cells, obj.area, plan.density[i]};
      if (plan.density_source[i] == "learned") {
        initial[obj.id] = plan.density[i];
      }
    }
  }
  groups = density_groups(colors, model.shared_nets());
  std::vector<size_t> seen(colors.size()), wanted(colors.size());
  if (sample_route) {
    for (const auto& group : groups) {
      for (int i : group.colors) {
        wanted[i] = density_sample_size(colors[i].cells);
      }
    }
  } else {
    members.reserve(v.cells.size());
  }
  for (size_t i = 0; i < owner.size(); ++i) {
    const int index = owner[i];
    if (index < 0 || !colors[index].cells) {
      continue;
    }
    const auto& c = v.cells[i];
    // One midpoint per equal interval in the stable physical membership
    // order. Never sample by iteration order of a hash table.
    const size_t rank = seen[index]++;
    const size_t total = colors[index].cells;
    const size_t count = wanted[index];
    if (!sample_route || (rank * count + total / 2) / total != ((rank + 1) * count + total / 2) / total) {
      members.emplace(c.name, index);
    }
  }
}

bool place_impl::Density_study::match_sample(std::span<const size_t> counts, bool control) {
  if (counts.size() != colors.size()) {
    return false;
  }
  const auto incomplete
      = [&](const Density_group& group) { return std::ranges::any_of(group.colors, [&](int i) { return counts[i] != density_sample_size(colors[i].cells); }); };
  // The macro-to-cell handoff can replace a few mapped cells. Freeze the
  // complete groups at the control. An alternative must measure that same set.
  if (control) {
    std::erase_if(groups, incomplete);
    return !groups.empty();
  }
  return !groups.empty() && std::ranges::none_of(groups, incomplete);
}

// How hard a quick solve pushes the cells apart at its start, against the pull of the wires. A placement starts with a hundredth of
// that pull: the wires draw all cells into one pile first, and most iterations go into taking the pile apart again.
static constexpr double kQuickDensityWeight = 10;

void place_impl::quick_solve(Options& o, int iterations) {
  o.quick = true;
  o.iterations = o.schedule_iterations = std::min(o.iterations, iterations);
  o.io_iterations = std::min(o.io_iterations, o.iterations);
  o.min_iterations = std::min(o.min_iterations, o.iterations);
  o.post_density_factor = 0;
  o.initial_density_weight = std::max(o.initial_density_weight, kQuickDensityWeight);
  o.density_weight_seed.reset();
  // The nets keep the weights that they come with. Timing the wires while they move costs more than the solve itself.
  o.macro_timing_interval = 0;
  // No macro has to find a place beside the generated memories and adders. Packed into blocks they would look like places without room.
  o.ware_as_macro.clear();
}

// 32 bins are the coarsest grid that the solver takes.
int place_impl::quick_bins(int iterations) { return int(std::bit_floor(unsigned(std::max(iterations, 64)) / 2)); }

void place_impl::after_quick_solve(Options& o) {
  // The quick solve shows where the cells belong, but it spread them fast. The wires alone draw them together again, around the macros or
  // around the flops that a learned seed holds, so that the full solve spreads them with care. From the spread cells themselves it ends
  // with longer wires.
  o.quadratic_seed_handoff = true;
  // The density starts as strong as the wires. The weight at the end of the quick solve belongs to its own density grid.
  o.density_weight_seed.reset();
  o.initial_density_weight = std::max(o.initial_density_weight, 1.);
}

// What a routable placement still shows in a check this early, as shares of the gcells with cells: legalization spreads the cells of a full
// gcell into the ones around it, and the whole global route finds a way around the few tracks that a short one leaves over.
static constexpr double kFullGcells = .05, kTracksOver = .01;

place_impl::Route_lack place_impl::route_lack(const Legroute_plan_report& r) {
  const auto beyond = [&](size_t count, double share) { return count - std::min(count, size_t(share * double(r.occupied_gcells))); };
  return {beyond(r.overflow_tracks, kTracksOver), beyond(r.density_full_gcells, kFullGcells), 2 * r.density_full_gcells > r.occupied_gcells};
}

// Room for the cells and the wires comes first. Between two trials that have it, the setup deficit and the wires of the whole design decide.
// Those say something only about solves that have spread their cells.
bool place_impl::improves(const Trial& t, const Trial& base, const Options& o, double wire_margin, double slack_margin) {
  if (!t.ready || !base.ready || (base.lack && !t.lack)) {
    return false;
  }
  const bool bank = t.name == "bank";
  if (bank && (!t.bank.valid || !base.bank.valid || !t.bank.channel || t.bank.tracks < t.bank.demand || t.bank.span_um >= base.bank.span_um)) {
    return false;
  }
  if (t.failed != base.failed) {
    return base.failed;
  }
  if (t.lack && base.lack && *t.lack != *base.lack) {
    return *t.lack < *base.lack;
  }
  if (t.doubtful != base.doubtful) {
    return base.doubtful;
  }
  if (!t.settled || !base.settled || t.slack.has_value() != base.slack.has_value() || (base.pressure && !t.pressure)) {
    return false;
  }
  const double slack = t.slack.value_or(0), before = base.slack.value_or(0);
  if (std::min(0., slack) < std::min(0., before) || t.wire > base.wire * 1.02 || (t.pressure && base.pressure && *t.pressure > *base.pressure)) {
    return false;
  }
  const bool gain = slack > before + slack_margin;
  const bool relieved
      = (t.name == "color-density" || t.name == "chunk-density") && t.pressure && base.pressure && *base.pressure > 0 && *t.pressure < .95 * *base.pressure;
  if (bank) {
    return gain || relieved;
  }
  return o.arrangement_search_metric == "wns" ? gain : (gain && before < 0) || relieved || t.wire < base.wire * (1 - wire_margin);
}

namespace {
using V = rapidjson::Value;
using Alloc = rapidjson::Document::AllocatorType;
using Clock = std::chrono::steady_clock;
double elapsed(Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); }
V str(const std::string& s, Alloc& a) { return V(s.c_str(), s.size(), a); }

// Use the existing process deadline, including while an external solver
// is blocked and cannot poll it. The watchdog may only fail the run.
class Learn_watchdog {
  std::mutex mutex;
  std::string progress = "planning candidates";
  std::jthread monitor;

public:
  Learn_watchdog() {
    place_watchdog_check("placement learning", progress);
    if (place_watchdog_limit_s() > 0) {
      monitor = std::jthread([this](std::stop_token stop) {
        std::condition_variable_any changed;
        std::unique_lock lock(mutex);
        while (!stop.stop_requested()) {
          place_watchdog_check("placement learning", progress);
          changed.wait_for(lock, stop, std::chrono::milliseconds(place_watchdog_remaining_ms()), [] { return false; });
        }
      });
    }
  }

  void stage(std::string description) {
    std::lock_guard lock(mutex);
    place_watchdog_check("placement learning", progress);
    progress = std::move(description);
  }
};

// Keep interrupted attempts, including the poses reached before a timing or
// routing failure. Only a run with a production outcome may suggest a choice.
rapidjson::Document history(const Learn_phase& phase) {
  rapidjson::Document doc;
  if (phase.incremental && !phase.file.empty()) {
    if (auto bytes = file_utils::read_file(phase.file)) {
      doc.Parse<rapidjson::kParseFullPrecisionFlag>(bytes->c_str());
      if (doc.IsObject() && doc.HasMember("schema_version") && doc["schema_version"] == 1 && doc.HasMember("runs") && doc["runs"].IsArray()) {
        return doc;
      }
    }
  }
  doc.SetObject();
  doc.AddMember("schema_version", 1, doc.GetAllocator());
  doc.AddMember("runs", V(rapidjson::kArrayType), doc.GetAllocator());
  return doc;
}

void save(Learn_phase& phase, const V& doc) {
  if (phase.file.empty()) {
    return;
  }
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);
  phase.journal.assign(buffer.GetString(), buffer.GetSize());
  if (auto ec = file_utils::write_file_atomic(phase.file, phase.journal)) {
    diag::warn("pass.place", "place-lessons-write", "io").msg("cannot write {}: {}", phase.file, ec.message()).emit();
  }
}

std::vector<Macro_pose> poses(const ph::Technology& tech, const ph::Floorplan& frame, bool movable) {
  std::vector<Macro_pose> result;
  for (const auto& c : frame.components) {
    if (movable && (c.place.status == Status::FIXED || c.place.status == Status::LOCKED)) {
      continue;
    }
    const auto m = tech.macros.find(c.macro);
    if (m != tech.macros.end() && ph::hard_macro(m->second) && ph::placement_mask(c, tech) == ph::Placement_mask::none) {
      result.push_back({c.name.str(), c.macro.str(), ph::orientation_name(c.place.orientation), double(c.place.x) / frame.dbu, double(c.place.y) / frame.dbu});
    }
  }
  return result;
}

V positions(const std::vector<Macro_pose>& macros, Alloc& a) {
  V out(rapidjson::kArrayType);
  for (const auto& p : macros) {
    V m(rapidjson::kObjectType);
    m.AddMember("name", str(p.name, a), a).AddMember("master", str(p.master, a), a).AddMember("orientation", str(p.orientation, a), a);
    m.AddMember("x_um", p.x_um, a).AddMember("y_um", p.y_um, a);
    out.PushBack(m, a);
  }
  return out;
}

V channel_metrics(const Bank_metrics& m, Alloc& a) {
  V out(rapidjson::kObjectType);
  if (m.channel) {
    const auto& r = m.channel_dbu;
    V box(rapidjson::kArrayType);
    box.PushBack(r.xl, a).PushBack(r.yl, a).PushBack(r.xh, a).PushBack(r.yh, a);
    out.AddMember("box_dbu", box, a).AddMember("demand", m.demand, a).AddMember("tracks", m.tracks, a);
    if (m.free_sites >= 0) {
      out.AddMember("free_sites", m.free_sites, a).AddMember("widest_gap_sites", m.widest_gap_sites, a);
    }
  }
  return out;
}

// A trial leaves nothing behind but its measurements. No router runs in it, and no step that only a finished placement needs.
void bound(Options& o, int cap, const std::string& dir) {
  isolate_trial(o);
  o.learning_probe = true;
  limit_probe(o, o, cap);
  o.post_density_factor = 0;
  o.macro_timing_interval = 0;
  o.legalize_timing_strength = 0;
  o.legalize_timing_corrections = 0;
  o.snapshots = false;
  o.allow_increase_area = false;
  o.legroute = false;
  o.satlegalize_options.route_grid = false;
  o.boundarypins = {};
  o.output_dir = dir;
  fs::create_directories(dir);
}

int macro_cap(const Options& o, int iterations) {
  return o.arrangement_search_cell_iterations ? std::min<unsigned>(iterations, o.arrangement_search_cell_iterations) : iterations;
}

double hpwl(const Result& result) {
  rapidjson::Document q;
  q.Parse(result.qor.c_str());
  return q.IsObject() && q.HasMember("hpwl_um") && q["hpwl_um"].IsNumber() ? q["hpwl_um"].GetDouble() : 0.;
}

using Densities = std::map<std::string, double>;
using Density_choices = std::map<std::string, Densities>;

// Measure the same complete color membership in each tested placement.
std::vector<double> color_pressure(const Density_study& study, const ph::Floorplan& frame, std::span<const double> pressure) {
  if (study.members.empty() || pressure.size() != frame.components.size()) {
    return {};
  }
  std::vector<size_t> counts(study.colors.size());
  std::vector<double> samples(study.colors.size());
  for (size_t i = 0; i < pressure.size(); ++i) {
    auto it = study.members.find(frame.components[i].name);
    if (it != study.members.end() && std::isfinite(pressure[i])) {
      samples[it->second] += std::max(pressure[i], 0.);
      ++counts[it->second];
    }
  }
  for (const auto& group : study.groups) {
    for (int i : group.colors) {
      if (counts[i] != study.colors[i].cells) {
        return {};
      }
      samples[i] /= counts[i];
    }
  }
  return samples;
}

// Predict local steps from a short route. Only the combined choice can
// consume a placement trial, under the normal work budget.
// A group borrows pressure information from its neighbors, but keeps a
// separate key, target and measurement for each constituent color.
Density_choices density_choices(const Density_study& study, std::span<const double> samples_by_color, const Densities& prior, std::string_view mode, V& run,
                                Alloc& a) {
  const auto& colors = study.colors;
  auto groups = study.groups;
  std::set<std::string> homes;
  Density_choices choices;
  V samples(rapidjson::kArrayType);
  for (size_t j = 0; j < groups.size(); ++j) {
    auto& group = groups[j];
    for (int i : group.colors) {
      const auto& c = colors[i];
      homes.insert(c.home);
      group.pressure += samples_by_color[i] * c.cells / group.cells;
      const auto key = std::to_string(study.keys[i]);
      V entry(rapidjson::kObjectType);
      entry.AddMember("id", str(c.id, a), a).AddMember("key", str(key, a), a).AddMember("home", str(c.home, a), a);
      entry.AddMember("group", uint64_t(j), a).AddMember("group_cells", uint64_t(group.cells), a).AddMember("cells", uint64_t(c.cells), a);
      entry.AddMember("base", c.density, a).AddMember("pressure", samples_by_color[i], a);
      if (study.sample_route) {
        entry.AddMember("sample_cells", uint64_t(density_sample_size(c.cells)), a);
      }
      if (auto old = prior.find(key); old != prior.end()) {
        // The control has already used compatible targets. Do not count
        // the same observation again as extra pressure.
        entry.AddMember("prior", old->second, a);
      }
      samples.PushBack(entry, a);
    }
  }
  if (study.sample_route) {
    const auto begin = Clock::now();
    auto prediction = predict_density(colors, groups, samples_by_color);
    V steps(rapidjson::kObjectType);
    for (const auto& [home, step] : prediction.step) {
      steps.AddMember(str(home, a), V(step), a);
    }
    run.AddMember("density_step_by_chunk", steps, a).AddMember("density_prediction_seconds", elapsed(begin), a);
    if (!prediction.targets.empty()) {
      choices.emplace("color-density", std::move(prediction.targets));
    }
  } else if (mode != "replan") {
    if (auto local = density_proposal(colors, groups, false); !local.empty()) {
      choices.emplace("color-density", std::move(local));
    }
  }
  if (mode != "sample" && mode != "local" && homes.size() > 1) {
    auto global = density_proposal(colors, groups, true);
    if (!global.empty() && (choices.empty() || global != choices.begin()->second)) {
      choices.emplace("chunk-density", std::move(global));
    }
  }
  if (!samples.Empty()) {
    run.AddMember("color_density", samples, a);
  }
  return choices;
}

// Keep the control's starting reservations separate from a winning
// transfer. Replaying a transfer must start from the same control.
Densities initial_densities(const V& run, bool by_key = false) {
  Densities result;
  if (run.HasMember("density_start") && run["density_start"].IsArray()) {
    for (const auto& item : run["density_start"].GetArray()) {
      if (!item.IsObject() || !item.HasMember("id") || !item["id"].IsString() || !item.HasMember("key") || !item["key"].IsString() || !item.HasMember("density")
          || !item["density"].IsNumber()) {
        return {};
      }
      const double d = item["density"].GetDouble();
      if (!(d > 0 && d <= 1) || !result.emplace(item[by_key ? "key" : "id"].GetString(), d).second) {
        return {};
      }
    }
  }
  return result;
}

void record_initial(const Density_study& study, V& run, Alloc& a) {
  if (study.initial.empty()) {
    return;
  }
  V entries(rapidjson::kArrayType);
  for (size_t i = 0; i < study.colors.size(); ++i) {
    const auto& id = study.colors[i].id;
    if (auto it = study.initial.find(id); it != study.initial.end()) {
      V entry(rapidjson::kObjectType);
      entry.AddMember("id", str(id, a), a).AddMember("key", str(std::to_string(study.keys[i]), a), a).AddMember("density", it->second, a);
      entries.PushBack(entry, a);
    }
  }
  run.AddMember("density_start", entries, a);
}

// The densities of the selected trial, whatever its kind: a later trial builds on the best one before it. Only a measured, winning allocation
// may be replayed. Require the per-color records and that trial to agree on every target.
std::optional<Densities> density_targets(const V& run) {
  const V* selected = nullptr;
  for (const auto& t : run["trials"].GetArray()) {
    if (t.IsObject() && t.HasMember("name") && t["name"] == run["selected"]) {
      selected = &t;
    }
  }
  Densities result;
  if (!selected || !selected->HasMember("density_targets")) {
    const bool lost = run["selected"] == "color-density" || run["selected"] == "chunk-density";
    return lost ? std::nullopt : std::optional(result);
  }
  const auto& targets = (*selected)["density_targets"];
  if (!targets.IsObject() || !run.HasMember("color_density") || !run["color_density"].IsArray()) {
    return std::nullopt;
  }
  for (const auto& item : run["color_density"].GetArray()) {
    if (!item.IsObject() || !item.HasMember("target")) {
      continue;
    }
    if (!item.HasMember("id") || !item["id"].IsString() || !item["target"].IsNumber() || !item.HasMember("group_cells") || !item["group_cells"].IsUint64()
        || item["group_cells"].GetUint64() < density_min_cells) {
      return std::nullopt;
    }
    const auto target = item["target"].GetDouble();
    if (!(target > 0 && target <= 1) || !result.emplace(item["id"].GetString(), target).second) {
      return std::nullopt;
    }
  }
  if (result.empty() || targets.MemberCount() != result.size()) {
    return std::nullopt;
  }
  for (const auto& m : targets.GetObject()) {
    const auto it = result.find(m.name.GetString());
    if (it == result.end() || !m.value.IsNumber() || it->second != m.value.GetDouble()) {
      return std::nullopt;
    }
  }
  return result;
}

using Failures = std::map<std::string, bool>;  // starts of this command whose placement failed. True: with these very options

struct Advice {
  Densities prior_density;
  const V* prior = nullptr;
  std::set<std::string> preferred;
  Failures failed;
};

void recall_failure(const Failures& failures, Trial& t) {
  if (const auto it = failures.find(t.name); it != failures.end()) {
    (it->second ? t.failed : t.doubtful) = true;
  }
}

// Only an exact match may supply coordinates or repeat a trial. Matching
// local interfaces can supply densities for a fresh placement.
Advice recall(const Learn_phase& phase, const V& runs) {
  Advice result;
  auto& [prior_density, prior, preferred, failures] = result;
  std::vector<const V*> completed;
  const V* last_frame = nullptr;
  for (const auto& run : runs.GetArray()) {
    if (!run.IsObject() || !run.HasMember("selected") || !run["selected"].IsString() || !run.HasMember("outcome") || !run["outcome"].IsObject()) {
      continue;
    }
    // Older journals may have compared a machine-dependent subset of trials.
    if (run.HasMember("budget_seconds") && run["budget_seconds"] != 0) {
      continue;
    }
    const auto& outcome = run["outcome"];
    const bool stopped = outcome.HasMember("stopped");  // no placement came of it
    if (!run.HasMember("trials") || !run["trials"].IsArray()
        || !std::ranges::any_of(run["trials"].GetArray(),
                                [&](const V& trial) {
                                  return trial.IsObject() && trial.HasMember("name") && trial["name"] == run["selected"] && !trial.HasMember("error")
                                         && trial.HasMember("hpwl_um") && trial["hpwl_um"].IsNumber() && trial["hpwl_um"].GetDouble() > 0;
                                })
        || !outcome.HasMember("candidate") || outcome["candidate"] != run["selected"]
        || (!stopped && (!outcome.HasMember("hpwl_um") || !outcome["hpwl_um"].IsNumber())) || !run.HasMember("iterations") || !run["iterations"].IsInt()
        || run["iterations"].GetInt() < 1 || run["iterations"].GetInt() > 10000) {
      continue;
    }
    const auto targets = density_targets(run);
    if (!targets) {
      continue;
    }
    const bool failed = stopped
                        || (outcome.HasMember("global_route") && outcome["global_route"].IsObject() && outcome["global_route"].HasMember("verdict")
                            && outcome["global_route"]["verdict"] == "failed");
    const auto same = [&](const char* key, const std::string& value) { return !value.empty() && run.HasMember(key) && run[key] == value.c_str(); };
    const bool exact = same("identity", phase.identity);
    // A fresh comparison still knows which starts failed in production.
    // Only automatic reuse or a restart can skip the comparison entirely.
    if (exact) {
      last_frame = stopped ? nullptr : &run;
      if (failed) {
        std::erase_if(completed, [&](const V* earlier) { return (*earlier)["selected"] == run["selected"]; });
      } else {
        completed.push_back(&run);
      }
    }
    if (exact || same("command", phase.command)) {
      // What the record of difficulties adds to the options of a failed run is an attempt to help it, not another command. A start that
      // such an attempt has helped is as good as any other.
      const std::string start = run["selected"].GetString();
      if (failed) {
        failures[start] |= exact;
      } else if (const auto it = failures.find(start); it != failures.end() && (exact || !it->second)) {
        failures.erase(it);
      }
    }
    for (const auto& [key, value] : initial_densities(run, true)) {
      if (failed) {
        prior_density.erase(key);
      } else {
        prior_density[key] = value;
      }
    }
    if (!targets->empty()) {
      for (const auto& entry : run["color_density"].GetArray()) {
        if (entry.IsObject() && entry.HasMember("key") && entry["key"].IsString() && entry.HasMember("target") && entry["target"].IsNumber()) {
          const auto value = entry["target"].GetDouble();
          if (failed) {
            prior_density.erase(entry["key"].GetString());
          } else if (value > 0 && value <= 1) {
            prior_density[entry["key"].GetString()] = value;
          }
        }
      }
    }
    if (run["selected"] == "bank" && run.HasMember("bank_key") && run["bank_key"].IsString()) {
      if (failed) {
        preferred.erase(run["bank_key"].GetString());
      } else {
        preferred.emplace(run["bank_key"].GetString());
      }
    }
  }
  // A longer search can lose to the first production route. Keep the
  // better measured start for the next run, taking the latest on ties.
  // Restarting an explicit measurement must continue its latest frame.
  const auto rank = [](const V& run) {
    const auto& out = run["outcome"];
    const auto* gr = out.HasMember("global_route") && out["global_route"].IsObject() ? &out["global_route"] : nullptr;
    const bool routed = gr && gr->HasMember("verdict") && (*gr)["verdict"] == "passed";
    const auto slack = routed && gr->HasMember("wns_ps") && (*gr)["wns_ps"].IsNumber() ? (*gr)["wns_ps"].GetDouble() : std::numeric_limits<double>::lowest();
    return std::pair{routed, slack};
  };
  if (!phase.refresh) {
    for (const auto* run : completed) {
      if (!prior || rank(*run) >= rank(*prior)) {
        prior = run;
      }
    }
  }
  if (!prior && phase.restart) {
    prior = last_frame;
  }
  return result;
}

// The last cell solve has already seen the candidate's macros and pins.
// Save its registered endpoints and the originally movable hard macros,
// even when a trial temporarily fixed them for comparison. They stay while
// the wires pull (FIXED). With `cells`, the other cells start from their
// places as well (PLACED).
std::shared_ptr<const ph::Floorplan> capture_seed(const Options& o, const ph::Floorplan& frame, const std::vector<Macro_pose>& movable, bool cells) {
  auto seed = std::make_shared<ph::Floorplan>();
  seed->design = frame.design;
  seed->die = frame.die;
  seed->dbu = frame.dbu;
  seed->terminals = frame.terminals;
  std::set<Name> flops, macros;
  const auto& lib = o.technology().cells;
  for (const auto* family : {&lib.dffs, &lib.async_dffs}) {
    for (const auto& cell : *family) {
      flops.emplace(cell.name);
    }
  }
  for (const auto& pose : movable) {
    macros.emplace(pose.name);
  }
  const auto& tech = o.technology().lef;
  for (const auto& c : frame.components) {
    const bool fixed = c.place.status == Status::FIXED || c.place.status == Status::LOCKED;
    const auto m = tech.macros.find(c.macro);
    const bool stays = macros.contains(c.name) || (!fixed && (flops.contains(c.macro) || (m != tech.macros.end() && ph::hard_macro(m->second))));
    if (stays || (cells && !fixed)) {
      seed->components.push_back(c);
      seed->components.back().place.status = stays ? Status::FIXED : Status::PLACED;
    }
  }
  return seed;
}

void install_seed(Options& o, const Learn_phase& phase) {
  o.learned_seed = phase.seed;
  o.learned_density = phase.density_targets;
  if (phase.chunk_plan && o.fp_chunks) {
    o.accepted_chunk_plan = phase.chunk_plan;
    if (phase.selected == "hierarchy") {
      o.chunk_repeated_scopes = true;
    }
  }
}

bool recall_seed(Options& o, Learn_phase& phase, const V& prior) {
  try {
    auto seed = ph::read_def_text(prior["seed_def"].GetString(), "place_lessons.json");
    if (seed.dbu != o.technology().lef.dbu || seed.die.empty()) {
      return false;
    }
    if (prior.HasMember("chunk_plan") && prior["chunk_plan"].IsString()) {
      phase.chunk_plan = std::make_shared<const std::string>(prior["chunk_plan"].GetString());
    }
    phase.seed = std::make_shared<const ph::Floorplan>(std::move(seed));
    phase.selected = prior["selected"].GetString();
    phase.density_targets = *density_targets(prior);
    phase.density_targets.merge(initial_densities(prior));
    install_seed(o, phase);
    return true;
  } catch (const std::exception& e) {
    diag::warn("pass.place", "place-lesson-stale", "io").msg("ignoring incompatible placement seed: {}", e.what()).emit();
    return false;
  }
}

std::vector<Bank_plan> find_banks(const Options& o, const Result& macro, const ph::Technology& tech, std::vector<Macro_pose>& movable) {
  // A restored DEF net can start with a sink. Only the mapped driver-first
  // representation is suitable for tracing the shared data inputs.
  const auto& frame = macro.floorplan;
  if (o.unresolved_def_nets || frame.rows.empty()) {
    return {};
  }
  rapidjson::Document q;
  q.Parse(macro.qor.c_str());
  if (!q.IsObject() || (q.HasMember("macro_pdn") && q["macro_pdn"].IsObject() && q["macro_pdn"].HasMember("active") && q["macro_pdn"]["active"].IsTrue())) {
    return {};
  }
  auto channel = o.macro_channel;
  if (q.HasMember("macro_channel") && q["macro_channel"].IsObject() && q["macro_channel"].HasMember("x_um") && q["macro_channel"].HasMember("y_um")) {
    channel = std::pair{q["macro_channel"]["x_um"].GetDouble(), q["macro_channel"]["y_um"].GetDouble()};
  }
  const Clock_chunk_homes chunks(macro.accepted_chunk_plan);
  std::map<std::string, std::string> homes;
  if (chunks.regions.size() > 1) {
    for (const auto& c : frame.components) {
      if (ph::hard_macro(tech.macros.at(c.macro))) {
        homes.emplace(c.name.str(), chunks.member(true, c.name.view()));
      }
    }
  }
  auto plans = bank_plans(o.technology(), frame, resolved_macro_halo(o, tech.sites.at(frame.rows.front().site).height), channel,
                          o.legroute_options.route_layers, &movable, homes, o.fixed_macro_off_track);
  if (!homes.empty()) {
    for (auto& plan : plans) {
      const auto fits = [&](const Macro_pose& pose) {
        const auto& home = homes.at(pose.name);
        const auto& master = tech.macros.at(pose.master);
        const auto x = std::round(pose.x_um * frame.dbu), y = std::round(pose.y_um * frame.dbu);
        return !home.empty()
               && chunk_contains(chunks.regions.at(home), {x, y, x + std::round(master.width * frame.dbu), y + std::round(master.height * frame.dbu)});
      };
      if (!std::ranges::all_of(plan.poses, fits)) {
        plan.poses.clear();
        plan.reason = "bank channel extends outside its assigned chunk";
      }
    }
    std::stable_partition(plans.begin(), plans.end(), [](const auto& p) { return !p.poses.empty(); });
  }
  return plans;
}

V& start_record(const Learn_phase& phase, V& runs, Alloc& a, std::string_view kind, const place_impl::Learn_work& work, const Bank_plan* bank = nullptr) {
  while (runs.Size() >= 8) {
    runs.Erase(runs.Begin());
  }
  runs.PushBack(V(rapidjson::kObjectType), a);
  auto& run = runs[runs.Size() - 1];
  run.AddMember("identity", str(phase.identity, a), a).AddMember("command", str(phase.command, a), a).AddMember("kind", str(std::string(kind), a), a);
  run.AddMember("limit", work.limit, a).AddMember("iterations", phase.iterations, a).AddMember("chunk_limit", phase.trials, a);
  V estimate(rapidjson::kObjectType);
  estimate.AddMember("synthesis", work.synthesis, a).AddMember("placement", work.placement, a).AddMember("trial", work.trial, a);
  estimate.AddMember("percent", phase.work_percent, a).AddMember("explicit_trials", phase.force, a);
  run.AddMember("estimated_work", estimate, a);
  run.AddMember("trials", V(rapidjson::kArrayType), a);
  if (!phase.macro_colors.empty()) {
    V colors(rapidjson::kObjectType);
    for (const auto& [instance, color] : phase.macro_colors) {
      colors.AddMember(str(instance, a), str(color, a), a);
    }
    run.AddMember("colors", colors, a);
  }
  if (bank) {
    run.AddMember("bank_key", str(bank->key, a), a);
    run.AddMember("proposed", channel_metrics(bank->proposed, a), a);
    V members(rapidjson::kArrayType), sources(rapidjson::kArrayType);
    for (const auto& name : bank->banks) {
      members.PushBack(str(name, a), a);
    }
    for (const auto& name : bank->sources) {
      sources.PushBack(str(name, a), a);
    }
    V sinks(rapidjson::kArrayType);
    for (const auto& bit : bank->bits) {
      V pins(rapidjson::kArrayType);
      for (const auto& pin : bit) {
        pins.PushBack(str(ph::connection_label(pin.instance, pin.pin), a), a);
      }
      sinks.PushBack(pins, a);
    }
    run.AddMember("sinks", sinks, a);
    run.AddMember("banks", members, a).AddMember("sources", sources, a).AddMember("bank_reason", str(bank->reason, a), a);
  }
  return run;
}

void measure_timing(const Options& o, const Result& r, Trial& t, const Trial& control, V& record, Alloc& a) {
  const auto timing_start = Clock::now();
  const auto timing = o.arrangement_search_evaluate(r);
  record.AddMember("timing_seconds", elapsed(timing_start), a);
  if (timing.tns && std::isfinite(*timing.tns * timing.time_unit_ps)) {
    t.tns = *timing.tns * timing.time_unit_ps;
    record.AddMember("tns_ps", *t.tns, a);
    if (control.tns) {
      record.AddMember("delta_tns_ps", *t.tns - *control.tns, a);
    }
  }
  if (timing.wns && std::isfinite(*timing.wns * timing.time_unit_ps)) {
    t.slack = *timing.wns * timing.time_unit_ps;
    t.critical_path_ps = timing.critical_path_ps();
    record.AddMember("wns_ps", *t.slack, a);
    if (control.slack) {
      record.AddMember("delta_wns_ps", *t.slack - *control.slack, a);
    }
  }
}

// Site rounding and a failed cut can erase a small transfer. Compare
// actual color seed windows before crediting a proposal with a win.
bool record_allocation(const Trial& control, const Trial& trial, V& record, Alloc& a) {
  if (!control.chunk_plan || !trial.chunk_plan) {
    return false;
  }
  rapidjson::Document base, plan;
  base.Parse(control.chunk_plan->c_str());
  plan.Parse(trial.chunk_plan->c_str());
  std::map<std::string_view, const V*> boxes;
  for (const auto& home : base["chunks"].GetArray()) {
    for (const auto& member : home["members"].GetArray()) {
      boxes.emplace(member["id"].GetString(), &member["box_dbu"]);
    }
  }
  uint64_t changed = 0;
  V shapes(rapidjson::kArrayType);
  for (const auto& chunk : plan["chunks"].GetArray()) {
    uint64_t count = 0;
    for (const auto& member : chunk["members"].GetArray()) {
      if (member["density_source"] != "learned") {
        continue;
      }
      auto it = boxes.find(member["id"].GetString());
      count += it != boxes.end() && *it->second != member["box_dbu"];
    }
    changed += count;
    V box(rapidjson::kObjectType);
    box.AddMember("id", V(chunk["id"], a), a).AddMember("box_dbu", V(chunk["box_dbu"], a), a).AddMember("changed_colors", count, a);
    shapes.PushBack(box, a);
  }
  const auto& com = plan["communication"];
  record.AddMember("chunk_boxes", shapes, a).AddMember("retained_nets", com.HasMember("retained_nets") ? com["retained_nets"].GetUint64() : 0, a);
  return changed > 0;
}

// One short global route by the real capacities, with the repeaters that the long wires will need.
std::vector<double> measure_route(const Options& o, const Result& r, hhds::Graph& source, Trial& t, V& record, Alloc& a, Density_study* study, bool probe) try {
  auto check = o;
  isolate_trial(check);
  check.legroute_options.global_rounds = std::min(check.legroute_options.global_rounds, 2u);
  if (!check.legroute_plan.net_pops || check.legroute_plan.net_pops > check.legroute_plan.route_net_pops) {
    check.legroute_plan.net_pops = check.legroute_plan.route_net_pops;
  }
  check.legroute_rescue_pops = 0;
  check.legroute_options.rescue_pops = 0;
  if (check.plan_global_buffers) {
    check.legroute_options.buffer_drive = global_buffer_drive(check, r.graph ? *r.graph : source, &r.floorplan);
  }
  record.AddMember("net_pops_limit", check.legroute_plan.net_pops, a).AddMember("route_rounds_limit", check.legroute_options.global_rounds, a);
  const auto begin = Clock::now();
  std::vector<int> sampled_colors;
  if (probe && study && study->sample_route) {
    auto& sample = check.legroute_options.density_sample;
    for (size_t i = 0; i < r.floorplan.components.size(); ++i) {
      if (const auto it = study->members.find(r.floorplan.components[i].name); it != study->members.end()) {
        sample.push_back(i);
        sampled_colors.push_back(it->second);
      }
    }
  }
  const auto with_memories = detail::technology_of_memories(r, check);
  const auto plan = frame_verdict_plan(r.floorplan, check, with_memories ? *with_memories : check.technology().lef);
  t.lack = route_lack(plan);
  record["stage"].SetString("global_route");
  rapidjson::Document capacity;
  capacity.Parse(legroute_failure(plan, false, "real").json().c_str());
  record.AddMember("capacity", V(capacity, a), a).AddMember("occupied_gcells", uint64_t(plan.occupied_gcells), a);
  record.AddMember("planned_buffers", uint64_t(plan.buffer_demand.planned), a);
  record.AddMember("room", t.lack->none(), a).AddMember("route_seconds", elapsed(begin), a);
  if (!study || !study->sample_route) {
    return {};
  }
  // Use all signals to compare the actual solves. The local sample only
  // predicts which alternatives merit one of those solves.
  t.pressure = double(plan.overflow_tracks + plan.unrouted) / std::max<size_t>(1, plan.signals);
  record.AddMember("route_pressure", *t.pressure, a);
  if (!probe) {
    return {};
  }
  record.AddMember("sample_cells", uint64_t(sampled_colors.size()), a).AddMember("sample_tiles", uint64_t(plan.sample_tiles), a);
  record.AddMember("sample_detours", uint64_t(plan.sample_detours), a).AddMember("sample_seconds", plan.sample_seconds, a);
  if (sampled_colors.size() != plan.sample_pressure.size() || sampled_colors.empty()) {
    return {};
  }
  std::vector<size_t> counts(study->colors.size());
  std::vector<double> means(study->colors.size());
  for (size_t j = 0; j < sampled_colors.size(); ++j) {
    const double p = plan.sample_pressure[j];
    if (std::isfinite(p) && p >= 0) {
      means[sampled_colors[j]] += p;
      ++counts[sampled_colors[j]];
    }
  }
  const auto groups = study->groups.size();
  const bool covered = study->match_sample(counts, t.name == "control");
  if (groups > study->groups.size()) {
    record.AddMember("excluded_sample_groups", uint64_t(groups - study->groups.size()), a);
  }
  if (!covered) {
    record.AddMember("incomplete_sample", true, a);
    return {};
  }
  for (const auto& group : study->groups) {
    for (int i : group.colors) {
      means[i] /= counts[i];
    }
  }
  return means;
} catch (const std::exception& e) {
  record.AddMember("route_error", str(e.what(), a), a);
  return {};
}

// The options of a trial of the last stage: global placement alone, with every cell where the wires and the density put it.
void prepare_cells(Options& cells, int cap, const std::string& dir) {
  bound(cells, cap, dir);
  quick_solve(cells, cap);
  cells.optimization_pending = true;
  cells.completed_stage = Placement_stage::final;
  cells.handoff_taps = false;
  if (cells.pg != "off" && cells.pg != "none" && cells.core_margin >= 0) {
    // The grid keeps a site and a row free around a generated core. Without them the real placement has another core and drops the start.
    cells.core_margin = std::max(cells.core_margin, 1. / cells.technology().lef.dbu);
  }
  cells.pg = "off";
  cells.pg_channels.clear();
  cells.satlegalize = false;
}

void measure_placement(const Options& cells, int full_iterations, const Result& r, Trial& t, const Trial& control, const Bank_plan* bank, V& record, Alloc& a) {
  t.wire = hpwl(r);
  if (t.wire <= 0) {
    throw std::runtime_error("no placement to measure");
  }
  record["stage"].SetString("placed");
  rapidjson::Document metrics;
  metrics.Parse(r.qor.c_str());
  // Piled cells have short wires. A trial that spreads its cells faster
  // may still lose after the full solve.
  t.settled = cells.iterations >= full_iterations;
  if (metrics.HasMember("gp_overflow") && metrics["gp_overflow"].IsNumber()) {
    const double overflow = metrics["gp_overflow"].GetDouble();
    record.AddMember("gp_overflow", overflow, a);
    t.settled |= overflow <= 2 * cells.stop_overflow;
  }
  record.AddMember("comparable", t.settled, a).AddMember("density_bins", r.gp_bins, a);
  record.AddMember("hpwl_um", t.wire, a).AddMember("delta_hpwl_um", t.wire - control.wire, a);
  if (bank) {
    t.bank = bank->measure(cells.technology().lef, r.floorplan);
    record.AddMember("span_um", t.bank.span_um, a).AddMember("channel", t.bank.channel, a).AddMember("gap_um", t.bank.gap_um, a);
    record.AddMember("demand", t.bank.demand, a).AddMember("tracks", t.bank.tracks, a);
    record.AddMember("access", channel_metrics(t.bank, a), a);
  }
}

// The estimated wire demand of a trial, and for the study of the color densities its share in every color.
std::vector<double> measure_demand(const Options& o, const Result& r, const Density_study* study, Trial& t, V& record, Alloc& a) {
  auto settings = o.area_fit;
  settings.oracle = "rudy";
  std::vector<double> pressure;
  const auto demand = area_fit_route(o.technology().lef, r.floorplan, settings, o.legroute_options.route_layers, study ? &pressure : nullptr);
  record.AddMember("peak_demand", demand.peak, a);
  if (!demand.capacity_valid) {
    return {};
  }
  t.pressure = demand.overflow;
  record.AddMember("demand_overflow", *t.pressure, a);
  return study ? color_pressure(*study, r.floorplan, pressure) : std::vector<double>{};
}

void record_pressure(const Density_study& study, const std::vector<double>& samples, V& record, Alloc& a) {
  if (samples.empty()) {
    throw std::runtime_error("density comparison lacks matching cell measurements");
  }
  V by_color(rapidjson::kObjectType);
  for (const auto& group : study.groups) {
    for (int i : group.colors) {
      by_color.AddMember(str(study.colors[i].id, a), V(samples[i]), a);
    }
  }
  record.AddMember("color_pressure", by_color, a);
}

// The targets of a density experiment, against the reservations of the control.
void apply_density(Options& settings, const Densities& targets, const Trial& control, V& record, Alloc& a) {
  settings.learned_density = targets;
  settings.density_reference = control.chunk_plan;
  V values(rapidjson::kObjectType);
  for (const auto& [id, value] : targets) {
    values.AddMember(str(id, a), V(value), a);
  }
  record.AddMember("density_targets", values, a);
}

void record_targets(const Densities& targets, V& run, Alloc& a) {
  for (auto& entry : run["color_density"].GetArray()) {
    if (auto it = targets.find(entry["id"].GetString()); it != targets.end()) {
      entry.AddMember("target", it->second, a);
    }
  }
}

void record_chunk_trials(const std::string& report, V& run, Alloc& a) {
  if (!fs::is_regular_file(report)) {
    return;
  }
  if (const auto bytes = file_utils::read_file(report)) {
    rapidjson::Document detail;
    detail.Parse(bytes->c_str());
    if (detail.IsObject() && detail.HasMember("chunks")) {
      run.AddMember("chunk_trials", V(detail["chunks"], a), a);
    }
  }
}

// Compare the floorplanner's actual cuts. A target count alone says nothing
// about whether the same logic and memories were kept together.
struct Cut_feedback {
  unsigned homes = 0;
  uint64_t crossings = 0, largest = 0, budget = 0;
  bool family = false;
  explicit Cut_feedback(const Result& result) {
    if (!result.accepted_chunk_plan) {
      return;
    }
    rapidjson::Document plan;
    plan.Parse(result.accepted_chunk_plan->c_str());
    if (!plan.IsObject() || !plan.HasMember("chunks")) {
      return;
    }
    family = plan.HasMember("repeated_scope_candidate");
    homes = plan["chunks"].Size();
    budget = plan["budget_bytes"].GetUint64();
    crossings = plan["communication"]["crossing_nets"].GetUint64();
    for (const auto& home : plan["chunks"].GetArray()) {
      largest = std::max(largest, home["estimated_bytes"].GetUint64());
    }
  }
  bool fits() const { return homes && (!budget || largest <= budget); }
  void record(V& trial, Alloc& a) const {
    trial.AddMember("chunk_count", homes, a).AddMember("crossing_nets", crossings, a).AddMember("largest_chunk_bytes", largest, a);
  }
};

// A placement that somebody has already begun, guided or restricted is not learning's to start.
bool learnable(const hhds::Graph& source, const Options& o) {
  if (!o.learn || o.learn->started || !o.full || o.timing_seed || o.retain_placement || o.analyze_colors_only || o.gui || o.gp_search.enabled
      || o.native_gp_timing || o.area_fit.enabled || !o.chunk_manifest.empty() || o.output_dir.empty() || o.previous || o.keep_floorplan
      || o.placement_area_resume || o.macro_mode != "none" || o.macro_seed != "free" || o.fixed_macro_poses || o.macro_replay_poses || !o.seed_file.empty()
      || !o.macro_seed_state.empty() || !o.macro_start_swap.first.empty() || o.iterations <= 0 || o.macro_magnet.enabled || o.macro_anchor.enabled
      || o.arrangement_search != "auto" || !o.arrangement_search_eval_iterations.empty()) {
    return false;
  }
  return !o.metadata
         || std::ranges::all_of(
             std::array{"livehd.placement.hints", "livehd.placement.state", "livehd.placement.chunk_plan", "livehd.placement.chunk_guidance"},
             [&](const char* key) { return o.metadata->select(key, source.get_name()).empty(); });
}

// What surrounds the trials: no hook, trace or journal takes them for steps of the placement.
struct Exploring {
  Explore_scope scope;
  flow_trace::Stages stages{false};
  flow_trace::Step step{"learn"};
  Learn_watchdog watchdog;
  explicit Exploring(const Options& o) : scope(o) {}
};

// A fresh directory also prevents an old macro_seed.json from making a
// generator that produced nothing look successful.
struct Scratch {
  std::string directory;
  explicit Scratch(const std::string& parent) {
    fs::create_directories(parent);
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(parent, ec)) {
      if (entry.path().filename().string().starts_with(".learn-")) {
        fs::remove_all(entry.path(), ec);  // of a killed run
      }
    }
    directory = parent + "/.learn-XXXXXX";
    if (!::mkdtemp(directory.data())) {
      directory.clear();
      diag::warn("pass.place", "place-learn-scratch", "io").msg("cannot create trial directory in {}", parent).emit();
    }
  }
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;
  ~Scratch() {
    if (!directory.empty()) {
      std::error_code ec;
      fs::remove_all(directory, ec);
    }
  }
};

// What sets a trial of the cells apart. The journal has it, so that a later run can repeat that trial alone.
struct Recipe {
  std::string name = "control";
  int bins = 0;  // the finest density grid
  uint32_t seed = 0;
  Densities densities;

  void apply(Options& o) const {
    o.bin_max = bins;
    o.seed = seed;
  }
  void write(V& record, Alloc& a) const { record.AddMember("finest_bins", bins, a).AddMember("seed", seed, a); }
};

// The trials of `run` that lead to its selected one again: the reservations of a density experiment start from those of the control.
std::vector<Recipe> repeat(const V* run) {
  std::vector<Recipe> result;
  if (!run || !run->HasMember("kind") || (*run)["kind"] != "cells") {
    return result;
  }
  const auto densities = density_targets(*run);
  for (const auto& trial : (*run)["trials"].GetArray()) {
    if (!trial.IsObject() || !trial.HasMember("name") || (trial["name"] != (*run)["selected"] && (!densities || densities->empty() || !result.empty()))) {
      continue;
    }
    if (!trial.HasMember("finest_bins") || !trial["finest_bins"].IsInt() || trial["finest_bins"].GetInt() < 1 || !trial.HasMember("seed")
        || !trial["seed"].IsUint()) {
      return {};
    }
    result.push_back({trial["name"].GetString(), trial["finest_bins"].GetInt(), trial["seed"].GetUint(), {}});
    if (trial["name"] == (*run)["selected"]) {
      result.back().densities = *densities;
      return result;
    }
  }
  return {};
}

// What became of the start that the last run in the journal selected.
void record_outcome(Learn_phase& phase, const std::function<void(V&, Alloc&)>& fill) {
  if (phase.journal.empty()) {
    return;
  }
  rapidjson::Document doc;
  doc.Parse<rapidjson::kParseFullPrecisionFlag>(phase.journal.c_str());
  auto& a = doc.GetAllocator();
  auto& runs = doc["runs"];
  V out(rapidjson::kObjectType);
  fill(out, a);
  out.AddMember("candidate", str(phase.selected, a), a);
  runs[runs.Size() - 1].AddMember("outcome", out, a);
  save(phase, doc);
}

}  // namespace

void place_impl::limit_probe(Options& trial, const Options& source, int cap) {
  if (source.completed_stage == Placement_stage::macro) {
    cap = macro_cap(source, cap);
  }
  trial.iterations = std::min(source.iterations, cap);
  trial.io_iterations = std::min(source.io_iterations, cap);
  trial.schedule_iterations = std::min(source.schedule_iterations, cap);
  trial.fp_iterations = std::min(source.fp_iterations, cap);
  trial.min_iterations = std::min(source.min_iterations, trial.iterations);
}

place_impl::Learn_work place_impl::estimate_learning(const Options& o, const Learn_phase& phase, bool macros) {
  // All candidates place the same design, so the number of cells cancels.
  // Price a fresh mapping conservatively at one ordinary quick solve. Setting
  // a deeper trial cap must not increase the credit for synthesis.
  const unsigned synthesis = phase.synthesis ? Learn_phase::quick_iterations : 0;
  const int cells = macros && o.final_iterations > 0 ? o.final_iterations : o.iterations;
  const int floorplan = o.fp_place ? o.fp_iterations : 0;
  const int coarse = macros ? o.iterations : 0;
  const unsigned placement = cells + floorplan + coarse + o.io_iterations;
  // Charge a complete comparison before admitting the next one. The IO
  // prototype is shared. Routing the production design earns no credit.
  const unsigned trial
      = std::max(1, std::min(cells, phase.iterations) + std::min(floorplan, phase.iterations) + std::min(coarse, macro_cap(o, phase.iterations)));
  const double slots = (synthesis + placement) * (phase.work_percent / 100.) / trial;
  const unsigned limit = phase.force ? phase.trials : static_cast<unsigned>(std::clamp(std::ceil(slots), 1., double(std::numeric_limits<unsigned>::max())));
  return {synthesis, placement, trial, limit};
}

bool Learn_phase::deepen(size_t components, size_t macros, size_t pairs) {
  // A large bank with at least half of all macro pairs connected by
  // dataflow needs time for its cells to spread before comparing seeds.
  if (!automatic_iterations || components < large_frame || macros < min_bank || pairs * 4 < macros * (macros - 1)) {
    return false;
  }
  affinity_macros = macros;
  affinity_pairs = pairs;
  iterations = deep_iterations;
  return true;
}

void Learn_phase::stopped(std::string_view reason) {
  if (std::exchange(pending, false)) {
    record_outcome(*this, [&](V& out, Alloc& a) { out.AddMember("stopped", str(std::string(reason), a), a); });
  }
}

void Learn_phase::observe(const Result& placed, const ph::Technology& tech) {
  pending = false;
  rapidjson::Document q;
  q.Parse(placed.qor.c_str());
  if (!q.IsObject() || !q.HasMember("hpwl_um")) {
    return;
  }
  record_outcome(*this, [&](V& out, Alloc& a) {
    for (auto key : {"hpwl_um", "die_area_um2", "cells_legalized", "legal"}) {
      if (q.HasMember(key)) {
        out.AddMember(str(key, a), V(q[key], a), a);
      }
    }
    if (q.HasMember("global_route") && q["global_route"].IsObject()) {
      const auto& measured = q["global_route"];
      V summary(rapidjson::kObjectType);
      for (auto key : {"wns_ps", "tns_ps", "hold_wns_ps", "verdict", "capacity", "reason", "congestion_is_estimate"}) {
        if (measured.HasMember(key)) {
          summary.AddMember(str(key, a), V(measured[key], a), a);
        }
      }
      out.AddMember("global_route", summary, a);
    }
    if (auto actual = poses(tech, placed.floorplan, false); !actual.empty()) {
      out.AddMember("macros", positions(actual, a), a);
    }
  });
}

// The last solve of the cells comes after a quick solve of them in which a router finds room. Every trial is such a solve. Most designs need
// one. Another follows only while none before it has room.
bool place_impl::learn_start(hhds::Graph& source, Options& o, Macro_stage* macro) {
  if (!learnable(source, o) || (!macro && ((!o.final_cells && !o.cell_stage) || o.restart_seed))) {
    return false;
  }
  auto& phase = *o.learn;
  if (phase.restore) {
    phase.started = phase.reused = true;
    install_seed(o, phase);
    if (!phase.seed) {
      return false;  // the first run took the ordinary flow
    }
    after_quick_solve(o);
    return true;
  }
  if (!phase.force && !phase.refresh && o.iterations < 40) {
    return false;
  }
  const auto start = Clock::now();
  auto doc = history(phase);
  auto& runs = doc["runs"];
  auto& a = doc.GetAllocator();
  auto [prior_density, prior, preferred, failures] = recall(phase, runs);
  auto recipes = repeat(prior);
  const bool reuse = !recipes.empty();
  const int cap = reuse ? (*prior)["iterations"].GetInt() : phase.iterations;
  // The chunks compared as many starts as the recorded run allowed.
  const auto chunk_key = reuse && prior->HasMember("chunk_limit") ? "chunk_limit" : "limit";
  const unsigned chunk_trials = reuse && prior->HasMember(chunk_key) && (*prior)[chunk_key].IsUint() ? (*prior)[chunk_key].GetUint() : phase.trials;
  const int bins = std::min(o.bin_max, quick_bins(std::min(o.iterations, cap)));
  if (!reuse) {
    recipes.push_back({"control", bins, o.seed, {}});
  }
  const Scratch scratch(o.output_dir);
  if (scratch.directory.empty()) {
    return false;
  }
  // An explicit density experiment compares its trials whether or not the control has room.
  const bool experiment = phase.color_density == "local" || phase.color_density == "replan" || phase.color_density == "sample";
  const auto study = o.fp_chunks && phase.color_density != "off" ? std::make_shared<Density_study>() : nullptr;
  if (study) {
    if (reuse) {
      study->initial = initial_densities(*prior);
    } else {
      study->prior = prior_density;
    }
    study->in_reservations = experiment;
    study->sample_route = phase.color_density == "sample" && o.legroute;
  }
  const auto work = estimate_learning(o, phase, false);
  auto& run = start_record(phase, runs, a, "cells", work);
  const auto keep_journal = [&] {
    if (!reuse) {
      save(phase, doc);
    }
  };
  // The macro stage itself is the first trial of a design with fixed macros. It belongs to the placement, with every callback, and what it
  // throws is the caller's.
  std::optional<Exploring> exploring;
  if (!macro) {
    exploring.emplace(o);
  }
  struct Start {
    std::unique_ptr<hhds::GraphLibrary> library = std::make_unique<hhds::GraphLibrary>();
    Result placed;  // points into the library
  } kept;
  std::vector<Trial> trials;
  size_t best = 0;
  const double margin = o.arrangement_search_margin_pct / 100;
  double slack_margin = 0;  // ps, of the critical path of the first trial
  for (size_t next = 0; next < recipes.size() && (reuse || next < work.limit); ++next) {
    auto recipe = recipes[next];
    if (next && !reuse) {
      if (!trials[best].improvable() && !(experiment && !recipe.densities.empty())) {
        break;
      }
      // It changes the best trial so far.
      recipe.bins = std::max(recipe.bins, recipes[best].bins);
      if (recipe.densities.empty()) {
        recipe.densities = recipes[best].densities;
      }
      recipes[next] = recipe;
    }
    const bool density = !recipe.densities.empty();
    const auto begin = Clock::now();
    const bool stage = macro && !next;
    trials.push_back({recipe.name});
    auto& t = trials.back();
    recall_failure(failures, t);
    run["trials"].PushBack(V(rapidjson::kObjectType), a);
    auto& record = run["trials"][run["trials"].Size() - 1];
    record.AddMember("name", str(recipe.name, a), a).AddMember("stage", "started", a);
    recipe.write(record, a);
    auto settings = o;
    const auto dir = stage ? o.output_dir : scratch.directory + "/" + recipe.name;
    if (stage) {
      quick_solve(settings, cap);
    } else {
      exploring->watchdog.stage(std::format("trial {}/{} ({})", next + 1, work.limit, recipe.name));
      keep_journal();
      if (macro) {
        bound(settings, cap, dir);
        quick_solve(settings, cap);
      } else {
        prepare_cells(settings, cap, dir);
        if (!experiment) {
          settings.arrangement_search_evaluate = {};  // nothing compares the timing of these trials
        }
      }
    }
    recipe.apply(settings);
    settings.density_study = study;
    settings.chunk_learn_trials = chunk_trials;
    Start current;
    const auto solve = [&] {
      bool notify = false;
      record.AddMember("gp_limit", settings.iterations, a);
      current.placed = macro ? macro->solve(*current.library, settings) : place_single_frame(source, *current.library, settings, {}, notify);
      record.AddMember("cell_seconds", elapsed(begin), a);
    };
    if (stage) {
      solve();
      exploring.emplace(o);
    }
    try {
      if (!stage) {
        if (density) {
          apply_density(settings, recipe.densities, trials.front(), record, a);
        }
        solve();
      }
      const auto& placed = current.placed;
      measure_placement(settings, o.iterations, placed, t, trials.front(), nullptr, record, a);
      t.chunk_plan = placed.accepted_chunk_plan;
      if (density && !record_allocation(trials.front(), t, record, a)) {
        throw std::runtime_error("density transfer left all color seed windows unchanged");
      }
      if (experiment && o.arrangement_search_evaluate && placed.parasitics) {
        measure_timing(o, placed, t, trials.front(), record, a);
      }
      std::vector<double> samples;
      if (!reuse && o.legroute) {
        exploring->watchdog.stage("global routing " + recipe.name);
        samples = measure_route(o, placed, source, t, record, a, study.get(), !next || density);
      }
      const bool sample = !reuse && study && !study->groups.empty() && (next ? density : experiment || t.lacks_room());
      if (sample && !study->sample_route) {
        samples = measure_demand(o, placed, study.get(), t, record, a);
      }
      if (sample && density) {
        record_pressure(*study, samples, record, a);
      }
      t.ready = true;
      if (!next && !reuse) {
        // What else may make room: a density grid that sees narrower gaps, which helps most, other densities for the colors, and another seed
        // for the places of the fillers. An explicit density experiment goes first.
        std::vector<Recipe> others;
        if (!samples.empty()) {
          for (const auto& [name, densities] : density_choices(*study, samples, prior_density, phase.color_density, run, a)) {
            others.push_back({name, bins, o.seed, densities});
          }
        }
        if (o.bin_max > bins && placed.gp_bins == bins) {
          others.insert(experiment ? others.end() : others.begin(), {"fine", std::min(o.bin_max, 2 * bins), o.seed, {}});
        }
        if (phase.repeat_seed && placed.gp_fillers) {
          others.push_back({"reseed", bins, o.seed + 1, {}});
        }
        recipes.insert(recipes.end(), others.begin(), others.end());
      }
    } catch (const std::exception& e) {
      record.AddMember("error", str(e.what(), a), a);
    }
    if (!next) {
      record_chunk_trials(dir + "/chunk_refinement.json", run, a);
    }
    record.AddMember("seconds", elapsed(begin), a);
    slack_margin = o.arrangement_search_margin.ps(trials.front().critical_path_ps);
    if (!next || improves(t, trials[best], o, margin, slack_margin) || (reuse && t.ready)) {
      best = next;
      std::swap(kept, current);
    }
    keep_journal();
    if (!trials.front().ready) {
      break;
    }
  }
  const auto& selected = trials[best];
  phase.started = true;
  phase.selected = selected.name;
  phase.attempted = trials.size();
  phase.reused = reuse;
  if (!macro && !selected.ready) {
    diag::warn("pass.place", "place-learn-control", "progress").msg("skipping an unusable trial placement").emit();
    return false;
  }
  if (selected.lacks_room()) {
    diag::warn("pass.place", "place-learn-room", "unsupported")
        .msg(
            "none of {} trial placements has room for its wires and cells; the placement goes on with the best one ({}), which lacks {} tracks and space in {} gcells{}",
            trials.size(), selected.name, selected.lack ? selected.lack->tracks : 0, selected.lack ? selected.lack->gcells : 0,
            selected.failed || selected.doubtful ? ", and an earlier run failed from it" : "")
        .hint("a larger core, a lower density target or wider channels between the macros give it more room")
        .emit();
  }
  if (macro) {
    if (best) {
      promote_arrangement(o.output_dir, scratch.directory + "/" + selected.name, scratch.directory + "/control");
    }
    macro->library = std::move(kept.library);
    macro->placed = std::move(kept.placed);
  } else {
    phase.seed = capture_seed(o, kept.placed.floorplan, {}, true);
    phase.chunk_plan = selected.chunk_plan;
    phase.density_targets = recipes[best].densities;
    if (study) {
      phase.density_targets.insert(study->initial.begin(), study->initial.end());
    }
    install_seed(o, phase);
    after_quick_solve(o);
    run.AddMember("seed_components", uint64_t(phase.seed->components.size()), a).AddMember("fixed_ios", uint64_t(phase.seed->terminals.size()), a);
  }
  if (!reuse && study) {
    record_initial(*study, run, a);
  }
  if (!reuse && !recipes[best].densities.empty()) {
    record_targets(recipes[best].densities, run, a);
  }
  run.AddMember("selected", str(phase.selected, a), a).AddMember("seconds", elapsed(start), a);
  phase.pending = !reuse;
  keep_journal();
  diag::stat("pass.place", "place-learn", "progress")
      .msg("placement learning: {} trials in {:.2f} s, the cells start from {}", trials.size(), elapsed(start), phase.selected)
      .emit();
  return true;
}

// The arrangement of movable macros. Each trial solves the macro stage and then the cells around its macros. The production macro stage starts
// from the macros, flops and pins of the best one.
bool place_impl::learn_macros(hhds::Graph& source, Options& o, const Final_input& final_input) {
  if (!learnable(source, o) || o.restart_seed) {
    return false;
  }
  auto& phase = *o.learn;
  const auto start = Clock::now();
  const auto& tech = o.technology().lef;
  if (phase.restore) {
    phase.started = phase.reused = true;
    install_seed(o, phase);
    return phase.seed != nullptr;  // Without a seed the first run took the ordinary flow.
  }
  auto doc = history(phase);
  auto& runs = doc["runs"];
  auto& a = doc.GetAllocator();
  const auto [prior_density, prior, preferred, failures] = recall(phase, runs);
  if (prior && prior->HasMember("seed_def") && (*prior)["seed_def"].IsString() && recall_seed(o, phase, *prior)) {
    phase.started = phase.reused = true;
    return true;
  }
  if (!phase.force && !phase.refresh && o.iterations < 40) {
    return false;
  }
  const Scratch scratch(o.output_dir);
  if (scratch.directory.empty()) {
    return false;
  }
  const auto& root = scratch.directory;
  Exploring exploring(o);
  auto& watchdog = exploring.watchdog;
  hhds::GraphLibrary control_library;
  const bool study_density = o.fp_chunks && phase.color_density != "off" && !phase.generators_only;
  auto study = study_density ? std::make_shared<Density_study>() : nullptr;
  if (study) {
    study->prior = prior_density;
    study->in_reservations = true;
    study->sample_route = phase.color_density == "sample" && o.legroute;
  }
  Density_choices density_trials;
  std::optional<Result> macro;
  double control_seconds = 0;
  {
    const auto begin = Clock::now();
    auto settings = o;
    bound(settings, phase.iterations, root + "/control");
    settings.learn = o.learn;  // collect macro colors from the bounded control
    settings.chunk_learn_trials = phase.trials;
    settings.density_study = study;
    watchdog.stage("preparing free macro control");
    try {
      bool notify = false;
      macro = place_single_frame(source, control_library, settings, {}, notify, phase.automatic_iterations ? &o : nullptr);
      control_seconds = elapsed(begin);
    } catch (const std::exception& e) {
      diag::warn("pass.place", "place-learn-control", "progress").msg("skipping unusable macro trial: {}", e.what()).emit();
      phase.started = true;
      phase.selected = "control";
      return false;  // Nothing was compared. The caller may still search arrangements.
    }
  }
  const auto free_poses = poses(tech, macro->floorplan, true);
  if (free_poses.empty()) {
    return false;
  }
  const auto size = macro->floorplan.components.size();
  const bool assess_cuts = o.fp_chunks && o.chunk_auto_scopes && !o.chunk_target && !phase.generators_only && size >= Learn_phase::large_frame;
  const auto control_cut = assess_cuts ? std::optional(Cut_feedback(*macro)) : std::nullopt;
  const bool hierarchy = control_cut && control_cut->family && control_cut->homes == 1 && control_cut->fits();
  if (!hierarchy && !phase.macro_comparison && (!study || study->groups.empty())) {
    phase.started = true;
    phase.selected = "control";
    return false;
  }
  const int macro_limit = macro_cap(o, phase.iterations);
  std::vector<std::string> names{"control"};
  std::vector<Bank_plan> plans;
  std::vector<Macro_pose> movable;
  if (hierarchy) {
    names.emplace_back("hierarchy");
  }
  if (phase.macro_comparison && !phase.generators_only) {
    names.emplace_back("fixed");
    if (free_poses.size() >= Learn_phase::min_bank) {
      plans = find_banks(o, *macro, tech, movable);
      std::stable_partition(plans.begin(), plans.end(), [&](const auto& p) { return !p.poses.empty() && preferred.contains(p.key); });
      if (!plans.empty() && !plans.front().poses.empty()) {
        names.emplace_back("bank");
      }
      if (!movable.empty()) {
        names.emplace_back("bank-movable");
      }
    }
  }
  if (phase.macro_comparison && (free_poses.size() > 1 || phase.generators_only)) {
    for (const auto& name : o.arrangement_search_candidates) {
      if (std::ranges::find(names, name) == names.end()) {
        names.push_back(name);
      }
    }
  }
  if (names.size() < 2 && (!study_density || size < 2 * density_min_cells)) {
    return false;
  }
  phase.started = true;
  phase.selected = "control";
  const auto* bank = plans.empty() ? nullptr : &plans.front();
  const bool fixed_bank = bank && !bank->poses.empty();
  const auto estimate = estimate_learning(o, phase, true);
  const unsigned limit = estimate.limit;
  // If the bank has no distinct movable start, measure cell seed noise.
  if (limit >= 4 && phase.repeat_seed && fixed_bank && movable.empty()) {
    names.insert(names.begin() + 3 + hierarchy, "repeat");
  }
  // A movable start compares directly to the free control. The fixed
  // channel proposal also needs its matched fixed replay.
  if (limit == 2 && names.size() > 2 && names[1] == "fixed") {
    if (!movable.empty()) {
      std::iter_swap(names.begin() + 1, std::ranges::find(names, "bank-movable"));
    } else if (!fixed_bank) {
      std::swap(names[1], names[2]);
    }
  }
  const auto candidate = [&](const std::string& name) {
    auto trial = o;
    bound(trial, phase.iterations, root + "/" + name);
    trial.density_study = study;
    trial.chunk_learn_trials = phase.trials;
    if (name == "fixed" || name == "bank") {
      trial.macro_replay_poses = std::make_shared<const std::vector<Macro_pose>>(name == "fixed" ? free_poses : bank->poses);
    } else {
      if (name == "hierarchy") {
        trial.chunk_repeated_scopes = true;
      } else if (!density_trials.contains(name)) {
        trial.macro_seed = name;
      }
      if (name == "bank-movable") {
        trial.macro_replay_poses = std::make_shared<const std::vector<Macro_pose>>(movable);
      }
    }
    return trial;
  };
  auto& run = start_record(phase, runs, a, "macros", estimate, bank);
  if (phase.affinity_macros) {
    run.AddMember("depth_reason", "macro_affinity", a)
        .AddMember("affinity_macros", uint64_t(phase.affinity_macros), a)
        .AddMember("affinity_pairs", uint64_t(phase.affinity_pairs), a);
  }
  std::vector<Trial> trials;
  double margin = o.arrangement_search_margin_pct / 100, slack_margin = 0;
  // Density proposals depend on the control measurement. Only the prefix
  // before their insertion point is known while that control is in flight.
  const size_t bank_slots = fixed_bank ? 2 : (movable.empty() ? 0 : 1);
  const size_t density_slot = std::min(names.size(), 1 + size_t(hierarchy) + (phase.color_density == "auto" ? bank_slots : 0));
  struct Probe {
    std::unique_ptr<hhds::GraphLibrary> macro_library;
    std::optional<Result> arrangement;
    hhds::GraphLibrary scratch;
    std::optional<Result> placement;
    hhds::Graph* input = nullptr;  // what the cells were placed from
    Options cells;
    int full_iterations = 0;
    std::shared_ptr<const std::string> chunk_plan;
    double seconds = 0;
    std::exception_ptr error;
  };
  auto& jobs = Job_manager::global();
  const auto nodes = std::max<uint64_t>(1, size);
  const auto predicted = jobs.stats()[static_cast<unsigned>(Job_class::place_explore)].predicted_bytes(nodes);
  const auto probe_bytes = std::max(predicted, process_rss(::getpid()));
  size_t peak_batch = 1;
  while (trials.size() < std::min<size_t>(names.size(), limit)) {
    const size_t next = trials.size();
    size_t end = std::min<size_t>(names.size(), limit);
    if (!next && study && !study->groups.empty()) {
      end = std::min(end, density_slot);
    }
    // A repeated macro handoff rewrites the control's fixed.def.
    if (!next) {
      end = std::min<size_t>(end, std::ranges::find(names, "repeat") - names.begin());
    }
    std::vector<Job_slot> slots;
    if (!o.fp_place && !o.chunk_require_fit && o.threads == 1) {
      slots = jobs.try_batch(Job_class::place_explore, std::min<size_t>(end - next, jobs.ceiling()), nodes, probe_bytes, 0);
    }
    const size_t count = std::max<size_t>(1, slots.size());
    peak_batch = std::max(peak_batch, count);
    std::vector<Probe> batch(count);
    auto& records = run["trials"];
    for (size_t i = next; i < next + count; ++i) {
      V record(rapidjson::kObjectType);
      record.AddMember("name", str(names[i], a), a).AddMember("stage", "started", a);
      records.PushBack(record, a);
    }
    save(phase, doc);
    const auto label_for = [&](size_t i) { return std::format("trial {}/{} ({}) ", i + 1, limit, names[i]); };
    // HHDS may fill traversal caches while flattening. Serialize that prefix,
    // journal writes and handoffs. Only a private frame runs without the lock.
    std::mutex owner;
    const auto solve = [&](size_t k) {
      auto& work = batch[k];
      const size_t i = next + k;
      const auto& name = names[i];
      const auto label = label_for(i);
      const auto dir = root + "/" + name;
      const auto begin = Clock::now();
      const auto preparation = name == "control" ? control_seconds : 0.;
      std::unique_lock lock(owner);
      auto& record = records[static_cast<unsigned>(i)];
      const auto place_frame = [&](hhds::Graph& graph, hhds::GraphLibrary& library, Options& settings) {
        // A placement fills an empty study. Trials that run together must not share that one.
        if (settings.density_study && settings.density_study->colors.empty()) {
          settings.density_study = std::make_shared<Density_study>(*settings.density_study);
        }
        bool notify = false;
        auto result = place_single_frame(graph, library, settings, [&] { lock.unlock(); }, notify);
        if (!lock.owns_lock()) {
          lock.lock();
        }
        return result;
      };
      watchdog.stage(label + "preparing handoff");
      try {
        auto* handoff = &*macro;
        const bool density = density_trials.contains(name);
        if (name != "control" && name != "repeat") {
          work.macro_library = std::make_unique<hhds::GraphLibrary>();
          auto settings = candidate(name);
          if (density) {
            apply_density(settings, density_trials.at(name), trials.front(), record, a);
          }
          if (settings.macro_replay_poses) {
            record.AddMember("requested", positions(*settings.macro_replay_poses, a), a);
            save(phase, doc);
          }
          work.arrangement = place_frame(source, *work.macro_library, settings);
          handoff = &*work.arrangement;
          if ((!density && name != "hierarchy" && !fs::is_regular_file(dir + "/macro_seed.json")) || handoff->floorplan.die != macro->floorplan.die) {
            throw std::runtime_error("incompatible macro handoff");
          }
        }
        if (control_cut) {
          const auto cut = handoff == &*macro ? *control_cut : Cut_feedback(*handoff);
          cut.record(record, a);
          if (name == "hierarchy" && (!cut.fits() || cut.homes <= control_cut->homes)) {
            throw std::runtime_error("no finer hierarchy plan fits the worker budget");
          }
        }
        record["stage"].SetString("macro");
        record.AddMember("macro_seconds", preparation + elapsed(begin), a).AddMember("macro_gp_limit", std::min(o.iterations, macro_limit), a);
        if (handoff->macro_gp_timing) {
          const auto& timing = handoff->macro_gp_timing->timing;
          if (timing.wns && std::isfinite(*timing.wns * timing.time_unit_ps)) {
            record.AddMember("handoff_wns_ps", *timing.wns * timing.time_unit_ps, a);
          }
        }
        record.AddMember("macros", positions(poses(tech, handoff->floorplan, false), a), a).AddMember("handoff_hpwl_um", hpwl(*handoff), a);
        save(phase, doc);
        auto copy = *handoff;
        int fixed = 0;
        auto& cells = work.cells;
        cells = final_input(copy, root + "/" + (name == "repeat" ? "control" : name), fixed);
        if (name == "repeat") {
          ++cells.seed;
        }
        work.full_iterations = cells.iterations;
        prepare_cells(cells, phase.iterations, dir + "/cells");
        record.AddMember("seed", cells.seed, a).AddMember("gp_limit", cells.iterations, a);
        watchdog.stage(label + std::format("cell placement, GP limit {}", cells.iterations));
        const auto cell_start = Clock::now();
        work.input = handoff->fp_resized_cells || handoff->fp_repair_edits ? handoff->graph.get() : &source;
        work.chunk_plan = handoff->accepted_chunk_plan;
        work.placement = place_frame(*work.input, work.scratch, cells);
        record.AddMember("cell_seconds", elapsed(cell_start), a);
      } catch (const std::exception&) {
        work.error = std::current_exception();
      }
      work.seconds = preparation + elapsed(begin);
    };
    if (slots.empty()) {
      solve(0);
    } else {
      run_workers(count, [&](size_t k) {
        slots[k].attach();
        solve(k);
        slots[k].detach();
      });
      slots.clear();
    }
    // The timing engine, pressure feedback, router, margins and ranking all
    // see the original plan order, independent of worker completion order.
    for (size_t k = 0; k < count; ++k) {
      auto& work = batch[k];
      const auto begin = Clock::now();
      const auto name = names[next + k];
      const auto label = label_for(next + k);
      const bool density = density_trials.contains(name);
      auto& record = run["trials"][static_cast<unsigned>(next + k)];
      trials.push_back({name});
      auto& t = trials.back();
      recall_failure(failures, t);
      try {
        if (work.error) {
          std::rethrow_exception(work.error);
        }
        const auto& r = *work.placement;
        measure_placement(work.cells, work.full_iterations, r, t, trials.front(), bank, record, a);
        save(phase, doc);
        if (o.arrangement_search_evaluate && r.parasitics) {
          watchdog.stage(label + "timing");
          measure_timing(o, r, t, trials.front(), record, a);
        }
        if (name != "repeat") {
          t.seed = capture_seed(o, r.floorplan, free_poses, false);
          t.chunk_plan = work.chunk_plan;
        }
        if (density && !record_allocation(trials.front(), t, record, a)) {
          throw std::runtime_error("density transfer left all color seed windows unchanged");
        }
        const bool sample = study && (name == "control" || density) && !study->groups.empty();
        std::vector<double> samples;
        if (o.legroute && name != "repeat") {
          watchdog.stage(label + "global routing");
          samples = measure_route(work.cells, r, *work.input, t, record, a, study.get(), sample);
        }
        if (o.legroute || sample || trials.front().pressure) {
          watchdog.stage(label + "routing demand");
          if (!study || !study->sample_route) {
            samples = measure_demand(o, r, sample ? study.get() : nullptr, t, record, a);
          }
          if (density) {
            record_pressure(*study, samples, record, a);
          } else if (!samples.empty()) {
            density_trials = density_choices(*study, samples, prior_density, phase.color_density, run, a);
            // Keep a bank experiment and its required controls together.
            size_t slot = density_slot;
            for (const auto* experiment : {"color-density", "chunk-density"}) {
              if (density_trials.contains(experiment) && slot < limit) {
                names.insert(names.begin() + slot++, experiment);
              }
            }
          }
        }
        t.ready = true;
        if (name == "repeat") {
          margin = std::max(margin, std::abs(t.wire / trials.front().wire - 1));
          if (t.slack && trials.front().slack) {
            slack_margin = std::max(slack_margin, std::abs(*t.slack - *trials.front().slack));
          }
        }
      } catch (const std::exception& e) {
        record.AddMember("error", str(e.what(), a), a);
      }
      if (name == "control") {
        record_chunk_trials(root + "/control/chunk_refinement.json", run, a);
      }
      record.AddMember("seconds", work.seconds + elapsed(begin), a);
      const bool usable = trials.front().ready;
      while (!usable && run["trials"].Size() > trials.size()) {
        run["trials"].PopBack();
      }
      save(phase, doc);
      if (!usable) {
        break;
      }
    }
    if (!trials.front().ready) {
      break;
    }
  }
  run.AddMember("peak_batch", uint64_t(peak_batch), a);
  // Unsettled solves cannot win. Report joint early improvement as a
  // diagnostic for a longer experiment, never as a routing verdict.
  const auto& control = trials.front();
  for (const auto& t : trials) {
    if (t.name != "repeat" && t.ready && control.ready && !(control.settled && t.settled) && t.slack && control.slack && *t.slack > *control.slack
        && t.wire < control.wire && t.pressure && control.pressure && *t.pressure <= *control.pressure) {
      run.AddMember("extension_candidate", str(t.name, a), a);
      break;
    }
  }
  study.reset();
  slack_margin = std::max(slack_margin, o.arrangement_search_margin.ps(trials.front().critical_path_ps));
  // Wait for the repeat to establish both noise margins. The fixed bank must
  // also beat the matched fixed replay at the common placement/demand depth.
  size_t best = 0;
  const auto fixed_replay = std::ranges::find(trials, "fixed", &Trial::name);
  for (size_t i = 1; i < trials.size(); ++i) {
    const auto& t = trials[i];
    if (t.name != "repeat" && improves(t, trials.front(), o, margin, slack_margin)
        && (t.name != "bank" || (fixed_replay != trials.end() && improves(t, *fixed_replay, o, margin, slack_margin)))
        && (!best || improves(t, trials[best], o, 0, 0))) {
      best = i;
    }
  }
  const auto& selected = trials[best];
  phase.selected = selected.name;
  phase.attempted = trials.size();
  if (selected.ready && selected.seed) {
    phase.seed = selected.seed;
    phase.chunk_plan = selected.chunk_plan;
    if (density_trials.contains(selected.name)) {
      phase.density_targets = density_trials.at(selected.name);
      record_targets(phase.density_targets, run, a);
    }
    if (study) {
      phase.density_targets.insert(study->initial.begin(), study->initial.end());
      record_initial(*study, run, a);
    }
    install_seed(o, phase);
    run.AddMember("seed_components", uint64_t(phase.seed->components.size()), a).AddMember("fixed_ios", uint64_t(phase.seed->terminals.size()), a);
    if (!phase.file.empty()) {
      std::ostringstream def;
      ph::write_def(*phase.seed, def);
      run.AddMember("seed_def", str(def.str(), a), a);
      if (phase.chunk_plan) {
        rapidjson::Document plan;
        plan.Parse(phase.chunk_plan->c_str());
        if (plan.IsObject() && plan.HasMember("chunks") && plan["chunks"].IsArray() && plan["chunks"].Size() > 1) {
          run.AddMember("chunk_plan", str(*phase.chunk_plan, a), a);
        }
      }
    }
  }
  run.AddMember("selected", str(phase.selected, a), a)
      .AddMember("seconds", elapsed(start), a)
      .AddMember("wire_margin", margin, a)
      .AddMember("slack_margin_ps", slack_margin, a);
  // A small budget can fund just the control. Its production route is
  // evidence for the next comparison even if no challenger finished.
  phase.pending = selected.ready && selected.seed;
  save(phase, doc);
  diag::stat("pass.place", "place-learn", "progress")
      .msg("placement learning: {} trials in {:.2f} s, selected {}", trials.size(), elapsed(start), phase.selected)
      .emit();
  return trials.front().ready;  // An unusable control leaves the ordinary flow, including its arrangement search.
}
}  // namespace livehd::placement
