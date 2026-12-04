// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// The agent channel of the placement GUI (.claude/skills/livehd/agent_socket.md): a local process (an assistant, a script) asks
// questions and paints on the page. Highlights and the selection live in the session, so the page and the agent see the
// same thing; "critical" is answered by the flow thread through the timing provider.
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <thread>
#include <unordered_set>

#include "core/file_utils.hpp"
#include "core/hash_util.hpp"
#include "core/job_manager.hpp"
#include "gui_centroid.hpp"
#include "gui_clock.hpp"
#include "gui_geometry.hpp"
#include "gui_scan.hpp"
#include "gui_session.hpp"
#include "gui_target.hpp"
#include "gui_tracks.hpp"
#include "gui_wire.hpp"
#include "gui_worker.hpp"
#include "pass/place/macro_state.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "re2/re2.h"

namespace livehd::placement::gui {

namespace {
bool below_instance(std::string_view name, std::string_view hierarchy) {
  return name.size() > hierarchy.size() && name.starts_with(hierarchy)
         && (name[hierarchy.size()] == '.' || name[hierarchy.size()] == '/');
}

// The instances a request names: `where` (a target, gui_target.hpp) and/or the older chunk, hierarchy, source_file and kind
// keys, which are the same selectors spelled as fields. Nothing: the request names no set, or `why` says what is wrong.
std::optional<std::vector<std::string>> instance_members(const Scene& scene, const rapidjson::Value& request, std::string* why = nullptr) {
  std::string error;
  const auto  refuse = [&](std::string reason) {
    if (why) {
      *why = std::move(reason);
    }
    return std::nullopt;
  };
  std::vector<Target_term> terms{{"kind", "instances"}};
  if (request.HasMember("where")) {
    if (!request["where"].IsString()) {
      return refuse("where is a target selector string here (help topic=target)");
    }
    auto parsed = parse_target({request["where"].GetString(), request["where"].GetStringLength()}, error);
    if (!error.empty()) {
      return refuse(error);
    }
    terms.insert(terms.end(), std::make_move_iterator(parsed.begin()), std::make_move_iterator(parsed.end()));
  }
  bool named = request.HasMember("where");
  for (const auto& [key, selector] : {std::pair{"chunk", "chunk"}, std::pair{"hierarchy", "hier"}, std::pair{"source_file", "src"}}) {
    if (!request.HasMember(key)) {
      continue;
    }
    if (!request[key].IsString() || !request[key].GetStringLength()) {
      return refuse(std::string(key) + " must be a non-empty string");
    }
    terms.push_back({selector, request[key].GetString()});
    named = true;
  }
  if (request.HasMember("kind")) {
    const std::string kind = request["kind"].IsString() ? request["kind"].GetString() : "";
    if (kind != "all" && kind != "macros" && kind != "flops") {
      return refuse("kind is all, macros or flops");
    }
    if (kind != "all") {
      terms.push_back({"kind", kind == "flops" ? "regs" : "macros"});
    }
  }
  if (!named) {
    return refuse("name the members with where=TARGET, or a bound chunk, hierarchy or source_file");
  }
  const auto found = resolve_target(Target_view{scene}, terms, error);
  if (!error.empty()) {
    return refuse(error);
  }
  std::vector<std::string> names;
  names.reserve(found.size());
  for (const int i : found) {
    names.push_back(scene.nodes[size_t(i)].name);
  }
  return names;
}

std::string esc(const std::string& s) {
  std::string out;
  for (const unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          out += std::format("\\u{:04x}", unsigned(c));
        } else {
          out += char(c);
        }
    }
  }
  return out;
}
std::string num(double v) { return std::isfinite(v) ? std::format("{}", v) : "null"; }
std::string err_json(const std::string& why) { return std::format(R"({{"ok":false,"error":"{}"}})", esc(why)); }
std::string metric_delta(const rapidjson::Value& reference, const rapidjson::Value& candidate, const char* key) {
  const auto& a = reference[key];
  const auto& b = candidate[key];
  return a.IsNumber() && b.IsNumber() ? num(b.GetDouble() - a.GetDouble()) : "null";
}
bool same_endpoints(const rapidjson::Value& a, const rapidjson::Value& b) {
  return a["endpoints"] == b["endpoints"] && a["population"] == b["population"] && a["clock_population"] == b["clock_population"];
}
bool compatible_score(const rapidjson::Value& x, const rapidjson::Value& y, bool matched, bool same_routing) {
  bool        same_score = x["quality"]["estimator"] == y["quality"]["estimator"];
  const auto& left       = x["quality"]["components"];
  const auto& right      = y["quality"]["components"];
  if (left.Size() != right.Size()) {
    same_score = false;
  }
  for (unsigned i = 0; same_score && i < left.Size(); ++i) {
    for (const auto* key : {"loss", "weight", "half"}) {
      same_score &= left[i][key] == right[i][key];
    }
    if (left[i]["weight"].GetDouble() > 0) {
      const std::string_view loss(left[i]["loss"].GetString());
      if (loss == "negative_wns_ps" || loss == "negative_tns_ps") {
        same_score &= matched;
      } else if (loss == "routing_overflow" || loss == "overflow_bin_share") {
        same_score &= same_routing;
      }
    }
  }
  return same_score;
}
std::string timing_groups(const rapidjson::Value& a, const rapidjson::Value& b, const char* key) {
  if (!a.IsObject() || !b.IsObject() || !a.HasMember(key) || !b.HasMember(key)) {
    return "null";
  }
  const auto& left = a[key];
  const auto& right = b[key];
  std::set<std::string> names;
  for (const auto* groups : {&left, &right}) {
    for (const auto& item : groups->GetObject()) {
      names.insert(item.name.GetString());
    }
  }
  std::string rows;
  for (const auto& name : names) {
    const auto x = left.FindMember(name.c_str()), y = right.FindMember(name.c_str());
    const bool has_left = x != left.MemberEnd(), has_right = y != right.MemberEnd();
    const bool matched = has_left && has_right && same_endpoints(x->value, y->value);
    auto delta = [&](const char* metric) { return matched ? metric_delta(x->value, y->value, metric) : "null"; };
    rows += std::format(R"({}"{}":{{"coverage":"{}","reference_endpoints":{},"candidate_endpoints":{},"wns_ps":{},"tns_ps":{},"failing":{}}})",
                        rows.empty() ? "" : ",", esc(name), matched ? "matched" : "changed",
                        has_left ? x->value["endpoints"].GetUint() : 0, has_right ? y->value["endpoints"].GetUint() : 0,
                        delta("wns_ps"), delta("tns_ps"), delta("failing"));
  }
  return "{" + rows + "}";
}
// Only physical recipe inputs can be overridden by an exploration. Runtime,
// admission and output paths belong to the session. Values use the CLI spelling.
std::string replay_flags(const rapidjson::Value& request, Restart_request& checkpoint) {
  if (!request.HasMember("set")) {
    return {};
  }
  const auto& values = request["set"];
  if (!values.IsObject()) {
    return "set requires a physical option map";
  }
  static const std::set<std::string> allowed{"lhd.seed",
                                             "synth.place.aspect",
                                             "synth.place.utilization",
                                             "synth.place.area",
                                             "synth.place.die",
                                             "synth.place.core",
                                             "synth.place.density",
                                             "synth.place.halo",
                                             "synth.place.iterations"};
  const bool clock_variant = request.HasMember("clock_variant") && request["clock_variant"] == true;
  for (const auto& field : values.GetObject()) {
    const std::string key(field.name.GetString(), field.name.GetStringLength());
    if (!field.value.IsString() || field.value.GetStringLength() != std::strlen(field.value.GetString())) {
      return "replay override values must be CLI strings";
    }
    if (clock_variant && key.starts_with("synth.place.pcrs.") && key != "synth.place.pcrs.clock") {
      rapidjson::Document change(rapidjson::kObjectType);
      auto& alloc = change.GetAllocator();
      change.AddMember("op", "option", alloc).AddMember("key", rapidjson::Value(field.name, alloc), alloc)
          .AddMember("value", rapidjson::Value(field.value, alloc), alloc);
      Clock_edits staged;
      bool changed = false;
      clock_edit(Scene{}, staged, change, changed);
      if (!changed) {
        return "unsupported clock replay override " + key;
      }
    } else if (!allowed.contains(key) && !(clock_variant && key == "synth.place.pcrs.clock" && field.value == "true")) {
      return "unsupported replay override " + key;
    }
    if (!checkpoint.set.emplace(key, field.value.GetString()).second) {
      return "repeated replay override " + key;
    }
  }
  return {};
}
const char* kind_name(Kind k) {
  switch (k) {
    case Kind::cell: return "cell";
    case Kind::macro: return "macro";
    case Kind::fixed: return "fixed";
    case Kind::blockage: return "blockage";
    case Kind::io: return "io";
  }
  return "?";
}
// #rgb .. #rrggbbaa, or a CSS colour name; nothing else reaches the page's style.
bool valid_color(const std::string& c) {
  if (c.size() >= 4 && c.size() <= 9 && c[0] == '#') {
    return std::all_of(c.begin() + 1, c.end(), [](unsigned char ch) { return std::isxdigit(ch) != 0; });
  }
  return c.size() >= 3 && c.size() <= 20 && std::all_of(c.begin(), c.end(), [](unsigned char ch) { return std::isalpha(ch) != 0; });
}
// Full result details have a byte budget. Every closed experiment keeps its
// identifying fields, final status, measured metrics and cost for the life of the session.
std::string compact_history(const std::string& record) {
  rapidjson::Document d;
  d.Parse<rapidjson::kParseFullPrecisionFlag>(record.c_str());
  auto& a = d.GetAllocator();
  for (const std::string name : {"patch", "segment"}) {
    if (!d.HasMember(name.c_str()) || d[name.c_str()].IsNull()) {
      continue;
    }
    const auto& patch = d[name.c_str()];
    const auto commands = patch.IsArray() ? patch.Size() : 1u;
    rapidjson::StringBuffer serialized;
    rapidjson::Writer<rapidjson::StringBuffer> writer(serialized);
    patch.Accept(writer);
    d.AddMember(rapidjson::Value((name + "_commands").c_str(), a).Move(), commands, a);
    const auto hash = std::format("{:016x}", hash_util::fnv1a64(std::string_view(serialized.GetString(), serialized.GetSize())));
    d.AddMember(rapidjson::Value((name + "_hash").c_str(), a), rapidjson::Value(hash.c_str(), a), a);
    d.RemoveMember(name.c_str());
  }
  for (auto key : {"signature", "geometry", "set"}) {
    d.RemoveMember(key);
  }
  if (d.HasMember("annotation") && d["annotation"].IsString() && d["annotation"].GetStringLength() > 256) {
    const auto original = d["annotation"].GetStringLength();
    const auto* message = d["annotation"].GetString();
    size_t length = 256;
    while ((static_cast<unsigned char>(message[length]) & 0xc0) == 0x80) {
      --length;
    }
    const std::string prefix(message, length);
    d["annotation"].SetString(prefix.c_str(), prefix.size(), a);
    d.AddMember("annotation_bytes", original, a);
  }
  for (auto field : {"result", "last_measurement"}) {
    if (!d.HasMember(field) || !d[field].IsObject()) {
      continue;
    }
    auto& result = d[field];
    result.RemoveMember("signature");
    if (result.HasMember("summary") && result["summary"].IsObject()) {
      auto& timing = result["summary"]["timing"];
      if (timing.HasMember("endpoints") && timing["endpoints"].IsObject()) {
        // The number of clocks can grow with the design. Keep totals and the bounded path families.
        timing["endpoints"].RemoveMember("capture_clocks");
        timing["endpoints"].RemoveMember("clock_periods_ps");
        timing["endpoints"].RemoveMember("clock_periods_ns");
        timing["endpoints"].RemoveMember("constraint_issues");
      }
    }
    if (result.HasMember("validation") && result["validation"].IsObject()) {
      auto& validation = result["validation"];
      validation.RemoveMember("inputs");
      validation.RemoveMember("sha256");
      if (validation.HasMember("setup_timing") && validation["setup_timing"].IsObject()) {
        auto& timing = validation["setup_timing"];
        if (timing.HasMember("endpoints") && timing["endpoints"].IsObject()) {
          timing["endpoints"].RemoveMember("capture_clocks");
          timing["endpoints"].RemoveMember("clock_periods_ns");
        }
      }
    }
  }
  d.AddMember("details_evicted", true, a);
  rapidjson::StringBuffer output;
  rapidjson::Writer<rapidjson::StringBuffer> writer(output);
  d.Accept(writer);
  return {output.GetString(), output.GetSize()};
}
constexpr size_t kMaxNames = 200000;
}  // namespace

std::string Session::node_details_locked(size_t i) const {
  if (!scene_ || i >= scene_->nodes.size()) {
    return "null";
  }
  const auto&  n   = scene_->nodes[i];
  const double um  = scene_->dbu_per_um > 0 ? scene_->dbu_per_um : 1;
  const double x   = frame_ && i < frame_->x.size() ? double(frame_->x[i]) : 0, y = frame_ && i < frame_->y.size() ? double(frame_->y[i]) : 0;
  std::string  orientations;
  for (const auto& value : n.allowed_orientations) {
    orientations += std::format(R"({}"{}")", orientations.empty() ? "" : ",", esc(value));
  }
  std::string             locations;
  std::array<unsigned, 4> sides{};
  for (const auto& pin : n.signal_pins) {
    const std::array distance{pin.x, n.w - pin.x, pin.y, n.h - pin.y};
    ++sides[std::ranges::min_element(distance) - distance.begin()];
    locations += std::format(R"({}{{"pin":"{}","x":{},"y":{}}})",
                             locations.empty() ? "" : ",",
                             esc(pin.name),
                             num(x + pin.x),
                             num(y + pin.y));
  }
  auto out = std::format(
      R"({{"name":"{}","kind":"{}","register":{},"master":"{}","class":"{}","x_um":{},"y_um":{},"w_um":{},"h_um":{},"area_um2":{},"movable":{},"pinned":{},"pins":{},"orient":"{}","allowed_orientations":[{}],"signal_pins_dbu":[{}],"pin_sides":{{"left":{},"right":{},"bottom":{},"top":{}}}}})",
      esc(n.name),
      kind_name(n.kind),
      n.seq ? "true" : "false",
      esc(n.master),
      esc(n.klass),
      num(x / um),
      num(y / um),
      num(n.w / um),
      num(n.h / um),
      num(n.w * n.h / (um * um)),
      n.movable ? "true" : "false",
      pins_.contains(n.name) ? "true" : "false",
      n.pins,
      esc(n.orient),
      orientations,
      locations,
      sides[0],
      sides[1],
      sides[2],
      sides[3]);
  if (n.kind == Kind::macro || n.kind == Kind::fixed) {
    out.pop_back();  // the routing-track constraint a pinned or fixed pose must meet
    out += std::format(R"(,"track_check":"{}"}})", esc(track_describe(*scene_, i, n.orient)));
  }
  return out;
}

void Session::set_selection_locked(std::vector<std::string> names) {
  selection_count_ = names.size();
  if (names.size() > 5000) {
    names.resize(5000);
  }
  selection_ = std::move(names);
  ++sel_version_;
  bump_locked();
}

int Session::add_highlight_locked(const std::string& label, const std::string& color, const std::string& regex, const std::string& scope,
                                  std::vector<std::string> names, bool truncated) {
  std::erase_if(highlights_, [&](const Highlight& h) { return h.label == label; });  // the same label repaints
  Highlight h;
  h.id        = next_highlight_++;
  h.label     = label;
  h.color     = color;
  h.regex     = regex;
  h.scope     = scope;
  h.names     = std::move(names);
  h.truncated = truncated;
  highlights_.push_back(std::move(h));
  ++hl_version_;
  bump_locked();
  return highlights_.back().id;
}

std::string Session::highlights_json() const {
  std::lock_guard lk(m_);
  std::string     out = std::format(R"({{"v":{},"h":[)", hl_version_);
  for (size_t k = 0; k < highlights_.size(); ++k) {
    const auto& h = highlights_[k];
    std::string idx;
    size_t      count = 0;
    if (scene_) {
      for (const auto& name : h.names) {
        if (const auto it = scene_->index.find(name); it != scene_->index.end()) {
          idx += (count ? "," : "") + std::to_string(it->second);
          ++count;
        }
      }
    }
    out += std::format(R"({}{{"id":{},"label":"{}","color":"{}","regex":"{}","scope":"{}","total":{},"count":{},"truncated":{},"idx":[{}]}})", k ? "," : "",
                       h.id, esc(h.label), esc(h.color), esc(h.regex), esc(h.scope), h.names.size(), count, h.truncated ? "true" : "false", idx);
  }
  return out + "]}";
}

std::string Session::selection_json() const {
  std::lock_guard lk(m_);
  std::string     idx;
  size_t          count = 0;
  if (scene_) {
    for (const auto& name : selection_) {
      if (const auto it = scene_->index.find(name); it != scene_->index.end()) {
        idx += (count ? "," : "") + std::to_string(it->second);
        ++count;
      }
    }
  }
  return std::format(R"({{"v":{},"n":{},"idx":[{}]}})", sel_version_, selection_count_, idx);
}

std::string Session::Background::status() const {
  if (!terminal_row.empty()) {
    return terminal_row;
  }
  const bool terminal = worker ? worker->terminal() : state != "queued" && state != "starting";
  auto                row = worker ? worker->status()
                                   : std::format(R"({{"id":"{}","tier":"{}","state":"{}","reason":"{}"}})", id, tier, state, esc(reason));
  rapidjson::Document details;
  details.Parse(row.c_str());
  const double worker_s = details.HasMember("worker_s") ? details["worker_s"].GetDouble()
                          : admitted != decltype(admitted){} && finished != decltype(finished){}
                              ? std::chrono::duration<double>(finished - admitted).count() : 0;
  const auto   now       = std::chrono::steady_clock::now();
  const auto   queue_end = admitted != decltype(admitted){} ? admitted : finished != decltype(finished){} ? finished : now;
  const auto   queue_s   = std::chrono::duration<double>(queue_end - submitted).count();
  row.pop_back();
  row        += R"(,"set":{)";
  bool first  = true;
  for (const auto& [key, value] : checkpoint.set) {
    row   += std::format(R"({}"{}":"{}")", first ? "" : ",", esc(key), esc(value));
    first  = false;
  }
  row += "}";
  if (worker && !reason.empty()) {
    row += std::format(R"(,"worker_selection_reason":"{}")", esc(reason));
  }
  if (!worker && state == "queued" && (waiting_for_memory || waiting_for_admission)) {
    row += std::format(R"(,"queue_reason":"{}")", waiting_for_memory ? "session memory reservation" : "shared CPU or memory admission");
  }
  if (timing_call_limit >= 0) {
    row += std::format(R"(,"timing_call_limit":{})", timing_call_limit);
  }
  if (deadline_s) {
    row += std::format(R"(,"deadline_s":{})", deadline_s);
  }
  if (!until.empty()) {
    row += std::format(R"(,"until":"{}")", esc(until));
  }
  if (!measure_maps) {
    row += R"(,"maps":false)";
  }
  if (tier == "T4") {
    row += std::format(R"(,"placement_seconds":{},"placement_time_source":"{}")", placement_seconds, placement_time_source);
  }
  if (tier == "T3") {
    row += std::format(R"(,"repair_policy":{{"sizing":{},"buffering":{},"resynthesis":{}}},"budget":{{"repair_trials":{}}})",
                       repair_mode.contains("sizing"),
                       repair_mode.contains("buffering"),
                       repair_mode.contains("resynthesis"),
                       repair_limit);
  }
  row += std::format(
      R"(,"mode":"background","parent":"{}","label":"{}","client":"{}","annotation":"{}","baseline":"{}","baseline_frame":{},"gate":"{}","trace_seq":{},"queue_s":{},"elapsed_s":{},"active_cells":{},"scope_recipe":"{}","estimator":"{}","patch":{}}})",
      esc(parent),
      esc(label),
      esc(client),
      esc(annotation),
      baseline,
      frame,
      esc(checkpoint.label),
      checkpoint.seq,
      queue_s,
      queue_s + worker_s,
      active_cells,
      scope_key,
      esc(estimator),
      patch.empty() ? "[]" : patch);
  if (terminal) {
    terminal_row = row;
  }
  return row;
}

std::string Session::foreground_status_locked() const {
  auto status = foreground_->status();
  status.pop_back();
  std::string flags;
  for (const auto& [key, value] : foreground_flags_) {
    flags += std::format(R"({}"{}":"{}")", flags.empty() ? "" : ",", esc(key), esc(value));
  }
  return status + std::format(R"(,"baseline_frame":{},"label":"{}","annotation":"{}","client":"{}","set":{{{}}}}})",
                              foreground_frame_, esc(foreground_label_), esc(foreground_annotation_), esc(foreground_client_), flags);
}

std::string Session::snapshot_reason_locked() const {
  const bool ready = snapshot_owner_ && snapshot_baseline_ == baseline_identity_locked();
  return !cfg_.snapshot_available          ? "the configured timing engine requires spawned replay"
               : cfg_.explore_worker == "replay" ? "replay selected by configuration"
               : ready                           ? ""
               : snapshot_attempt_ == baseline_identity_locked() && !snapshot_reason_.empty()
                   ? snapshot_reason_
                   : "a frozen timing checkpoint is created on first use";
}
bool Session::queue_full_locked() const {
  return std::ranges::count_if(background_, [](const auto& pair) { return !pair.second.worker && pair.second.state == "queued"; })
         >= cfg_.explore_queue;
}
uint64_t Session::memory_prediction(size_t nodes, bool full_replay) const {
  const auto from_nodes = Job_manager::global().stats()[static_cast<unsigned>(Job_class::place_explore)].predicted_bytes(nodes);
  // Replay reconstructs the entire evaluator. The retained main evaluator supplies a measured lower estimate even
  // for the first replay, before the admission table has seen a completed worker for this design.
  return full_replay && cfg_.session_root_pid > 0 ? std::max(from_nodes, process_rss(cfg_.session_root_pid)) : from_nodes;
}
bool Session::memory_fits_locked(uint64_t additional) const {
  if (!cfg_.session_memory_bytes) {
    return true;
  }
  uint64_t available = cfg_.session_memory_bytes;
  const auto charge = [&](uint64_t bytes) {
    if (bytes > available) {
      return false;
    }
    available -= bytes;
    return true;
  };
  if (!charge(process_tree_rss(cfg_.session_root_pid)) || !charge(additional) || !charge(checkpoint_reserved_bytes_)
      || (foreground_ && !charge(foreground_->unallocated_memory(foreground_reserved_bytes_)))) {
    return false;
  }
  for (const auto& [id, job] : background_) {
    // Newly admitted workers may still be small. Reserve their predicted growth as well as their current RSS.
    if (job.worker && !charge(job.worker->unallocated_memory(job.reserved_bytes))) {
      return false;
    }
    if (!job.worker && job.state == "starting" && !charge(job.reserved_bytes)) {
      return false;
    }
  }
  return true;
}
std::string Session::exploration_limits_locked() const {
  size_t queued = 0, running = 0;
  for (const auto& [id, job] : background_) {
    if (job.worker) {
      running += !job.worker->terminal();
    } else {
      queued  += job.state == "queued";
      running += job.state == "starting";
    }
  }
  return std::format(
      R"({{"lhd_jobs":{},"background_slots":{},"running":{},"queued":{},"max_queued":{},"open":{},"max_open":{},"timeout_s":{},"threads_per_worker":{},"memory_mb_per_worker":{},"session_memory_bytes":{},"disk_mb_per_worker":{},"history_limit_mb":{},"history_evicted":{}}})",
      Job_manager::global().ceiling(),
      cfg_.explore_jobs,
      running,
      queued,
      cfg_.explore_queue,
      background_.size() + geometry_results_.size() + bool(foreground_),
      cfg_.explore_open,
      cfg_.explore_timeout,
      cfg_.explore_threads,
      cfg_.worker_memory_mb,
      cfg_.session_memory_bytes,
      cfg_.worker_disk_mb,
      cfg_.history_result_mb,
      history_evicted_);
}
void Session::dispatch_explorations(std::stop_token stop) {
  std::unique_lock lock(m_);
  while (!stop.stop_requested()) {
    std::set<std::pair<std::string, std::string>> observations;
    if (!cfg_.experiment_path.empty()) {
      for (auto& [id, job] : background_) {
        if (job.completion_seen || !trial_groups_.contains(job.client)) {
          continue;
        }
        const bool terminal = job.worker ? job.worker->terminal() : job.state != "queued" && job.state != "starting";
        if (terminal) {
          observations.emplace(job.client, job.tier);
          job.completion_seen = true;
        }
      }
    }
    if (!observations.empty()) {
      cv_.notify_all();
      lock.unlock();
      for (const auto& [trial, tier] : observations) {
        rapidjson::Document where(rapidjson::kObjectType);
        auto& a = where.GetAllocator();
        where.AddMember("trial", rapidjson::Value(trial.c_str(), a), a)
            .AddMember("tier", rapidjson::Value(tier.c_str(), a), a);
        trial_call(where, "observe_trial");
      }
      lock.lock();
      if (stop.stop_requested()) {
        return;
      }
    }
    size_t running = 0, heavy = 0;
    for (const auto& [id, job] : background_) {
      if ((job.tier == "T3" || job.tier == "T4") && job.worker && !job.worker->terminal()) {
        ++heavy;
      }
    }
    std::map<std::string, Background*> clients;
    for (auto& [id, job] : background_) {
      if (job.worker) {
        running += !job.worker->terminal();
        continue;
      }
      if (job.state == "starting") {
        ++running;
      }
      if (job.state != "queued") {
        continue;
      }
      if (job.parent == "main" && (!frame_ || job.frame != frame_->id || job.baseline != baseline_identity_locked()
          || (state_name_ != "gate" && state_name_ != "paused") || gate_name_ != job.checkpoint.label)) {
        job.state    = "stale";
        job.finished = std::chrono::steady_clock::now();
        job.reason   = "baseline gate or frame changed";
        continue;
      }
      if (std::chrono::steady_clock::now() - job.submitted > std::chrono::seconds(job.deadline_s ? job.deadline_s : cfg_.timeout_for(job.tier))) {
        job.finished = std::chrono::steady_clock::now();
        job.state    = "timed_out";
        job.reason   = job.waiting_for_memory ? "queue admission deadline reached waiting for session memory" : "queue admission deadline reached";
        cv_.notify_all();
        continue;
      }
      if ((job.tier == "T3" || job.tier == "T4") && heavy >= size_t(cfg_.heavy_jobs)) {
        continue;
      }
      if (job.worker_kind != "replay" && (job.tier == "T1" || job.tier == "T2") && job.baseline != snapshot_baseline_) {
        if (snapshot_attempt_ != job.baseline) {
          continue;
        }
        if (job.worker_kind == "snapshot") {
          job.state    = snapshot_reason_.starts_with("session memory budget") ? "budget_exhausted" : "failed";
          job.reason   = snapshot_reason_;
          job.finished = std::chrono::steady_clock::now();
          continue;
        }
        job.worker_kind = "replay";
        job.reason      = snapshot_reason_;
      }
      if (job.worker_kind != "replay" && job.until == "gp_end" && snapshot_owner_ && !snapshot_owner_->carries_gp()) {
        job.reason = "the current checkpoint cannot retain native GP";
        if (job.worker_kind == "snapshot") {
          job.state    = "failed";
          job.finished = std::chrono::steady_clock::now();
          continue;
        }
        job.worker_kind = "replay";
      }
      // Select the oldest pending request of each client first.
      auto& first = clients[job.client];
      if (!first || job.submitted < first->submitted) {
        first = &job;
      }
    }
    if (!clients.empty() && running < size_t(cfg_.explore_jobs)) {
      auto it = clients.upper_bound(last_client_);
      if (it == clients.end()) {
        it = clients.begin();
      }
      auto& job  = *it->second;
      const bool snapshot = (job.tier == "T1" || job.tier == "T2") && job.worker_kind != "replay" && snapshot_owner_
                            && job.baseline == snapshot_baseline_;
      const auto prediction = memory_prediction(job.baseline_nodes, !snapshot && job.tier != "T4");
      if (!memory_fits_locked(prediction)) {
        job.waiting_for_memory = true;
        last_client_ = job.client;
        if (!running && !checkpoint_reserved_bytes_) {
          job.reason = "session memory budget cannot accommodate the predicted worker";
          job.state = "budget_exhausted";
          job.finished = std::chrono::steady_clock::now();
          cv_.notify_all();
        } else {
          jobs_changed_.wait_for(lock, std::chrono::milliseconds(100));
        }
        continue;
      }
      job.waiting_for_memory = false;
      auto slot = Job_manager::global().try_acquire(Job_class::place_explore, job.baseline_nodes, prediction, false, 1,
                                                   snapshot ? 1 : cfg_.explore_threads);
      job.waiting_for_admission = !slot;
      if (slot) {
        try {
          job.admitted = std::chrono::steady_clock::now();
          job.reserved_bytes = prediction;
          Config worker_config = cfg_;
          worker_config.timing_call_limit = job.timing_call_limit;
          if (job.tier != "T4") {
            worker_config.score = job.score;
            worker_config.score_estimator = job.estimator;
          }
          const int duration = job.deadline_s ? job.deadline_s : cfg_.timeout_for(job.tier);
          worker_config.worker_deadline = job.submitted + std::chrono::seconds(duration);
          if (job.tier == "T4") {
            job.worker = std::make_shared<Replay_worker>(worker_config,
                                                         scratch_root_locked(),
                                                         job.id,
                                                         job.validation_document,
                                                         job.placement_seconds,
                                                         std::move(slot));
            job.validation_document.reset();
          } else if (snapshot) {
            job.worker = std::make_shared<Replay_worker>(worker_config,
                                                         scratch_root_locked(),
                                                         job.id,
                                                         job.baseline,
                                                         job.patch.empty() ? "[]" : job.patch,
                                                         std::move(slot),
                                                         snapshot_owner_,
                                                         job.until=="gp_end" ? "@gp_end" : job.relax,
                                                         job.measure_maps);
          } else {
            job.worker = std::make_shared<Replay_worker>(worker_config,
                                                         scratch_root_locked(),
                                                         job.id,
                                                         job.checkpoint,
                                                         job.baseline,
                                                         std::move(slot),
                                                         job.tier,
                                                         job.patch,
                                                         job.relax,
                                                         job.repair_mode,
                                                         job.repair_limit,
                                                         job.until);
          }
          job.checkpoint.captured_trace.reset();
          job.state    = "running";
          last_client_ = job.client;
        } catch (const std::exception& e) {
          job.state    = "failed";
          job.reason   = e.what();
          job.finished = std::chrono::steady_clock::now();
        }
        cv_.notify_all();
        continue;
      }
    }
    jobs_changed_.wait_for(lock, std::chrono::milliseconds(100));
  }
}

