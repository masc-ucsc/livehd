// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "flow_steps.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <format>
#include <fstream>

#include "file_utils.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "woothash.hpp"

namespace lhd::steps {
namespace fs = std::filesystem;

namespace {
// The flow of `lhd synth --set synth.place=true --set synth.route=true`, in order. The names are the existing phase and
// log names; the ordinal sorts them. A step that does not run (off by option) is recorded as skipped.
constexpr Step_def kSteps[] = {
    {"compile", 10, "lg.save", false, "inou.slang/upass/tolg/aegraph/bitwidth/legalize/formal: <workdir>/synth/lg", true},
    {"pass.color", 20, "pass.color", false, "synthesis regions (colors)", true},
    {"pass.abc", 30, "pass.abc", false, "BSYN or ABC mapping: <workdir>/synth/net, qor.json (alias: pass.bsyn)", true},
    {"fp_plan.boundary_resynth", 110, "fp_plan.boundary_resynth", true, "boundary resynthesis before placement"},
    {"fp_plan.buffer_cleanup", 120, "fp_plan.buffer_cleanup", false, "mapped buffer cleanup"},
    {"fp_plan.net_weights", 130, "fp_plan.net_weights", false, "net weights from the timing after synthesis"},
    {"fp_plan.frame", 140, "", true, "frame, floorplan and macro plans, cell global placement"},
    {"final_plan.virtual_buffers", 150, "final_plan.virtual_buffers", true, "virtual buffer tree expansion"},
    {"final_plan.optimize", 160, "", true, "initial clock, timing-driven placement, sizing, repair, resynthesis"},
    {"final_plan.clock_tree", 170, "final_plan.clock_tree", true, "final PCRS clock tree: place/pcrs_clock.json"},
    {"global_router", 180, "", true, "legroute gate, verdict, repair and late realization: place/out.def"},
    {"global_router.clock_route", 185, "global_router.clock_route", false, "clock-net routing stage (off by default)"},
    {"global_router.boundary_resynth", 190, "log:global_router.boundary_resynth", false, "boundary resynthesis after placement"},
    {"detail_router.preroute", 195, "detail_router.preroute", false, "pre-routing (optional)"},
    {"detail_router.route", 200, "detail_router.route", true, "global-router stop, verdict, detailed route: route/routed.def"},
    {"detail_router.timing", 210, "detail_router.timing", true, "post-route RC extraction and timing"},
    {"detail_router.post_size", 220, "detail_router.post_size", true, "post-route sizing (off by default)"},
    {"detail_router.hold_repair", 230, "detail_router.hold_repair", true, "post-route hold repair"},
    {"signoff.timing", 240, "signoff.timing", true, "final STA: synth/timing.json"},
    {"physical_cache.store", 260, "physical_cache.store", true, "reports and the physical cache"},
};

// The step names before the flow's steps were grouped by category (fp_plan, macro_plan, final_plan, global_router,
// detail_router): refused with the new name.
constexpr std::pair<std::string_view, std::string_view> kRetiredSteps[] = {
    {"pass.place.io_resynth", "fp_plan.boundary_resynth"},
    {"pass.place.buffer_cleanup", "fp_plan.buffer_cleanup"},
    {"pass.place.post_synth_timing", "fp_plan.net_weights"},
    {"pass.place", "fp_plan.frame"},
    {"pass.place.virtual_buffers", "final_plan.virtual_buffers"},
    {"pass.place.optimize", "final_plan.optimize"},
    {"pass.pcrs.clock.final", "final_plan.clock_tree"},
    {"pass.place.final_legalize", "global_router"},
    {"pass.route.clock", "global_router.clock_route"},
    {"pass.place.io_resynth.final", "global_router.boundary_resynth"},
    {"pass.place.preroute", "detail_router.preroute"},
    {"pass.route", "detail_router.route"},
    {"pass.route.timing", "detail_router.timing"},
    {"pass.route.post_size", "detail_router.post_size"},
    {"pass.route.hold_repair", "detail_router.hold_repair"},
    {"pass.timing", "signoff.timing"},
    {"pass.place.save", "physical_cache.store"},
};

// Prefix rules, the first match wins (so a longer prefix goes first). A key that matches no rule is semantic and read
// by the first step: the safe fallback (a restart then refuses to change it).
struct Prefix_rule {
  std::string_view prefix;
  bool exact;
  std::string_view first_reader;
  Option_class cls;
};
constexpr Prefix_rule kRules[] = {
    // never change a result: reuse tiers are a speedup, never an oracle; the watchdog never decides
    {                                "lhd.stats",  true,                   "compile", Option_class::nonsemantic},
    {                                "lhd.steps",  true,                   "compile", Option_class::nonsemantic},
    {                          "lhd.incremental",  true,                   "compile", Option_class::nonsemantic},
    {                           "lhd.ram_max_gb",  true,                   "compile", Option_class::nonsemantic},
    {                       "lhd.ram_host_share",  true,                   "compile", Option_class::nonsemantic},
    {                      "synth.dr.watchdog_s",  true,                   "compile", Option_class::nonsemantic},
    // placement reads synth.route itself (route handoff, wished positions) and the clock stage option
    {                              "synth.route",  true,                   "compile",    Option_class::semantic},
    {                    "synth.route.io_layers",  true,  "fp_plan.boundary_resynth",    Option_class::semantic},
    {                       "synth.route.layers",  true,  "fp_plan.boundary_resynth",    Option_class::semantic},
    {                         "synth.dr.hi_cost",  true,             "global_router",    Option_class::semantic},
    {                  "synth.dr.trunk_min_rows",  true,             "global_router",    Option_class::semantic},
    {          "synth.clock.route_trunk_spacing",  true,             "global_router",    Option_class::semantic},
    {                    "synth.dr.soft_spacing",  true,             "global_router",    Option_class::semantic},
    {         "synth.clock.route_trunk_discount",  true,             "global_router",    Option_class::semantic},
    {                  "synth.clock.route_stage",  true,             "global_router",    Option_class::semantic},
    {                           "synth.dr.hold_", false, "detail_router.hold_repair",    Option_class::semantic},
    {                       "synth.dr.post_size", false,   "detail_router.post_size",    Option_class::semantic},
    {         "synth.dr.coupling_window_percent",  true, "detail_router.hold_repair",    Option_class::semantic},
    // Clock planning can consume the same coupling characterization before routing.
    {                    "synth.route.timing_si",  true,             "global_router",    Option_class::semantic},
    {                                "synth.gr.", false,  "fp_plan.boundary_resynth",    Option_class::semantic},
    {                            "synth.dr.spef",  true,  "fp_plan.boundary_resynth",    Option_class::semantic},
    {                          "synth.dr.abacus",  true,             "global_router",    Option_class::semantic},
    {                     "synth.dr.sites_first",  true,       "detail_router.route",    Option_class::semantic},
    {                    "synth.dr.gcell_repair",  true,             "global_router",    Option_class::semantic},
    {                      "synth.dr.gcell_bind",  true,             "global_router",    Option_class::semantic},
    {                       "synth.dr.pin_guard",  true,             "global_router",    Option_class::semantic},
    {              "synth.route.timing_coupling",  true,  "fp_plan.boundary_resynth",    Option_class::semantic},
    {                          "synth.dr.timing", false,      "detail_router.timing",    Option_class::semantic},
    {                                "synth.dr.", false,       "detail_router.route",    Option_class::semantic},
    // read by the stop before the detailed route (part of detail_router.route); the gate only reports continue_on_failure (its
    // "stop" field), so a stopped run is resumed with --from detail_router.route --set ...continue_on_failure=true
    { "synth.place.legroute.continue_on_failure",  true,       "detail_router.route",    Option_class::semantic},
    // the final local repair runs after the gate's verdict, in the final placement
    {          "synth.place.legroute.plan.learn",  true,             "global_router",    Option_class::semantic},
    {              "synth.place.legroute.repair",  true,             "global_router",    Option_class::semantic},
    {        "synth.place.legroute.repair_moves",  true,             "global_router",    Option_class::semantic},
    {        "synth.place.legroute.repair_reach",  true,             "global_router",    Option_class::semantic},
    {         "synth.place.legroute.rescue_pops",  true,             "global_router",    Option_class::semantic},
    {       "synth.place.legroute.verdict_frame",  true,       "detail_router.route",    Option_class::semantic},
    // sizing after the last late edit, before the route
    {                  "synth.place.meet_limits",  true,             "global_router",    Option_class::semantic},
    {                    "synth.place.path_size",  true,             "global_router",    Option_class::semantic},
    {              "synth.place.path_size.moves",  true,             "global_router",    Option_class::semantic},
    {                 "synth.place.recover_area",  true,             "global_router",    Option_class::semantic},
    // the unplaced wire estimate of technology mapping (pass.tmap.size, inside pass.abc) sizes its die with these
    {                         "synth.place.tune",  true,                  "pass.abc",    Option_class::semantic},
    {                        "synth.place.learn",  true,                  "pass.abc",    Option_class::semantic},
    {               "synth.place.learn.area_inverters",  true,                  "pass.abc",    Option_class::semantic},
    {                  "synth.place.learn.extra",  true,                  "pass.abc",    Option_class::semantic},
    {                  "synth.place.utilization",  true,                  "pass.abc",    Option_class::semantic},
    {            "synth.place.area_search.start",  true,                  "pass.abc",    Option_class::semantic},
    // Realization can change the mapped netlist before placement starts.
    { "synth.place.virtual_data_buffers.realize",  true,                  "pass.abc",    Option_class::semantic},
    {"synth.place.virtual_clock_buffers.realize",  true,                  "pass.abc",    Option_class::semantic},
    // a windowed macro move applied to the state entering the final clock tree
    {                      "synth.place.window.", false,     "final_plan.clock_tree",    Option_class::semantic},
    // windows, window_split and window_hold_loss: the first clock tree is built without windows
    {                  "synth.clock.tree.window", false,     "final_plan.clock_tree",    Option_class::semantic},
    // The physical clock options (synth.clock.tree*, the clock-gate flatten of buffer cleanup, the clock weight of the
    // quadratic seed) are placement options: read by the first placement step, like synth.place.*.
    {                         "synth.clock.tree", false,  "fp_plan.boundary_resynth",    Option_class::semantic},
    {                 "synth.clock.gate_flatten",  true,  "fp_plan.boundary_resynth",    Option_class::semantic},
    {               "synth.clock.quadratic_seed",  true,  "fp_plan.boundary_resynth",    Option_class::semantic},
    {                  "synth.place.chunk.clock",  true,             "global_router",    Option_class::semantic},
    // Conservative until the per-prefix restart test (R4) narrows it: every placement option is read by the first
    // placement step.
    {                             "synth.place.", false,  "fp_plan.boundary_resynth",    Option_class::semantic},
    // Sizes the placement chunks. Mapping only asks it how many covers may run at once, which changes no result.
    {                        "lhd.ram_budget_gb",  true,  "fp_plan.boundary_resynth",    Option_class::semantic},
};

constexpr std::pair<std::string_view, std::string_view> kOffValues[] = {
    {  "synth.clock.tree.bypass_buffers",  "false"},
    {           "synth.clock.tree.cells", "marked"},
    {      "synth.clock.tree.fast_trunk",  "false"},
    {"synth.clock.tree.window_hold_loss",      "0"},
    {    "synth.clock.tree.window_split",  "false"},
    {          "synth.place.meet_limits",    "off"},
    {         "synth.place.recover_area",    "off"},
};

const Step_def& step_or_throw(std::string_view name) {
  const auto* s = find(name);
  if (!s) {
    if (const auto renamed = retired_step(name); !renamed.empty()) {
      throw Step_error("usage", std::format("flow step '{}' was renamed to '{}'", name, renamed), "lhd synth --list-steps names them");
    }
    throw Step_error("usage", std::format("unknown flow step '{}'", name), "lhd synth --list-steps names them");
  }
  return *s;
}

rapidjson::Document read_json(const fs::path& path) {
  rapidjson::Document doc;
  const auto text = livehd::file_utils::read_file(path.string());
  if (!text) {
    doc.SetNull();
    return doc;
  }
  doc.Parse<rapidjson::kParseFullPrecisionFlag>(text->c_str());
  if (doc.HasParseError()) {
    doc.SetNull();
  }
  return doc;
}

void write_json(const fs::path& path, const std::string& text) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  if (const auto error = livehd::file_utils::write_file_atomic(path.string(), text + "\n"); error) {
    throw Step_error("io", std::format("cannot write {}: {}", path.string(), error.message()), "check --workdir");
  }
}

std::string dir_name(const Step_def& s) { return std::format("{:03d}-{}", s.ordinal, s.name); }

std::string options_json(const Option_list& list) {
  std::string out = "[";
  for (size_t i = 0; i < list.size(); ++i) {
    rapidjson::StringBuffer sb;
    rapidjson::Writer<rapidjson::StringBuffer> w(sb);
    w.StartArray();
    w.String(list[i].first.c_str());
    w.String(list[i].second.c_str());
    w.EndArray();
    out += (i ? "," : "") + std::string(sb.GetString(), sb.GetSize());
  }
  return out + "]";
}

Option_list options_from_json(const rapidjson::Value& v) {
  Option_list out;
  if (v.IsArray()) {
    for (const auto& kv : v.GetArray()) {
      if (kv.IsArray() && kv.Size() == 2 && kv[0].IsString() && kv[1].IsString()) {
        out.emplace_back(kv[0].GetString(), kv[1].GetString());
      }
    }
  }
  return out;
}

uint64_t generation_of(const fs::path& manifest) {
  const auto doc = read_json(manifest);
  return doc.IsObject() && doc.HasMember("generation") && doc["generation"].IsUint64() ? doc["generation"].GetUint64() : 0;
}

Workdir_steps* g_current = nullptr;
}  // namespace

