// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <condition_variable>
#include <mutex>
#include <thread>

#include "bank_plan.hpp"
#include "core/job_manager.hpp"
#include "core/worker_pool.hpp"
#include "place_internal.hpp"
#include "work_budget.hpp"

namespace livehd::placement {
// The physical member index belongs to a single control. A local key has
// no coordinates, graph-local IDs, or dependence on unrelated colors.
void place_impl::Density_study::collect(const View& v, const Options& options, const Chunk_model& model, const Chunk_plan& plan, std::span<const int> owner) {
  const auto& d = v.design;
  const auto field = [](uint64_t h, std::string_view part) { return hash_text(part, hash_util::combine64(h, part.size())); };
  const auto tech = hash_text(std::format("color-density-v2:{}:{}:{}:{}:{}", options.technology().content_hash, options.legroute_options.route_layers,
                                          options.chunk_route_layers, options.route_layer_adjustment, options.density));
  colors.resize(model.objects.size());
  keys.resize(colors.size());
  for (size_t i = 0; i < colors.size(); ++i) {
    const auto& obj = model.objects[i];
    if (!obj.macro && !obj.fixed && obj.id != "__ties" && obj.area > 0) {
      colors[i] = {obj.id, plan.chunks.at(plan.home[i]).id, obj.cells, obj.area, plan.density[i]};
      keys[i] = field(tech, obj.id);
    }
  }
  members.reserve(v.cells.size());
  for (size_t i = 0; i < owner.size(); ++i) {
    const int index = owner[i];
    if (index < 0 || !colors[index].cells) {
      continue;
    }
    const auto& c = v.cells[i];
    members.emplace(c.name, index);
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
      if (node < owner.size() && owner[node] >= 0) {
        auto& key = keys[owner[node]];
        key = hash_util::combine64(key, net);
      }
    }
  }
  groups = density_groups(colors, model.shared_nets());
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

struct Trial {
  std::string name;
  double wire = 0;
  std::optional<double> slack, tns, pressure;
  bool settled = false;
  std::optional<Legroute_failure> route;
  std::optional<ph::Floorplan> route_frame;
  std::shared_ptr<const ph::Floorplan> seed;
  std::shared_ptr<const std::string> chunk_plan;
  Bank_metrics bank;
  bool ready = false;
};

// One common comparison depth. A short maze search is evidence of pressure,
// never a routing verdict. Setup deficit and whole-design wire guard a local win.
bool improves(const Trial& t, const Trial& base, const Options& o, double wire_margin, double slack_margin) {
  if (!t.ready || !base.ready || (base.pressure && !t.pressure) || (base.route && !t.route) || !t.settled || !base.settled
      || t.slack.has_value() != base.slack.has_value()) {
    return false;
  }
  const double slack = t.slack.value_or(0), before = base.slack.value_or(0);
  if (std::min(0., slack) < std::min(0., before) || t.wire > base.wire * 1.02) {
    return false;
  }
  const bool gain = slack > before + slack_margin;
  bool relieved = false;
  if (t.route && base.route) {
    const auto pressure
        = [](const auto& r) { return std::tuple{r.unrouted, r.overflow_tracks, r.hard_pin_full_gcells, r.pin_full_gcells, r.density_full_gcells}; };
    if (t.route->failed != base.route->failed) {
      if (t.route->failed) {
        return false;
      }
      relieved = true;
    } else if (pressure(*t.route) > pressure(*base.route)) {
      return false;
    }
    relieved |= t.route->failed && pressure(*t.route) < pressure(*base.route);
  } else if (t.pressure && base.pressure && *t.pressure > *base.pressure) {
    return false;
  }
  if ((t.name == "color-density" || t.name == "chunk-density") && !base.route && t.pressure && base.pressure) {
    relieved = *base.pressure > 0 && *t.pressure < .95 * *base.pressure;
  }
  if (t.name == "bank") {
    return t.bank.valid && base.bank.valid && t.bank.channel && t.bank.tracks >= t.bank.demand && t.bank.span_um < base.bank.span_um && (gain || relieved);
  }
  return o.arrangement_search_metric == "wns" ? gain : (gain && before < 0) || relieved || t.wire < base.wire * (1 - wire_margin);
}

void apply_cell_choice(Options& o, const std::string& choice) {
  if (choice == "no-quadratic") {
    o.quadratic_seed_rounds = 0;
  } else if (choice == "spread") {
    o.initial_density_weight *= 2;
  }
}

void bound(Options& o, int cap, const std::string& dir) {
  isolate_trial(o);
  o.learning_probe = true;
  limit_probe(o, o, cap);
  o.post_density_factor = 0;
  // One STA on legalized cells. Keep the incoming net weights but avoid
  // taking expensive intermediate timing snapshots on the trial path.
  o.macro_timing_interval = 0;
  o.legalize_timing_strength = 0;
  o.legalize_timing_corrections = 0;
  o.snapshots = false;
  o.allow_increase_area = false;
  o.legroute = false;
  o.satlegalize_options.route_grid = false;
  o.legroute_options.margin_repeaters = false;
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

// Each experiment is one full placement under the normal trial budget.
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
      if (auto old = prior.find(key); old != prior.end()) {
        // A matched earlier win biases the new comparison by at most
        // half a step. Current demand still decides the area balance.
        entry.AddMember("prior", old->second, a);
        group.pressure += .5 * std::clamp(c.density / old->second - 1., -.05, .05) * c.cells / group.cells;
      }
      samples.PushBack(entry, a);
    }
  }
  if (mode != "replan") {
    if (auto local = density_proposal(colors, groups, false); !local.empty()) {
      choices.emplace("color-density", std::move(local));
    }
  }
  if (mode != "local" && homes.size() > 1) {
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

// Only a measured, winning allocation may be replayed. Require the
// per-color records and the winning trial to agree on every target.
std::optional<Densities> density_targets(const V& run) {
  Densities result;
  if (run["selected"] != "color-density" && run["selected"] != "chunk-density") {
    return result;
  }
  if (!run.HasMember("color_density") || !run["color_density"].IsArray()) {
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
  for (const auto& t : run["trials"].GetArray()) {
    if (t.IsObject() && t.HasMember("name") && t["name"] == run["selected"] && t.HasMember("density_targets") && t["density_targets"].IsObject()
        && !result.empty() && t["density_targets"].MemberCount() == result.size()) {
      for (auto& m : t["density_targets"].GetObject()) {
        auto it = result.find(m.name.GetString());
        if (it == result.end() || !m.value.IsNumber() || it->second != m.value.GetDouble()) {
          return std::nullopt;
        }
      }
      return result;
    }
  }
  return std::nullopt;
}

struct Advice {
  Densities prior_density;
  const V* prior = nullptr;
  std::set<std::string> preferred;
};

// Only an exact match may supply coordinates. Matching local interfaces
// alone can only reorder new measurements.
Advice recall(const Learn_phase& phase, const V& runs) {
  Advice result;
  auto& [prior_density, prior, preferred] = result;
  for (const auto& run : runs.GetArray()) {
    if (!run.IsObject() || !run.HasMember("selected") || !run["selected"].IsString() || !run.HasMember("outcome") || !run["outcome"].IsObject()) {
      continue;
    }
    // Older journals may have compared a machine-dependent subset of trials.
    if (run.HasMember("budget_seconds") && run["budget_seconds"] != 0) {
      continue;
    }
    const auto& outcome = run["outcome"];
    if (!run.HasMember("trials") || !run["trials"].IsArray()
        || !std::ranges::any_of(run["trials"].GetArray(),
                                [&](const V& trial) {
                                  return trial.IsObject() && trial.HasMember("name") && trial["name"] == run["selected"] && !trial.HasMember("error")
                                         && trial.HasMember("hpwl_um") && trial["hpwl_um"].IsNumber() && trial["hpwl_um"].GetDouble() > 0;
                                })
        || !outcome.HasMember("candidate") || outcome["candidate"] != run["selected"] || !outcome.HasMember("hpwl_um") || !outcome["hpwl_um"].IsNumber()
        || !run.HasMember("iterations") || !run["iterations"].IsInt() || run["iterations"].GetInt() < 1 || run["iterations"].GetInt() > 10000) {
      continue;
    }
    const auto targets = density_targets(run);
    if (!targets) {
      continue;
    }
    const bool failed = outcome.HasMember("global_route") && outcome["global_route"].IsObject() && outcome["global_route"].HasMember("verdict")
                        && outcome["global_route"]["verdict"] == "failed";
    if (!phase.refresh && !phase.identity.empty() && run.HasMember("identity") && run["identity"] == phase.identity.c_str()) {
      prior = !failed && run.HasMember("seed_def") && run["seed_def"].IsString() ? &run : nullptr;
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
  return result;
}

// The last cell solve has already seen the candidate's macros and pins.
// Save just its registered endpoints. Preserve only originally movable
// hard macros, even when a trial temporarily fixed them for comparison.
std::shared_ptr<const ph::Floorplan> capture_seed(const Options& o, const ph::Floorplan& frame, const std::vector<Macro_pose>& movable) {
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
    if (macros.contains(c.name) || (!fixed && (flops.contains(c.macro) || (m != tech.macros.end() && ph::hard_macro(m->second))))) {
      seed->components.push_back(c);
      seed->components.back().place.status = Status::PLACED;
    }
  }
  return seed;
}

void install_seed(Options& o, const Learn_phase& phase) {
  o.learned_seed = phase.seed;
  o.learned_density = phase.density_targets;
  if (phase.chunk_plan && o.fp_chunks) {
    o.accepted_chunk_plan = phase.chunk_plan;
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

V& start_record(const Learn_phase& phase, V& runs, Alloc& a, unsigned limit, const Bank_plan* bank) {
  while (runs.Size() >= 8) {
    runs.Erase(runs.Begin());
  }
  runs.PushBack(V(rapidjson::kObjectType), a);
  auto& run = runs[runs.Size() - 1];
  run.AddMember("identity", str(phase.identity, a), a).AddMember("limit", limit, a).AddMember("iterations", phase.iterations, a);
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

void queue_route(Trial& t, Result& r) {
  // Count physical instances after mapping, including every slice of a memory.
  // Larger frames keep the demand estimate and pay for routing in production.
  constexpr size_t component_limit = 30000;
  if ((t.settled || t.name == "control") && t.name != "repeat" && r.floorplan.components.size() <= component_limit) {
    t.route_frame = std::move(r.floorplan);
  }
}

void measure_route(const Options& cells, Trial& t, V& record, Alloc& a) {
  record.AddMember("net_pops_limit", cells.legroute_plan.net_pops, a).AddMember("route_rounds_limit", cells.legroute_options.global_rounds, a);
  const auto gr = Clock::now();
  t.route = legroute_failure(frame_verdict_plan(*t.route_frame, cells), false, "real");
  const double seconds = elapsed(gr);
  record["stage"].SetString("global_route");
  record["seconds"].SetDouble(record["seconds"].GetDouble() + seconds);
  rapidjson::Document capacity;
  capacity.Parse(t.route->json().c_str());
  record.AddMember("capacity", V(capacity, a), a).AddMember("route_seconds", seconds, a);
}

size_t select_trial(std::vector<Trial>& trials, const Options& o, double margin, double slack_margin, V& records, Alloc& a, Learn_watchdog& watchdog) {
  // Wait for the repeat to establish both noise margins. The fixed bank must
  // also beat the matched fixed replay at the common placement/demand depth.
  auto& control = trials.front();
  size_t best = 0;
  const auto fixed = std::ranges::find(trials, "fixed", &Trial::name);
  for (size_t i = 1; i < trials.size(); ++i) {
    const auto& t = trials[i];
    if (t.name != "repeat" && improves(t, control, o, margin, slack_margin)
        && (t.name != "bank" || (fixed != trials.end() && improves(t, *fixed, o, margin, slack_margin))) && (!best || improves(t, trials[best], o, 0, 0))) {
      best = i;
    }
  }
  if (!control.ready || !control.route_frame || !trials[best].route_frame) {
    return best;
  }
  // Bound the real-capacity check to the control and the strongest challenger.
  // Recheck at equal depth so an unprobed runner-up cannot win by default.
  auto cells = o;
  isolate_trial(cells);
  cells.legroute_options.global_rounds = std::min(cells.legroute_options.global_rounds, 2u);
  if (!cells.legroute_plan.net_pops || cells.legroute_plan.net_pops > cells.legroute_plan.route_net_pops) {
    cells.legroute_plan.net_pops = cells.legroute_plan.route_net_pops;
  }
  cells.legroute_rescue_pops = 0;
  cells.legroute_options.rescue_pops = 0;
  for (size_t i : {size_t{0}, best}) {
    watchdog.stage("global routing " + trials[i].name);
    auto& record = records[static_cast<rapidjson::SizeType>(i)];
    try {
      measure_route(cells, trials[i], record, a);
    } catch (const std::exception& e) {
      record.AddMember("route_error", str(e.what(), a), a);
      return 0;
    }
    if (!best) {
      break;
    }
  }
  return best && improves(trials[best], control, o, margin, slack_margin) ? best : 0;
}

void prepare_cells(Options& cells, int cap, const std::string& dir) {
  bound(cells, cap, dir);
  // A short GP can still have substantial overlap. Use the native row
  // legalizer here. The selected plan alone pays for terminal refinement.
  cells.optimization_pending = true;
  // The selected trial's pins stay fixed in production, which must find them on its own routing tracks.
  cells.probe_lef_tracks = cells.route_handoff;
  cells.route_handoff = cells.wished = false;
  cells.completed_stage = Placement_stage::final;
  cells.legalize_cells = true;
  cells.handoff_taps = false;
  cells.pg = "off";
  cells.pg_channels.clear();
  cells.satlegalize = false;
}

void measure_cells(const Options& cells, int full_iterations, const Result& r, Trial& t, const Trial& control, const Bank_plan* bank, V& record, Alloc& a) {
  t.wire = hpwl(r);
  if (!r.cells_legal || t.wire <= 0) {
    throw std::runtime_error("no legal placement measurement");
  }
  record["stage"].SetString("legalized");
  rapidjson::Document metrics;
  metrics.Parse(r.qor.c_str());
  // Before density settles, native legalization can move most cells.
  // A seed that spreads faster may still lose after the full solve.
  t.settled = cells.iterations >= full_iterations;
  if (metrics.HasMember("gp_overflow") && metrics["gp_overflow"].IsNumber()) {
    const double overflow = metrics["gp_overflow"].GetDouble();
    record.AddMember("gp_overflow", overflow, a);
    t.settled |= overflow <= 2 * cells.stop_overflow;
  }
  record.AddMember("comparable", t.settled, a);
  record.AddMember("hpwl_um", t.wire, a).AddMember("delta_hpwl_um", t.wire - control.wire, a);
  if (bank) {
    t.bank = bank->measure(cells.technology().lef, r.floorplan);
    record.AddMember("span_um", t.bank.span_um, a).AddMember("channel", t.bank.channel, a).AddMember("gap_um", t.bank.gap_um, a);
    record.AddMember("demand", t.bank.demand, a).AddMember("tracks", t.bank.tracks, a);
    record.AddMember("access", channel_metrics(t.bank, a), a);
  }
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

void Learn_phase::observe(const Result& placed, const ph::Technology& tech) {
  pending = false;
  if (journal.empty()) {
    return;
  }
  rapidjson::Document doc, q;
  doc.Parse<rapidjson::kParseFullPrecisionFlag>(journal.c_str());
  q.Parse(placed.qor.c_str());
  if (!q.IsObject() || !q.HasMember("hpwl_um")) {
    return;
  }
  auto& a = doc.GetAllocator();
  auto& run = doc["runs"][doc["runs"].Size() - 1];
  V out(rapidjson::kObjectType);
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
  out.AddMember("candidate", str(selected, a), a);
  run.AddMember("outcome", out, a);
  save(*this, doc);
}

bool place_impl::learn_placement(hhds::Graph& source, Options& o, const Final_input& final_input) {
  if (!o.learn || o.learn->started || !o.full || (!final_input && !o.final_cells && !o.cell_stage) || o.timing_seed || o.retain_placement
      || o.analyze_colors_only || o.gui || o.gp_search.enabled || o.native_gp_timing || o.area_fit.enabled || !o.chunk_manifest.empty() || o.output_dir.empty()
      || o.previous || o.keep_floorplan || o.restart_seed || o.placement_area_resume || o.macro_mode != "none" || o.macro_seed != "free" || o.fixed_macro_poses
      || o.macro_replay_poses || !o.seed_file.empty() || !o.macro_seed_state.empty() || !o.macro_start_swap.first.empty() || o.iterations <= 0
      || o.macro_magnet.enabled || o.macro_anchor.enabled || o.arrangement_search != "auto" || !o.arrangement_search_eval_iterations.empty()) {
    return false;
  }
  if (o.metadata) {
    for (const auto* key : {"livehd.placement.hints", "livehd.placement.state", "livehd.placement.chunk_plan", "livehd.placement.chunk_guidance"}) {
      if (!o.metadata->select(key, source.get_name()).empty()) {
        return false;
      }
    }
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
  const auto [prior_density, prior, preferred] = recall(phase, runs);
  if (prior && recall_seed(o, phase, *prior)) {
    phase.started = phase.reused = true;
    return true;
  }
  if (!phase.force && !phase.refresh && o.iterations < 40) {
    return false;
  }
  Learn_watchdog watchdog;
  // A fresh directory also prevents an old macro_seed.json from making a
  // generator that produced nothing look successful.
  struct Scratch {
    std::string directory;
    ~Scratch() {
      std::error_code ec;
      fs::remove_all(directory, ec);
    }
  };
  fs::create_directories(o.output_dir);
  auto temp = o.output_dir + "/.learn-XXXXXX";
  if (!::mkdtemp(temp.data())) {
    diag::warn("pass.place", "place-learn-scratch", "io").msg("cannot create trial directory in {}", o.output_dir).emit();
    return false;
  }
  const Scratch scratch_dir{temp};
  const auto& root = scratch_dir.directory;
  Explore_scope scope(o);
  const flow_trace::Stages stages(false);
  const flow_trace::Step step("learn");
  hhds::GraphLibrary control_library;
  std::optional<Result> macro;
  const bool study_density = o.fp_chunks && phase.color_density != "off" && !phase.generators_only;
  auto study = study_density ? std::make_shared<Density_study>() : nullptr;
  Density_choices density_trials;
  double control_seconds = 0;
  if (final_input) {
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
  const auto free_poses = macro ? poses(tech, macro->floorplan, true) : std::vector<Macro_pose>{};
  if (macro && free_poses.empty()) {
    return false;
  }
  const auto size = macro ? macro->floorplan.components.size() : source.grouped_hierarchy().size_hint();
  const bool large = size >= Learn_phase::large_frame;
  const auto macro_limit = macro_cap(o, phase.iterations);
  std::vector<std::string> names{"control"};
  std::vector<Bank_plan> plans;
  std::vector<Macro_pose> movable;
  if (macro && !phase.macro_comparison && (!study || study->groups.empty())) {
    phase.started = true;
    phase.selected = "control";
    return false;
  }
  if (macro) {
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
  } else {
    if (phase.quadratic && o.quadratic_seed_rounds && (!o.restart_seed || o.quadratic_seed_handoff || o.cell_stage)) {
      names.emplace_back("no-quadratic");
    }
    if (phase.density_weight && !o.density_weight_seed) {
      names.emplace_back("spread");
    }
    if (names.size() > 1 && phase.repeat_seed && (phase.force || size >= 10000 || phase.refresh)) {
      names.emplace_back("repeat");
    }
  }
  if (names.size() < 2 && (!study_density || size < 2 * density_min_cells)) {
    return false;
  }
  phase.started = true;
  phase.selected = "control";
  // Very large frames normally pay for two solves. A fixed bank needs
  // both controls. When both bank experiments fit, compare them together.
  const auto* bank = plans.empty() ? nullptr : &plans.front();
  const bool fixed_bank = bank && !bank->poses.empty();
  const unsigned large_limit = fixed_bank ? (movable.empty() ? 3 : 4) : 2;
  const unsigned automatic = large ? large_limit : free_poses.size() >= Learn_phase::min_bank ? 4 : size >= 10000 || macro ? 3 : 2;
  const unsigned limit = phase.force ? phase.trials : std::min(automatic, phase.trials);
  // If the bank has no distinct movable start, measure cell seed noise.
  if (limit == 4 && phase.repeat_seed && fixed_bank && movable.empty()) {
    names.insert(names.begin() + 3, "repeat");
  }
  // A movable start compares directly to the free control. The fixed
  // channel proposal also needs its matched fixed replay.
  if (macro && limit == 2 && names.size() > 2 && names[1] == "fixed") {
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
      trial.macro_seed = density_trials.contains(name) ? "free" : name;
      if (name == "bank-movable") {
        trial.macro_replay_poses = std::make_shared<const std::vector<Macro_pose>>(movable);
      }
    }
    return trial;
  };
  auto& run = start_record(phase, runs, a, limit, bank);
  if (phase.affinity_macros) {
    run.AddMember("depth_reason", "macro_affinity", a)
        .AddMember("affinity_macros", uint64_t(phase.affinity_macros), a)
        .AddMember("affinity_pairs", uint64_t(phase.affinity_pairs), a);
  }
  std::vector<Trial> trials;
  double margin = o.arrangement_search_margin_pct / 100, slack_margin = o.arrangement_search_margin_ps;
  // Density proposals depend on the control measurement. Only the prefix
  // before their insertion point is known while that control is in flight.
  const size_t density_slot = (phase.color_density == "auto" && (fixed_bank || !movable.empty())) ? std::min(names.size(), size_t(fixed_bank ? 3 : 2)) : 1;
  struct Probe {
    std::unique_ptr<hhds::GraphLibrary> macro_library;
    std::optional<Result> arrangement;
    hhds::GraphLibrary scratch;
    std::optional<Result> placement;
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
    if (!next && study && (!macro || !study->groups.empty())) {
      end = std::min(end, density_slot);
    }
    // A repeated macro handoff rewrites the control's fixed.def.
    if (!next && macro) {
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
        // An empty study can acquire membership during a probe. Only the
        // control supplies shared membership and drives proposal generation.
        if (name != "control" && settings.density_study && settings.density_study->colors.empty()) {
          settings.density_study = std::make_shared<Density_study>();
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
        auto* handoff = macro ? &*macro : nullptr;
        const bool density = density_trials.contains(name);
        const auto apply_density = [&](Options& settings) {
          settings.learned_density = density_trials.at(name);
          settings.density_reference = trials.front().chunk_plan;
          settings.chunk_learn_trials = macro ? phase.trials : limit;
          V targets(rapidjson::kObjectType);
          for (const auto& [id, value] : settings.learned_density) {
            targets.AddMember(str(id, a), V(value), a);
          }
          record.AddMember("density_targets", targets, a);
        };
        if (macro && name != "control" && name != "repeat") {
          work.macro_library = std::make_unique<hhds::GraphLibrary>();
          auto settings = candidate(name);
          if (density) {
            apply_density(settings);
          }
          if (settings.macro_replay_poses) {
            record.AddMember("requested", positions(*settings.macro_replay_poses, a), a);
            save(phase, doc);
          }
          work.arrangement = place_frame(source, *work.macro_library, settings);
          handoff = &*work.arrangement;
          if ((!density && !fs::is_regular_file(dir + "/macro_seed.json")) || handoff->floorplan.die != macro->floorplan.die) {
            throw std::runtime_error("incompatible macro handoff");
          }
        }
        auto& cells = work.cells;
        cells = o;
        if (handoff) {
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
          cells = final_input(copy, root + "/" + (name == "repeat" ? "control" : name), fixed);
        } else {
          apply_cell_choice(cells, name);
        }
        if (name == "repeat") {
          ++cells.seed;
        }
        work.full_iterations = cells.iterations;
        prepare_cells(cells, phase.iterations, dir + "/cells");
        record.AddMember("seed", cells.seed, a).AddMember("gp_limit", cells.iterations, a);
        if (!handoff) {
          cells.density_study = study;
          cells.chunk_learn_trials = limit;
          if (density) {
            apply_density(cells);
          }
        }
        watchdog.stage(label + std::format("cell placement, GP limit {}", cells.iterations));
        const auto cell_start = Clock::now();
        auto& graph = handoff && (handoff->fp_resized_cells || handoff->fp_repair_edits) ? *handoff->graph : source;
        work.placement = place_frame(graph, work.scratch, cells);
        record.AddMember("cell_seconds", elapsed(cell_start), a);
        work.chunk_plan = handoff ? handoff->accepted_chunk_plan : work.placement->accepted_chunk_plan;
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
    // The timing engine, pressure feedback, margins and ranking all see
    // the original plan order, independent of worker completion order.
    for (size_t k = 0; k < count; ++k) {
      auto& work = batch[k];
      const auto begin = Clock::now();
      const auto name = names[next + k];
      const auto label = label_for(next + k);
      const auto dir = root + "/" + name;
      const bool density = density_trials.contains(name);
      auto& record = run["trials"][static_cast<unsigned>(next + k)];
      trials.push_back({name});
      auto& t = trials.back();
      try {
        if (work.error) {
          std::rethrow_exception(work.error);
        }
        auto& r = *work.placement;
        measure_cells(work.cells, work.full_iterations, r, t, trials.front(), bank, record, a);
        save(phase, doc);
        if (o.arrangement_search_evaluate && r.parasitics) {
          watchdog.stage(label + "timing");
          measure_timing(o, r, t, trials.front(), record, a);
        }
        if (name != "repeat") {
          t.seed = capture_seed(o, r.floorplan, free_poses);
          t.chunk_plan = work.chunk_plan;
        }
        if (density && !record_allocation(trials.front(), t, record, a)) {
          throw std::runtime_error("density transfer left all color seed windows unchanged");
        }
        const bool sample = study && (name == "control" || density) && !study->groups.empty();
        if (o.legroute || sample || trials.front().pressure) {
          watchdog.stage(label + "routing demand");
          auto settings = o.area_fit;
          settings.oracle = "rudy";
          std::vector<double> pressure;
          const auto demand = area_fit_route(tech, r.floorplan, settings, o.legroute_options.route_layers, sample ? &pressure : nullptr);
          record.AddMember("peak_demand", demand.peak, a);
          if (demand.capacity_valid) {
            t.pressure = demand.overflow;
            record.AddMember("demand_overflow", *t.pressure, a);
          }
          auto samples = sample && demand.capacity_valid ? color_pressure(*study, r.floorplan, pressure) : std::vector<double>{};
          if (density) {
            if (samples.empty()) {
              throw std::runtime_error("density comparison lacks matching cell measurements");
            }
            V by_color(rapidjson::kObjectType);
            for (const auto& group : study->groups) {
              for (int i : group.colors) {
                by_color.AddMember(str(study->colors[i].id, a), V(samples[i]), a);
              }
            }
            record.AddMember("color_pressure", by_color, a);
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
          if (o.legroute) {
            queue_route(t, r);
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
        const auto report = dir + (macro ? "" : "/cells") + "/chunk_refinement.json";
        if (fs::is_regular_file(report)) {
          if (const auto bytes = file_utils::read_file(report)) {
            rapidjson::Document detail;
            detail.Parse(bytes->c_str());
            if (detail.IsObject() && detail.HasMember("chunks")) {
              run.AddMember("chunk_trials", V(detail["chunks"], a), a);
            }
          }
        }
      }
      record.AddMember("seconds", work.seconds + elapsed(begin), a);
      if (!trials.front().ready) {
        while (run["trials"].Size() > trials.size()) {
          run["trials"].PopBack();
        }
        break;
      }
      save(phase, doc);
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
  watchdog.stage("selecting among " + std::to_string(trials.size()) + " trials");
  const auto best = select_trial(trials, o, margin, slack_margin, run["trials"], a, watchdog);
  const auto& selected = trials[best];
  phase.selected = selected.name;
  phase.attempted = trials.size();
  if (selected.ready && selected.seed) {
    phase.seed = selected.seed;
    phase.chunk_plan = selected.chunk_plan;
    if (density_trials.contains(selected.name)) {
      phase.density_targets = density_trials.at(selected.name);
      for (auto& entry : run["color_density"].GetArray()) {
        if (auto it = phase.density_targets.find(entry["id"].GetString()); it != phase.density_targets.end()) {
          entry.AddMember("target", it->second, a);
        }
      }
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
  phase.pending = trials.size() > 1 && trials.front().ready
                  && std::ranges::any_of(trials.begin() + 1, trials.end(), [](const auto& trial) { return trial.ready && trial.name != "repeat"; });
  save(phase, doc);
  diag::stat("pass.place", "place-learn", "progress")
      .msg("placement learning: {} trials in {:.2f} s, selected {}", trials.size(), elapsed(start), phase.selected)
      .emit();
  return trials.front().ready;  // An unusable control leaves the ordinary flow, including its arrangement search.
}
}  // namespace livehd::placement