std::string Session::exploration_get(const std::string& id, const std::string& route) const {
  std::shared_ptr<Replay_worker> worker;
  std::shared_ptr<Session>       geometry;
  {
    std::lock_guard lock(m_);
    if (const auto found = geometry_results_.find(id); found != geometry_results_.end()) {
      geometry = found->second.document;
    } else if (const auto job = background_.find(id); job != background_.end()) {
      worker = job->second.worker;
    } else if (!foreground_ || id != foreground_id_) {
      throw std::runtime_error("unknown exploration");
    } else {
      worker = foreground_;
    }
  }
  if (geometry) {
    return geometry->read_document(route);
  }
  if (!worker || (!worker->ready() && !route.starts_with("/validation/"))) {
    throw std::runtime_error("exploration not ready");
  }
  return worker->get(route);
}
bool Session::discard_exploration(const std::string& id) {
  std::unique_lock lk(m_);
  if (closing_workers_.contains(id)) {
    return false;
  }
  std::shared_ptr<Replay_worker> worker;
  if (auto job = background_.find(id); job != background_.end()) {
    worker = job->second.worker;
    if (!worker && job->second.state == "queued") {
      job->second.state = "cancelled";
    }
  } else if (foreground_ && foreground_id_ == id) {
    worker = foreground_;
  } else if (!geometry_results_.contains(id)) {
    return false;
  }
  if (worker) {
    // Keep the slot and ledger entry visible while the process group is stopping.
    const bool foreground = worker == foreground_;
    closing_workers_.insert(id);
    lk.unlock();
    worker->cancel();
    if (foreground) {
      worker->collect_foreground_history(uint64_t(cfg_.history_result_mb) << 20);
    }
    lk.lock();
    closing_workers_.erase(id);
  }
  std::string row;
  if (auto job = background_.find(id); job != background_.end()) {
    job->second.finished = std::chrono::steady_clock::now();
    row = job->second.status();
    background_.erase(job);
  } else if (auto geometry = geometry_results_.find(id); geometry != geometry_results_.end()) {
    row = geometry->second.summary;
    geometry_results_.erase(geometry);
  } else if (foreground_ && foreground_id_ == id) {
    row = foreground_status_locked();
    foreground_.reset();
    foreground_id_.clear();
    foreground_flags_.clear();
  } else {
    return false;
  }
  // Bound open jobs separately from the session's compact history.
  rapidjson::Document history;
  history.Parse<rapidjson::kParseFullPrecisionFlag>(row.c_str());
  history.AddMember("closed", true, history.GetAllocator());
  history.AddMember("close_reason", "discarded", history.GetAllocator());
  if (std::string_view(history["state"].GetString()) == "running"
      || std::string_view(history["state"].GetString()) == "starting") {
    history["state"].SetString("cancelled");
  }
  rapidjson::StringBuffer                    buf;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
  history.Accept(writer);
  closed_bytes_ += buf.GetSize();
  closed_workers_.emplace_back(id, std::string(buf.GetString(), buf.GetSize()));
  while (closed_bytes_ > (uint64_t(cfg_.history_result_mb) << 20)) {
    const auto& [old_id, oldest] = closed_workers_.front();
    closed_summaries_[old_id] = compact_history(oldest);
    closed_bytes_ -= oldest.size();
    closed_workers_.pop_front();
    ++history_evicted_;
  }
  jobs_changed_.notify_one();
  cv_.notify_all();
  bump_locked();
  return true;
}

std::string Session::submit_reply(const std::string& json, bool* accepted) {
  uint64_t sequence = 0;
  const auto why = submit(json, &sequence);
  if (accepted) {
    *accepted = why.empty();
  }
  if (!why.empty()) {
    return err_json(why);
  }
  return sequence ? std::format(R"({{"ok":true,"status":"queued","sequence":{}}})", sequence) : R"({"ok":true,"status":"applied"})";
}

std::string Session::record_trial_event(std::string_view event, const std::string& trial, const std::string& tier,
                                        std::string_view payload) const {
  if (cfg_.experiment_path.empty()) {
    return {};
  }
  file_utils::File_lock lock;
  std::string why;
  if (!lock.open(cfg_.experiment_path + ".lock", why) || !lock.exclusive()) {
    return why.empty() ? "cannot lock experiment journal" : why;
  }
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const auto entry = std::format(R"({{"schema_version":1,"event":"{}","trial":"{}","tier":"{}","timestamp_ms":{},"payload":{}}})" "\n",
                                 event, esc(trial), esc(tier), now, payload);
  const auto error = file_utils::append_file(cfg_.experiment_path, entry, true, true);
  return error ? "cannot append experiment journal: " + error.message() : std::string{};
}

std::string Session::archived_trials(const std::string& trial, const std::string& tier, bool events) const {
  std::map<std::string, std::string> rows;
  std::set<std::string> ids;
  std::string history;
  if (!cfg_.experiment_path.empty()) {
    std::ifstream file(cfg_.experiment_path);
    for (std::string line; std::getline(file, line);) {
      rapidjson::Document entry;
      entry.Parse(line.c_str());
      if (!entry.IsObject() || !entry.HasMember("schema_version") || entry["schema_version"] != 1
          || !entry.HasMember("trial") || !entry["trial"].IsString() || !entry.HasMember("event") || !entry["event"].IsString()
          || !entry.HasMember("tier") || !entry["tier"].IsString() || !entry.HasMember("payload")) {
        continue;
      }
      const std::string id = entry["trial"].GetString();
      ids.insert(id);
      if ((!trial.empty() && trial != id) || (!tier.empty() && entry["tier"] != tier.c_str())) {
        continue;
      }
      if (events) {
        history += (history.empty() ? "" : ",") + line;
      } else if (entry["event"] == "observed" || entry["event"] == "submitted") {
        auto& payload = entry["payload"];
        if (!payload.IsObject() || !payload.HasMember("branches") || !payload["branches"].IsObject()) {
          continue;
        }
        auto& row = rows[entry["tier"].GetString()];
        const auto active = [](const rapidjson::Value& branch) {
          return branch.IsObject() && branch.HasMember("state") && (branch["state"] == "queued" || branch["state"] == "running"
                                               || branch["state"] == "starting" || branch["state"] == "configuring");
        };
        rapidjson::Document old;
        old.Parse(row.c_str());
        auto& branches = payload["branches"];
        if (old.IsObject() && old.HasMember("branches") && old["branches"].IsObject()) {
          auto& alloc = entry.GetAllocator();
          for (const auto& branch : old["branches"].GetObject()) {
            const auto next = branches.FindMember(branch.name);
            if (next == branches.MemberEnd()) {
              branches.AddMember(rapidjson::Value(branch.name, alloc), rapidjson::Value(branch.value, alloc), alloc);
            } else if (active(next->value) && !active(branch.value)) {
              next->value.CopyFrom(branch.value, alloc);
            }
          }
        }
        row = metadata::canonical(payload);
      }
    }
  }
  if (events) {
    return R"({"ok":true,"events":[)" + history + "]}";
  }
  if (trial.empty()) {
    for (const auto& id : ids) {
      history += std::format(R"({}"{}")", history.empty() ? "" : ",", esc(id));
    }
    return R"({"ok":true,"trials":[)" + history + "]}";
  }
  if (rows.empty()) {
    return err_json("unknown trial or tier");
  }
  rapidjson::Document row;
  row.Parse(rows.rbegin()->second.c_str());
  row.AddMember("archived", true, row.GetAllocator());
  if (row.HasMember("branches") && row["branches"].IsObject()) {
    for (auto& branch : row["branches"].GetObject()) {
      auto& value = branch.value;
      if (value.IsObject() && value.HasMember("state") && (value["state"] == "queued" || value["state"] == "running" || value["state"] == "starting"
                                       || value["state"] == "configuring")) {
        value["state"].SetString("interrupted");
        if (value.HasMember("status")) {
          value["status"].SetString("interrupted");
        }
        if (value.HasMember("ok")) {
          value["ok"].SetBool(false);
        }
      }
    }
  }
  return metadata::canonical(row);
}