std::span<const Step_def> table() { return kSteps; }

std::string_view retired_step(std::string_view name) {
  for (const auto& [old_name, new_name] : kRetiredSteps) {
    if (old_name == name) {
      return new_name;
    }
  }
  return {};
}

const Step_def* find(std::string_view key) {
  // Step 30 retains its original name on disk for existing workdirs and restart commands.
  if (key == "pass.bsyn") {
    key = "pass.abc";
  }
  unsigned ordinal = 0;
  const auto [end, error] = std::from_chars(key.data(), key.data() + key.size(), ordinal);
  const bool numeric = error == std::errc{} && end == key.data() + key.size();
  for (const auto& s : kSteps) {
    if (s.name == key || (numeric && s.ordinal == ordinal)) {
      return &s;
    }
  }
  return nullptr;
}

std::string restartable_names() {
  std::string out;
  for (const auto& s : kSteps) {
    if (s.entry || s.rerun) {
      out += std::format("{}{} ({})", out.empty() ? "" : ", ", s.name, s.ordinal);
    }
  }
  return out;
}

const Step_def* restart_point(std::string_view key) {
  const auto* s = find(key);
  if (!s) {
    return nullptr;
  }
  const Step_def* best = nullptr;
  for (const auto& e : kSteps) {
    if (e.ordinal <= s->ordinal && (e.entry || e.rerun)) {
      best = &e;
    }
  }
  return best;
}

Output restart_output(std::string_view kind, bool mapped, std::string_view from, std::string_view until) {
  const bool exported = kind == "synth-lg";
  if (!exported && !mapped) {
    return Output::write;
  }
  if (const auto* start = restart_point(from); start && !start->rerun) {
    return Output::keep;
  }
  const auto* stop = find(until);
  return exported || (stop && stop->name == "pass.abc") ? Output::write : Output::stale;
}

Option_reader option_reader(std::string_view key) {
  for (const auto& r : kRules) {
    if (r.exact ? key == r.prefix : key.starts_with(r.prefix)) {
      return {r.first_reader, r.cls};
    }
  }
  return {kSteps[0].name, Option_class::semantic};
}

std::span<const std::pair<std::string_view, std::string_view>> off_values() { return kOffValues; }

std::string_view off_value(std::string_view key) {
  const auto found = std::ranges::find(kOffValues, key, &std::pair<std::string_view, std::string_view>::first);
  return found == std::end(kOffValues) ? std::string_view{} : found->second;
}

std::optional<Mode> parse_mode(std::string_view text) {
  if (text == "off") {
    return Mode::off;
  }
  if (text == "light") {
    return Mode::light;
  }
  if (text == "full") {
    return Mode::full;
  }
  return std::nullopt;
}