std::string Session::trial_call(const rapidjson::Value& req, std::string_view command) {
  const auto string = [&](const char* key, std::string fallback = {}) {
    return req.HasMember(key) && req[key].IsString() ? std::string(req[key].GetString(), req[key].GetStringLength()) : fallback;
  };
  const auto wait = req.HasMember("wait_ms") && req["wait_ms"].IsInt() ? req["wait_ms"].GetInt() : 0;
  if (wait < 0 || wait > 60000 || (req.HasMember("wait_ms") && !req["wait_ms"].IsInt())) {
    return err_json("wait_ms must be an integer in [0,60000]");
  }
  const auto call = [&](const rapidjson::Value& request) {
    rapidjson::Document reply;
    reply.Parse<rapidjson::kParseFullPrecisionFlag>(agent_call(metadata::canonical(request)).c_str());
    return reply;
  };
  const auto group_json = [&](const std::string& id, const Trial_group& group, const std::string& tier, int wait_ms,
                              bool* complete = nullptr) {
    rapidjson::Document out(rapidjson::kObjectType);
    auto& a = out.GetAllocator();
    auto json = [&](const std::string& v) { return rapidjson::Value(v.data(), rapidjson::SizeType(v.size()), a); };
    rapidjson::Value selection(rapidjson::kArrayType), stages(rapidjson::kArrayType), branches(rapidjson::kObjectType);
    for (const auto& name : group.selection) {
      selection.PushBack(json(name), a);
    }
    for (const auto& [stage, entries] : group.stages) {
      stages.PushBack(json(stage), a);
    }
    const auto stage = group.stages.find(tier);
    if (stage == group.stages.end()) {
      return err_json("unknown trial tier");
    }
    rapidjson::Document query(rapidjson::kObjectType);
    auto& qa = query.GetAllocator();
    rapidjson::Value ids(rapidjson::kArrayType);
    for (const auto& [name, receipt] : stage->second) {
      rapidjson::Document submitted;
      submitted.Parse(receipt.c_str());
      if (submitted.HasMember("id")) {
        ids.PushBack(rapidjson::Value(submitted["id"], qa), qa);
      }
    }
    rapidjson::Document status;
    if (!ids.Empty()) {
      query.AddMember("cmd", wait_ms ? rapidjson::Value("explore_wait") : rapidjson::Value("explorations"), qa);
      query.AddMember("ids", ids, qa).AddMember("timeout_ms", wait_ms, qa);
      status = call(query);
    }
    bool terminal = true;
    for (const auto& [name, receipt] : stage->second) {
      rapidjson::Document submitted;
      submitted.Parse(receipt.c_str());
      const rapidjson::Value* result = &submitted;
      if (submitted.HasMember("id") && status.IsObject() && status.HasMember("explorations")) {
        for (const auto& row : status["explorations"].GetArray()) {
          if (row["id"] == submitted["id"]) {
            result = &row;
            break;
          }
        }
      }
      rapidjson::Value row(*result, a);
      if (row.HasMember("state")) {
        row.AddMember("status", rapidjson::Value(row["state"], a), a);
        terminal &= row["state"] != "queued" && row["state"] != "starting" && row["state"] != "configuring"
                    && row["state"] != "running" && row["state"] != "ready";
        if (!row.HasMember("ok")) {
          row.AddMember("ok", row["state"] == "done" || row["state"] == "running" || row["state"] == "queued"
                              || row["state"] == "starting" || row["state"] == "configuring", a);
        }
      } else {
        row.AddMember("status", "rejected", a);
      }
      branches.AddMember(json(name), row, a);
    }
    if (complete) {
      *complete = terminal;
    }
    out.AddMember("ok", true, a).AddMember("trial", json(id), a).AddMember("baseline", json(group.baseline), a)
        .AddMember("frame", group.frame, a).AddMember("tier", json(tier), a).AddMember("hypothesis", json(group.hypothesis), a)
        .AddMember("selection", selection, a).AddMember("tiers", stages, a).AddMember("branches", branches, a);
    return metadata::canonical(out);
  };
  const auto observed = [&](const std::string& trial, const Trial_group& group, const std::string& tier, int wait_ms,
                            bool dispatched = false) {
    if (!group.stages.contains(tier)) {
      return err_json("unknown trial tier");
    }
    bool complete = false;
    auto reply = group_json(trial, group, tier, wait_ms, &complete);
    if ((complete || dispatched) && !cfg_.experiment_path.empty()) {
      std::lock_guard lock(trial_completion_mutex_);
      const auto key = std::pair{trial, tier};
      if (!completed_trial_stages_.contains(key)) {
        if (auto error = record_trial_event("observed", trial, tier, reply); !error.empty()) {
          return err_json(error);
        }
        if (complete) {
          completed_trial_stages_.insert(key);
        }
      }
    }
    return reply;
  };
  std::string id = string("trial");
  if (command == "history") {
    return archived_trials(id, string("tier"), true);
  }
  if (command == "trials" && id.empty()) {
    std::lock_guard lock(m_);
    if (!cfg_.experiment_path.empty()) {
      return archived_trials({}, {}, false);
    }
    std::string ids;
    for (const auto& [name, group] : trial_groups_) {
      ids += std::format(R"({}"{}")", ids.empty() ? "" : ",", esc(name));
    }
    return std::format(R"({{"ok":true,"trials":[{}]}})", ids);
  }
  if (command == "trial" || command == "screen") {
    const auto tier = command == "screen" ? std::string("T0") : string("tier", "T1");
    const auto target = string("target", "main");
    const bool targeted = req.HasMember("capture");
    if (targeted && (tier != "T3" || string("capture").empty() || req.HasMember("policy") || req.HasMember("set")
                     || req.HasMember("scope") || req.HasMember("worker") || req.HasMember("until"))) {
      return err_json("capture requires a T3 trial with a named flop and no policy, set, scope, worker or until override");
    }
    if (target != cfg_.target || (tier != "T0" && tier != "T1" && tier != "T2" && tier != "T3" && tier != "T4")) {
      return err_json("trial requires the current session and tier T0 through T4");
    }
    if (!req.HasMember("branches") || !req["branches"].IsObject() || req["branches"].ObjectEmpty()
        || req["branches"].MemberCount() >= unsigned(cfg_.explore_open)) {
      return err_json("supply named candidate branches and leave capacity for their control");
    }
    std::map<std::string, std::string> requests;
    bool clock_variants = false, placement_variants = false;
    for (const auto& item : req["branches"].GetObject()) {
      const std::string label(item.name.GetString(), item.name.GetStringLength());
      if (label.empty() || label == "control" || label == "main" || requests.contains(label)
          || !item.value.IsObject() || item.value.MemberCount() != 1
          || (!item.value.HasMember("copy") && !item.value.HasMember("mesh") && !item.value.HasMember("clock")
              && (!item.value.HasMember("moves") || !item.value["moves"].IsArray()))) {
        return err_json("each named candidate needs moves, copy, mesh or clock; control is generated automatically");
      }
      if (item.value.HasMember("clock")) {
        clock_variants = true;
        if (!item.value["clock"].IsObject() || item.value["clock"].ObjectEmpty()) {
          return err_json("clock needs scalar clock builder options");
        }
        requests.emplace(label, "[]");
        continue;
      }
      placement_variants = true;
      if (item.value.HasMember("copy")) {
        if (targeted || (tier != "T1" && tier != "T2")) {
          return err_json("copy is a T1 or T2 placement experiment");
        }
        requests.emplace(label, "[]");
        continue;
      }
      if (item.value.HasMember("mesh")) {
        if (targeted || (tier != "T0" && tier != "T1" && tier != "T2")) {
          return err_json("mesh requires T0, T1 or T2");
        }
        requests.emplace(label, "[]");
        continue;
      }
      std::set<std::string> names;
      std::string patch;
      for (const auto& move : item.value["moves"].GetArray()) {
        if (!move.IsObject() || move.MemberCount() != 3 || !move.HasMember("name") || !move["name"].IsString()
            || !move.HasMember("x_dbu") || !move["x_dbu"].IsInt64() || !move.HasMember("y_dbu") || !move["y_dbu"].IsInt64()) {
          return err_json("moves need name and integer x_dbu and y_dbu body coordinates");
        }
        std::string name(move["name"].GetString(), move["name"].GetStringLength());
        if (name.empty() || !names.insert(name).second) {
          return err_json("a branch must name each moved instance once");
        }
        patch += std::format(R"({}{{"cmd":"move","nodes":["{}"],"x":[{}],"y":[{}],"strict_pose":true}})",
                             patch.empty() ? "" : ",", esc(name), move["x_dbu"].GetInt64(), move["y_dbu"].GetInt64());
      }
      requests.emplace(label, "[" + patch + "]");
    }
    if (clock_variants && (placement_variants || tier != "T2" || req.HasMember("scope") || req.HasMember("set")
                           || req.HasMember("until") || req.HasMember("worker") || req.HasMember("budget"))) {
      return err_json("clock-only T2 branches run through CTS with the session recipe and their own clock options");
    }
    if (req.HasMember("replay_reference") && (!req["replay_reference"].IsBool() || (!clock_variants && !targeted))) {
      return err_json("replay_reference is a boolean for clock or capture trials");
    }
    const bool replay_reference = req.HasMember("replay_reference") && req["replay_reference"].GetBool();
    requests.emplace("control", "[]");
    std::optional<Box> neighborhood;
    const auto* scope = req.HasMember("scope") ? &req["scope"] : nullptr;
    const bool around = scope && scope->IsObject() && scope->HasMember("around");
    const bool preview = req.HasMember("preview") && req["preview"] == true;
    std::string capture;
    std::map<std::string, Clock_edits> clocks;
    Trial_group group;
    {
      std::lock_guard lock(m_);
      if (!frame_ || (state_name_ != "gate" && state_name_ != "paused") || !queue_.empty()) {
        return err_json("trial requires a stable placement gate");
      }
      Command expectation;
      if (auto why = parse_expectation(req, expectation); !why.empty()) {
        return err_json(why);
      }
      if (auto why = check_expectation_locked(expectation); !why.empty()) {
        return err_json(why);
      }
      if (clock_variants && (!frame_ || gate_name_ != "edit" || !scene_->clock_nets.empty())) {
        return err_json("clock rebuild trials need the pre-CTS edit gate");
      }
      for (const auto& branch : req["branches"].GetObject()) {
        if (branch.value.HasMember("clock")) {
          auto& staged = clocks[branch.name.GetString()];
          for (const auto& option : branch.value["clock"].GetObject()) {
            rapidjson::Document change(rapidjson::kObjectType);
            auto& a = change.GetAllocator();
            change.AddMember("op", "option", a).AddMember("key", rapidjson::Value(option.name, a), a)
                .AddMember("value", rapidjson::Value(option.value, a), a);
            bool changed = false;
            auto receipt = clock_edit(*scene_, staged, change, changed);
            if (!changed) {
              return receipt;
            }
          }
        }
        if (branch.value.HasMember("mesh")) {
          const auto& mesh = branch.value["mesh"];
          const auto vector = [&](const char* key) {
            return mesh.HasMember(key) && mesh[key].IsArray() && mesh[key].Size() == 2
                   && mesh[key][0].IsInt64() && mesh[key][1].IsInt64();
          };
          if (!mesh.IsObject() || !mesh.HasMember("members") || !mesh.HasMember("columns") || !mesh["columns"].IsUint()
              || !mesh["columns"].GetUint() || !vector("origin_dbu") || (mesh.HasMember("gap_dbu") && !vector("gap_dbu"))) {
            return err_json("mesh needs members, columns, origin_dbu [x,y], and optional gap_dbu [x,y]");
          }
          const auto& members = mesh["members"];
          std::vector<std::string> names;
          if (members.IsObject()) {
            if (auto found = instance_members(*scene_, members)) {
              names = std::move(*found);
              std::ranges::sort(names);
            }
          } else if (members.IsArray()) {
            for (const auto& name : members.GetArray()) {
              if (!name.IsString()) {
                return err_json("mesh members must be macro instance names");
              }
              names.emplace_back(name.GetString(), name.GetStringLength());
            }
          }
          const size_t cols = mesh["columns"].GetUint();
          if (names.empty() || names.size() > 4096 || cols > names.size()) {
            return err_json("mesh needs at most 4096 macros and no more columns than macros");
          }
          const double gx = mesh.HasMember("gap_dbu") ? mesh["gap_dbu"][0].GetDouble() : 0;
          const double gy = mesh.HasMember("gap_dbu") ? mesh["gap_dbu"][1].GetDouble() : 0;
          if (gx < 0 || gy < 0) {
            return err_json("mesh gaps must be nonnegative");
          }
          std::vector<double> xs(cols), ys((names.size() + cols - 1) / cols);
          std::vector<int> nodes;
          std::set<int> used;
          for (size_t i = 0; i < names.size(); ++i) {
            const int node = scene_->node_index(names[i]);
            if (node < 0 || !used.insert(node).second || scene_->nodes[node].exclusion
                || (scene_->nodes[node].kind != Kind::macro && scene_->nodes[node].kind != Kind::fixed)) {
              return err_json("mesh requires distinct, known physical macros");
            }
            xs[i % cols] = std::max(xs[i % cols], scene_->nodes[node].w);
            ys[i / cols] = std::max(ys[i / cols], scene_->nodes[node].h);
            nodes.push_back(node);
          }
          const auto offsets = [](std::vector<double>& sizes, double at, double gap) {
            for (double& size : sizes) {
              const double next = at + size + gap;
              size = at;
              at = next;
            }
          };
          offsets(xs, mesh["origin_dbu"][0].GetDouble(), gx);
          offsets(ys, mesh["origin_dbu"][1].GetDouble(), gy);
          std::string patch;
          for (size_t i = 0; i < nodes.size(); ++i) {
            const auto& node = scene_->nodes[nodes[i]];
            const double x = xs[i % cols], y = ys[i / cols];
            if (x < scene_->die.xl || y < scene_->die.yl || x + node.w > scene_->die.xh || y + node.h > scene_->die.yh) {
              return err_json("mesh places " + node.name + " outside the core");
            }
            patch += std::format(R"({}{{"cmd":"move","nodes":["{}"],"x":[{}],"y":[{}],"strict_pose":true}})",
                                 patch.empty() ? "" : ",", esc(node.name), std::llround(x), std::llround(y));
          }
          requests.at(branch.name.GetString()) = "[" + patch + "]";
        }
        if (!branch.value.HasMember("copy")) {
          continue;
        }
        const auto& copy = branch.value["copy"];
        if (!copy.IsObject() || copy.MemberCount() != 3 || !copy.HasMember("source") || !copy["source"].IsString()
            || !copy.HasMember("target") || !copy["target"].IsString() || !copy.HasMember("offset_dbu")
            || !copy["offset_dbu"].IsArray() || copy["offset_dbu"].Size() != 2 || !copy["offset_dbu"][0].IsInt64()
            || !copy["offset_dbu"][1].IsInt64() || gate_name_ == "post_cts"
            || scene_->fanin_offsets.size() != scene_->nodes.size() + 1) {
          return err_json("copy needs source, target, and integer offset_dbu [dx,dy] on a pre-CTS connectivity frame");
        }
        const std::string source = copy["source"].GetString(), dest = copy["target"].GetString();
        if (source.empty() || dest.empty() || source == dest || below_instance(source, dest) || below_instance(dest, source)) {
          return err_json("copy requires distinct, disjoint hierarchy instances");
        }
        std::map<std::string_view, int> from, to;
        for (size_t i = 0; i < scene_->nodes.size(); ++i) {
          const auto& node = scene_->nodes[i];
          if (node.kind == Kind::io || node.kind == Kind::blockage || node.exclusion) {
            continue;
          }
          const std::string_view name = node.name;
          if (below_instance(name, source)) {
            from.emplace(name.substr(source.size() + 1), int(i));
          } else if (below_instance(name, dest)) {
            to.emplace(name.substr(dest.size() + 1), int(i));
          }
        }
        if (from.empty() || from.size() != to.size()) {
          return err_json("copy requires complete one-to-one instance membership");
        }
        const auto local_fanins = [&](int node, const std::string& group_name) {
          std::vector<std::string_view> pins;
          for (int k = scene_->fanin_offsets[node]; k < scene_->fanin_offsets[node + 1]; ++k) {
            const std::string_view name = scene_->nodes[scene_->fanin_nodes[k]].name;
            pins.push_back(below_instance(name, group_name) ? name.substr(group_name.size() + 1) : std::string_view{});
          }
          std::ranges::sort(pins);
          return pins;
        };
        rapidjson::Document patch(rapidjson::kArrayType);
        auto& a = patch.GetAllocator();
        rapidjson::Value names(rapidjson::kArrayType), xs(rapidjson::kArrayType), ys(rapidjson::kArrayType);
        const double dx = copy["offset_dbu"][0].GetDouble(), dy = copy["offset_dbu"][1].GetDouble();
        for (const auto& [relative, i] : from) {
          const auto peer = to.find(relative);
          if (peer == to.end()) {
            return err_json("copy is missing the peer of " + scene_->nodes[i].name);
          }
          const int j = peer->second;
          const auto& src = scene_->nodes[i];
          const auto& dst = scene_->nodes[j];
          if (src.master != dst.master || src.kind != dst.kind || src.pins != dst.pins || src.w != dst.w || src.h != dst.h) {
            return err_json("copy found a different cell binding at " + dst.name);
          }
          if (src.kind != Kind::cell && src.orient != dst.orient) {
            return err_json("copy requires matching macro orientations at " + dst.name);
          }
          if (local_fanins(i, source) != local_fanins(j, dest)) {
            return err_json("copy found different fanin at " + dst.name);
          }
          const double x = frame_->x[i] + dx, y = frame_->y[i] + dy;
          if (x < scene_->die.xl || y < scene_->die.yl || x + dst.w > scene_->die.xh || y + dst.h > scene_->die.yh) {
            return err_json("copy places " + dst.name + " outside the core");
          }
          if (x == frame_->x[j] && y == frame_->y[j]) {
            continue;
          }
          names.PushBack(rapidjson::Value(dst.name.c_str(), a), a);
          xs.PushBack(int64_t(std::llround(x)), a);
          ys.PushBack(int64_t(std::llround(y)), a);
        }
        if (!names.Empty()) {
          rapidjson::Value move(rapidjson::kObjectType);
          move.AddMember("cmd", "move", a).AddMember("nodes", names, a).AddMember("x", xs, a).AddMember("y", ys, a)
              .AddMember("strict_pose", true, a);
          patch.PushBack(move, a);
        }
        requests.at(branch.name.GetString()) = metadata::canonical(patch);
      }
      if (targeted) {
        const auto index = scene_->node_index(string("capture"));
        if (index < 0 || !scene_->nodes[index].seq || scene_->nodes[index].kind != Kind::cell) {
          return err_json("capture must resolve to a standard-cell flip-flop at the baseline");
        }
        capture = scene_->nodes[index].name;
        if (std::ranges::any_of(requests, [](const auto& item) { return item.second != "[]"; })) {
          return err_json("capture resynthesis compares the same starting placement; supply an empty moves array");
        }
      }
      if (around) {
        const auto& names = (*scope)["around"];
        if (!names.IsArray() || names.Empty() || scope->MemberCount() != 2 || !scope->HasMember("margin_um")
            || !(*scope)["margin_um"].IsNumber() || (*scope)["margin_um"].GetDouble() < 0) {
          return err_json("scope needs a nonempty around array and a nonnegative margin_um");
        }
        const double margin = (*scope)["margin_um"].GetDouble() * scene_->dbu_per_um;
        if (!std::isfinite(margin)) {
          return err_json("invalid neighborhood margin");
        }
        Box bounds{INFINITY, INFINITY, -INFINITY, -INFINITY};
        const auto include = [&](int i, double x, double y) {
          const auto& node = scene_->nodes[i];
          const bool macro = node.kind == Kind::fixed || node.kind == Kind::macro;
          const double hx = margin + (macro ? scene_->halo_x : 0);
          const double hy = margin + (macro ? scene_->halo_y : 0);
          bounds.xl = std::min(bounds.xl, x - hx);
          bounds.yl = std::min(bounds.yl, y - hy);
          bounds.xh = std::max(bounds.xh, x + node.w + hx);
          bounds.yh = std::max(bounds.yh, y + node.h + hy);
        };
        for (const auto& name : names.GetArray()) {
          const int i = name.IsString() ? scene_->node_index(name.GetString()) : -1;
          if (i < 0) {
            return err_json("scope contains an unknown or ambiguous instance");
          }
          include(i, frame_->x[i], frame_->y[i]);
        }
        for (const auto& branch : req["branches"].GetObject()) {
          if (!branch.value.HasMember("moves")) {
            return err_json("copy or mesh needs an explicit target scope rather than around");
          }
          for (const auto& move : branch.value["moves"].GetArray()) {
            const int i = scene_->node_index(move["name"].GetString());
            if (i < 0) {
              continue;  // Exploration reports this branch's binding error.
            }
            const auto& node = scene_->nodes[i];
            const auto x = move["x_dbu"].GetDouble(), y = move["y_dbu"].GetDouble();
            if (x < scene_->die.xl || y < scene_->die.yl || x + node.w > scene_->die.xh || y + node.h > scene_->die.yh) {
              continue;
            }
            include(i, frame_->x[i], frame_->y[i]);
            const auto resolved = (node.kind == Kind::macro || node.kind == Kind::fixed)
                                      ? track_nearest(*scene_, i, node.orient, x, y) : std::array{x, y};
            include(i, resolved[0], resolved[1]);
          }
        }
        const auto& core = scene_->die;
        neighborhood = Box{std::max(core.xl, bounds.xl), std::max(core.yl, bounds.yl),
                           std::min(core.xh, bounds.xh), std::min(core.yh, bounds.yh)};
        if (neighborhood->xl >= neighborhood->xh || neighborhood->yl >= neighborhood->yh) {
          return err_json("neighborhood does not contain placement area");
        }
      }
      if (preview) {
        if (!neighborhood) {
          return err_json("preview requires scope.around and scope.margin_um");
        }
        const auto& box = *neighborhood;
        size_t active = 0, frozen = 0;
        for (size_t i = 0; i < scene_->nodes.size(); ++i) {
          const auto& n = scene_->nodes[i];
          if (n.movable && frame_->x[i] >= box.xl && frame_->y[i] >= box.yl
              && frame_->x[i] + n.w <= box.xh && frame_->y[i] + n.h <= box.yh) {
            ++active;
          } else if (n.kind != Kind::io) {
            ++frozen;
          }
        }
        return std::format(R"({{"ok":true,"frame":{},"baseline":"{}","scope":{{"box":[{},{},{},{}]}},"units":"dbu","active_objects":{},"frozen_objects":{}}})",
                           frame_->id, baseline_identity_locked(), box.xl, box.yl, box.xh, box.yh, active, frozen);
      }
      if (id.empty()) {
        id = std::format("{}-t{}", epoch_, next_trial_++);
        group.baseline = baseline_identity_locked();
        group.target = target;
        group.frame = frame_->id;
        group.checkpoint_hpwl = stats_.hpwl_um;
        group.replay_reference = replay_reference;
        group.selection = selection_;
        group.hypothesis = string("hypothesis");
      } else {
        const auto found = trial_groups_.find(id);
        if (found == trial_groups_.end() || found->second.baseline != baseline_identity_locked() || found->second.target != target) {
          return err_json("trial baseline is stale or unavailable");
        }
        group = found->second;
        if (group.replay_reference != replay_reference) {
          return err_json("trial stages must use the same reference mode");
        }
        if (group.stages.contains(tier)) {
          return err_json("this tier already exists for the experiment");
        }
      }
      auto& stage = group.stages[tier];
      for (const auto& [label, patch] : requests) {
        stage.emplace(label, std::format(R"({{"state":"queued","patch":{}}})", patch));
      }
      if (!cfg_.experiment_path.empty()) {
        const auto summary = group_json(id, group, tier, 0);
        rapidjson::Document event;
        event.Parse(summary.c_str());
        event.AddMember("request", rapidjson::Value(req, event.GetAllocator()), event.GetAllocator());
        if (auto error = record_trial_event("submitted", id, tier, metadata::canonical(event)); !error.empty()) {
          return err_json(error);
        }
      }
      trial_groups_.insert_or_assign(id, group);
    }
    for (const auto& [label, patch] : requests) {
      rapidjson::Document query;
      query.Parse(std::format(R"({{"cmd":"explore","target":"{}","tier":"{}","patch":{},"label":"{}","client":"{}","annotation":"{}","expect":{{"frame":{},"baseline":"{}"}}}})",
                              esc(target), tier, patch, esc(id + "/" + label), esc(id), esc(group.hypothesis),
                              group.frame, esc(group.baseline)).c_str());
      auto& a = query.GetAllocator();
      for (const auto* key : {"budget", "worker", "until", "policy", "set", "maps"}) {
        if (req.HasMember(key)) {
          query.AddMember(rapidjson::StringRef(key), rapidjson::Value(req[key], a), a);
        }
      }
      if (clock_variants) {
        rapidjson::Value settings(rapidjson::kObjectType);
        settings.AddMember("synth.place.pcrs.clock", "true", a);
        for (const auto& [key, val] : clocks[label].options) {
          settings.AddMember(rapidjson::Value(key.c_str(), a), rapidjson::Value(val.c_str(), a), a);
        }
        query.AddMember("until", "end", a).AddMember("clock_variant", true, a).AddMember("set", settings, a);
      }
      if (targeted) {
        rapidjson::Value policy(rapidjson::kObjectType);
        policy.AddMember("resynthesis", true, a);
        query.AddMember("policy", policy, a).AddMember("capture", rapidjson::Value(capture.c_str(), a), a)
            .AddMember("repair_control", label == "control", a);
        if (!query.HasMember("budget")) {
          rapidjson::Value budget(rapidjson::kObjectType);
          budget.AddMember("repair_trials", 1, a);
          query.AddMember("budget", budget, a);
        }
      }
      if (replay_reference) {
        query.AddMember("replay_reference", true, a);
      }
      if (neighborhood && tier == "T2") {
        rapidjson::Value resolved(rapidjson::kObjectType), bounds(rapidjson::kArrayType);
        for (const auto edge : {neighborhood->xl, neighborhood->yl, neighborhood->xh, neighborhood->yh}) {
          bounds.PushBack(edge, a);
        }
        resolved.AddMember("box", bounds, a);
        query.AddMember("scope", resolved, a);
      } else if (scope && !around) {
        query.AddMember("scope", rapidjson::Value(*scope, a), a);
      }
      if (!query.HasMember("worker") && cfg_.snapshot_available && cfg_.explore_worker != "replay"
          && (tier == "T1" || (tier == "T2" && !query.HasMember("until")))) {
        query.AddMember("worker", "snapshot", a);
      }
      const auto receipt = agent_call(metadata::canonical(query));
      group.stages[tier].insert_or_assign(label, receipt);
      std::lock_guard lock(m_);
      trial_groups_.at(id).stages[tier].insert_or_assign(label, receipt);
    }
    return observed(id, group, tier, wait);
  }
  Trial_group group;
  {
    std::lock_guard lock(m_);
    const auto found = trial_groups_.find(id);
    if (found == trial_groups_.end()) {
      return command == "trials" ? archived_trials(id, string("tier"), false) : err_json("unknown active trial");
    }
    group = found->second;
  }
  const auto tier = string("tier", group.stages.rbegin()->first);
  if (command == "trials" || command == "observe_trial") {
    return observed(id, group, tier, wait, command == "observe_trial");
  }
  const auto stage = group.stages.find(tier);
  if (stage == group.stages.end()) {
    return err_json("unknown trial tier");
  }
  if (command == "discard") {
    size_t count = 0;
    for (const auto& [label, receipt] : stage->second) {
      rapidjson::Document r;
      r.Parse(receipt.c_str());
      if (r.HasMember("id")) {
        count += discard_exploration(r["id"].GetString());
      }
    }
    const auto status = group_json(id, group, tier, 0);
    if (auto error = record_trial_event("observed", id, tier, status); !error.empty()) {
      return err_json(error);
    }
    const auto reply = std::format(R"({{"ok":true,"trial":"{}","closed":{}}})", esc(id), count);
    if (auto error = record_trial_event("discarded", id, tier, reply); !error.empty()) {
      return err_json(error);
    }
    return reply;
  }
  const auto branch = string("branch");
  auto branch_id = [&](const std::string& name) -> std::string {
    const auto item = stage->second.find(name);
    if (item == stage->second.end()) {
      return {};
    }
    rapidjson::Document r;
    r.Parse(item->second.c_str());
    return r.HasMember("id") ? r["id"].GetString() : std::string{};
  };
  const auto candidate = branch_id(branch), reference = branch_id(string("reference", "control"));
  if (command == "apply" || command == "undo") {
    if (group.replay_reference) {
      return err_json("replayed-reference experiments cannot be promoted to the flow");
    }
    uint64_t sequence = 0;
    std::shared_ptr<Session> result;
    if (command == "apply") {
      if (candidate.empty() || branch == "control" || tier != "T2") {
        return err_json("apply requires a named measured T2 candidate");
      }
      std::shared_ptr<Replay_worker> worker;
      {
        std::lock_guard lock(m_);
        if (const auto found = background_.find(candidate); found != background_.end()) {
          worker = found->second.worker;
        }
      }
      try {
        result = worker ? worker->saved_result() : nullptr;
      } catch (const std::exception& error) {
        return err_json(error.what());
      }
      if (!result || !result->scene_ || !result->frame_ || result->legalization_status_ != "applied"
          || !result->geometry_conflicts_.empty()) {
        return err_json("apply requires a completed legal placement relaxation");
      }
    }
    std::unique_lock lock(m_);
    auto& recorded = trial_groups_.at(id);
    if (gate_name_ == "post_cts" || (finished_ && cfg_.restart)) {
      // No solver waits here, so keeping a candidate re-runs the flow with the macros it moved held at its poses.
      if (command != "apply" || !cfg_.restart || !frame_) {
        return err_json("post_cts keep restarts the flow around moved macros and is not available here");
      }
      Command moved;
      moved.cmd = "macro_move";
      for (size_t i = 0; i < scene_->nodes.size(); ++i) {
        const auto& node = scene_->nodes[i];
        if ((node.kind != Kind::macro && node.kind != Kind::fixed) || node.exclusion) {
          continue;
        }
        const auto j = result->scene_->node_index(node.name);
        if (j < 0 || (result->frame_->x[j] == frame_->x[i] && result->frame_->y[j] == frame_->y[i])) {
          continue;
        }
        moved.nodes.push_back(node.name);
        moved.x.push_back(result->frame_->x[j]);
        moved.y.push_back(result->frame_->y[j]);
      }
      if (moved.nodes.empty()) {
        return err_json("post_cts keep restarts the flow around moved macros, and this candidate moved none");
      }
      sequence = moved.sequence = recorded.applied = ++queued_sequence_;
      queue_.push_back(std::move(moved));
      cv_.notify_all();
      return std::format(R"({{"ok":true,"status":"restarting","sequence":{}}})", sequence);
    }
    if (!frame_ || (state_name_ != "gate" && state_name_ != "paused") || !queue_.empty() || !foreground_id_.empty()) {
      return err_json("apply and undo require an idle main placement gate");
    }
    Command positions;
    positions.cmd = "place_positions";
    positions.trial_id = id;
    positions.trial_tier = tier;
    positions.trial_branch = command == "apply" ? branch : std::string{};
    positions.expected_frame = frame_->id;
    positions.expected_baseline = baseline_identity_locked();
    if (command == "apply") {
      if (recorded.baseline != *positions.expected_baseline || recorded.frame != frame_->id || recorded.applied) {
        return err_json("trial baseline is stale or already applied");
      }
      if (scene_->topology_hash != result->scene_->topology_hash || scene_->masters_hash != result->scene_->masters_hash
          || scene_->nodes.size() != result->scene_->nodes.size()) {
        return err_json("candidate changed the placement topology");
      }
      auto& inverse = recorded.inverse;
      inverse = {};
      inverse.cmd = positions.cmd;
      positions.trial_exact = inverse.trial_exact = at_edit_;
      if (positions.trial_exact && !pending_moves_.empty()) {
        return err_json("accept or clear the pending manual edit before applying a measured trial");
      }
      for (size_t i = 0; i < scene_->nodes.size(); ++i) {
        const auto& node = scene_->nodes[i];
        const auto j = result->scene_->node_index(node.name);
        if (j < 0 || node.orient != result->scene_->nodes[j].orient) {
          return err_json("candidate changed instance bindings or orientation");
        }
        const auto x = result->frame_->x[j], y = result->frame_->y[j];
        if (x == frame_->x[i] && y == frame_->y[i]) {
          continue;
        }
        if (pins_.contains(node.name) || (!node.movable && !(positions.trial_exact && node.kind == Kind::fixed && !node.exclusion))) {
          return err_json("candidate changes a pose held by this gate: " + node.name);
        }
        positions.nodes.push_back(node.name);
        positions.x.push_back(x);
        positions.y.push_back(y);
        inverse.nodes.push_back(node.name);
        inverse.x.push_back(frame_->x[i]);
        inverse.y.push_back(frame_->y[i]);
      }
      if (positions.nodes.empty()) {
        return R"({"ok":true,"status":"unchanged"})";
      }
      sequence = recorded.applied = ++queued_sequence_;
    } else {
      const auto receipt = command_results_.find(recorded.applied);
      rapidjson::Document applied;
      if (receipt != command_results_.end()) {
        applied.Parse(receipt->second.c_str());
      }
      if (recorded.undone || !applied.IsObject() || applied["status"] != "applied" || applied["frame"].GetUint64() != frame_->id
          || applied["baseline"].GetString() != *positions.expected_baseline) {
        return err_json("undo requires the unchanged applied placement");
      }
      positions.nodes = recorded.inverse.nodes;
      positions.x = recorded.inverse.x;
      positions.y = recorded.inverse.y;
      positions.trial_exact = recorded.inverse.trial_exact;
      sequence = recorded.undone = ++queued_sequence_;
    }
    positions.sequence = sequence;
    queue_.push_back(std::move(positions));
    cv_.notify_all();
    if (wait) {
      updates_.wait_for(lock, std::chrono::milliseconds(wait), [&] { return command_results_.contains(sequence) || exit_.load(); });
      if (const auto receipt = command_results_.find(sequence); receipt != command_results_.end()) {
        return receipt->second;
      }
    }
    return std::format(R"({{"ok":true,"status":"queued","sequence":{}}})", sequence);
  }
  if (candidate.empty() || reference.empty()) {
    return err_json("comparison needs two admitted branches from the same tier");
  }
  if (wait) {
    agent_call(std::format(R"({{"cmd":"explore_wait","ids":["{}","{}"],"timeout_ms":{}}})", candidate, reference, wait));
  }
  rapidjson::Document query;
  query.Parse(std::format(R"({{"cmd":"compare","reference":"{}","candidate":"{}"}})", reference, candidate).c_str());
  auto comparison = call(query);
  if (comparison.IsObject() && comparison.HasMember("ok") && comparison["ok"] == true) {
    auto& a = comparison.GetAllocator();
    comparison.AddMember("trial", rapidjson::Value(id.c_str(), a), a);
    comparison.AddMember("branch", rapidjson::Value(branch.c_str(), a), a);
    comparison.AddMember("reference_branch", rapidjson::Value(string("reference", "control").c_str(), a), a);
    rapidjson::Value checkpoint(rapidjson::kObjectType);
    rapidjson::Value delta;
    if (group.checkpoint_hpwl >= 0 && tier != "T0" && tier != "T4") {
      query.Parse(std::format(R"({{"cmd":"explorations","ids":["{}"]}})", candidate).c_str());
      const auto evidence = call(query);
      if (evidence.HasMember("explorations") && !evidence["explorations"].Empty()) {
        const auto& row = evidence["explorations"][0];
        if (row.HasMember("result") && row["result"].IsObject() && row["result"].HasMember("summary")) {
          const auto& summary = row["result"]["summary"];
          if (summary.HasMember("metrics") && summary["metrics"]["hpwl"]["value"].IsNumber()) {
            delta.SetDouble(summary["metrics"]["hpwl"]["value"].GetDouble() - group.checkpoint_hpwl);
          }
        }
      }
    }
    checkpoint.AddMember("hpwl_um", delta, a);
    comparison.AddMember("delta_checkpoint", checkpoint, a);
  }
  auto reply = metadata::canonical(comparison);
  if (auto error = record_trial_event("compared", id, tier, reply); !error.empty()) {
    return err_json(error);
  }
  return reply;
}