std::string_view mode_name(Mode m) { return m == Mode::off ? "off" : m == Mode::light ? "light" : "full"; }

Option_list options_before(const Option_list& effective, uint16_t ordinal, bool inclusive) {
  Option_list out;
  for (const auto& kv : effective) {
    const auto r = option_reader(kv.first);
    if (r.cls == Option_class::nonsemantic) {
      continue;
    }
    const auto* s = find(r.first_reader);
    const auto o = s ? s->ordinal : 0;
    if (o < ordinal || (inclusive && o == ordinal)) {
      out.push_back(kv);
    }
  }
  std::ranges::sort(out);
  return out;
}

uint64_t hash_bytes(std::string_view bytes, uint64_t seed) { return lh::woothash64(bytes.data(), bytes.size(), seed); }

uint64_t hash_options(const Option_list& options) {
  uint64_t h = 1021;
  for (const auto& [k, v] : options) {
    h = hash_bytes(k, h);
    h = hash_bytes(v, h ^ 0x9e3779b97f4a7c15ULL);
  }
  return h;
}

std::string hex(uint64_t value) { return std::format("{:016x}", value); }

namespace {
uint64_t hash_file(const fs::path& path, uint64_t* bytes) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return 0;
  }
  std::vector<char> buf(size_t{8} << 20);
  uint64_t h = 1021, n = 0;
  for (;;) {
    const auto got = ::read(fd, buf.data(), buf.size());
    if (got <= 0) {
      break;
    }
    h = lh::woothash64(buf.data(), static_cast<uint64_t>(got), h);
    n += static_cast<uint64_t>(got);
  }
  ::close(fd);
  if (bytes) {
    *bytes += n;
  }
  return hash_bytes(std::to_string(n), h);
}
}  // namespace

uint64_t hash_path(const fs::path& path, uint64_t* bytes) {
  std::error_code ec;
  if (fs::is_regular_file(path, ec)) {
    return hash_file(path, bytes);
  }
  if (!fs::is_directory(path, ec)) {
    return 0;
  }
  std::vector<fs::path> files;
  for (const auto& e : fs::recursive_directory_iterator(path, ec)) {
    if (e.is_regular_file(ec)) {
      files.push_back(e.path());
    }
  }
  std::ranges::sort(files);
  uint64_t h = 1021;
  for (const auto& f : files) {
    h = hash_bytes(fs::relative(f, path, ec).string(), h);
    h = hash_bytes(hex(hash_file(f, bytes)), h);
  }
  return h ? h : 1;
}

uint64_t binary_hash() {
#ifdef __linux__
  static const uint64_t value = hash_path("/proc/self/exe");
#else
  static const uint64_t value = hash_path(livehd::file_utils::get_exe_file());
#endif
  return value;
}

Workdir_steps* current() { return g_current; }
void set_current(Workdir_steps* s) { g_current = s; }

Workdir_steps::Workdir_steps(fs::path workdir, Mode mode, Run_plan plan, Option_list effective, std::string salts)
    : workdir_(std::move(workdir)), mode_(mode), plan_(std::move(plan)), effective_(std::move(effective)), salts_(std::move(salts)) {
  root_ = workdir_ / "steps";
  std::ranges::sort(effective_);
  // Each process that writes manifests opens a new generation: a step written in a later generation than a step after
  // it makes the later one stale (an earlier step ran again).
  const auto index = read_json(root_ / "index.json");
  generation_ = (index.IsObject() && index.HasMember("generation") && index["generation"].IsUint64() ? index["generation"].GetUint64() : 0) + 1;
}

bool Workdir_steps::before_from(std::string_view step) const {
  if (plan_.from.empty()) {
    return false;
  }
  return step_or_throw(step).ordinal < step_or_throw(plan_.from).ordinal;
}

void Workdir_steps::stop_after(std::string_view step) {
  if (plan_.until.empty() || !stopped_.empty()) {
    return;
  }
  if (step_or_throw(step).ordinal >= step_or_throw(plan_.until).ordinal) {
    stopped_ = step;
    throw Stop_after{std::string(step)};
  }
}

fs::path Workdir_steps::dir(std::string_view step) const { return root_ / dir_name(step_or_throw(step)); }

void Workdir_steps::note_phase(std::string_view phase, double ms) {
  if (phase == "pass.bsyn") {
    phase = "pass.abc";
  }
  for (const auto& s : kSteps) {
    if (before_from(s.name)) {
      continue;  // a phase that encloses the --from step (pass.route encloses pass.route.timing): the step was restored
    }
    // the first end per attempt; a later normal end replaces a failure the flow caught and recovered from
    if (const auto it = written_.find(s.name); !s.phase.empty() && s.phase == phase && (it == written_.end() || it->second.status == "failed")) {
      write_manifest(s, "done", ms, {});
    }
  }
}

void Workdir_steps::mark_done(std::string_view step, double ms, const std::map<std::string, double>& counters) {
  const auto& s = step_or_throw(step);
  write_manifest(s, "done", ms, counters);
}