std::string Session::agent_dispatch(const std::string& json, int timeout_ms) {
  rapidjson::Document d;
  d.Parse<rapidjson::kParseFullPrecisionFlag>(json.c_str());
  if (d.HasParseError() || !d.IsObject() || !d.HasMember("cmd") || !d["cmd"].IsString()) {
    return err_json("send a JSON object with a \"cmd\" (see cmd=help)");
  }
  // The length matters: a "\u0000" inside the text must not shorten it ("state\u0000x" is not "state").
  const std::string cmd(d["cmd"].GetString(), d["cmd"].GetStringLength());
  if (cmd == "trial" || cmd == "trials" || cmd == "history" || cmd == "screen" || cmd == "apply"
      || ((cmd == "compare" || cmd == "discard" || cmd == "undo") && d.HasMember("trial"))) {
    return trial_call(d, cmd);
  }
  const auto        str = [&](const char* key, const std::string& def = "") {
    return d.HasMember(key) && d[key].IsString() ? std::string(d[key].GetString(), d[key].GetStringLength()) : def;
  };
  const auto integer = [&](const char* key, int def) { return d.HasMember(key) && d[key].IsInt() ? d[key].GetInt() : def; };
  // A bounded integer argument. Absent: the default. Present but not an integer in [lo, hi] (a string, 2.7, 0, -1,
  // 1e300): `why` says so, instead of the value being ignored or clamped to something the caller did not ask for.
  const auto bounded = [&](const char* key, int def, int lo, int hi, std::string& why) {
    if (!d.HasMember(key)) {
      return def;
    }
    if (!d[key].IsInt() || d[key].GetInt() < lo || d[key].GetInt() > hi) {
      why = std::format("{} must be an integer in [{}, {}]", key, lo, hi);
      return def;
    }
    return d[key].GetInt();
  };
  const auto number  = [&](const char* key, double def) { return d.HasMember(key) && d[key].IsNumber() ? d[key].GetDouble() : def; };
  // A browser cannot round-trip arbitrary 64-bit JSON integers through Number.
  // Offer the serialized array for downloads/editors; normal socket clients still get records.
  const auto record_field = [&](const std::string& records) {
    return str("encoding") == "json_text" ? std::format(R"("records_json":"{}")", esc(records))
                                         : std::format(R"("records":{})", records);
  };

  if (cmd == "inspect") {
    const auto what = str("what", "nodes");
    if (what != "nodes" && what != "macros" && what != "geometry" && what != "critical" && what != "maps" && what != "clock"
        && what != "selection" && what != "summary" && what != "members" && what != "cone") {
      return err_json("unknown inspect subject");
    }
    d.RemoveMember("what");
    const auto operation = what == "nodes" || what == "macros" ? std::string("find") : what;
    auto& a = d.GetAllocator();
    d["cmd"].SetString(operation.c_str(), a);
    if (operation == "find" && !d.HasMember("regex")) {
      d.AddMember("regex", ".*", a);
    }
    if (what == "macros" && !d.HasMember("scope")) {
      d.AddMember("scope", "macros", a);
    }
    return agent_call(metadata::canonical(d));
  }
  if (cmd == "members" || cmd == "cone" || (cmd == "clock" && str("what") == "branch")) {
    std::shared_ptr<const Scene> scene;
    uint64_t frame = 0;
    {
      std::lock_guard lock(m_);
      if (!scene_ || !frame_) {
        return err_json("no published placement");
      }
      Command expectation;
      if (auto why = parse_expectation(d, expectation); !why.empty()) {
        return err_json(why);
      }
      if (auto why = check_expectation_locked(expectation); !why.empty()) {
        return err_json(why);
      }
      scene = scene_;
      frame = frame_->id;
    }
    std::string bad;
    const int limit = bounded("limit", 256, 1, 4096, bad);
    if (!bad.empty() || (d.HasMember("highlight") && !d["highlight"].IsBool())) {
      return err_json(bad.empty() ? "highlight must be boolean" : bad);
    }
    std::vector<std::string> names, boundaries;
    bool truncated = false;
    if (cmd == "members") {
      std::string why;
      auto        members = instance_members(*scene, d, &why);
      if (!members) {
        return err_json("members: " + why);
      }
      names = std::move(*members);
    } else if (cmd == "clock") {
      const auto branch = d.HasMember("branch") ? clock_branch_flops(*scene, d["branch"]) : std::nullopt;
      if (!branch) {
        return err_json("unknown or ambiguous clock branch; inspect clock nets on a CTS frame");
      }
      for (const int i : *branch) {
        names.push_back(scene->nodes[i].name);
      }
    } else {
      const int root = scene->node_index(str("name"));
      const int depth = bounded("depth", 8, 1, 64, bad);
      if (!bad.empty() || root < 0 || scene->fanin_offsets.size() != scene->nodes.size() + 1) {
        return err_json(bad.empty() ? "cone requires a known instance on a frame with directed connectivity" : bad);
      }
      std::vector<std::pair<int, int>> pending{{root, 0}};
      std::unordered_set<int> seen{root};
      for (size_t head = 0; head < pending.size(); ++head) {
        const auto [i, level] = pending[head];
        const auto& node = scene->nodes[i];
        if (i != root && (node.seq || node.kind != Kind::cell)) {
          boundaries.push_back(node.name);
          continue;
        }
        names.push_back(node.name);
        for (int k = scene->fanin_offsets[i]; k < scene->fanin_offsets[i + 1]; ++k) {
          const int driver = scene->fanin_nodes[k];
          if (seen.contains(driver)) {
            continue;
          }
          if (level == depth || pending.size() >= size_t(limit)) {
            truncated = true;
            continue;
          }
          seen.insert(driver);
          pending.emplace_back(driver, level + 1);
        }
      }
    }
    const size_t count = names.size();
    if (count > size_t(limit)) {
      truncated = true;
      names.resize(limit);
    }
    int highlight = -1;
    if (d.HasMember("highlight") && d["highlight"].GetBool()) {
      auto paint = names;
      paint.insert(paint.end(), boundaries.begin(), boundaries.end());
      std::lock_guard lock(m_);
      if (scene_ != scene || !frame_ || frame_->id != frame) {
        return err_json("frame changed before highlighting; retry with the current frame");
      }
      highlight = add_highlight_locked(str("label", cmd == "clock" ? "clock branch" : cmd), str("color", "#4eb3fe"), "", cmd,
                                       std::move(paint), truncated);
    }
    rapidjson::Document out(rapidjson::kObjectType);
    auto& a = out.GetAllocator();
    rapidjson::Value found(rapidjson::kArrayType), edges(rapidjson::kArrayType);
    for (const auto& name : names) {
      found.PushBack(rapidjson::Value(name.c_str(), a), a);
    }
    for (const auto& name : boundaries) {
      edges.PushBack(rapidjson::Value(name.c_str(), a), a);
    }
    out.AddMember("ok", true, a).AddMember("frame", frame, a).AddMember("count", uint64_t(count), a)
        .AddMember("names", found, a).AddMember("boundaries", edges, a).AddMember("truncated", truncated, a)
        .AddMember("highlight_id", highlight, a);
    return metadata::canonical(out);
  }
  if (cmd == "feedback") {
    if (cfg_.feedback_dir.empty()) {
      return err_json("feedback requires a named --workdir on the main session");
    }
    std::lock_guard             lock(m_);
    const std::filesystem::path dir    = cfg_.feedback_dir;
    const auto                  encode = [](const auto& object) {
      rapidjson::StringBuffer                    buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      object.Accept(writer);
      return std::string(buffer.GetString(), buffer.GetSize());
    };
    const auto op = str("op", "list");
    if (op == "list") {
      std::vector<std::filesystem::path> paths;
      std::error_code                    error;
      for (std::filesystem::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
        if (it->path().extension() == ".json") {
          paths.push_back(it->path());
        }
      }
      if (error && error != std::errc::no_such_file_or_directory) {
        return err_json(error.message());
      }
      std::ranges::sort(paths, std::greater{});
      std::string bad;
      const int   limit  = bounded("limit", 25, 1, 100, bad);
      const int   offset = bounded("offset", 0, 0, 1000000, bad);
      if (!bad.empty()) {
        return err_json(bad);
      }
      std::string rows;
      for (size_t i = size_t(offset); i < paths.size() && i < size_t(offset + limit); ++i) {
        if (const auto bytes = file_utils::read_file(paths[i]); bytes) {
          rapidjson::Document note;
          note.Parse(bytes->c_str());
          if (note.IsObject()) {
            note.RemoveMember("image");
            rows += (rows.empty() ? "" : ",") + encode(note);
          }
        }
      }
      return std::format(R"({{"ok":true,"total":{},"notes":[{}]}})", paths.size(), rows);
    }
    rapidjson::Document note(rapidjson::kObjectType);
    auto&               alloc     = note.GetAllocator();
    auto                id        = str("id");
    const auto          text      = str("text");
    const auto          now       = std::chrono::system_clock::now().time_since_epoch();
    const auto          timestamp = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
    const auto          set       = [&](const char* key, const std::string& val) {
      note.RemoveMember(key);
      note.AddMember(rapidjson::StringRef(key), rapidjson::Value(val.data(), rapidjson::SizeType(val.size()), alloc), alloc);
    };
    if (op == "submit") {
      const auto image = str("image");
      if (text.empty() || text.size() > 4096 || !d.HasMember("view") || !d["view"].IsObject()
          || (!image.empty() && (!image.starts_with("data:image/jpeg;base64,") || image.size() > 250000))) {
        return err_json("feedback needs short text, a view, and optionally a JPEG preview");
      }
      id = std::to_string(timestamp);
      note.AddMember("timestamp_us", timestamp, alloc);
      note.AddMember("view", rapidjson::Value(d["view"], alloc), alloc);
      set("id", id);
      set("text", text);
      set("status", "open");
      set("image", image);
      std::filesystem::create_directories(dir);
    } else if (op == "get" || op == "reply") {
      if (id.empty() || id.size() > 20 || id.find_first_not_of("0123456789") != std::string::npos) {
        return err_json("invalid feedback id");
      }
      const auto bytes = file_utils::read_file(dir / (id + ".json"));
      if (!bytes || !note.Parse(bytes->c_str()).IsObject()) {
        return err_json("unknown feedback id");
      }
      if (op == "get") {
        return std::format(R"({{"ok":true,"note":{}}})", encode(note));
      }
      const auto status = str("status", "acked");
      if (text.empty() || text.size() > 4096 || (status != "acked" && status != "resolved")) {
        return err_json("reply needs short text and status acked or resolved");
      }
      if (!note.HasMember("replies")) {
        note.AddMember("replies", rapidjson::Value(rapidjson::kArrayType), alloc);
      }
      rapidjson::Value reply(rapidjson::kObjectType);
      reply.AddMember("timestamp_us", timestamp, alloc);
      reply.AddMember("text", rapidjson::Value(text.data(), rapidjson::SizeType(text.size()), alloc), alloc);
      note["replies"].PushBack(reply, alloc);
      set("status", status);
    } else {
      return err_json("feedback op must be list, submit, get or reply");
    }
    if (const auto error = file_utils::write_file_atomic(dir / (id + ".json"), encode(note)); error) {
      return err_json(error.message());
    }
    bump_locked();
    return std::format(R"({{"ok":true,"id":"{}"}})", id);
  }

  const auto expected_revision_locked = [&]() {
    Command expectation;
    if (auto why = parse_expectation(d, expectation); !why.empty()) {
      return why;
    }
    return check_expectation_locked(expectation);
  };

  // The main controller also admits jobs based on a foreground scratch session. Capture its
  // immutable frame and replay segment together while it is still at the requested gate.
  std::shared_ptr<Replay_worker> scratch;
  std::unique_ptr<Session> scratch_doc;
  Session* basis = this;
  std::string source_trace, source_gate;
  int source_nth = 0;
  bool source_intent = false, source_orientation = false;
  std::map<std::string, std::string> inherited_flags;
  const auto target_session = str("target", cfg_.target);
  if (cmd == "explore" && target_session != cfg_.target) {
    {
      std::lock_guard lock(m_);
      if (!foreground_ || foreground_id_ != target_session || !foreground_->ready()) {
        return err_json("requested exploration baseline is unavailable");
      }
      scratch = foreground_;
      inherited_flags = foreground_flags_;
    }
    try {
      std::string snapshot;
      bool can_legalize;
      wire::unpack(scratch->get("/baseline.snapshot"), snapshot, source_trace, source_gate, source_nth, can_legalize, source_intent, source_orientation);
      scratch_doc = read_result_snapshot(snapshot);
      basis = scratch_doc.get();
      basis->gate_name_ = source_gate;
      basis->state_name_ = "gate";
      basis->legalize_available_ = can_legalize;
    } catch (const std::exception& ex) {
      return err_json(ex.what());
    }
  }
  const auto baseline_expected = [&] {
    Command expected;
    if (auto why = parse_expectation(d, expected); !why.empty()) {
      return why;
    }
    return basis->check_expectation_locked(expected);
  };
  if (cmd == "explore" && (str("tier") == "T0" || str("tier") == "T4")) {
    const bool               validate = str("tier") == "T4";
    Config                   cfg;
    std::string              id, baseline;
    auto                     frame = std::make_shared<Frame>();
    std::shared_ptr<Session> doc;
    std::vector<Command>     commands;
    std::set<std::string>    edited;
    const auto               parse_patch = [&](const auto& object) -> std::string {
      if (!object.IsObject()) {
        return "patch must contain placement commands";
      }
      if (object.HasMember("expect") || object.HasMember("target")) {
        return "patch entries use a common submission target and revision";
      }
      rapidjson::StringBuffer                    buf;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
      object.Accept(writer);
      Command c;
      if (auto why = parse_command(buf.GetString(), c); !why.empty()) {
        return why;
      }
      if (c.cmd != "move" && c.cmd != "pin" && c.cmd != "unpin") {
        return "unsupported geometry command " + c.cmd;
      }
      commands.push_back(std::move(c));
      return {};
    };
    if (!d.HasMember("patch")) {
      return err_json("explore needs patch");
    }
    if (d["patch"].IsArray()) {
      for (const auto& item : d["patch"].GetArray()) {
        if (auto why = parse_patch(item); !why.empty()) {
          return err_json(why);
        }
      }
    } else if (auto why = parse_patch(d["patch"]); !why.empty()) {
      return err_json(why);
    }
    std::unique_lock lock(m_);
    if (scratch && foreground_ != scratch) {
      return err_json("foreground exploration closed during submission");
    }
    if (!basis->scene_ || !basis->frame_) {
      return err_json("no placement available");
    }
    if (validate && d.HasMember("placement_seconds")
        && (!d["placement_seconds"].IsNumber() || !std::isfinite(d["placement_seconds"].GetDouble())
            || d["placement_seconds"].GetDouble() < 0)) {
      return err_json("placement_seconds must be a nonnegative elapsed time");
    }
    if (validate && (cfg_.validation_args.empty() || cfg_.worker_args.empty() || !cfg_.heavy_jobs || !cfg_.explore_jobs)) {
      return err_json("T4 needs a configured downstream flow and a heavy worker share");
    }
    if (validate && ((basis->state_name_ != "gate" && basis->state_name_ != "paused") || (!scratch && (checkpoints_.empty() || !queue_.empty())))) {
      return err_json("T4 requires a stable gate");
    }
    if (validate && (d.HasMember("policy") || d.HasMember("set") || d.HasMember("scope") || d.HasMember("budget"))) {
      return err_json("T4 uses the session's fixed full-design recipe");
    }
    if (target_session != basis->cfg_.target) {
      return err_json("unknown geometry baseline");
    }
    if (auto why = baseline_expected(); !why.empty()) {
      return err_json(why);
    }
    if (background_.size() + geometry_results_.size() + bool(foreground_) >= size_t(cfg_.explore_open)) {
      return err_json("open exploration limit reached");
    }
    id                    = std::format("x{}", next_worker_++);
    baseline              = basis->baseline_identity_locked();
    cfg.target            = id;
    cfg.input_identity    = basis->cfg_.input_identity;
    cfg.source_identity   = basis->cfg_.source_identity;
    cfg.intent            = basis->cfg_.intent;
    cfg.open_browser      = false;
    cfg.hello             = cfg_.hello;
    cfg.policy            = basis->cfg_.policy;
    cfg.score             = basis->cfg_.score;
    cfg.score_estimator   = basis->cfg_.score_estimator;
    doc                   = std::make_shared<Session>(std::move(cfg));
    doc->initial_policy_  = initial_policy_;
    doc->scene_           = basis->scene_;
    doc->scene_version_   = basis->scene_version_;
    doc->design_hash_     = basis->design_hash_;
    doc->hint_hash_       = basis->hint_hash_;
    doc->stage_name_      = basis->stage_name_;
    doc->gate_name_       = basis->gate_name_;
    doc->state_name_      = "done";
    doc->options_json_    = basis->options_json_;
    doc->period_ps_       = basis->period_ps_;
    doc->intent_revision_ = basis->intent_revision_;
    doc->intent_report_   = basis->intent_report_;
    doc->intent_report_frame_ = basis->intent_report_frame_;
    doc->intent_status_ = basis->intent_status_;
    doc->pins_            = basis->pins_;
    doc->suspended_pins_  = basis->suspended_pins_;
    doc->frame_id_        = basis->frame_->id;
    const auto baseframe  = basis->frame_;
    const auto started    = std::chrono::steady_clock::now();
    // Reserve the result under the lock; the candidate itself only uses the
    // immutable scene/frame and never needs the solver or an admission slot.
    geometry_results_.emplace(id, Geometry_result{nullptr, std::format(R"({{"id":"{}","tier":"T0","state":"running"}})", id), false, str("label"), inherited_flags});
    lock.unlock();
    std::string why;
    try {
      *frame = *baseframe;
      doc->push_frame_locked(frame);
      Edits unused;
      for (auto& c : commands) {
        if (!(why = doc->resolve_move_locked(c)).empty()) {
          break;
        }
        bool moves_fixed = false;
        for (const auto& name : c.nodes) {
          if (c.strict_pose && !edited.insert(name).second) {
            why = "duplicate instance " + name;
            break;
          }
          auto it = doc->scene_->index.find(name);
          if (it == doc->scene_->index.end()) {
            why = "unknown node " + name;
            break;
          }
          const auto& node = doc->scene_->nodes[it->second];
          if (!node.movable && (c.cmd == "pin" || (c.cmd == "move" && node.kind != Kind::fixed))) {
            why = "requires a movable node: " + name;
            break;
          }
          if (c.cmd == "pin" && doc->geometry_conflicts_.contains(name)) {
            why = "pin refused on illegal macro " + name;
            break;
          }
          moves_fixed |= c.cmd == "move" && node.kind == Kind::fixed;
        }
        if (!why.empty()) {
          break;
        }
        if (moves_fixed) {
          c.cmd = "proposal_move";
        }
        doc->apply_locked(c, unused);
      }
    } catch (const std::exception& e) {
      why = e.what();
    }
    const auto estimate = !validate && why.empty() ? macro_screen_delta(*doc->scene_, *baseframe, *doc->frame_, edited)
                                                   : Macro_screen_delta{};
    lock.lock();
    const auto found = geometry_results_.find(id);
    if (found == geometry_results_.end()) {
      return err_json("exploration was discarded");
    }
    rapidjson::StringBuffer patch_buffer;
    rapidjson::Writer<rapidjson::StringBuffer> patch_writer(patch_buffer);
    d["patch"].Accept(patch_writer);
    const auto row_fields = std::format(R"(,"parent":"{}","client":"{}","label":"{}","annotation":"{}","baseline":"{}","baseline_frame":{},"patch":{})",
                                        esc(target_session), esc(str("client")), esc(str("label")), esc(str("annotation")),
                                        baseline, baseframe->id, patch_buffer.GetString());
    const auto controller_cost = [&] {
      const double run = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
      return std::format(R"(,"run_s":{},"elapsed_s":{},"work":{})", run, run, doc->work_.json());
    };
    if (!why.empty()) {
      found->second.failed = true;
      found->second.summary = std::format(R"({{"id":"{}","tier":"{}","worker":"controller","state":"failed","reason":"{}"{}}})",
                                          id, validate ? "T4" : "T0", esc(why), row_fields + controller_cost());
      cv_.notify_all();
      return std::format(R"({{"ok":false,"id":"{}","error":"{}"}})", id, esc(why));
    }
    doc->stats_.hpwl_um = doc->stats_.overflow = -1;
    if (validate) {
      geometry_results_.erase(found);
      if (!scratch && (baseline != baseline_identity_locked() || gate_name_ != doc->gate_name_)) {
        return err_json("stale validation baseline");
      }
      if (queue_full_locked()) {
        return err_json("background queue limit reached");
      }
      Background job;
      job.id                    = id;
      job.parent = target_session;
      job.baseline_nodes = basis->scene_->nodes.size();
      job.tier                  = "T4";
      job.checkpoint.set        = inherited_flags;
      job.frame                 = basis->frame_->id;
      job.baseline              = baseline;
      job.submitted             = started;
      job.checkpoint.label      = basis->gate_name_;
      job.checkpoint.seq        = basis->seq_;
      job.label                 = str("label");
      job.client                = str("client");
      job.annotation            = str("annotation");
      job.estimator             = "OpenROAD";
      job.validation_document   = doc;
      job.placement_time_source = d.HasMember("placement_seconds") ? "caller" : "session_wall";
      job.placement_seconds
          = d.HasMember("placement_seconds")
                ? d["placement_seconds"].GetDouble()
                : std::max(0.,
                           std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count()
                               - cfg_.invocation_start_s);
      job.patch = patch_buffer.GetString();
      background_.emplace(id, std::move(job));
      if (!dispatcher_.joinable()) {
        dispatcher_ = std::jthread([this](std::stop_token token) { dispatch_explorations(token); });
      }
      jobs_changed_.notify_one();
      return std::format(R"({{"ok":true,"id":"{}","state":"queued"}})", id);
    }
    const auto geometry = doc->geometry_conflicts_.empty() ? "clear" : "illegal";
    const auto signature = macro_signature(*doc->scene_, *doc->frame_);
    std::string poses;
    for (const auto& name : edited) {
      const auto i = doc->scene_->index.at(name);
      poses += std::format(R"({}{{"name":"{}","x_dbu":{},"y_dbu":{}}})",
                           poses.empty() ? "" : ",", esc(name), num(doc->frame_->x[i]), num(doc->frame_->y[i]));
    }
    const auto row = std::format(
        R"({{"id":"{}","tier":"T0","worker":"controller","state":"done"{},"signature":{},"geometry_status":"{}"{},"result":{{"summary":{},"geometry_status":"{}","resolved":[{}],"screen_estimate":{{"estimator":"macro_pin_peer_centers","covered_pins":{},"hpwl_delta_um":{},"rudy_peak_delta":{}}}}}}})",
        id, row_fields, signature, geometry, controller_cost(),
        doc->summary_locked(), geometry, poses, estimate.covered_pins,
        estimate.covered_pins ? num(estimate.hpwl_um) : "null", estimate.covered_pins ? num(estimate.rudy_peak) : "null");
    found->second.document = std::move(doc);
    found->second.summary  = row;
    bump_locked();
    cv_.notify_all();
    return std::format(R"({{"ok":true,"id":"{}","state":"done","result":{}}})", id, row);
  }
  if (cmd == "explore") {
    std::lock_guard lock(m_);
    const auto      tier = str("tier");
    if (tier != "T1" && tier != "T2" && tier != "T3") {
      return err_json("supported background tiers are T0, T1, T2 and T3");
    }
    if (queue_full_locked()) {
      return err_json("background queue limit reached");
    }
    if (cfg_.worker_args.empty() || !cfg_.explore_jobs || Job_manager::global().ceiling() < 2) {
      return err_json("no background replay capacity");
    }
    if ((scratch && foreground_ != scratch) || cfg_.target != "main") {
      return err_json("unknown background baseline");
    }
    if (!basis->frame_ || (!scratch && ((state_name_ != "gate" && state_name_ != "paused") || checkpoints_.empty() || !queue_.empty()))) {
      return err_json("a stable placement gate is required");
    }
    if (auto why = baseline_expected(); !why.empty()) {
      return err_json(why);
    }
    if (background_.size() + geometry_results_.size() + bool(foreground_) >= size_t(cfg_.explore_open)) {
      return err_json("open exploration limit reached");
    }
    for (const auto* option : {"policy", "until"}) {
      if (d.HasMember(option) && !(tier == "T3" && std::string_view(option) == "policy")
          && !(tier == "T2" && std::string_view(option) == "until")) {
        return err_json("unsupported " + tier + " option " + option);
      }
    }
    int deadline_s = cfg_.timeout_for(tier);
    if (d.HasMember("budget") && d["budget"].IsObject() && d["budget"].HasMember("elapsed_s")) {
      auto& budget = d["budget"];
      const auto& seconds = budget["elapsed_s"];
      if (!seconds.IsInt() || seconds.GetInt() < 1 || seconds.GetInt() > deadline_s) {
        return err_json("budget.elapsed_s must be positive and within the configured tier deadline");
      }
      deadline_s = seconds.GetInt();
      budget.RemoveMember("elapsed_s");
      if (budget.ObjectEmpty()) {
        d.RemoveMember("budget");
      }
    }
    // Frozen geometry and bounded relaxation need exactly one final measurement.
    // A named stop or repair can also invoke timing inside the ordinary flow.
    const bool one_measurement = tier == "T1" || (tier == "T2" && !d.HasMember("until"));
    int timing_call_limit = one_measurement ? 1 : -1;
    if (d.HasMember("budget") && d["budget"].IsObject() && d["budget"].HasMember("timing_calls")) {
      auto& budget = d["budget"];
      const auto& calls = budget["timing_calls"];
      if (!calls.IsInt() || calls.GetInt() < 1) {
        return err_json("budget.timing_calls must be a positive integer");
      }
      if (!one_measurement) {
        timing_call_limit = calls.GetInt();
      }
      budget.RemoveMember("timing_calls");
      if (budget.ObjectEmpty()) {
        d.RemoveMember("budget");
      }
    }
    if (tier == "T1" && (d.HasMember("scope") || d.HasMember("budget"))) {
      return err_json("T1 uses frozen geometry and one full timing call");
    }
    if (!d.HasMember("patch")) {
      return err_json("explore needs a patch");
    }
    const auto&                          patch = d["patch"];
    std::vector<const rapidjson::Value*> entries;
    if (patch.IsArray()) {
      if (patch.Size() > 4096) {
        return err_json("patch exceeds 4096 commands");
      }
      for (const auto& entry : patch.GetArray()) {
        entries.push_back(&entry);
      }
    } else {
      entries.push_back(&patch);
    }
    std::set<std::string> active;
    bool                  restricted = false;
    bool                  exact_scope = false;
    Background            job;
    const bool variant = d.HasMember("set") && d["set"].IsObject() && !d["set"].ObjectEmpty();
    const bool clock_variant = d.HasMember("clock_variant") && d["clock_variant"] == true;
    if (auto why = replay_flags(d, job.checkpoint); !why.empty()) {
      return err_json(why);
    }
    if (clock_variant && (tier != "T2" || str("until") != "end" || !variant || !entries.empty()
        || !job.checkpoint.set.contains("synth.place.pcrs.clock")
        || std::ranges::any_of(job.checkpoint.set, [](const auto& option) { return !option.first.starts_with("synth.place.pcrs."); }))) {
      return err_json("clock variants need a terminal T2 replay with clock options and no geometry patch");
    }
    if (tier == "T3") {
      if (!cfg_.heavy_jobs) {
        return err_json("repair workers disabled");
      }
      if (!cfg_.repair_available) {
        return err_json("terminal repair requires full placement and an enabled timing engine");
      }
      if (!d.HasMember("policy") || !d["policy"].IsObject()) {
        return err_json("T3 requires an explicit repair policy");
      }
      bool size = false, buffer = false, resynth = false;
      for (const auto& entry : d["policy"].GetObject()) {
        const std::string_view key = entry.name.GetString();
        if (!entry.value.IsBool() || (key != "sizing" && key != "buffering" && key != "resynthesis")) {
          return err_json("T3 policy supports sizing, buffering and resynthesis booleans");
        }
        (key == "sizing" ? size : key == "buffering" ? buffer : resynth) = entry.value.GetBool();
      }
      if (resynth && !cfg_.resynthesis_available) {
        return err_json("the ABC cone resynthesis provider is unavailable");
      }
      if (d.HasMember("scope") && (buffer || resynth)) {
        return err_json("scoped repair supports sizing; buffering and resynthesis require expanded implementation scope");
      }
      if (!size && !buffer && !resynth) {
        return err_json("T3 requires an enabled repair operation");
      }
      if (d.HasMember("capture")) {
        const auto capture = str("capture");
        const int i = capture.empty() ? -1 : basis->scene_->node_index(capture);
        if (i < 0 || !basis->scene_->nodes[i].seq || basis->scene_->nodes[i].kind != Kind::cell
            || !resynth || size || buffer || !entries.empty() || d.HasMember("scope") || variant
            || (d.HasMember("repair_control") && !d["repair_control"].IsBool())) {
          return err_json("capture trials require a flip-flop, an unchanged pose and resynthesis only");
        }
        job.checkpoint.set["synth.place.resynth.capture"] = basis->scene_->nodes[i].name;
      } else if (d.HasMember("repair_control")) {
        return err_json("repair_control needs a capture flop");
      }
      if (!d.HasMember("budget") || !d["budget"].IsObject()
          || d["budget"].MemberCount() != 1u + unsigned(d.HasMember("scope") && d["budget"].HasMember("active_cells"))
          || !d["budget"].HasMember("repair_trials") || !d["budget"]["repair_trials"].IsUint()
          || d["budget"]["repair_trials"].GetUint() < 1 || d["budget"]["repair_trials"].GetUint() > 64) {
        return err_json("T3 requires budget.repair_trials in [1,64]");
      }
      job.repair_limit = d["budget"]["repair_trials"].GetUint();
      job.repair_mode  = size ? "sizing" : "";
      if (buffer) {
        job.repair_mode += " buffering";
      }
      if (resynth) {
        job.repair_mode += " resynthesis";
      }
      if (d.HasMember("repair_control") && d["repair_control"].GetBool()) {
        job.repair_mode = "control";
      }
    }
    if (tier == "T2" && d.HasMember("until")) {
      if (d.HasMember("scope") || d.HasMember("budget")) {
        return err_json("a named stop runs the ordinary full placement flow; use iterations for a bounded movement scope");
      }
      if (!d["until"].IsString()) {
        return err_json("until needs a placement gate name or end");
      }
      job.until = d["until"].GetString();
      job.active_cells
          = std::count_if(basis->scene_->nodes.begin(), basis->scene_->nodes.end(), [](const Node& n) { return n.movable; });
      static const std::set<std::string> stops{"fp", "macro", "macro_legalize", "final", "gp_end", "legalize", "edit", "end"};
      if (!stops.contains(job.until)) {
        return err_json("unknown T2 stop");
      }
    }
    const bool scoped_repair = tier == "T3" && d.HasMember("scope");
    if ((tier == "T2" && job.until.empty()) || scoped_repair) {
      if (!scoped_repair && (!basis->legalize_available_ || !d.HasMember("budget") || !d["budget"].IsObject() || !d["budget"].HasMember("iterations")
          || !d["budget"]["iterations"].IsInt())) {
        return err_json("T2 requires a legalization gate and budget.iterations");
      }
      for (const auto& entry : d["budget"].GetObject()) {
        if (std::string_view(entry.name.GetString()) != (scoped_repair ? "repair_trials" : "iterations")
            && std::string_view(entry.name.GetString()) != "active_cells") {
          return err_json("unsupported T2 budget field");
        }
      }
      rapidjson::Document cmd_json;
      cmd_json.SetObject();
      auto& alloc = cmd_json.GetAllocator();
      if (scoped_repair) {
        cmd_json.AddMember("cmd", "repair_scope", alloc);
        cmd_json.AddMember("trials", job.repair_limit, alloc);
      } else {
        cmd_json.AddMember("cmd", "relax", alloc);
        cmd_json.AddMember("iterations", d["budget"]["iterations"].GetInt(), alloc);
      }
      if (d.HasMember("scope")) {
        restricted        = true;
        const auto& scope = d["scope"];
        if (!scope.IsObject()) {
          return err_json("invalid movement scope");
        }
        exact_scope = scope.HasMember("chunk") || scope.HasMember("clock_branch");
        double halo = 0;
        if (scope.HasMember("halo_dbu")) {
          if (!scope["halo_dbu"].IsNumber() || (halo = scope["halo_dbu"].GetDouble()) < 0 || !std::isfinite(halo)) {
            return err_json("invalid relaxation halo");
          }
        }
        unsigned selectors = scope.HasMember("chunk") || scope.HasMember("hierarchy") || scope.HasMember("source_file");
        for (auto key : {"nodes", "cluster", "region", "box", "clock_branch"}) {
          selectors += scope.HasMember(key);
        }
        if (selectors != 1) {
          return err_json("choose one movement scope: nodes, chunk/hierarchy/source_file, cluster, region, box or clock_branch");
        }
        std::optional<Box> window;
        if (scope.HasMember("box")) {
          const auto& box = scope["box"];
          if (!box.IsArray() || box.Size() != 4) {
            return err_json("scope box needs four DBU coordinates");
          }
          for (const auto& v : box.GetArray()) {
            if (!v.IsNumber() || !std::isfinite(v.GetDouble())) {
              return err_json("invalid scope box");
            }
          }
          window = Box{box[0].GetDouble(), box[1].GetDouble(), box[2].GetDouble(), box[3].GetDouble()};
          if (window->xl >= window->xh || window->yl >= window->yh) {
            return err_json("empty scope box");
          }
        } else if (scope.HasMember("region")) {
          if (!scope["region"].IsUint() || !basis->regions_ || basis->regions_frame_ != basis->frame_->id
              || scope["region"].GetUint() >= basis->regions_->rects.size() / 5) {
            return err_json("requested region unavailable at this frame; request regions first");
          }
          const auto k = size_t(scope["region"].GetUint()) * 5;
          window       = Box{basis->regions_->rects[k], basis->regions_->rects[k + 1], basis->regions_->rects[k + 2], basis->regions_->rects[k + 3]};
        } else if (scope.HasMember("cluster")) {
          if (!scope["cluster"].IsString() || !basis->scene_->groups.contains(scope["cluster"].GetString())) {
            return err_json("unknown placement cluster");
          }
          for (int i : basis->scene_->groups.at(scope["cluster"].GetString())) {
            if (i >= 0 && size_t(i) < basis->scene_->nodes.size() && basis->scene_->nodes[i].movable) {
              active.insert(basis->scene_->nodes[i].name);
            }
          }
        } else if (scope.HasMember("clock_branch")) {
          const auto branch = clock_branch_flops(*basis->scene_, scope["clock_branch"]);
          if (!branch) {
            return err_json("unknown or ambiguous clock branch at the baseline");
          }
          for (const int i : *branch) {
            if (basis->scene_->nodes[i].movable) {
              active.insert(basis->scene_->nodes[i].name);
            }
          }
        } else if (scope.HasMember("nodes")) {
          if (!scope["nodes"].IsArray()) {
            return err_json("scope nodes must be an array");
          }
          for (const auto& name : scope["nodes"].GetArray()) {
            if (!name.IsString()) {
              return err_json("scope nodes must be names or scene indices");
            }
            const std::string key = name.GetString();
            const auto index = basis->scene_->node_index(key);
            if (index < 0) {
              return err_json(key.starts_with('#') ? "unknown scene index " + key : "unknown scope node");
            }
            if (basis->scene_->nodes[index].movable) {
              active.insert(basis->scene_->nodes[index].name);
            }
          }
        } else {
          const auto members = instance_members(*basis->scene_, scope);
          if (!members) {
            return err_json("invalid chunk or hierarchy member selector at the baseline");
          }
          for (const auto& name : *members) {
            if (basis->scene_->nodes[basis->scene_->index.at(name)].movable) {
              active.insert(name);
            }
          }
        }
        if (halo > 0 && !window) {
          for (const auto& name : active) {
            const auto i = basis->scene_->index.at(name);
            const Box  body{basis->frame_->x[i], basis->frame_->y[i], basis->frame_->x[i] + basis->scene_->nodes[i].w, basis->frame_->y[i] + basis->scene_->nodes[i].h};
            if (!window) {
              window = body;
            } else {
              window = Box{std::min(window->xl, body.xl),
                           std::min(window->yl, body.yl),
                           std::max(window->xh, body.xh),
                           std::max(window->yh, body.yh)};
            }
          }
        }
        if (window && !exact_scope) {
          for (size_t i = 0; i < basis->scene_->nodes.size(); ++i) {
            const auto& n = basis->scene_->nodes[i];
            if (n.movable && basis->frame_->x[i] >= window->xl - halo && basis->frame_->x[i] + n.w <= window->xh + halo
                && basis->frame_->y[i] >= window->yl - halo && basis->frame_->y[i] + n.h <= window->yh + halo) {
              active.insert(n.name);
            }
          }
        }
        if (active.empty()) {
          return err_json("movement scope contains no movable objects at the baseline");
        }
        rapidjson::Value names(rapidjson::kArrayType), resolved(rapidjson::kObjectType);
        if (scope.HasMember("kernel")) {
          if (scoped_repair) {
            return err_json("a movement kernel is only used for T2 relaxation");
          }
          if (!scope["kernel"].IsString()
              || (std::string_view(scope["kernel"].GetString()) != "local"
                  && std::string_view(scope["kernel"].GetString()) != "full_reference")) {
            return err_json("unknown movement kernel");
          }
          resolved.AddMember("kernel", rapidjson::Value(scope["kernel"], alloc), alloc);
        }
        for (const auto& name : active) {
          names.PushBack(rapidjson::Value(name.c_str(), alloc), alloc);
        }
        if (window) {
          job.window = {window->xl - halo, window->yl - halo, window->xh + halo, window->yh + halo};
          rapidjson::Value box(rapidjson::kArrayType);
          for (double edge : {window->xl - halo, window->yl - halo, window->xh + halo, window->yh + halo}) {
            box.PushBack(edge, alloc);
          }
          resolved.AddMember("box", box, alloc);
        }
        resolved.AddMember("nodes", names, alloc);
        cmd_json.AddMember("scope", resolved, alloc);
      }
      const auto active_count
          = restricted ? active.size()
                       : std::count_if(basis->scene_->nodes.begin(), basis->scene_->nodes.end(), [](const Node& n) { return n.movable; });
      job.active_cells = active_count;
      if (d["budget"].HasMember("active_cells")) {
        const auto& limit = d["budget"]["active_cells"];
        if (!limit.IsUint64() || limit.GetUint64() < active_count) {
          return err_json("movement scope exceeds active_cells budget");
        }
      }
      rapidjson::StringBuffer                    buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      cmd_json.Accept(writer);
      job.relax = buffer.GetString();
      Command parsed;
      if (auto why = parse_command(job.relax, parsed); !why.empty()) {
        return err_json(why);
      }
    }
    auto requested = str("worker", cfg_.explore_worker);
    if (requested != "auto" && requested != "snapshot" && requested != "replay") {
      return err_json("unknown worker selection");
    }
    if (d.HasMember("maps") && !d["maps"].IsBool()) {
      return err_json("maps must be boolean");
    }
    job.measure_maps = !d.HasMember("maps") || d["maps"].GetBool();
    std::string fallback;
    if (scratch) {
      fallback = "the foreground replay segment requires a spawned evaluator";
    } else if (tier == "T2" && job.until == "gp_end") {
      fallback = basis->native_gp_reason_locked();
      if (fallback.empty() && !job.checkpoint.set.empty()) {
        fallback = "flag changes require a spawned flow";
      }
    } else if (tier != "T1" && !(tier == "T2" && !job.relax.empty())) {
      fallback = "this implementation tier requires a spawned flow";
    } else if (!cfg_.snapshot_available) {
      fallback = "the configured timing engine requires spawned replay";
    } else if (!job.checkpoint.set.empty()) {
      fallback = "flag changes require a spawned flow";
    }
    if (!job.measure_maps) {
      if (!one_measurement || !fallback.empty() || requested == "replay") {
        return err_json("maps=false requires a frozen T1 or bounded T2 snapshot");
      }
      requested = "snapshot";
    }
    bool fixed_translation = false;
    std::set<std::string> edited;
    const bool can_translate_fixed = (tier == "T1" || (tier == "T2" && !job.relax.empty())) && fallback.empty()
                                     && requested != "replay" && basis == this;
    for (const auto* entry : entries) {
      if (!entry->IsObject() || !entry->HasMember("cmd") || !(*entry)["cmd"].IsString() || entry->HasMember("expect")
          || entry->HasMember("target")) {
        return err_json("patch entries use a common submission target and revision");
      }
      rapidjson::StringBuffer                    buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      entry->Accept(writer);
      Command c;
      if (auto why = parse_command(buffer.GetString(), c); !why.empty()) {
        return err_json(why);
      }
      if (c.cmd != "move" && c.cmd != "pin" && c.cmd != "unpin" && c.cmd != "intent_apply") {
        return err_json("unsupported exploration patch command " + c.cmd);
      }
      if (c.cmd == "intent_apply" || !c.orientations.empty()) {
        fallback = "orientation and native intent edits require replay";
      }
      if (c.cmd == "intent_apply" && (restricted || !(scratch ? source_intent : bool(intent_provider_)))) {
        return err_json("intent patch needs a full-design native intent gate");
      }
      if (auto why = basis->resolve_move_locked(c, nullptr, source_orientation, can_translate_fixed); !why.empty()) {
        return err_json(why);
      }
      for (size_t i = 0; i < c.nodes.size(); ++i) {
        const auto& name = c.nodes[i];
        if (c.strict_pose && !edited.insert(name).second) {
          return err_json("duplicate instance " + name);
        }
        const auto& node = basis->scene_->nodes.at(basis->scene_->index.at(name));
        const bool proposed = can_translate_fixed && c.cmd == "move" && c.orientations.empty()
                              && node.kind == Kind::fixed && !node.exclusion;
        if (!node.movable && !proposed) {
          return err_json("requires a movable node at this gate: " + name);
        }
        if (proposed) {
          fixed_translation = true;
          const auto index = basis->scene_->index.at(name);
          const auto inside = [&](double x, double y) {
            return x >= job.window.xl && y >= job.window.yl && x + node.w <= job.window.xh && y + node.h <= job.window.yh;
          };
          if (exact_scope) {
            return err_json("patch addresses a frozen exterior node: " + name);
          }
          if (restricted && (!inside(basis->frame_->x[index], basis->frame_->y[index]) || !inside(c.x[i], c.y[i]))) {
            return err_json("fixed macro destination needs a box scope covering the macro: " + name);
          }
        } else if (restricted && !active.contains(name)) {
          return err_json("patch addresses a frozen exterior node: " + name);
        }
      }
    }
    if (fixed_translation && !fallback.empty()) {
      return err_json("fixed macro translations require a frozen snapshot");
    }
    if (fixed_translation) {
      requested = "snapshot";
    }
    if (requested == "snapshot" && !fallback.empty() && (tier == "T1" || d.HasMember("worker"))) {
      return err_json(fallback);
    }
    job.timing_call_limit = timing_call_limit;
    job.worker_kind = fallback.empty() ? requested : "replay";
    job.deadline_s = deadline_s;
    if (requested != "replay") {
      job.reason = fallback;
    }
    if (!entries.empty()) {
      rapidjson::StringBuffer                    buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      patch.Accept(writer);
      job.patch = buffer.GetString();
    }
    job.checkpoint.trace_source = private_trace_path_;
    job.checkpoint.recipe_variant = variant || d.HasMember("capture");
    job.checkpoint.clock_variant = clock_variant;
    if (d.HasMember("capture") || clock_variant) {
      job.checkpoint.expected_placement = basis->placement_identity_locked();
    }
    if (d.HasMember("replay_reference")) {
      if (!d["replay_reference"].IsBool() || job.checkpoint.expected_placement.empty()) {
        return err_json("replay_reference is a boolean for clock or capture exploration");
      }
      job.checkpoint.replay_reference = d["replay_reference"].GetBool();
    }
    job.checkpoint.set.insert(inherited_flags.begin(), inherited_flags.end());
    job.parent = target_session;
    job.baseline_nodes = basis->scene_->nodes.size();
    if (scratch) {
      job.checkpoint.captured_trace = std::move(source_trace);
    }
    job.id             = std::format("x{}", next_worker_++);
    job.submitted      = std::chrono::steady_clock::now();
    job.estimator      = basis->cfg_.score_estimator;
    job.score          = basis->cfg_.score;
    job.annotation     = str("annotation");
    std::string recipe = job.until + job.relax + (d.HasMember("capture") ? "capture_resynthesis" : job.repair_mode)
                         + std::to_string(job.repair_limit);
    if (clock_variant) {
      recipe += "|clock_variant";
    } else {
      for (const auto& [key, setting] : job.checkpoint.set) {
        recipe += std::format("|{}={}#{}", key, setting.size(), setting);
      }
    }
    job.scope_key        = std::format("{:016x}", hash_util::fnv1a64(recipe));
    job.label            = str("label");
    job.client           = str("client");
    job.tier             = tier;
    job.frame            = basis->frame_->id;
    job.baseline         = basis->baseline_identity_locked();
    job.checkpoint.label = scratch ? source_gate : checkpoints_.back().label;
    job.checkpoint.nth   = scratch ? source_nth : checkpoints_.back().nth;
    job.checkpoint.seq   = basis->seq_;
    if (job.worker_kind != "replay" && job.baseline != snapshot_baseline_ && job.baseline != snapshot_attempt_) {
      snapshot_requested_ = job.baseline;
      cv_.notify_all();
    }
    auto id = job.id;
    background_.emplace(id, std::move(job));
    if (!dispatcher_.joinable()) {
      dispatcher_ = std::jthread([this](std::stop_token token) { dispatch_explorations(token); });
    }
    jobs_changed_.notify_one();
    return std::format(R"({{"ok":true,"id":"{}","state":"queued"}})", id);
  }
  if (cmd == "similarity") {
    rapidjson::Document reference, candidate;
    for (const auto& [key, doc] : {
             std::pair{"reference", &reference},
             std::pair{"candidate", &candidate}
    }) {
      if (!d.HasMember(key) || !d[key].IsString()) {
        return err_json("similarity requires reference and candidate targets");
      }
      const auto  target = str(key);
      std::string signature;
      {
        std::lock_guard lock(m_);
        for (const auto& [id, record] : closed_workers_) {
          if (id != target) {
            continue;
          }
          rapidjson::Document row;
          row.Parse(record.c_str());
          const auto& value = row.HasMember("signature") || !row.HasMember("result") ? static_cast<const rapidjson::Value&>(row) : row["result"];
          if (!value.IsObject() || !value.HasMember("signature")) {
            return err_json("target has no measured signature");
          }
          rapidjson::StringBuffer                    text;
          rapidjson::Writer<rapidjson::StringBuffer> writer(text);
          value["signature"].Accept(writer);
          signature = text.GetString();
          break;
        }
      }
      if (signature.empty()) {
        signature = agent_call(std::format(R"({{"cmd":"signature","target":"{}"}})", esc(target)));
      }
      doc->Parse(signature.c_str());
      if (!doc->IsObject() || !doc->HasMember("macros") || !(*doc)["macros"].IsObject()) {
        return err_json("signature unavailable for " + target);
      }
    }
    const auto& a      = reference["macros"];
    const auto& b      = candidate["macros"];
    unsigned    common = 0, matches = 0;
    for (const auto& m : a.GetObject()) {
      if (!b.HasMember(m.name)) {
        continue;
      }
      ++common;
      for (auto key : {"group", "side", "order", "orient", "position"}) {
        matches += m.value[key] == b[m.name][key];
      }
    }
    const auto members = a.MemberCount() + b.MemberCount() - common;
    return std::format(
        R"({{"ok":true,"common_macros":{},"union_macros":{},"matched_fields":{},"fields_per_macro":5,"similarity":{}}})",
        common,
        members,
        matches,
        members ? num(double(matches) / (5. * members)) : "null");
  }
  if (cmd == "compare") {
    // The reference is another measured candidate, which may use an empty
    // patch. A later repaint or timing refresh on main is never a reference.
    std::lock_guard lock(m_);
    auto            lookup = [&](const std::string& id) {
      rapidjson::Document row;
      if (id == "main" && frame_ && has_timing_ && !timing_est_ && evaluated_frame_ == frame_->id) {
        const auto identity = baseline_identity_locked();
        const auto ref      = std::format(
            R"({{"state":"done","tier":"T1","baseline":"{}","replayed_baseline":"{}","scope_recipe":"{:016x}","estimator":"{}","result":{{"summary":{}}}}})",
            identity,
            identity,
            hash_util::fnv1a64("0"),
            esc(cfg_.score_estimator),
            summary_locked());
        row.Parse<rapidjson::kParseFullPrecisionFlag>(ref.c_str());
        return row;
      }
      if (auto it = background_.find(id); it != background_.end()) {
        row.Parse<rapidjson::kParseFullPrecisionFlag>(it->second.status().c_str());
        return row;
      }
      if (auto geometry = geometry_results_.find(id); geometry != geometry_results_.end()) {
        row.Parse<rapidjson::kParseFullPrecisionFlag>(geometry->second.summary.c_str());
        return row;
      }
      for (const auto& [closed_id, archived] : closed_workers_) {
        if (closed_id == id) {
          row.Parse<rapidjson::kParseFullPrecisionFlag>(archived.c_str());
          return row;
        }
      }
      if (auto found = closed_summaries_.find(id); found != closed_summaries_.end()) {
        row.Parse<rapidjson::kParseFullPrecisionFlag>(found->second.c_str());
        return row;
      }
      row.SetNull();
      return row;
    };
    const auto a = lookup(str("reference")), b = lookup(str("candidate"));
    if (!a.IsObject() || !b.IsObject()) {
      return err_json("comparison requires two measured exploration ids");
    }
    for (const auto* field : {"state", "tier", "baseline"}) {
      if (!a.HasMember(field) || !b.HasMember(field) || a[field] != b[field]) {
        return err_json(std::string("unmatched ") + field);
      }
    }
    if (std::string_view(a["state"].GetString()) != "done") {
      return err_json("comparison requires completed measurements");
    }
    if (std::string_view(a["tier"].GetString()) == "T0") {
      const bool control = a.HasMember("patch") && a["patch"].IsArray() && a["patch"].Empty();
      const auto difference = [&](const char* key) {
        if (!control || !b.HasMember("result") || !b["result"].IsObject() || !b["result"].HasMember("screen_estimate")) {
          return std::string("null");
        }
        const auto& estimate = b["result"]["screen_estimate"];
        return estimate[key].IsNumber() ? num(estimate[key].GetDouble()) : std::string("null");
      };
      return std::format(
          R"({{"ok":true,"tier":"T0","baseline":"{}","geometry":{{"reference":"{}","candidate":"{}"}},"delta":{{"macro_pin_hpwl_um":{},"macro_pin_rudy_peak":{}}}}})",
          a["baseline"].GetString(), a["geometry_status"].GetString(), b["geometry_status"].GetString(), difference("hpwl_delta_um"),
          difference("rudy_peak_delta"));
    }
    for (const auto* field : {"scope_recipe", "estimator"}) {
      if (!a.HasMember(field) || !b.HasMember(field) || a[field] != b[field]) {
        return err_json(std::string("unmatched ") + field);
      }
    }
    if ((a.HasMember("details_evicted") || b.HasMember("details_evicted")) && std::string_view(a["tier"].GetString()) == "T4") {
      return err_json("detailed downstream comparison evidence expired");
    }
    if (a.HasMember("tier") && std::string_view(a["tier"].GetString()) == "T4") {
      for (const auto* row : {&a, &b}) {
        if (!row->HasMember("result") || !(*row)["result"].IsObject() || !(*row)["result"].HasMember("validation")) {
          return err_json("downstream validation unavailable");
        }
      }
      const auto& x = a["result"]["validation"];
      const auto& y = b["result"]["validation"];
      for (auto key : {"floorplan_sha256",
                       "templates_sha256",
                       "aspect",
                       "openroad_sha256",
                       "scorer_sha256",
                       "technology_constraints_sha256",
                       "threads"}) {
        if (!x["inputs"].HasMember(key) || !y["inputs"].HasMember(key) || x["inputs"][key] != y["inputs"][key]) {
          return err_json("unmatched validation recipe");
        }
      }
      if (std::string_view(x["row"]["status"].GetString()) != "routed"
          || std::string_view(y["row"]["status"].GetString()) != "routed") {
        return err_json("both validations must complete routing");
      }
      auto diff = [&](const char* metric) {
        if (!x["row"].HasMember(metric) || !y["row"].HasMember(metric)) {
          return std::string("null");
        }
        const auto& l = x["row"][metric];
        const auto& r = y["row"][metric];
        return l.IsNumber() && r.IsNumber() ? num(r.GetDouble() - l.GetDouble()) : "null";
      };
      const auto* left       = routed_endpoints(x);
      const auto* right      = routed_endpoints(y);
      const bool  compatible = left && right && (*left)["clock_periods_ns"] == (*right)["clock_periods_ns"];
      const bool  matched    = compatible && same_endpoints((*left)["total"], (*right)["total"]);
      const auto& lhs        = a["result"]["summary"];
      const auto& rhs        = b["result"]["summary"];
      const bool  same_score = compatible_score(lhs, rhs, matched, lhs["routing"]["estimator"] == rhs["routing"]["estimator"]);
      return std::format(
          R"({{"ok":true,"tier":"T4","baseline":"{}","geometry":{{"reference":"{}","candidate":"{}"}},"timing_coverage":"{}","delta":{{"wns_ns":{},"tns_ns":{},"failing":{},"capture_clocks":{},"path_families":{},"drc":{},"wl_um":{},"quality":{}}}}})",
          esc(a["baseline"].GetString()),
          a["result"]["geometry_status"].GetString(),
          b["result"]["geometry_status"].GetString(),
          matched         ? "matched"
          : left && right ? "changed"
                          : "unavailable",
          matched ? diff("wns") : "null",
          matched ? diff("tns") : "null",
          matched ? metric_delta((*left)["total"], (*right)["total"], "failing") : "null",
          compatible ? timing_groups(*left, *right, "capture_clocks") : "null",
          compatible ? timing_groups(*left, *right, "path_families") : "null",
          diff("drc"),
          diff("wl_um"),
          same_score ? metric_delta(lhs["quality"], rhs["quality"], "score") : "null");
    }
    if (!a.HasMember("result") || !b.HasMember("result") || !a["result"].IsObject() || !b["result"].IsObject()
        || !a["result"].HasMember("summary") || !b["result"].HasMember("summary")) {
      return err_json("candidate measurements unavailable");
    }
    if (!a.HasMember("replayed_baseline") || !b.HasMember("replayed_baseline")
        || a["replayed_baseline"] != b["replayed_baseline"]) {
      return err_json("unmatched replayed baseline");
    }
    const auto& x = a["result"]["summary"];
    const auto& y = b["result"]["summary"];
    const auto& xends = x["timing"]["endpoints"];
    const auto& yends = y["timing"]["endpoints"];
    const bool measured = xends.IsObject() && yends.IsObject() && x["timing"]["model"] == y["timing"]["model"]
                          && xends["engine"] == yends["engine"] && xends["setup_corners"] == yends["setup_corners"]
                          && xends["clock_periods_hash"] == yends["clock_periods_hash"]
                          && xends["constraint_issues_hash"] == yends["constraint_issues_hash"];
    const bool matched = measured && same_endpoints(xends["total"], yends["total"]) && xends["total"]["endpoints"].GetUint() > 0;
    const bool same_routing = x["routing"]["estimator"] == y["routing"]["estimator"];
    const bool same_score = compatible_score(x, y, matched, same_routing);
    const auto measurement_delta = [&](const char* key) {
      return x.HasMember("metrics") && y.HasMember("metrics") && x["metrics"].HasMember(key) && y["metrics"].HasMember(key)
                 ? metric_delta(x["metrics"][key], y["metrics"][key], "value")
                 : std::string("null");
    };
    return std::format(
        R"({{"ok":true,"tier":"{}","reference":"{}","candidate":"{}","reference_frame":{},"candidate_frame":{},"baseline":"{}","replayed_baseline":"{}","geometry":{{"reference":"{}","candidate":"{}"}},"timing_coverage":"{}","delta":{{"wns_ps":{},"tns_ps":{},"frequency_mhz":{},"failing":{},"capture_clocks":{},"path_families":{},"overflow_bin_share":{},"hpwl_um":{},"cell_area_um2":{},"core_area_um2":{},"quality":{}}}}})",
        a["tier"].GetString(),
        esc(str("reference")),
        esc(str("candidate")),
        x["timing"]["frame"].GetUint64(),
        y["timing"]["frame"].GetUint64(),
        esc(a["baseline"].GetString()),
        esc(a["replayed_baseline"].GetString()),
        x["geometry_status"].GetString(),
        y["geometry_status"].GetString(),
        !measured ? "unavailable" : matched ? "matched" : "changed",
        matched ? metric_delta(x["timing"], y["timing"], "wns_ps") : "null",
        matched ? metric_delta(x["timing"], y["timing"], "tns_ps") : "null",
        matched && xends.HasMember("frequency_mhz") && yends.HasMember("frequency_mhz") ? metric_delta(xends, yends, "frequency_mhz") : "null",
        matched ? metric_delta(xends["total"], yends["total"], "failing") : "null",
        measured ? timing_groups(xends, yends, "capture_clocks") : "null",
        measured ? timing_groups(xends, yends, "path_families") : "null",
        same_routing ? metric_delta(x["routing"], y["routing"], "overflow_bin_share") : "null",
        measurement_delta("hpwl"),
        measurement_delta("cell_area"),
        measurement_delta("core_area"),
        same_score ? metric_delta(x["quality"], y["quality"], "score") : "null");
  }
  if (cmd == "export" && str("what") == "scope") {
    std::lock_guard lock(m_);
    auto            found = background_.find(str("target"));
    if (found == background_.end() || (found->second.tier != "T2" && found->second.tier != "T3")) {
      return err_json("select an open T2 or T3 exploration");
    }
    const auto& job = found->second;
    if (job.relax.empty()) {
      return std::format(R"({{"ok":true,"resolved":{{"scope":"full_design","until":"{}"}}}})", esc(job.until));
    }
    return R"({"ok":true,"resolved":)" + job.relax + "}";
  }
  if (cmd == "exploration_note") {
    const auto id = str("id"), verdict = str("verdict"), text = str("text");
    if ((verdict != "accepted" && verdict != "rejected") || text.empty() || text.size() > 4096) {
      return err_json("specify accepted or rejected and a short reason");
    }
    std::lock_guard lk(m_);
    if (!background_.contains(id) && !geometry_results_.contains(id) && !closed_summaries_.contains(id)
        && std::ranges::none_of(closed_workers_, [&](const auto& entry) { return entry.first == id; })) {
      return err_json("unknown exploration");
    }
    exploration_notes_.insert_or_assign(id, std::pair{verdict, text});
    bump_locked();
    return R"({"ok":true})";
  }
  if (cmd == "explorations" || cmd == "explore_wait") {
    auto until
        = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::clamp(integer("timeout_ms", timeout_ms), 0, 60000));
    std::unique_lock      lk(m_);
    std::set<std::string> ids;
    if (d.HasMember("ids")) {
      if (!d["ids"].IsArray()) {
        return err_json("ids must be an array");
      }
      for (const auto& id : d["ids"].GetArray()) {
        if (!id.IsString()) {
          return err_json("invalid exploration id");
        }
        ids.insert(id.GetString());
        if (!background_.contains(id.GetString()) && !geometry_results_.contains(id.GetString())
            && foreground_id_ != id.GetString() && !closed_summaries_.contains(id.GetString())
            && std::ranges::none_of(closed_workers_, [&](const auto& entry) { return entry.first == id.GetString(); })) {
          return err_json("unknown exploration");
        }
      }
    }
    const auto matches  = [&](const std::string& id) { return ids.empty() || ids.contains(id); };
    const auto finished = [&] {
      size_t n = 0, done = 0;
      for (const auto& [id, j] : background_) {
        if (matches(id)) {
          ++n;
          done += j.worker ? j.worker->terminal() : (j.state != "queued" && j.state != "starting");
        }
      }
      for (const auto& [id, j] : geometry_results_) {
        if (matches(id)) {
          ++n;
          done += bool(j.document) || j.failed;
        }
      }
      if (foreground_ && matches(foreground_id_)) {
        ++n;
        done += foreground_->ready() || foreground_->terminal();
      }
      // Closed IDs named in a wait count as finished even when another client closed them mid-wait.
      if (!ids.empty()) {
        done += ids.size() - n;
        n = ids.size();
      }
      return n == 0 || (d.HasMember("any") && d["any"].IsBool() && d["any"].GetBool() ? done > 0 : done == n);
    };
    while (cmd == "explore_wait" && !finished() && !exit_.load() && std::chrono::steady_clock::now() < until) {
      cv_.wait_for(lk, std::chrono::milliseconds(50));
    }
    // A terminal background result is immutable until discard. Closing or eviction
    // changes its storage class. A new controller may reuse IDs, so scope the hint to its epoch.
    const bool incremental = cmd == "explorations" && d.HasMember("known");
    std::map<std::string, std::string> known;
    if (incremental) {
      if (!d["known"].IsObject()) {
        return err_json("known must map exploration IDs to record states");
      }
      if (str("epoch") == epoch_) {
        for (const auto& item : d["known"].GetObject()) {
          if (item.value.IsString()) {
            known.emplace(item.name.GetString(), item.value.GetString());
          }
        }
      }
    }
    std::string rows, unchanged;
    auto append = [](std::string& array, const std::string& element) {
      if (!array.empty()) {
        array += ",";
      }
      array += element;
    };
    const auto cached = [&](const std::string& id, std::string_view state) {
      auto it = known.find(id);
      if (it == known.end() || it->second != state) {
        return false;
      }
      append(unchanged, std::format(R"("{}")", esc(id)));
      return true;
    };
    for (const auto& [id, job] : background_) {
      if (matches(id)) {
        const bool active = job.worker ? !job.worker->terminal() : job.state == "queued" || job.state == "starting";
        if (active || !cached(id, "terminal")) {
          append(rows, job.status());
        }
      }
    }
    for (const auto& [id, result] : geometry_results_) {
      if (matches(id) && (!(result.document || result.failed) || !cached(id, "terminal"))) {
        append(rows, result.summary);
      }
    }
    for (const auto& [id, row] : closed_summaries_) {
      if (matches(id) && !cached(id, "evicted")) {
        append(rows, row);
      }
    }
    for (const auto& [id, row] : closed_workers_) {
      if (matches(id) && !cached(id, "closed")) {
        append(rows, row);
      }
    }
    if (foreground_ && matches(foreground_id_)) {
      append(rows, foreground_status_locked());
    }
    std::string decisions;
    for (const auto& [id, note] : exploration_notes_) {
      if (matches(id)) {
        append(decisions, std::format(R"("{}":{{"verdict":"{}","text":"{}"}})", esc(id), esc(note.first), esc(note.second)));
      }
    }
    return std::format(R"({{"ok":true,"epoch":"{}","limits":{},"main":{},"explorations":[{}],"decisions":{{{}}}{}}})",
                       esc(epoch_),
                       exploration_limits_locked(),
                       summary_locked(),
                       rows,
                       decisions,
                       incremental ? R"(,"unchanged":[)" + unchanged + "]" : "");
  }
  if (cmd == "explore_begin") {
    std::lock_guard lk(m_);
    if (cfg_.worker_args.empty()) {
      return err_json("replay evaluator unavailable for this session");
    }
    if (foreground_) {
      return err_json("foreground exploration already open");
    }
    if (background_.size() + geometry_results_.size() >= size_t(cfg_.explore_open)) {
      return err_json("open exploration limit reached");
    }
    if ((state_name_ != "gate" && state_name_ != "paused") || checkpoints_.empty() || !frame_ || !queue_.empty()) {
      return err_json("a stable placement gate is required");
    }
    if (str("target", "main") != "main") {
      return err_json("unknown exploration baseline");
    }
    if (auto why = expected_revision_locked(); !why.empty()) {
      return err_json(why);
    }
    const auto prediction = memory_prediction(scene_->nodes.size(), true);
    const auto host = host_resources();
    if (!memory_fits_locked(prediction)) {
      return err_json("session memory budget cannot accommodate foreground replay");
    }
    if (host.available && host.available < prediction) {
      return err_json("insufficient available memory for replay");
    }
    const auto&     cp = checkpoints_.back();
    Restart_request base;
    if (auto why = replay_flags(d, base); !why.empty()) {
      return err_json(why);
    }
    base.trace_source = private_trace_path_;
    base.recipe_variant = !base.set.empty();
    base.label    = cp.label;
    base.nth      = cp.nth;
    base.seq      = seq_;
    const auto id = std::format("x{}", next_worker_++);
    try {
      foreground_    = std::make_shared<Replay_worker>(cfg_, scratch_root_locked(), id, base, baseline_identity_locked());
      foreground_reserved_bytes_ = prediction;
      foreground_id_ = id;
      foreground_flags_ = base.set;
      foreground_frame_ = frame_->id;
      foreground_label_ = str("label");
      foreground_annotation_ = str("annotation");
      foreground_client_ = str("client");
      bump_locked();
      return std::format(R"({{"ok":true,"id":"{}","state":"starting","baseline_frame":{},"baseline":"{}"}})",
                         id,
                         frame_->id,
                         baseline_identity_locked());
    } catch (const std::exception& e) {
      return err_json(e.what());
    }
  }
  if (cmd == "explore_discard") {
    const bool all = d.HasMember("all");
    if ((all && (!d["all"].IsBool() || !d["all"].GetBool()))
        || (d.HasMember("label") && (!d["label"].IsString() || !d["label"].GetStringLength()))
        || (d.HasMember("id") && !d["id"].IsString())
        || int(all) + int(d.HasMember("label")) + int(d.HasMember("id")) > 1) {
      return err_json("choose one exploration id, a nonempty label or all=true");
    }
    std::vector<std::string> ids;
    {
      std::lock_guard lock(m_);
      if (all || d.HasMember("label")) {
        const auto label = str("label");
        for (const auto& [id, job] : background_) {
          if (all || job.label == label) {
            ids.push_back(id);
          }
        }
        for (const auto& [id, geometry] : geometry_results_) {
          if (all || geometry.label == label) {
            ids.push_back(id);
          }
        }
        if (foreground_ && (all || foreground_label_ == label)) {
          ids.push_back(foreground_id_);
        }
        if (!all && ids.size() != 1) {
          return err_json(ids.empty() ? "unknown exploration label" : "ambiguous exploration label; choose an id");
        }
      } else {
        ids.push_back(str("id", foreground_id_));
      }
    }
    size_t closed = 0;
    for (const auto& id : ids) {
      closed += discard_exploration(id);
    }
    return !all && !closed ? err_json("unknown exploration")
                           : std::format(R"({{"ok":true,"target":"main","closed":{}}})", closed);
  }
  std::shared_ptr<Replay_worker> worker;
  std::shared_ptr<Session>       geometry;
  const bool exporting_flags = cmd == "export" && str("what") == "flags";
  std::map<std::string, std::string> recipe_flags;
  {
    std::lock_guard lk(m_);
    if (d.HasMember("target") && !d["target"].IsString()) {
      return err_json("invalid target");
    }
    const auto target = str("target", foreground_id_.empty() || cmd == "hello" || cmd == "help" ? cfg_.target : foreground_id_);
    if (target != cfg_.target) {
      if (const auto found = geometry_results_.find(target); found != geometry_results_.end()) {
        geometry = found->second.document;
        if (exporting_flags) {
          recipe_flags = found->second.recipe_flags;
        }
        if (!geometry) {
          return err_json("geometry check still running");
        }
      } else if (auto j = background_.find(target); j != background_.end()) {
        worker = j->second.worker;
        if (exporting_flags) {
          recipe_flags = j->second.checkpoint.set;
        }
        if (!worker || !worker->ready()) {
          return err_json("background result unavailable");
        }
        if (cmd != "geometry" && cmd != "maps" && cmd != "clusters" && cmd != "signature" && cmd != "state" && cmd != "summary"
            && cmd != "export" && cmd != "command_status" && cmd != "describe" && cmd != "find" && cmd != "selection" && cmd != "critical" && cmd != "evidence"
            && cmd != "leverage") {
          return err_json("background results are read-only");
        }
      } else if (!foreground_ || target != foreground_id_) {
        return err_json("unknown or closed exploration");
      } else {
        worker = foreground_;
        if (exporting_flags) {
          recipe_flags = foreground_flags_;
        }
      }
    }
  }
  if (exporting_flags && !recipe_flags.empty()) {
    // The controller owns the submitted recipe. The live or archived target owns its current policy.
    if (worker && !worker->ready()) {
      return err_json("exploration is not ready");
    }
    try {
      const auto policy = geometry ? geometry->agent_call(json, timeout_ms) : worker->agent(json);
      rapidjson::Document result, options;
      result.Parse(policy.c_str());
      if (!result.IsObject() || !result.HasMember("set") || !result["set"].IsObject()) {
        return policy;
      }
      options.Parse(options_json().c_str());
      for (const auto& [key, value] : recipe_flags) {
        if (key == "lhd.seed") {
          const auto it = std::find(cfg_.worker_args.begin(), cfg_.worker_args.end(), "--seed");
          if (it != cfg_.worker_args.end() && it + 1 != cfg_.worker_args.end() && *(it + 1) == value) {
            continue;
          }
        } else if (options.IsArray() && std::ranges::any_of(options.GetArray(), [&](const auto& opt) {
                     return key == opt["name"].GetString() && value == opt["value"].GetString();
                   })) {
          continue;
        }
        auto& alloc = result.GetAllocator();
        result["set"].AddMember(rapidjson::Value(key.c_str(), alloc), rapidjson::Value(value.c_str(), alloc), alloc);
      }
      rapidjson::StringBuffer buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      result.Accept(writer);
      return buffer.GetString();
    } catch (const std::exception& e) {
      return err_json(e.what());
    }
  }
  if (geometry) {
    if (cmd != "geometry" && cmd != "maps" && cmd != "clusters" && cmd != "signature" && cmd != "state" && cmd != "summary" && cmd != "export" && cmd != "describe"
        && cmd != "find" && cmd != "selection") {
      return err_json("completed geometry results are read-only");
    }
    return geometry->agent_call(json, timeout_ms);
  }
  if (worker) {
    if (!worker->ready()) {
      return err_json("exploration is not ready: " + worker->status());
    }
    try {
      return worker->agent(json);
    } catch (const std::exception& e) {
      return err_json(e.what());
    }
  }
  if (cmd == "whatif") {
    std::unique_lock lock(m_);
    if (!frame_ || (state_name_ != "gate" && state_name_ != "paused") || !queue_.empty()) {
      return err_json("whatif requires a stable placement gate");
    }
    if (auto why = expected_revision_locked(); !why.empty()) {
      return err_json(why);
    }
    if (!d.HasMember("candidates") || !d["candidates"].IsArray() || d["candidates"].Empty() || d["candidates"].Size() > 64) {
      return err_json("whatif requires 1 to 64 candidate moves or batches");
    }
    if (inline_requests_.size() >= 64) {
      return err_json("inline timing queue full");
    }
    const auto max_nets = integer("max_nets", 128);
    if (max_nets <= 0 || max_nets > 4096) {
      return err_json("max_nets must be in [1,4096]");
    }
    auto request        = std::make_shared<Inline_request>();
    request->frame      = frame_->id;
    const auto baseline = baseline_identity_locked();
    for (const auto& candidate : d["candidates"].GetArray()) {
      rapidjson::StringBuffer                    buf;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
      rapidjson::Document                        copy;  // a candidate is a move unless it says it is a batch
      copy.CopyFrom(candidate, copy.GetAllocator());
      if (copy.IsObject() && !copy.HasMember("cmd")) {
        copy.AddMember("cmd", "move", copy.GetAllocator());
      }
      copy.Accept(writer);
      Command move;
      if (auto why = parse_command(buf.GetString(), move); !why.empty()) {
        return err_json("candidate " + std::to_string(request->trials.size()) + ": " + why);
      }
      if (move.cmd != "move" && move.cmd != "batch") {
        return err_json("inline candidates require move or batch");
      }
      if (auto why = resolve_move_locked(move); !why.empty()) {
        return err_json(why);
      }
      if (!move.orientations.empty()
          || std::ranges::any_of(move.batch, [](const Command& entry) { return !entry.orientations.empty(); })) {
        return err_json("journal trials support translations; use T1 for orientation");
      }
      Timing_trial trial;
      trial.max_nets = max_nets;
      auto collect   = [&](const Command& command) {
        for (size_t i = 0; i < command.nodes.size(); ++i) {
          const auto node = scene_->index.at(command.nodes[i]);
          if (!scene_->nodes[node].movable) {
            return false;
          }
          trial.moves.push_back({node, command.x[i], command.y[i]});
        }
        return true;
      };
      if (!collect(move) || !std::ranges::all_of(move.batch, collect)) {
        return err_json("candidate requires a movable object");
      }
      request->trials.push_back(std::move(trial));
    }
    inline_requests_.push_back(request);
    cv_.notify_all();
    if (!cv_.wait_for(lock, std::chrono::milliseconds(std::clamp(integer("timeout_ms", timeout_ms), 1, 120000)), [&] {
          return request->done || exit_.load();
        })) {
      std::erase(inline_requests_, request);
      return err_json("inline timing request timed out");
    }
    if (!request->done || !request->error.empty()) {
      return err_json(request->done ? request->error : "session closed");
    }
    std::string rows;
    for (const auto& trial : request->trials) {
      const bool ok  = trial.error.empty();
      rows          += std::format(R"({}{{"ok":{},"error":"{}","touched_nets":{},"wns_ps":{},"tns_ps":{},"failing_endpoints":{}}})",
                          rows.empty() ? "" : ",",
                          ok,
                          esc(trial.error),
                          trial.touched,
                          ok ? num(trial.wns_ps) : "null",
                          ok ? num(trial.tns_ps) : "null",
                          ok ? std::to_string(trial.failing) : "null");
    }
    return std::format(
        R"({{"ok":true,"baseline":"{}","frame":{},"worker":"inline","model":"placement_rc","rollback_verified":true,"baseline_timing":{{"wns_ps":{},"tns_ps":{},"failing_endpoints":{}}},"candidates":[{}]}})",
        baseline,
        request->frame,
        num(request->wns_ps),
        num(request->tns_ps),
        request->failing,
        rows);
  }
  if (cmd == "score_config") {
    if (!d.HasMember("components") || !d["components"].IsArray()) {
      return err_json("score_config requires a components array");
    }
    const auto estimator = str("estimator", "rudy");
    if (estimator != "rudy" && estimator != "rsmt") {
      return err_json("unknown score estimator");
    }
    Score_components config;
    double           sum = 0;
    for (const auto& term : d["components"].GetArray()) {
      if (!term.IsObject() || !term.HasMember("loss") || !term["loss"].IsString() || !term.HasMember("weight")
          || !term["weight"].IsNumber() || !term.HasMember("half") || !term["half"].IsNumber()) {
        return err_json("each score component needs loss, weight and half");
      }
      const std::string name = term["loss"].GetString();
      if (name != "negative_wns_ps" && name != "negative_tns_ps" && name != "routing_overflow" && name != "overflow_bin_share"
          && name != "hpwl_um") {
        return err_json("unsupported score loss " + name);
      }
      const auto weight = term["weight"].GetDouble(), half = term["half"].GetDouble();
      if (!std::isfinite(weight) || weight < 0 || !std::isfinite(half) || half <= 0
          || !config.emplace(name, std::pair{weight, half}).second) {
        return err_json("invalid or repeated score component");
      }
      sum += weight;
    }
    if (!config.empty() && std::abs(sum - 1) > 1e-8) {
      return err_json("score weights must sum to one");
    }
    std::lock_guard lock(m_);
    if (!foreground_id_.empty()) {
      return err_json("discard the foreground exploration before changing main");
    }
    cfg_.score           = std::move(config);
    cfg_.score_estimator = estimator;
    score_map_wanted_    = true;
    if (all_maps_wanted_ && wanted_map_ != estimator) {
      wanted_map_ = estimator;
      map_dirty_ = true;
    }
    bump_locked();
    return R"({"ok":true,"summary":)" + summary_locked() + "}";
  }
  if (cmd == "signature" || cmd == "geometry") {
    std::shared_ptr<const Scene> scene;
    std::shared_ptr<const Frame> frame;
    std::shared_ptr<const std::string> report;
    {
      std::lock_guard lock(m_);
      scene = scene_;
      frame = frame_;
      if (cmd == "geometry" && findings_scene_.lock() == scene && findings_frame_.lock() == frame) {
        report = findings_json_;
      }
    }
    if (!scene || !frame) {
      return err_json("no published placement");
    }
    if (cmd == "signature") {
      return macro_signature(*scene, *frame);
    }
    if (d.HasMember("brief") && d["brief"] == true) {
      const auto& b = scene->die;
      return std::format(R"({{"ok":true,"frame":{},"units":"dbu","dbu_per_um":{},"core_dbu":[{},{},{},{}],"instances":{}}})",
                         frame->id, scene->dbu_per_um, b.xl, b.yl, b.xh, b.yh, scene->nodes.size());
    }
    if (!report) {
      report = std::make_shared<const std::string>(floorplan_findings(*scene, *frame));
      // A slow inspection of a previous frame must not evict a newer result.
      std::lock_guard lock(m_);
      if (scene == scene_ && frame == frame_ && report->size() <= 4 * 1024 * 1024) {
        findings_scene_ = scene;
        findings_frame_ = frame;
        findings_json_  = report;
      }
    }
    return *report;
  }
  if (cmd == "maps") {
    std::string maps;
    std::shared_ptr<const Scene> scene;
    std::shared_ptr<const Frame> frame;
    bool has_density = false;
    {
      std::lock_guard lock(m_);
      scene = scene_;
      frame = frame_;
      if (frame && scene && frame->id == measured_maps_frame_) {
        for (const auto& [kind, grid] : measured_maps_) {
          if (!maps.empty()) {
            maps += ",";
          }
          maps += grid_findings(*scene, *frame, kind, grid);
        }
        has_density = measured_maps_.contains("density");
      }
    }
    if (!has_density && frame && scene) {
      if (!maps.empty()) {
        maps += ",";
      }
      maps += grid_findings(*scene, *frame, "density", occupancy_grid(*scene, *frame, 32));
    }
    return std::format(R"({{"ok":true,"maps":[{}]}})", maps);
  }
  if (cmd == "macro_scan") {
    std::shared_ptr<const Scene> scene;
    std::shared_ptr<const Frame> frame;
    bool                         orientation_editable = false;
    std::shared_ptr<const Chunk_frame> chunks;
    {
      std::lock_guard lock(m_);
      if (auto why = expected_revision_locked(); !why.empty()) {
        return err_json(why);
      }
      scene = scene_;
      frame = frame_;
      // the same condition resolve_move_locked applies to an orientation change
      orientation_editable = bool(orientation_provider_) && state_name_ == "gate" && (gate_name_ == "fp" || gate_name_ == "macro");
    }
    chunks = chunk_frame_of(scene);
    if (!scene || !frame) {
      return err_json("no published placement");
    }
    return macro_scan(*scene, *frame, d, orientation_editable, chunks.get());
  }
  if (cmd == "clock") {
    // Read-only: the scene and frame are immutable snapshots, so the report runs outside the session lock.
    std::shared_ptr<const Scene> scene;
    std::shared_ptr<const Frame> frame;
    {
      std::lock_guard lock(m_);
      scene = scene_;
      frame = frame_;
    }
    if (!scene || !frame) {
      return err_json("no published placement");
    }
    return clock_query(*scene, *frame, d);
  }
  if (cmd == "clock_edit") {
    std::shared_ptr<const Scene> scene;
    {
      std::lock_guard lock(m_);
      scene = scene_;
    }
    if (!scene) {
      return err_json("no published placement");
    }
    if (str("op") != "apply") {
      std::lock_guard lock(m_);
      bool            changed = false;
      auto            reply   = clock_edit(*scene, clock_edits_, d, changed);
      if (changed) {
        bump_locked();
      }
      return reply;
    }
    // Apply: the staged decisions become the files and --set values of a restart. The tree is rebuilt by the flow,
    // with its own electrical and timing checks; nothing is patched in place.
    Clock_edits staged;
    {
      std::lock_guard lock(m_);
      staged = clock_edits_;
    }
    if (staged.empty()) {
      return err_json("nothing is staged (clock_edit op=drive|arrival|option first)");
    }
    if (cfg_.target != "main") {
      return err_json("clock decisions restart the main flow: apply them on target main");
    }
    if (cfg_.trace_path.empty()) {
      return err_json("clock_edit op=apply needs --workdir (the decision files are stored next to the action trace)");
    }
    const auto directory = std::filesystem::path(cfg_.trace_path).parent_path().string();
    const auto restart   = clock_restart(*scene, staged, directory);
    for (const auto& [path, contents] : restart.files) {
      std::ofstream out(path, std::ios::trunc);
      out << contents << '\n';
      if (!out) {
        return err_json("cannot write " + path);
      }
    }
    rapidjson::StringBuffer                    buf;
    rapidjson::Writer<rapidjson::StringBuffer> w(buf);
    w.StartObject();
    w.Key("cmd");
    w.String("restart");
    if (d.HasMember("checkpoint") && d["checkpoint"].IsInt()) {
      w.Key("checkpoint");
      w.Int(d["checkpoint"].GetInt());
    }
    w.Key("set");
    w.StartObject();
    for (const auto& [key, value] : restart.set) {
      w.Key(key.c_str());
      w.String(value.c_str(), rapidjson::SizeType(value.size()));
    }
    w.EndObject();
    w.Key("target");
    w.String(cfg_.target.c_str());
    w.EndObject();
    bool       accepted = false;
    const auto reply    = submit_reply(buf.GetString(), &accepted);
    if (!accepted) {
      return reply;
    }
    {
      std::lock_guard lock(m_);
      clock_edits_ = {};
      bump_locked();
    }
    std::string set;
    for (const auto& [key, value] : restart.set) {
      set += std::format(R"({}"{}":"{}")", set.empty() ? "" : ",", esc(key), esc(value));
    }
    return std::format(
        R"({{"ok":true,"status":"restarting","set":{{{}}},"note":"the flow re-runs with these settings; wait for state=finished (or a gate) and read clock again"}})",
        set);
  }
  if (cmd == "clusters") {
    std::lock_guard lk(m_);
    if (!scene_) {
      return err_json("no published scene");
    }
    std::string rows;
    for (const auto& [name, members] : scene_->groups) {
      rows += std::format(R"({}{{"name":"{}","members":{}}})", rows.empty() ? "" : ",", esc(name), members.size());
    }
    return R"({"ok":true,"clusters":[)" + rows + "]}";
  }
  if (cmd == "summary") {
    std::lock_guard lock(m_);
    return summary_locked();
  }
  if (cmd == "hello") {
    bool        ready;
    std::string reason;
    {
      std::lock_guard lock(m_);
      ready  = snapshot_owner_ && snapshot_baseline_ == baseline_identity_locked();
      reason = snapshot_reason_locked();
    }
    return std::format(
        R"({{"ok":true,"mode":"whole","trial_api":1,"session":{},"url":"{}","capabilities":{{"controller":"separate process","snapshot":{},"snapshot_ready":{},"snapshot_reason":"{}","geometry":true,"replay":{},"terminal_repair":{},"external_validation":{},"repair_operations":["sizing","buffering"{}],"local_repair":{},"local_repair_operations":["sizing"],"h2d_intent":false,"rigid_macro_magnets":false,"region_macro_buses":false}},"options":{},"state":{}}})",
        cfg_.hello,
        esc(url()),
        cfg_.snapshot_available && cfg_.explore_worker != "replay",
        ready,
        esc(reason),
        !cfg_.worker_args.empty(),
        cfg_.repair_available && cfg_.heavy_jobs > 0 && !cfg_.worker_args.empty(),
        !cfg_.validation_args.empty() && cfg_.heavy_jobs > 0,
        cfg_.resynthesis_available ? R"(,"resynthesis")" : "",
        cfg_.repair_available && cfg_.heavy_jobs > 0 && !cfg_.worker_args.empty(),
        d.HasMember("options") && d["options"] == true ? options_json() : "null",
        state_json());
  }
  if (cmd == "chunk_edit") {
    auto field = str("field");
    if ((field != "topology" && field != "geometry") || !d.HasMember("op") || (d.HasMember("apply") && !d["apply"].IsBool())) {
      return err_json("supply field (topology or geometry), op and an optional boolean apply");
    }
    const auto& op   = d["op"];
    const bool  undo = op.IsString() && std::string_view(op.GetString()) == "undo";
    if (!undo && !op.IsObject()) {
      return err_json("op must be an edit object or undo");
    }
    std::string design, intent, plan;
    uint64_t    frame, revision;
    {
      std::lock_guard lock(m_);
      if (!scene_ || !frame_ || scene_->phase != "fp" || scene_->chunk_plan.empty() || state_name_ != "gate") {
        return err_json("chunk edits require the live floorplan gate");
      }
      if (auto why = expected_revision_locked(); !why.empty()) {
        return err_json(why);
      }
      design   = scene_->design;
      intent   = cfg_.intent;
      frame    = frame_->id;
      revision = intent_revision_;
      if (field == "topology" && !undo) {
        auto& operation = d["op"];
        if (operation.HasMember("members") && operation["members"].IsString()
            && std::string_view(operation["members"].GetString()) == "selected") {
          if (selection_.empty() || selection_count_ != selection_.size()) {
            return err_json("select one or more floorplan objects; the entire selection must fit");
          }
          auto& members = operation["members"].SetArray();
          for (const auto& name : selection_) {
            const bool macro = name.starts_with("macro:");
            if (!macro && !name.starts_with("color:")) {
              return err_json("selection contains an object outside the floorplan");
            }
            rapidjson::Value member(rapidjson::kObjectType);
            member.AddMember("macro", macro, d.GetAllocator())
                .AddMember("id", rapidjson::Value(name.c_str() + 6, d.GetAllocator()), d.GetAllocator());
            members.PushBack(member, d.GetAllocator());
          }
        }
        plan = scene_->chunk_plan;
      }
    }
    metadata::Bundle        prior(intent), edits;
    rapidjson::Document     record(rapidjson::kObjectType);
    auto&                   a     = record.GetAllocator();
    // The planner accepts one ordered array per field; append to its owner.
    const rapidjson::Value* owner = nullptr;
    for (auto* r : prior.select("livehd.placement.chunk_guidance", design)) {
      edits.replace(*r);
      if (r->HasMember(field.c_str())) {
        owner = r;
      } else if (!owner && r->HasMember("id") && (*r)["id"] == "gui" && r->HasMember("design")
                 && (*r)["design"] == design.c_str()) {
        owner = r;
      }
    }
    if (owner) {
      record.CopyFrom(*owner, a);
    } else {
      record.AddMember("class", "livehd.placement.chunk_guidance", a)
          .AddMember("id", "gui", a)
          .AddMember("design", rapidjson::Value(design.c_str(), a), a);
    }
    if (!record.HasMember(field.c_str())) {
      record.AddMember(rapidjson::Value(field.c_str(), a), rapidjson::Value(rapidjson::kArrayType), a);
    }
    auto& ops = record[field.c_str()];
    if (!ops.IsArray() || (undo && ops.Empty())) {
      return err_json("no edit of this kind to undo or invalid edit history");
    }
    if (undo) {
      ops.PopBack();
    } else {
      rapidjson::Value next(op, a);
      if (!plan.empty() && !next.HasMember("before")) {
        rapidjson::Document live;
        live.Parse<rapidjson::kParseFullPrecisionFlag>(plan.c_str());
        rapidjson::Value boxes(rapidjson::kArrayType);
        for (const auto& c : live["chunks"].GetArray()) {
          rapidjson::Value box(rapidjson::kObjectType);
          box.AddMember("id", rapidjson::Value(c["id"], a), a)
              .AddMember("box_dbu", rapidjson::Value(c[c.HasMember("reference_box_dbu") ? "reference_box_dbu" : "box_dbu"], a), a);
          boxes.PushBack(box, a);
        }
        next.AddMember("before", boxes, a);
      }
      ops.PushBack(next, a);
    }
    edits.replace(record);
    const bool apply = d.HasMember("apply") && d["apply"].GetBool();
    return submit_reply(std::format(R"({{"cmd":"{}","expect":{{"frame":{},"intent":{}}},"records":{}}})",
                                    apply ? "intent_apply" : "intent_preview",
                                    frame,
                                    revision,
                                    edits.json()));
  }
  if (cmd == "centroids") {
    // The authored records of the placement hints, and the groups the flow compiled (record centroids and PCRS leaf groups).
    std::string                                                design, intent;
    std::vector<std::pair<std::string, std::array<double, 4>>> compiled;
    {
      std::lock_guard lock(m_);
      if (!scene_) {
        return err_json("no scene yet");
      }
      design = scene_->design;
      intent = cfg_.intent;
      for (const auto& c : scene_->centroids) {
        if (c.name.starts_with("rec:")) {
          const auto found = scene_->groups.find(c.name);
          compiled.push_back({
              c.name.substr(4),
              {c.x, c.y, c.radius, found == scene_->groups.end() ? 0. : double(found->second.size())}
          });
        }
      }
    }
    rapidjson::Document out;
    out.Parse(list_centroid_records(intent, design).c_str());
    auto&            a = out.GetAllocator();
    rapidjson::Value flow(rapidjson::kArrayType);
    for (const auto& [id, v] : compiled) {
      rapidjson::Value row(rapidjson::kObjectType);
      row.AddMember("id", rapidjson::Value(id.c_str(), a), a)
          .AddMember("generated", !id.empty() && (id.starts_with("pcrs:") || id.starts_with("color:")), a)
          .AddMember("x_dbu", v[0], a)
          .AddMember("y_dbu", v[1], a)
          .AddMember("radius_dbu", v[2], a)
          .AddMember("members", static_cast<uint64_t>(v[3]), a);
      flow.PushBack(row, a);
    }
    out.AddMember("ok", true, a).AddMember("compiled", flow, a);
    rapidjson::StringBuffer                    buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    out.Accept(writer);
    return buffer.GetString();
  }
  if (cmd == "centroid_edit") {
    // Edits go to the placement hints as one record and are applied by the same intent path as every other hint edit.
    if (d.HasMember("apply") && !d["apply"].IsBool()) {
      return err_json("apply must be a boolean");
    }
    std::string   design, intent, module;
    uint64_t      frame = 0, revision = 0;
    Centroid_edit result;
    {
      std::lock_guard lock(m_);
      if (!scene_ || !frame_ || state_name_ != "gate" || !intent_provider_) {
        return err_json(
            "centroid edits require a placement gate with placement hints (a plain placement, not the chunk floorplan)");
      }
      if (auto why = expected_revision_locked(); !why.empty()) {
        return err_json(why);
      }
      if (str("members") == "selected" && selection_count_ != selection_.size()) {
        return err_json("the selection is too large to edit as a whole; name the members");
      }
      design   = scene_->design;
      intent   = cfg_.intent;
      frame    = frame_->id;
      revision = intent_revision_;
      module   = scene_->design;
      try {
        if (d.HasMember("members") && d["members"].IsObject()) {
          auto names = instance_members(*scene_, d["members"]);
          if (!names || names->empty()) {
            return err_json("centroid membership selector must match instances");
          }
          auto& a = d.GetAllocator();
          d["members"].SetArray();
          for (const auto& name : *names) {
            d["members"].PushBack(rapidjson::Value(name.c_str(), a), a);
          }
        }
        result = edit_centroids(intent, design, module, d, selection_, cfg_.centroid_strength, [&](const std::string& id) {
          std::vector<std::string> names;
          if (!id.starts_with("pcrs:")) {
            return names;
          }
          if (const auto found = scene_->groups.find("rec:" + id); found != scene_->groups.end()) {
            for (const int node : found->second) {
              names.push_back(scene_->nodes[node].name);
            }
          }
          return names;
        });
      } catch (const std::exception& e) {
        return err_json(e.what());
      }
    }
    const bool apply    = !d.HasMember("apply") || d["apply"].GetBool();
    bool       accepted = false;
    auto       reply    = submit_reply(std::format(R"({{"cmd":"{}","expect":{{"frame":{},"intent":{}}},"records_json":"{}"}})",
                                                   apply ? "intent_apply" : "intent_preview",
                                                   frame,
                                                   revision,
                                                   esc(result.intent)),
                                       &accepted);
    if (!accepted) {
      return reply;
    }
    return std::format(R"({{"ok":true,"edit":{},"submit":{}}})", result.reply, reply);
  }
  if (cmd == "chunk_interface") {
    std::string design, intent;
    uint64_t    frame = 0, revision = 0;
    {
      std::lock_guard lock(m_);
      if (!scene_ || !frame_ || scene_->phase != "fp" || scene_->chunk_plan.empty() || state_name_ != "gate") {
        return err_json("interface edits require the live chunk floorplan gate");
      }
      if (auto why = expected_revision_locked(); !why.empty()) {
        return err_json(why);
      }
      design   = scene_->design;
      intent   = cfg_.intent;
      frame    = frame_->id;
      revision = intent_revision_;
    }
    auto dst = str("chunk"), src = str("source"), ori = str("orientation", "auto");
    if (dst.empty() || (ori != "clear" && src.empty()) || (d.HasMember("orientation") && !d["orientation"].IsString())
        || (d.HasMember("apply") && !d["apply"].IsBool())) {
      return err_json("supply chunk, source and orientation (or clear), and an optional boolean apply");
    }
    const bool       apply = d.HasMember("apply") && d["apply"].GetBool();
    metadata::Bundle prior(intent), edits;
    bool             removed = false;
    for (auto* record : prior.select("livehd.placement.chunk_guidance", design)) {
      rapidjson::Document r;
      r.CopyFrom(*record, r.GetAllocator());
      if (r.HasMember("interface_copies") && r["interface_copies"].IsArray()) {
        auto& a = r["interface_copies"];
        for (auto it = a.Begin(); it != a.End();) {
          if (it->IsObject() && it->HasMember("target") && (*it)["target"].IsString() && dst == (*it)["target"].GetString()) {
            if (!r.HasMember("design") || r["design"].IsNull()) {
              return err_json("this interface is set by design-wide default metadata; edit that input explicitly");
            }
            it      = a.Erase(it);
            removed = true;
          } else {
            ++it;
          }
        }
      }
      edits.replace(r);
    }
    if (ori == "clear" && !removed) {
      return err_json("this home has no authored interface copy");
    }
    if (ori != "clear") {
      const auto          id = "interface:" + dst;
      rapidjson::Document r(rapidjson::kObjectType);
      auto&               a = r.GetAllocator();
      for (auto* e : edits.select("livehd.placement.chunk_guidance", design)) {
        if (e->HasMember("id") && (*e)["id"].IsString() && id == (*e)["id"].GetString() && e->HasMember("design")
            && (*e)["design"].IsString()) {
          r.CopyFrom(*e, a);
        }
      }
      if (!r.HasMember("class")) {
        r.AddMember("class", "livehd.placement.chunk_guidance", a)
            .AddMember("design", rapidjson::Value(design.c_str(), a), a)
            .AddMember("id", rapidjson::Value(id.c_str(), a), a);
      }
      if (!r.HasMember("interface_copies")) {
        r.AddMember("interface_copies", rapidjson::Value(rapidjson::kArrayType), a);
      }
      rapidjson::Value op(rapidjson::kObjectType);
      op.AddMember("source", rapidjson::Value(src.c_str(), a), a)
          .AddMember("target", rapidjson::Value(dst.c_str(), a), a)
          .AddMember("orientation", rapidjson::Value(ori.c_str(), a), a);
      r["interface_copies"].PushBack(op, a);
      edits.replace(r);
    }
    return submit_reply(std::format(R"({{"cmd":"{}","expect":{{"frame":{},"intent":{}}},"records":{}}})",
                                    apply ? "intent_apply" : "intent_preview",
                                    frame,
                                    revision,
                                    edits.json()));
  }
  if (cmd == "export" && str("what") != "macros") {
    std::lock_guard lock(m_);
    const auto      what = str("what");
    if (what == "relationships") {
      if (!scene_ || !frame_) {
        return err_json("no placement available");
      }
      std::string moves;
      for (const auto& move : relationships_) {
        if (!moves.empty()) {
          moves += ',';
        }
        moves += move;
      }
      return std::format(R"({{"ok":true,"target":"{}","frame":{},"units":"dbu","dbu_per_um":{},"moves":[{}]}})",
                         esc(cfg_.target),
                         frame_->id,
                         scene_->dbu_per_um,
                         moves);
    }
    if (what == "connected") {
      if (!scene_ || scene_->phase != "fp" || selection_.empty() || selection_count_ != selection_.size()) {
        return err_json("select floorplan members first");
      }
      std::string bad;
      const auto  limit = bounded("limit", 16, 1, 256, bad);
      if (!bad.empty()) {
        return err_json(bad);
      }
      const auto kind = str("kind");
      if (!kind.empty() && kind != "color" && kind != "macro") {
        return err_json("use kind=color or macro");
      }
      std::set<int> seeds;
      for (const auto& name : selection_) {
        seeds.insert(scene_->node_index(name));
      }
      std::vector<unsigned> counts(scene_->nodes.size());
      for (const auto& [net, count] : scene_->floorplan_nets) {
        if (std::ranges::any_of(net, [&](int i) { return seeds.contains(i); })) {
          for (int i : net) {
            if (!seeds.contains(i)) {
              counts.at(i) += count;
            }
          }
        }
      }
      std::vector<std::pair<unsigned, std::string>> ranked;
      for (size_t i = 0; i < counts.size(); ++i) {
        const auto& name = scene_->nodes[i].name;
        if (counts[i] && (kind.empty() || name.starts_with(kind + ":"))) {
          ranked.emplace_back(counts[i], name);
        }
      }
      std::sort(ranked.begin(), ranked.end(), [](const auto& l, const auto& r) {
        return l.first == r.first ? l.second < r.second : l.first > r.first;
      });
      std::string rows;
      auto        selection = selection_;
      for (size_t i = 0; i < std::min(size_t(limit), ranked.size()); ++i) {
        const auto& [count, name]  = ranked[i];
        rows                      += std::format(R"({}{{"name":"{}","shared_nets":{}}})", i ? "," : "", esc(name), count);
        selection.push_back(name);
      }
      if (d.HasMember("add_to_selection")) {
        if (!d["add_to_selection"].IsBool()) {
          return err_json("add_to_selection must be boolean");
        }
        if (d["add_to_selection"].GetBool()) {
          if (selection.size() > 5000) {
            return err_json("selection exceeds 5000 objects");
          }
          set_selection_locked(std::move(selection));
        }
      }
      return std::format(R"({{"ok":true,"count":{},"nodes":[{}]}})", ranked.size(), rows);
    }
    if (what == "chunks" || what == "chunk_members" || what == "chunk_pins" || what == "chunk_peers" || what == "chunk_transfers") {
      if (!scene_ || scene_->chunk_plan.empty()) {
        return err_json("no chunk floorplan at this frame");
      }
      auto view    = str("view", "live");
      bool preview = view == "preview";
      if (view != "live" && !preview) {
        return err_json("chunk view must be live or preview");
      }
      if (preview && (intent_status_ != "preview" || !frame_ || intent_report_frame_ != frame_->id)) {
        return err_json("no current chunk preview");
      }
      if (chunk_query_scene_.lock() != scene_ || chunk_query_preview_ != preview
          || (preview && chunk_query_sequence_ != intent_report_sequence_)) {
        auto parsed = std::make_shared<rapidjson::Document>();
        parsed->Parse<rapidjson::kParseFullPrecisionFlag>((preview ? intent_report_ : scene_->chunk_plan).c_str());
        chunk_query_plan_     = std::move(parsed);
        chunk_query_scene_    = scene_;
        chunk_query_preview_  = preview;
        chunk_query_sequence_ = intent_report_sequence_;
      }
      const auto& plan = *chunk_query_plan_;
      if (!plan.IsObject() || !plan.HasMember("chunks")) {
        return err_json("no chunk plan in this result");
      }
      auto filter = str("chunk");
      int  start = integer("offset", 0), limit = integer("limit", 64);
      if (start < 0 || limit < 1 || limit > 256 || (d.HasMember("offset") && !d["offset"].IsInt())
          || (d.HasMember("limit") && !d["limit"].IsInt())) {
        return err_json("use a nonnegative offset and a limit between 1 and 256");
      }
      if (what == "chunk_transfers") {
        const auto peer = str("peer");
        if (scene_->phase != "fp" || filter == peer) {
          return err_json("choose a source and a different peer at fp_plan");
        }
        std::vector<int> owner(scene_->nodes.size(), -1);
        int              source = -1, dest = -1, n = 0;
        for (const auto& c : plan["chunks"].GetArray()) {
          if (filter == c["id"].GetString()) {
            source = n;
          }
          if (peer == c["id"].GetString()) {
            dest = n;
          }
          for (const auto& m : c["members"].GetArray()) {
            int i = scene_->node_index(std::string(m["macro"].GetBool() ? "macro:" : "color:") + m["id"].GetString());
            if (i >= 0 && size_t(i) < owner.size()) {
              owner[i] = n;
            }
          }
          ++n;
        }
        if (source < 0 || dest < 0) {
          return err_json("unknown source or destination home");
        }
        std::vector<std::array<int64_t, 2>> gains(owner.size());
        for (const auto& [net, count] : scene_->floorplan_nets) {
          int  ns = 0, nd = 0;
          bool other = false;
          for (int i : net) {
            ns    += owner.at(i) == source;
            nd    += owner[i] == dest;
            other |= owner[i] != source && owner[i] != dest;
          }
          if (ns == 0) {
            continue;
          }
          const int seam_delta = int(ns > 1) - int(nd > 0);
          const int cut_delta  = other ? 0 : seam_delta;
          for (int i : net) {
            if (owner[i] == source) {
              gains[i][0] += int64_t(count) * seam_delta;
              gains[i][1] += int64_t(count) * cut_delta;
            }
          }
        }
        std::vector<std::tuple<int64_t, int64_t, std::string>> ranked;
        for (size_t i = 0; i < owner.size(); ++i) {
          const auto& name = scene_->nodes[i].name;
          if (owner[i] == source && name.starts_with("color:")) {
            ranked.emplace_back(gains[i][0], gains[i][1], name.substr(6));
          }
        }
        std::sort(ranked.begin(), ranked.end());
        std::string result;
        for (size_t i = start; i < ranked.size() && i < size_t(start) + size_t(limit); ++i) {
          const auto& [seam, cut, name] = ranked[i];
          if (!result.empty()) {
            result += ',';
          }
          result += std::format(R"({{"id":"{}","macro":false,"pair_net_delta":{},"cut_net_delta":{}}})", esc(name), seam, cut);
        }
        return std::format(R"({{"ok":true,"scope":"inter-member hypernets","total":{},"transfers":[{}]}})", ranked.size(), result);
      }
      if (what == "chunk_members") {
        for (const auto& c : plan["chunks"].GetArray()) {
          if (filter != c["id"].GetString()) {
            continue;
          }
          const auto&         members = c["members"];
          rapidjson::Document reply(rapidjson::kObjectType);
          auto&               a = reply.GetAllocator();
          rapidjson::Value    page(rapidjson::kArrayType);
          for (size_t i = start; i < members.Size() && page.Size() < unsigned(limit); ++i) {
            page.PushBack(rapidjson::Value(members[rapidjson::SizeType(i)], a), a);
          }
          reply.AddMember("ok", true, a)
              .AddMember("total", members.Size(), a)
              .AddMember("members", page, a)
              .AddMember("frame", frame_ ? frame_->id : 0, a)
              .AddMember("intent_revision", intent_revision_, a);
          return metadata::canonical(reply);
        }
        return err_json("chunk_members requires a known physical chunk");
      }
      if (what == "chunk_peers") {
        auto homes = plan["chunks"].GetArray();
        auto src   = std::find_if(homes.Begin(), homes.End(), [&](const auto& c) { return filter == c["id"].GetString(); });
        if (src == homes.End()) {
          return err_json("chunk_peers requires a known physical chunk");
        }
        auto root = [](const auto& c) -> std::string_view {
          return (c.HasMember("interface_copy") ? c["interface_copy"]["source"] : c["id"]).GetString();
        };
        // The planner emits one boundary contact per (home, crossing net).
        std::unordered_set<uint64_t> incident;
        for (const auto& p : (*src)["ports"].GetArray()) {
          incident.insert(p["net_index"].GetUint64());
        }
        rapidjson::Document reply(rapidjson::kObjectType);
        auto&               a = reply.GetAllocator();
        rapidjson::Value    peers(rapidjson::kArrayType);
        unsigned            total = 0;
        for (const auto& c : homes) {
          if (&c == &*src) {
            continue;
          }
          const bool logical  = c["partition"] == (*src)["partition"];
          const bool physical = logical && c["implementation"] == (*src)["implementation"];
          const bool pins     = root(c) == root(*src);
          unsigned   shared   = 0;
          for (const auto& p : c["ports"].GetArray()) {
            shared += incident.contains(p["net_index"].GetUint64());
          }
          if (!shared && !logical && !pins) {
            continue;
          }
          if (total++ < unsigned(start) || peers.Size() >= unsigned(limit)) {
            continue;
          }
          rapidjson::Value row(rapidjson::kObjectType);
          row.AddMember("id", rapidjson::Value(c["id"], a), a)
              .AddMember("box_dbu", rapidjson::Value(c["box_dbu"], a), a)
              .AddMember("shared_nets", shared, a)
              .AddMember("same_partition", logical, a)
              .AddMember("same_implementation", physical, a)
              .AddMember("shared_interface", pins, a);
          peers.PushBack(row, a);
        }
        reply.AddMember("ok", true, a)
            .AddMember("view", rapidjson::Value(view.c_str(), a), a)
            .AddMember("chunk", rapidjson::Value(filter.c_str(), a), a)
            .AddMember("frame", frame_ ? frame_->id : 0, a)
            .AddMember("intent_revision", intent_revision_, a)
            .AddMember("sequence", preview ? intent_report_sequence_ : 0, a)
            .AddMember("total", total, a)
            .AddMember("peers", peers, a);
        return metadata::canonical(reply);
      }
      if (what == "chunk_pins") {
        auto match = str("match", "all");
        if (filter.empty() || (match != "all" && match != "copied" && match != "local")) {
          return err_json("supply a physical chunk and match=all, copied or local");
        }
        auto homes = plan["chunks"].GetArray();
        auto c     = std::find_if(homes.Begin(), homes.End(), [&](const auto& h) { return filter == h["id"].GetString(); });
        if (c == homes.End()) {
          return err_json("unknown physical chunk: " + filter);
        }
        rapidjson::Document          reply(rapidjson::kObjectType);
        auto&                        a = reply.GetAllocator();
        rapidjson::Value             rows(rapidjson::kArrayType);
        size_t                       total = 0;
        std::map<uint64_t, unsigned> page_sources;
        for (const auto& pin : (*c)["ports"].GetArray()) {
          bool copied = pin.HasMember("copy_source_net");
          if ((match == "copied" && !copied) || (match == "local" && copied)) {
            continue;
          }
          if (total++ < unsigned(start) || rows.Size() >= unsigned(limit)) {
            continue;
          }
          if (copied) {
            page_sources.emplace(pin["copy_source_net"].GetUint64(), rows.Size());
          }
          rows.PushBack(rapidjson::Value(pin, a), a);
        }
        if (c->HasMember("interface_copy")) {
          const auto& copy = (*c)["interface_copy"];
          reply.AddMember("interface_copy", rapidjson::Value(copy, a), a);
          for (const auto& h : homes) {
            if (std::string_view(h["id"].GetString()) != copy["source"].GetString() || page_sources.empty()) {
              continue;
            }
            for (const auto& pin : h["ports"].GetArray()) {
              auto found = page_sources.find(pin["net_index"].GetUint64());
              if (found != page_sources.end()) {
                rows[found->second]
                    .AddMember("source_net", rapidjson::Value(pin["net"], a), a)
                    .AddMember("source_xy_dbu", rapidjson::Value(pin["xy_dbu"], a), a);
              }
            }
            break;
          }
        }
        reply.AddMember("ok", true, a)
            .AddMember("view", rapidjson::Value(view.c_str(), a), a)
            .AddMember("chunk", rapidjson::Value(filter.c_str(), a), a)
            .AddMember("frame", frame_ ? frame_->id : 0, a)
            .AddMember("intent_revision", intent_revision_, a)
            .AddMember("sequence", preview ? intent_report_sequence_ : 0, a)
            .AddMember("total", uint64_t(total), a)
            .AddMember("pins", rows, a);
        return metadata::canonical(reply);
      }
      std::map<std::string_view, const rapidjson::Value*> measurements;
      if (plan.HasMember("local_placement")) {
        for (const auto& r : plan["local_placement"].GetArray()) {
          measurements.emplace(r["id"].GetString(), &r);
        }
      }
      rapidjson::Document reply(rapidjson::kObjectType);
      auto&               a = reply.GetAllocator();
      rapidjson::Value    rows(rapidjson::kArrayType);
      int                 seen = 0;
      for (const auto& c : plan["chunks"].GetArray()) {
        auto id = c["id"].GetString();
        if (!filter.empty() && filter != id) {
          continue;
        }
        if (seen++ < start || rows.Size() >= unsigned(limit)) {
          continue;
        }
        rapidjson::Value row(rapidjson::kObjectType);
        for (const auto* f : {"id",
                              "partition",
                              "implementation",
                              "box_dbu",
                              "region_dbu",
                              "perimeter_dbu",
                              "worker_box_dbu",
                              "exclusions_dbu",
                              "density",
                              "estimated_bytes",
                              "incident_pin_hpwl_dbu",
                              "interface_copy"}) {
          if (c.HasMember(f)) {
            row.AddMember(rapidjson::StringRef(f), rapidjson::Value(c[f], a), a);
          }
        }
        row.AddMember("members", c["members"].Size(), a).AddMember("ports", c["ports"].Size(), a);
        if (auto it = measurements.find(id); it != measurements.end()) {
          row.AddMember("measurement", rapidjson::Value(*it->second, a), a);
        }
        rows.PushBack(row, a);
      }
      if (!filter.empty() && !seen) {
        return err_json("unknown physical chunk: " + filter);
      }
      reply.AddMember("ok", true, a)
          .AddMember("view", rapidjson::Value(view.c_str(), a), a)
          .AddMember("frame", frame_ ? frame_->id : 0, a)
          .AddMember("intent_revision", intent_revision_, a)
          .AddMember("sequence", preview ? intent_report_sequence_ : 0, a)
          .AddMember("dbu_per_um", scene_->dbu_per_um, a)
          .AddMember("crossing_pin_hpwl_dbu", plan["communication"]["pin_hpwl_dbu"].GetDouble(), a)
          .AddMember("total", seen, a)
          .AddMember("chunks", rows, a);
      return metadata::canonical(reply);
    }
    if (what == "floorplan") {
      if (!scene_ || scene_->chunk_plan.empty()) {
        return err_json("no floorplan chunks in this scene");
      }
      metadata::Bundle bundle(cfg_.intent);
      for (const auto* value : {&scene_->chunk_plan, &scene_->chunk_results}) {
        if (!value->empty()) {
          rapidjson::Document r;
          r.Parse<rapidjson::kParseFullPrecisionFlag>(value->c_str());
          r.RemoveMember("local_placement");
          bundle.replace(r);
        }
      }
      return std::format(R"({{"ok":true,{}}})", record_field(bundle.json()));
    }
    if (what == "intent") {
      return std::format(R"({{"ok":true,"revision":{},"frame":{},"sequence":{},{},"bindings":{},"status":"{}"}})",
                         intent_revision_, intent_report_frame_, intent_report_sequence_,
                         record_field(cfg_.intent),
                         intent_report_,
                         esc(intent_status_));
    }
    if (what == "summary") {
      return summary_locked();
    }
    if (what == "score") {
      return R"({"ok":true,"summary":)" + summary_locked() + "}";
    }
    if (what == "flags") {
      const auto& policy = cfg_.policy;
      std::string flags;
      for (const auto& [key, on, initial] : {
               std::tuple{      "no_sizing",       policy.no_sizing,       initial_policy_.no_sizing},
               std::tuple{ "no_resynthesis",  policy.no_resynthesis,  initial_policy_.no_resynthesis},
               std::tuple{"no_buffer_edits", policy.no_buffer_edits, initial_policy_.no_buffer_edits}
      }) {
        if (on != initial) {
          flags += std::format(R"({}"synth.place.policy.{}":{})", flags.empty() ? "" : ",", key, on);
        }
      }
      return R"({"ok":true,"set":{)" + flags + "}}";
    }
    return err_json("unknown export");
  }
  if (cmd == "export" && str("what") == "macros") {
    std::lock_guard lk(m_);
    if (!scene_ || !frame_) {
      return err_json("no placement available");
    }
    const auto format = str("format", "dbu");
    if (format != "dbu" && format != "placereasoner" && format != "def" && format != "metadata") {
      return err_json("unknown macro placement format");
    }
    std::vector<Macro_pose> poses;
    std::string rows, components;
    size_t      count = 0;
    const auto  chunks = format == "dbu" ? chunk_frame_of(scene_) : nullptr;  // each macro's home chunk and its place in it
    for (size_t i = 0; i < scene_->nodes.size(); ++i) {
      const auto& n = scene_->nodes[i];
      if ((n.kind != Kind::fixed && n.kind != Kind::macro) || n.name.starts_with("__lhd_frame_mask_")) {
        continue;
      }
      const auto                                      x = std::llround(frame_->x.at(i)), y = std::llround(frame_->y.at(i));
      const auto&                                     name = format == "dbu" || n.external_name.empty() ? n.name : n.external_name;
      static const std::map<std::string, std::string> odb_orient{
          { "N",    "R0"},
          { "W",   "R90"},
          { "S",  "R180"},
          { "E",  "R270"},
          {"FN",    "MY"},
          {"FE", "MYR90"},
          {"FS",    "MX"},
          {"FW", "MXR90"}
      };
      if (format == "metadata") {
        poses.push_back({n.name, n.master, n.orient, x / scene_->dbu_per_um, y / scene_->dbu_per_um});
      } else if (format == "def") {
        components += std::format("- {} {} + FIXED ( {} {} ) {} ;\n", name, n.master, x, y, n.orient);
      } else {
        const double scale  = format == "placereasoner" ? scene_->dbu_per_um : 1;
        std::string home;
        if (const auto* chunk = chunks ? chunks->of(n.name) : nullptr) {
          home = std::format(R"(,"chunk":"{}","chunk_x":{},"chunk_y":{})", esc(chunk->id), num(double(x) - chunk->box[0]), num(double(y) - chunk->box[1]));
        }
        rows               += std::format(R"({}{{"name":"{}","x":{},"y":{},"orient":"{}"{}}})",
                            count ? "," : "",
                            esc(name),
                            num(x / scale),
                            num(y / scale),
                            format == "placereasoner" ? odb_orient.at(n.orient) : n.orient,
                            home);
      }
      ++count;
    }
    if (format == "metadata") {
      if (scene_->design.empty()) {
        return err_json("no design name for placement metadata");
      }
      metadata::Bundle bundle(cfg_.intent);
      if (!scene_->chunk_plan.empty()) {
        if(scene_->phase=="fp")return err_json("coarse chunk objects have no final macro poses; export floorplan at this gate");
        rapidjson::Document r;r.Parse<rapidjson::kParseFullPrecisionFlag>(scene_->chunk_plan.c_str());r.RemoveMember("local_placement");bundle.replace(r);
      }
      bundle.erase_selected("livehd.placement.state", scene_->design);
      bundle.replace(macro_state(scene_->design, poses));
      return std::format(R"({{"ok":true,{}}})", record_field(bundle.json()));
    }
    if (format == "def") {
      const auto section = std::format("COMPONENTS {} ;\n{}END COMPONENTS\n", count, components);
      rapidjson::Document info;
      info.Parse(cfg_.hello.c_str());
      const std::string top = info.IsObject() && info.HasMember("top") && info["top"].IsString()
                                  && info["top"].GetStringLength() ? info["top"].GetString() : "placement";
      const auto& die = scene_->frame_die.xh > scene_->frame_die.xl ? scene_->frame_die : scene_->die;
      const auto file = std::format("VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN {} ;\n"
                                    "UNITS DISTANCE MICRONS {} ;\nDIEAREA ( {} {} ) ( {} {} ) ;\n{}END DESIGN\n",
                                    top, std::llround(scene_->dbu_per_um), std::llround(die.xl), std::llround(die.yl),
                                    std::llround(die.xh), std::llround(die.yh), section);
      return std::format(R"({{"ok":true,"frame":{},"components":"{}","def":"{}"}})", frame_->id, esc(section), esc(file));
    }
    std::string outline;
    if (format == "dbu") {
      for (const auto& ring : scene_->outline) {
        std::string points;
        for (const auto& [x, y] : ring) {
          points += std::format("{}[{},{}]", points.empty() ? "" : ",", x, y);
        }
        outline += std::format("{}[{}]", outline.empty() ? "" : ",", points);
      }
    }
    const auto& core = scene_->die;
    const auto view = format == "dbu" ? std::format(R"(,"core_dbu":[{},{},{},{}],"outline":[{}])",
                                                     core.xl, core.yl, core.xh, core.yh, outline) : "";
    return std::format(R"({{"ok":true,"units":"{}","dbu_per_um":{},"frame":{}{},"macros":[{}]}})",
                       format == "placereasoner" ? "um" : "dbu",
                       scene_->dbu_per_um,
                       frame_->id,
                       view,
                       rows);
  }
  if (cmd == "evaluate" && d.HasMember("wait_ms")) {
    // Full timing is asynchronous: the command is queued and `state.evaluation_seq` moves when the flow has measured.
    // With wait_ms the call returns the measurement (the summary) instead of leaving the caller to poll for it.
    std::string bad;
    const int   wait = bounded("wait_ms", 0, 0, 600000, bad);
    if (!bad.empty()) {
      return err_json(bad);
    }
    uint64_t before = 0;
    {
      std::lock_guard lk(m_);
      before = evaluation_seq_;
    }
    bool       accepted = false;
    const auto reply    = submit_reply(json, &accepted);
    if (!accepted || wait == 0) {
      return reply;
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait);
    for (;;) {
      {
        std::lock_guard lk(m_);
        if (evaluation_seq_ != before) {
          return std::format(R"({{"ok":true,"evaluation_seq":{},"evaluation_frame":{},"frame":{},"summary":{}}})", evaluation_seq_, evaluated_frame_,
                             frame_ ? frame_->id : 0, summary_locked());
        }
        if (exit_.load()) {
          return err_json("session closed");
        }
      }
      if (std::chrono::steady_clock::now() >= until) {
        return err_json("evaluation did not finish within wait_ms; it is still queued, poll state.evaluation_seq");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  }
  if (cmd == "repair_scope" || cmd == "intent_apply" || cmd == "intent_preview" || cmd == "batch" || cmd == "relax"
      || cmd == "legalize" || cmd == "policy" || cmd == "evaluate" || cmd == "move" || cmd == "macro_move" || cmd == "pin"
      || cmd == "unpin" || cmd == "adder_preview" || cmd == "adder_a" || cmd == "adder_b" || cmd == "adder_apply"
      || cmd == "adder_discard") {
    return submit_reply(json);
  }
  if (cmd == "help") {
    // "overview" is the short map an agent reads first; "commands" is the full argument reference.
    return R"HELP({"ok":true,
"client":"tools/lhd_gui.py --workdir W <command> key=value ... (or --socket PATH, or LHD_GUI_SOCKET); a JSON object as <command> is sent verbatim. Guide: .claude/skills/livehd/agent_socket.md",
"overview":{
"start":["hello","state","inspect","summary","help"],
"try":["try","keep","drop","view"],
"trials":["screen","trial","trials","compare","apply","discard","undo"],
"inspect":["find","members","cone","describe","selection","critical","geometry","maps","clusters","signature","leverage","evidence"],
"clock":["clock","clock_edit"],
"adder":["adder_preview","adder_a","adder_b","adder_apply","adder_discard"],
"centroids":["centroids","centroid_edit"],
"paint":["highlight","highlight_names","select","clear_highlight","highlights"],
"edit":["move","batch","macro_move","macro_scan","pin","unpin","relax","legalize","evaluate","command_status","cmd"],
"explore":["whatif","explore","explore_begin","explore_wait","explorations","compare","similarity","explore_discard","score_config"],
"collateral":["export","chunk_edit","chunk_interface","intent_preview","intent_apply"],
"loop":"state -> find/highlight where=TARGET (what to change) -> try where=TARGET action=... keep_if=... (a matched A/B fork, one verdict) -> keep | drop -> export. Advance the flow with cmd command={cmd:continue}. Any command takes fields=a,b.c to return only those values"},
"commands":{
"trial":"{trial?,tier?,branches,scope?,budget?,wait_ms?,hypothesis?,expect?,maps?,capture?,replay_reference?} -> matched branches with an empty control. Each branch has one of moves:[{name,x_dbu,y_dbu}], mesh:{members,columns,origin_dbu,gap_dbu?}, copy:{source,target,offset_dbu} or clock:{option:value}. T2 scope.clock_branch freezes every cell outside the branch. T3 capture names the flop whose data cone to resynthesize. For clock or cone trials replay_reference=true requires identical worker starting poses and permits a separate reference from the live poses",
"screen":"same branch format as trial; uses T0 geometry",
"adder_preview":"{scope,adder,expect?} -> placed adder A/B trial. Use state.adder_trial.scopes for the scope ID (string).",
"adder_a,adder_b":"{expect?} -> show the measured reference or candidate in the GUI",
"adder_apply,adder_discard":"{expect?} -> accept the placed candidate or restore the reference",
"trials":"{trial?,tier?,wait_ms?} -> live or archived trial IDs and branch receipts",
"history":"{trial?,tier?} -> durable trial events for this workdir",
"apply":"{trial,branch,tier:T2,wait_ms?} -> replay legal movable coordinates on the unchanged main frame",
"undo":"{trial,wait_ms?} -> restore the previous poses at the unchanged applied frame",
"inspect":"{what:nodes|macros|members|cone|geometry|critical|maps|clock|selection|summary} -> placement inspection",
"members":"{where?,chunk?,hierarchy?,source_file?,kind?:all|macros|flops,limit?,highlight?,expect?} -> instance names (cells and macros) of a target, or by the older chunk, hierarchy and source filters; the same keys can define a trial scope or bind centroid and mesh members",
"cone":"{name,depth?,limit?,highlight?,expect?} -> bounded data fanin, stopping at earlier flops, macros and IO",
"explore":"{tier:T0|T1|T2|T3|T4, target:main, patch, expect?, label?, client?} -> isolated geometry or frozen-netlist evaluation",
"feedback":"{op:list|submit|get|reply, id?, text?, view?, status?, limit?, offset?} -> durable human questions and agent replies",
"geometry":"{target?} -> outline, utilization, macro periphery, cluster bounds, facing strips with standard-cell occupancy and open entrances, and rasterized dead space in DBU",
"whatif":"{candidates:[move or batch,...], max_nets?, expect?, timeout_ms?} -> measured journal trials and rollback at one gate",
"macro_scan":"{node, positions?:[[x,y],...] | grid?:{nx,ny}, orientations?:[N|FN|FS|S,...], top?, refine?, frame?:die|chunk, chunk?, expect?} -> positions (DBU, lower-left; with frame chunk relative to the home chunk, whose box is the grid and the limit) of one macro ranked by its pin nets' half-perimeter, legal ones only, the current pose included, the best refined downhill; cells frozen, no timing, other macros' pins not counted: screen here, then whatif the best",
"maps":"{} -> frame, availability, peak, overflow, over-capacity share and hotspot boxes of each measured grid",
"clock":"{what?: summary|nets|sinks|pair|branch|map|view, ...} -> the native clock tree (synth.place.pcrs.clock=true). branch {branch,limit?,highlight?}: downstream standard-cell flops for a net index, name or driver. summary: per-root sinks, buffers, depth and estimated skew. nets {root?,sort?,limit?}: clock nets. sinks {root?,order?,limit?}: sinks sorted by arrival. pair {a,b}: shared path and estimated skew. map {metric?,bins?}: whole-die grid. Modelled arrivals describe the clock handoff's planned positions",
"centroids":"{} -> the centroid records of the placement hints (the GUI's and those from files) and the groups the flow compiled: record centroids and the PCRS leaf groups (id pcrs:N), with position, radius and member count",
"centroid_edit":"{op: create|delete|add|remove|move|set|adopt, apply?: true, ...} -> edit the centroid records (kind centroid in livehd.placement.hints) and apply them through intent_apply (apply false: preview). A centroid pulls its members: create {id?, members:[names]|selected, position?: [x_um,y_um]|{mode: free|at|relative, to, dx_um, dy_um}, layout?: floating|row|column|array|{kind, columns, gap_x_um, gap_y_um}, strength?, clock?: {drive, arrival_ps}}; add/remove {id, members}; move {to, members}; set {id, position|layout|strength|strength_scale|clock|members}; adopt {id: pcrs:N} writes a generated leaf group as an authored centroid; a member is an instance name or {centroid: id} (nesting). Needs a placement gate",
"clock_edit":"{op: drive|arrival|option|remove|clear|show|apply, ...} -> stage clock decisions, then rebuild. drive {leaf: driver instance or net index | pins:[...], step}: absolute leaf drive step (synth.place.pcrs.leaf_schedule). arrival {leaf | pins, wanted_ps}: wanted arrival of these loads (arrival_targets; needs option balance=true). option {key, value?}: a scalar synth.place.pcrs knob (balance, source_fork, leaf_fanout, leaf_radius_um, max_slew_ps, leaf_drive_steps, skew_rounds, hold_area_um2, ...). apply {checkpoint?}: writes the decision files and restarts the flow with them (from the start unless a state.cps index is given); the tree is rebuilt and re-checked by the flow, never patched in place",
"clusters":"{} -> available placement cluster names and member counts",
"explore_begin":"{expect?:{frame},set?:{physical_option:CLI_value}} -> start a private foreground replay at this gate",
"exploration_note":"{id,verdict:accepted|rejected,text} -> record the agent's reason in the activity viewer",
"explorations":"{ids?,epoch?,known?} -> limits, main measurements and matching records. Supply the previous epoch and known {id:terminal|closed|evicted} to receive unchanged IDs in place of cached rows.",
"compare":"{reference,candidate} -> candidate minus reference at matched baseline, tier and scope, with geometry on each side and timing coverage by clock and path family",
"explore_wait":"{timeout_ms?} -> wait for replay readiness or failure",
"explore_discard":"{id? | label? | all:true} -> discard scratch and return to main",
"score_config":"{estimator,components:[{loss,weight,half}]} -> set an informational score; empty components disables it",
"summary":"{} -> current timing, routing and configured quality with measurement frame IDs",
"hello":"{} -> invocation, files, capabilities, options and state",
"export":"{what:macros|relationships|intent|floorplan|chunks|chunk_members|chunk_pins|chunk_peers|chunk_transfers (chunk,peer)|flags|summary|score|scope, format?:metadata|dbu|placereasoner|def, encoding?:json_text} -> placement or session data",
"chunk_edit":"{field:topology|geometry,op,apply?:false,expect?} -> preview/apply one edit or undo; topology ops: {split,new_id,members}, {transfer,to,members}, {fuse:[keep,remove]}; geometry: {step:HOME,peer:HOME,depth_dbu:SIGNED_DEPTH,band_dbu?:WIDTH,offset_dbu?:START} or {reshape,aspect_ratio} (width/height), or {regions:{HOME:[[xl,yl,xh,yh],...]}}. Members may be the string selected, or {id,macro} from export what=chunk_members with chunk and optional offset/limit. Poll command_status, then export what=chunks with view=preview or live.",
"chunk_interface":"{chunk,source?,orientation:auto|N|FN|FS|S|clear,apply?:false,expect?} -> preview or apply a physical home interface; inspect export what=chunks or what=chunk_pins (chunk required, match=all|copied|local), view=preview or live, offset?, limit?",
"intent_apply":"{records or records_json,expect?} -> replace the applicable placement hints; preserve other design metadata",
"intent_preview":"{records or records_json,expect?} -> bind records and measure residuals; export intent returns the preview report",
"signature":"{} -> macro side, order, orientation and quantized position by logical group",
"similarity":"{reference,candidate} -> matched signature fields divided by all possible fields across both sets of macros",
"leverage":"{} -> per-clock and per-family path coverage, macro pins and channel intersection proxy",
"evidence":"{} -> full-frame electrical violations and worst path when the timer provides them",
"batch":"{moves:[move,...],expect?} -> atomic ordered moves resolved on one baseline",
"relax":"{iterations,scope?} -> bounded GP and legalization with frozen exterior and implementation",
"legalize":"{scope?:{nodes:[names] | box:[xl,yl,xh,yh]}} -> legalize the placement at a gate, preserving active pins; see state.legalization",
"evaluate":"{expect?:{frame,baseline?,target?,intent?,evaluation?}} -> request full timing; state.evaluation_seq identifies the completed attempt, evaluation_frame its placement",
"move":"{nodes, x/y (one number for every node, or one per node) or dx/dy or align+reference, gap?, edges?:body|halo, orientation?, frame?:die|chunk, chunk?, final?, expect?} -> queue a DBU edit; with frame chunk, x and y are measured from the lower-left corner of the chunk (the one named by chunk, else each node's home chunk) and the instruction stays recorded that way; command_status returns resolved coordinates. A fixed macro moved while the macro or final GP runs (running, paused in it, at its opening gate or at gp_end) goes to the nearest legal spot inside that solver: the cells keep their positions and the solve goes on around it, with no restart; at any other gate it is a macro_move",
"macro_move":"{nodes,x,y (DBU, lower-left),orientation?:N|S|FN|FS (one or one per node),final?} -> hold any macro at a pose and place everything else around it: remembers the pose and re-runs the flow to the latest gate with it there (pin of a placed macro, and move/pin of any macro at a gate with no running GP such as legalize, post_cts or after the flow, do the same; unpin releases it) (the session restarts: tools/lhd_gui.py --retry rides it out). To keep the current cells and go on from them, use move on the fixed macro while the macro or final GP runs",
"pin":"{nodes} -> anchor legal objects at their published positions",
"unpin":"{nodes} -> release selected anchors",
"help":"{topic?: a command, a group of the overview, or target; all?: true} -> the overview; one topic's arguments; or everything",
"try":"{where?, action, <the action's arguments>, keep_if?, auto?, hypothesis?, tier?, wait_ms?} or {where?, candidates:{NAME:{action,...},...}, ...} -> forks the accepted frame, applies each candidate beside an unchanged control, waits, and returns one verdict: control and per-candidate metrics, delta (candidate minus control), pass and missed criteria, best. keep_if fixes the acceptance criteria before the run, e.g. wns>=5, tns>=0, hpwl<=1% (wns/tns in ps, frequency MHz, hpwl um, failing endpoints, area um2; a % is of the control); keep refuses a candidate that misses them, and auto=true lets them decide (keep the best, else drop). tier (placement actions): T1 timing at the new coordinates (default), T2 bounded re-placement that can be kept. scope, budget, capture, policy and set pass through to the trial. See actions",
"keep,drop,view":"{try?: the last one, candidate?, side?: a|b, wait_ms?} -> keep applies a candidate to the flow, drop discards the fork, view shows the reference (a) or the candidate (b) of an adder try in the page",
"find":"{where, by?: src|file|hier|master|kind, limit?} -> the objects of a target: count, names, bbox_um; with by, the largest groups instead of the names (limit brings the names back): find where=path by=src says which source lines the worst path crosses. Older form: {regex, scope?, field?, limit?} with scope all|cells|comb|regs|macros|io|movable|fixed|selected and field name|master|any. Nothing is painted. help topic=target",
"highlight":"{where | regex, scope?, field?; color?, label?} -> paint the matches in the page; the same label repaints",
"highlight_names":"{names:[...], color?, label?}",
"clear_highlight":"{id | label | all:true}",
"highlights":"{} -> what is painted",
"critical":"{n? (25), margin_ps?} -> the most critical cells (worst pin slack estimate through the flow's timer), painted as 'critical'",
"select":"{where} or {names:[...]} or {regex, scope?, field?} -> the page's selection",
"selection":"{} -> details of what the user selected in the page (name, kind, master, class, size/position in um, pins)",
"describe":"{name} -> the same details for one node",
"state":"{full?: true} -> where the flow is and how good: frame, epoch, phase, state, gate, finished, hpwl, wns, tns, period, frequency_mhz. full=true is the whole record (checkpoints, stages, summary, adder_trial.scopes, ...); fields=summary.timing.hold_wns_ps picks from it",
"command_status":"{target?,sequence} -> queued, applied, rejected, stale, processed or expired; applied moves include DBU poses, pin state and conflicts",
"cmd":"{command: {...}, target?, expect?} -> any page command (run, pause, continue, stage, move, unpin, centroid, map, timing, screenshot, restart, area {edge,delta um | box:[xl,yl,xh,yh]}, fork {box:[xl,yl,xh,yh] um | nodes:[...]} -> a new page for the region (state.forks), ...)"}})HELP";
  }
  if (cmd == "state") {
    return state_json();
  }
  if (cmd == "command_status") {
    if (!d.HasMember("sequence") || !d["sequence"].IsUint64() || !d["sequence"].GetUint64()) {
      return err_json("command_status requires a positive command sequence");
    }
    const auto sequence = d["sequence"].GetUint64();
    std::lock_guard lock(m_);
    if (sequence > queued_sequence_) {
      return err_json("unknown command sequence");
    }
    if (const auto found = command_results_.find(sequence); found != command_results_.end()) {
      return found->second;
    }
    return std::format(R"({{"ok":true,"sequence":{},"status":"{}"}})", sequence, sequence > completed_sequence_ ? "queued" : "expired");
  }
  if (cmd == "cmd") {  // the page's own command vocabulary (move, run, stage, ...), through the same queue
    if (!d.HasMember("command") || !d["command"].IsObject()) {
      return err_json("cmd needs a \"command\" object");
    }
    rapidjson::StringBuffer                    buf;
    rapidjson::Writer<rapidjson::StringBuffer> w(buf);
    auto& inner = d["command"];
    if (d.HasMember("expect")) {
      if (inner.HasMember("expect") && inner["expect"] != d["expect"]) {
        return err_json("conflicting command expectations");
      }
      if (!inner.HasMember("expect")) {
        inner.AddMember("expect", d["expect"].Move(), d.GetAllocator());
      }
    }
    if (inner.HasMember("target") && (!inner["target"].IsString() || inner["target"].GetString() != cfg_.target)) {
      return err_json("conflicting command targets");
    }
    if (!inner.HasMember("target")) {
      inner.AddMember("target", rapidjson::Value(cfg_.target.c_str(), d.GetAllocator()), d.GetAllocator());
    }
    inner.Accept(w);
    return submit_reply(buf.GetString());
  }

  if (cmd == "clear_highlight") {
    std::lock_guard lk(m_);
    if (auto why = expected_revision_locked(); !why.empty()) {
      return err_json(why);
    }
    const size_t before = highlights_.size();
    if (d.HasMember("all") && d["all"].IsBool() && d["all"].GetBool()) {
      highlights_.clear();
    } else if (d.HasMember("id") && d["id"].IsInt()) {
      std::erase_if(highlights_, [&](const Highlight& h) { return h.id == d["id"].GetInt(); });
    } else if (d.HasMember("label") && d["label"].IsString()) {
      std::erase_if(highlights_, [&](const Highlight& h) { return h.label == d["label"].GetString(); });
    } else {
      return err_json("clear_highlight needs id, label or all:true");
    }
    ++hl_version_;
    bump_locked();
    return std::format(R"({{"ok":true,"removed":{}}})", before - highlights_.size());
  }
  if (cmd == "highlights") {
    std::lock_guard lk(m_);
    std::string     out = R"({"ok":true,"highlights":[)";
    for (size_t k = 0; k < highlights_.size(); ++k) {
      const auto& h = highlights_[k];
      out += std::format(R"({}{{"id":{},"label":"{}","color":"{}","regex":"{}","scope":"{}","count":{}}})", k ? "," : "", h.id, esc(h.label), esc(h.color),
                         esc(h.regex), esc(h.scope), h.names.size());
    }
    return out + "]}";
  }
  if (cmd == "selection") {
    std::lock_guard lk(m_);
    std::string     names;
    for (const auto& name : selection_) {
      names += std::format(R"({}"{}")", names.empty() ? "" : ",", esc(name));
    }
    std::string out   = std::format(R"({{"ok":true,"count":{},"names":[{}],"truncated":{},"nodes":[)",
                                    selection_count_,
                                    names,
                                    selection_count_ != selection_.size());
    size_t      shown = 0;
    if (scene_) {
      for (const auto& name : selection_) {
        const auto it = scene_->index.find(name);
        if (it == scene_->index.end() || shown >= 20) {
          continue;
        }
        out += (shown++ ? "," : "") + node_details_locked(size_t(it->second));
      }
    }
    return out + "]}";
  }
  if (cmd == "describe") {
    std::lock_guard lk(m_);
    if (!scene_) {
      return err_json("no design yet");
    }
    const auto i = scene_->node_index(str("name"));
    if (i < 0) {
      return err_json("unknown or ambiguous node in the current phase: " + str("name"));
    }
    const auto& node = scene_->nodes[size_t(i)];
    const bool gate = state_name_ == "gate" || state_name_ == "paused";
    const bool fixed = node.kind == Kind::fixed && !node.exclusion;
    const bool timing = gate && !cfg_.worker_args.empty() && cfg_.explore_jobs && (node.movable || (fixed && cfg_.snapshot_available));
    const bool relax = timing && legalize_available_;
    return std::format(R"({{"ok":true,"node":{},"operations":{{"screen":{},"move":{},"T1":{},"T2":{},"reason":"{}"}}}})",
                       node_details_locked(size_t(i)), node.movable || fixed, gate && node.movable, timing, relax,
                       !gate ? "evaluation needs a stable gate" : fixed ? "fixed pose changes require a frozen snapshot"
                             : !node.movable ? "object is fixed" : !relax ? "relaxation unavailable at this gate" : "");
  }

  if (cmd == "evidence" || cmd == "leverage") {
    std::lock_guard lock(m_);
    const bool      valid = frame_ && evaluated_frame_ == frame_->id && has_timing_ && !timing_est_;
    std::string     path;
    if (valid) {
      for (const auto& pin : worst_path_) {
        path += std::format("{}\"{}\"", path.empty() ? "" : ",", esc(pin));
      }
    }
    return std::format(
        R"({{"ok":true,"frame":{},"scope":"full_design","model":"{}","electrical_violations":{},"repair_advice":{},"worst_path":[{}],"endpoints":{}}})",
        evaluated_frame_,
        final_timing_model_.empty() ? "placement_rc" : final_timing_model_,
        valid && electrical_violations_ >= 0 ? std::to_string(electrical_violations_) : "null",
        repair_advice_locked(),
        path,
        valid ? endpoint_report_ : "null");
  }
  if (cmd == "critical") {
    std::string bad;
    const int   n = bounded("n", 25, 1, 500, bad);
    if (!bad.empty()) {
      return err_json(bad);
    }
    std::unique_lock lk(m_);
    const bool       archived = state_name_ == "done";
    if (!archived) {
      if (finished_ || failed_ || !scene_) {
        return err_json("timing is only available while the flow is running or paused inside it");
      }
      crit_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return !crit_pending_; });  // one query at a time
      if (crit_pending_) {
        return err_json("another critical query is still waiting for the flow");
      }
      crit_request_.n         = n;
      crit_request_.margin_ps = number("margin_ps", -1);
      crit_pending_           = true;
      const auto before       = crit_seq_;
      cv_.notify_all();
      if (!crit_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return crit_seq_ != before || exit_.load(); })) {
        crit_pending_ = false;
        return err_json("timed out: the flow is inside a stage that does not poll; pause it or retry");
      }
    } else if (!has_timing_) {
      return err_json("full timing unavailable for this result");
    }
    if (!crit_error_.empty()) {
      return err_json(crit_error_);
    }
    std::vector<std::string> names;
    std::string              cells;
    for (size_t k = 0; k < crit_result_.size() && k < size_t(n); ++k) {
      const auto& [name, slack] = crit_result_[k];
      if (archived && number("margin_ps", -1) >= 0 && slack > crit_result_.front().second + number("margin_ps", -1)) {
        break;
      }
      names.push_back(name);
      const auto it = scene_->index.find(name);
      cells += std::format(R"({}{{"name":"{}","slack_ps":{},"master":"{}","register":{}}})", k ? "," : "", esc(name), num(slack),
                           it == scene_->index.end() ? "" : esc(scene_->nodes[size_t(it->second)].master),
                           it != scene_->index.end() && scene_->nodes[size_t(it->second)].seq ? "true" : "false");
    }
    const int id
        = archived ? -1 : add_highlight_locked("critical", str("color", "#ff4d4d"), "", "critical", std::move(names), false);
    return std::format(R"({{"ok":true,"id":{},"estimate":{},"frame":{},"wns_ps":{},"cells":[{}]}})",
                       id,
                       timing_est_,
                       evaluated_frame_,
                       num(stats_.wns_ps),
                       cells);
  }

  // The rest select nodes by name/regex: find, highlight, highlight_names, select.
  // The pattern is RE2 (linear time, no backtracking): a nested quantifier such as (.*)*x cannot hold the session
  // lock, and with it the page and the flow, for minutes. It is compiled before the lock is taken. Backreferences
  // and lookaround do not exist in RE2 and are refused with its message.
  std::unique_ptr<RE2> re;
  std::string          limit_error;
  const int            limit = cmd == "find" ? bounded("limit", 50, 1, 1000, limit_error) : 15;
  if (!limit_error.empty()) {
    return err_json(limit_error);
  }
  const bool by_target = d.HasMember("where") && (cmd == "find" || cmd == "highlight" || cmd == "select");
  if (by_target && (d.HasMember("regex") || d.HasMember("scope") || d.HasMember("field") || d.HasMember("names"))) {
    return err_json("give where=TARGET, or the older regex/scope/field/names, not both");
  }
  if (!by_target && !(cmd == "highlight_names" || (cmd == "select" && d.HasMember("names"))) && (cmd == "find" || cmd == "highlight" || cmd == "select")) {
    if (str("regex").empty()) {
      return err_json(cmd + " needs a regex");
    }
    RE2::Options options;
    options.set_log_errors(false);
    options.set_max_mem(16 << 20);
    options.set_never_capture(true);
    re = std::make_unique<RE2>(str("regex"), options);
    if (!re->ok()) {
      return err_json("bad regex (RE2 syntax, no backreferences or lookaround): " + re->error());
    }
  }
  std::unique_lock lk(m_);
  if (!scene_) {
    return err_json("no design yet");
  }
  if (auto why = expected_revision_locked(); !why.empty()) {
    return err_json(why);
  }
  // The scene is immutable: scan it without the session lock. On a four-million-node design a scan is 100 ms or more, and
  // with the lock held every other client, the page and the flow's own publish waited behind it.
  const auto scene_hold    = scene_;
  const auto selection_now = selection_;
  lk.unlock();
  const auto&              s = *scene_hold;
  std::vector<std::string> names;
  size_t                   matched = 0;
  bool                     truncated = false;
  std::string              regex_text = str("regex"), scope = str("scope", "all");
  if (by_target) {
    // The shared way to name objects (gui_target.hpp). A find also sizes the set: its box and, with by=, what it is made of.
    const auto by = str("by");
    if (!by.empty() && (cmd != "find" || !target_group_known(by))) {
      return err_json("by groups a find: src, file, hier, master or kind");
    }
    const auto resolved = target_nodes(d["where"]);
    if (!resolved.error.empty()) {
      return err_json(resolved.error);
    }
    if (resolved.scene != scene_hold) {
      return err_json("the frame changed while resolving the target; retry");
    }
    matched          = resolved.nodes.size();
    regex_text       = d["where"].IsString() ? str("where") : std::string("names");
    scope            = "target";
    const size_t cap = cmd != "find" ? kMaxNames : by.empty() || d.HasMember("limit") ? size_t(limit) : 0;
    std::map<std::string, size_t> groups;
    const bool placed = resolved.frame && resolved.frame->x.size() == s.nodes.size() && resolved.frame->y.size() == s.nodes.size();
    Box        box{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(),
                   -std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
    for (const int i : resolved.nodes) {
      const auto& n = s.nodes[size_t(i)];
      if (names.size() < cap) {
        names.push_back(n.name);
      } else if (cmd != "find") {
        truncated = true;
        break;
      }
      if (!by.empty()) {
        ++groups[target_group_key(s, i, by)];
      }
      if (placed) {
        box.xl = std::min(box.xl, resolved.frame->x[size_t(i)]);
        box.yl = std::min(box.yl, resolved.frame->y[size_t(i)]);
        box.xh = std::max(box.xh, resolved.frame->x[size_t(i)] + n.w);
        box.yh = std::max(box.yh, resolved.frame->y[size_t(i)] + n.h);
      }
    }
    if (cmd == "find") {
      std::string listed, grouped;
      for (const auto& name : names) {
        listed += std::format("{}\"{}\"", listed.empty() ? "" : ",", esc(name));
      }
      auto reply = cap ? std::format(R"({{"ok":true,"count":{},"truncated":{},"names":[{}])", matched, matched > names.size() ? "true" : "false", listed)
                       : std::format(R"({{"ok":true,"count":{})", matched);  // with by=, the groups replace the names
      if (placed && matched) {
        const double um = s.dbu_per_um > 0 ? s.dbu_per_um : 1;
        reply += std::format(R"(,"bbox_um":[{},{},{},{}])", num(box.xl / um), num(box.yl / um), num(box.xh / um), num(box.yh / um));
      }
      if (!by.empty()) {
        std::vector<std::pair<std::string, size_t>> order(groups.begin(), groups.end());
        std::ranges::stable_sort(order, [](const auto& a, const auto& b) { return a.second > b.second; });
        size_t rest = 0;
        for (size_t k = 0; k < order.size(); ++k) {
          if (k < 20) {
            grouped += std::format(R"({}{{"key":"{}","count":{}}})", grouped.empty() ? "" : ",", esc(order[k].first.empty() ? "(none)" : order[k].first), order[k].second);
          } else {
            rest += order[k].second;
          }
        }
        reply += std::format(R"(,"by":"{}","groups":[{}],"other":{})", esc(by), grouped, rest);
      }
      return reply + "}";
    }
  } else if (cmd == "highlight_names" || (cmd == "select" && d.HasMember("names"))) {
    if (!d.HasMember("names") || !d["names"].IsArray()) {
      return err_json("names must be an array of strings");
    }
    for (const auto& v : d["names"].GetArray()) {
      if (!v.IsString()) {
        return err_json("names must be strings");
      }
      std::string name = v.GetString();
      if (!name.empty() && name[0] == '#') {  // node N of the current scene, as the page sends them
        const auto i = s.node_index(name);
        if (i < 0) {
          return err_json("unknown node " + name);
        }
        name = s.nodes[size_t(i)].name;
      }
      if (names.size() >= kMaxNames) {
        truncated = true;
        break;
      }
      names.push_back(std::move(name));
    }
  } else if (cmd == "find" || cmd == "highlight" || cmd == "select") {
    static const std::unordered_set<std::string> scopes{"all", "cells", "comb", "regs", "macros", "io", "movable", "fixed", "selected"};
    if (!scopes.contains(scope)) {
      return err_json("scope must be one of all, cells, comb, regs, macros, io, movable, fixed, selected");
    }
    const std::string field = str("field", "name");
    if (field != "name" && field != "master" && field != "any") {
      return err_json("field must be name, master or any");
    }
    std::unordered_set<std::string> chosen;
    if (scope == "selected") {
      chosen.insert(selection_now.begin(), selection_now.end());
    }
    for (const auto& n : s.nodes) {
      bool in = false;
      if (scope == "all") {
        in = n.kind != Kind::blockage;
      } else if (scope == "cells") {
        in = n.kind == Kind::cell;
      } else if (scope == "comb") {
        in = n.kind == Kind::cell && !n.seq;
      } else if (scope == "regs") {
        in = n.kind == Kind::cell && n.seq;
      } else if (scope == "macros") {
        in = n.kind == Kind::macro || n.kind == Kind::fixed;
      } else if (scope == "io") {
        in = n.kind == Kind::io;
      } else if (scope == "movable") {
        in = n.movable;
      } else if (scope == "fixed") {
        in = !n.movable && n.kind != Kind::io && n.kind != Kind::blockage;
      } else {
        in = chosen.contains(n.name);
      }
      if (!in) {
        continue;
      }
      const bool hit = (field != "master" && RE2::PartialMatch(n.name, *re)) || (field != "name" && RE2::PartialMatch(n.master, *re));
      if (hit) {
        ++matched;
        if (cmd == "find" && names.size() >= size_t(limit)) {
          continue;
        }
        if (names.size() >= kMaxNames) {
          truncated = true;
          break;
        }
        names.push_back(n.name);
      }
    }
  } else {
    return err_json("unknown cmd '" + cmd + "' (see cmd=help)");
  }
  std::string sample;
  for (size_t k = 0; k < names.size() && k < size_t(limit); ++k) {
    sample += std::format("{}\"{}\"", k ? "," : "", esc(names[k]));
  }
  if (cmd == "find") {
    return std::format(R"({{"ok":true,"count":{},"truncated":{},"names":[{}]}})", matched, matched > names.size() ? "true" : "false", sample);
  }
  lk.lock();  // the page's selection and highlights are session state
  if (cmd == "select") {
    const size_t count = names.size();
    set_selection_locked(std::move(names));
    return std::format(R"({{"ok":true,"count":{},"sample":[{}]}})", count, sample);
  }
  std::string label = str("label", regex_text.empty() ? "highlight" : regex_text), color = str("color");
  if (color.empty()) {
    static const char* palette[] = {"#ffd23f", "#3ddc97", "#ff6b6b", "#4cc9f0", "#f78fb3", "#b794f6"};
    color                        = palette[size_t(next_highlight_) % 6];
  }
  if (!valid_color(color)) {
    return err_json("color must be #rgb, #rrggbb or a CSS colour name");
  }
  const size_t count = names.size();
  const int    id    = add_highlight_locked(label, color, regex_text, scope, std::move(names), truncated);
  return std::format(R"({{"ok":true,"id":{},"label":"{}","color":"{}","count":{},"truncated":{},"sample":[{}]}})", id, esc(label), esc(color), count,
                     truncated ? "true" : "false", sample);
}

}  // namespace livehd::placement::gui