void Workdir_steps::mark_failed(std::string_view step) {
  const auto& s = step_or_throw(step);
  write_manifest(s, "failed", 0, {});
}

void Workdir_steps::note_phase_failed(std::string_view phase) {
  if (phase == "pass.bsyn") {
    phase = "pass.abc";
  }
  for (const auto& s : kSteps) {
    if (!s.phase.empty() && s.phase == phase && !before_from(s.name)) {
      note_step_unwound(s.name);
    }
  }
}

std::string Workdir_steps::summary_json(std::string_view stopped_after) const {
  rapidjson::StringBuffer sb;
  rapidjson::Writer<rapidjson::StringBuffer> w(sb);
  w.StartObject();
  w.Key("mode");
  w.String(std::string(mode_name(mode_)).c_str());
  w.Key("dir");
  w.String(root_.string().c_str());
  w.Key("generation");
  w.Uint64(generation_);
  w.Key("from");
  w.String(plan_.from.c_str());
  w.Key("until");
  w.String(plan_.until.c_str());
  w.Key("partial");
  w.Bool(!stopped_after.empty());
  w.Key("stopped_after");
  w.String(std::string(stopped_after).c_str());
  w.Key("steps");
  w.StartArray();
  for (const auto& s : kSteps) {
    const auto doc = read_json(root_ / dir_name(s) / "manifest.json");
    w.StartObject();
    w.Key("ordinal");
    w.Uint(s.ordinal);
    w.Key("step");
    w.String(std::string(s.name).c_str());
    w.Key("status");
    w.String(doc.IsObject() ? doc["status"].GetString() : "missing");
    w.Key("ran");  // recorded by this process
    w.Bool(written_.contains(s.name));
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  return {sb.GetString(), sb.GetSize()};
}

Step_scope::Step_scope(std::string_view step)
    : step_(step)
    , exceptions_(std::uncaught_exceptions())
    , t0_ms_(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count()) {}

void Step_scope::done(const std::map<std::string, double>& counters) {
  if (closed_) {
    return;
  }
  closed_ = true;
  if (auto* s = current()) {
    const double now = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    s->mark_done(step_, now - t0_ms_, counters);  // seconds: statistics only
  }
}

Step_scope::~Step_scope() {
  if (closed_ || std::uncaught_exceptions() <= exceptions_) {
    return;  // left without done(): a step that did not run is recorded skipped by close()
  }
  try {
    if (auto* s = current()) {
      s->note_step_unwound(step_);
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch) — a step record must never abort the run it describes
  }
}

void Workdir_steps::note_step_unwound(std::string_view step) {
  // not after the --until stop (its unwinding is not a failure), never a step a restart restores (a refused restart
  // must not touch the records it was refused on)
  if (stopped_.empty() && !written_.contains(step) && !before_from(step)) {
    write_manifest(step_or_throw(step), "failed", 0, {});
  }
}

void Workdir_steps::write_manifest(const Step_def& s, std::string_view status, double ms, const std::map<std::string, double>& counters) {
  if (mode_ == Mode::off) {
    return;
  }
  const auto options = options_before(effective_, s.ordinal, true);
  std::string text
      = std::format(R"({{"schema":1,"step":"{}","ordinal":{},"attempt":{},"generation":{},"status":"{}","binary":{{"exe":"{}","salts":"{}"}},)"
                    R"("options_hash":"{}","options":{},"counters":{{)",
                    s.name, s.ordinal, attempt_, generation_, status, hex(binary_hash()), salts_, hex(hash_options(options)), options_json(options));
  bool first = true;
  for (const auto& [k, v] : counters) {
    text += std::format("{}\"{}\":{}", first ? "" : ",", k, v);
    first = false;
  }
  // statistics only: never hashed, never compared
  text += std::format(R"(}},"stats":{{"seconds":{:.3f}}},"resumable":{}}})", ms / 1000.0, s.entry ? "true" : "false");
  write_json(dir(s.name) / "manifest.json", text);
  written_[std::string(s.name)] = {std::string(status), generation_};
  write_index();
}

void Workdir_steps::save_entry(std::string_view step, const std::vector<File_entry>& files, std::string_view state_json) {
  if (mode_ == Mode::off) {
    return;
  }
  const auto& s = step_or_throw(step);
  const auto edir = entry_dir(step);
  const auto start = std::chrono::steady_clock::now();
  std::error_code ec;
  fs::create_directories(edir, ec);
  write_json(edir / "state.json", std::string(state_json));
  // the options read before the step (a restart may change only options read by the step or after it)
  const auto before = options_before(effective_, s.ordinal, false);
  std::string list = "[";
  uint64_t total = 0, check = 1021;
  auto add = [&](const fs::path& p, bool ref, const std::string& shown) {
    uint64_t bytes = 0;
    const auto h = hash_path(p, &bytes);
    total += bytes;
    check = hash_bytes(shown + hex(h), check);
    rapidjson::StringBuffer sb;
    rapidjson::Writer<rapidjson::StringBuffer> w(sb);
    w.StartObject();
    w.Key("path");
    w.String(shown.c_str());
    w.Key("hash");
    w.String(hex(h).c_str());
    w.Key("bytes");
    w.Uint64(bytes);
    w.Key("ref");
    w.Bool(ref);
    w.EndObject();
    list += (list.size() > 1 ? "," : "") + std::string(sb.GetString(), sb.GetSize());
  };
  add(edir / "state.json", false, "state.json");
  for (const auto& f : files) {
    add(f.ref ? f.path : edir / f.path, f.ref, f.path.string());
  }
  list += "]";
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  write_json(edir / "entry.json",
             std::format(R"({{"schema":1,"step":"{}","generation":{},"attempt":{},"binary":"{}","options_hash":"{}","options":{},)"
                         R"("files":{},"checkpoint_hash":"{}","bytes":{},"stats":{{"hash_seconds":{:.3f}}}}})",
                         s.name, generation_, attempt_, hex(binary_hash()), hex(hash_options(before)), options_json(before), list, hex(check), total, seconds));
}

fs::path Loaded::checked_file(const fs::path& recorded) const {
  if (recorded.empty()) {
    return {};  // optional payload
  }
  for (const auto& f : files) {
    if (f.ref && f.path == recorded) {
      return f.path;
    }
  }
  // Older route entries stored the full path of an owned file in
  // state.json. The original workdir may have started another attempt.
  for (const auto& f : files) {
    if (!f.ref && (f.path == recorded || f.path == recorded.filename())) {
      return dir / f.path;
    }
  }
  throw Step_error("checkpoint", std::format("the entry in {} did not verify {}", dir.string(), recorded.string()), "rerun the flow");
}

Loaded Workdir_steps::load_entry(std::string_view step) const {
  const auto& s = step_or_throw(step);
  const auto edir = entry_dir(step);
  const auto doc = read_json(edir / "entry.json");
  if (!doc.IsObject()) {
    throw Step_error("checkpoint", std::format("no entry checkpoint for {} in {}", s.name, edir.string()),
                     "run the flow once with --set lhd.steps=light (it writes the checkpoints), then restart");
  }
  // (1) the options read before the step, by the rules of this build: an earlier one may have recorded some that the step reads itself
  const auto now = options_before(effective_, s.ordinal, false);
  const auto recorded = options_before(options_from_json(doc["options"]), s.ordinal, false);
  if (hash_options(now) != hash_options(recorded)) {
    std::map<std::string, std::pair<std::string, std::string>> diff;
    for (const auto& [k, v] : recorded) {
      diff[k].first = v;
    }
    for (const auto& [k, v] : now) {
      diff[k].second = v;
    }
    std::string named;
    std::string earliest;
    uint16_t earliest_ordinal = UINT16_MAX;
    for (const auto& [k, v] : diff) {
      if (v.first == v.second) {
        continue;
      }
      const auto reader = option_reader(k);
      const auto* rs = find(reader.first_reader);
      const auto off = off_value(k);
      const auto shown = [&](std::string_view value) { return !value.empty() ? value : !off.empty() ? off : "<default>"; };
      named += std::format("{}{}={} (checkpoint: {}) is read by {}", named.empty() ? "" : "; ", k, shown(v.second), shown(v.first), reader.first_reader);
      if (rs && rs->ordinal < earliest_ordinal) {
        earliest_ordinal = rs->ordinal;
        earliest = rs->name;
      }
    }
    throw Step_error("checkpoint", std::format("the entry checkpoint of {} was written with other options: {}", s.name, named),
                     std::format("an option read before {} cannot change on a restart; rerun from {} (or the full flow)", s.name,
                                 earliest.empty() ? "the start" : earliest));
  }
  // (3) no earlier step ran again after the entry was written
  const uint64_t entry_generation = doc["generation"].GetUint64();
  for (const auto& e : kSteps) {
    if (e.ordinal >= s.ordinal) {
      break;
    }
    const auto g = generation_of(root_ / dir_name(e) / "manifest.json");
    if (g > entry_generation) {
      throw Step_error("checkpoint", std::format("the entry checkpoint of {} is stale: {} ran again after it was written", s.name, e.name),
                       std::format("restart from {} or an earlier step", e.name));
    }
  }
  // (2) every file still has its hash
  Loaded out;
  if (doc.HasMember("files") && doc["files"].IsArray()) {
    for (const auto& f : doc["files"].GetArray()) {
      const fs::path shown = f["path"].GetString();
      const bool ref = f["ref"].GetBool();
      const auto path = ref ? shown : edir / shown;
      if (hex(hash_path(path)) != f["hash"].GetString()) {
        throw Step_error("checkpoint", std::format("the entry checkpoint of {} is stale: {} changed after it was written", s.name, path.string()),
                         "a later step or another run overwrote it; rerun the flow (or from an earlier step)");
      }
      out.files.push_back({shown, ref});
    }
  }
  // (4) the binary
  out.dir = edir;
  out.binary_differs = std::string_view(doc["binary"].GetString()) != hex(binary_hash());
  if (out.binary_differs && plan_.strict_binary) {
    throw Step_error("checkpoint", std::format("the entry checkpoint of {} was written by another binary", s.name),
                     "drop --strict-binary to accept it (results are byte-identical only for the same binary)");
  }
  out.state = livehd::file_utils::read_file((edir / "state.json").string()).value_or("");
  return out;
}

void Workdir_steps::close(bool completed) {
  if (mode_ == Mode::off) {
    return;
  }
  if (completed) {
    for (const auto& s : kSteps) {
      if (written_.contains(s.name) || before_from(s.name)) {
        continue;
      }
      write_manifest(s, "skipped", 0, {});
    }
  }
  write_index();
}

void Workdir_steps::write_index() const {
  std::string text = std::format(R"({{"schema":1,"generation":{},"steps":[)", generation_);
  bool first = true;
  for (const auto& s : kSteps) {
    const auto doc = read_json(root_ / dir_name(s) / "manifest.json");
    if (!doc.IsObject()) {
      continue;
    }
    text += std::format(R"({}{{"ordinal":{},"step":"{}","status":"{}","generation":{}}})", first ? "" : ",", s.ordinal, s.name, doc["status"].GetString(),
                        doc["generation"].GetUint64());
    first = false;
  }
  write_json(root_ / "index.json", text + "]}");
}

std::string Workdir_steps::list(const fs::path& workdir) {
  const auto root = workdir / "steps";
  std::string out = std::format("{:<4} {:<30} {:<8} {:>9} {:<9} {:>12}\n", "NNN", "step", "status", "seconds", "restart", "entry_bytes");
  uint64_t newest_before = 0;  // the newest generation of the steps listed so far
  for (const auto& s : kSteps) {
    const auto doc = read_json(root / dir_name(s) / "manifest.json");
    std::string status = "missing", seconds = "", restart = s.entry ? "entry" : s.rerun ? "rerun" : "", bytes = "";
    const uint64_t earlier = newest_before;
    if (doc.IsObject()) {
      status = doc["status"].GetString();
      const uint64_t g = doc["generation"].GetUint64();
      if (g < newest_before) {
        status = "stale";
      }
      newest_before = std::max(newest_before, g);
      if (doc.HasMember("stats") && doc["stats"].HasMember("seconds")) {
        seconds = std::format("{:.1f}", doc["stats"]["seconds"].GetDouble());
      }
    }
    if (s.entry) {
      const auto entry = read_json(root / dir_name(s) / "entry" / "entry.json");
      if (entry.IsObject()) {
        bytes = std::to_string(entry["bytes"].GetUint64());
        if (entry["generation"].GetUint64() < earlier) {
          // an earlier step ran after the entry was written (checked again, with the files, by --from)
          restart = "stale";
        }
      } else {
        restart = "none";
      }
    }
    out += std::format("{:<4} {:<30} {:<8} {:>9} {:<9} {:>12}\n", s.ordinal, s.name, status, seconds, restart, bytes);
  }
  return out;
}

}  // namespace lhd::steps
