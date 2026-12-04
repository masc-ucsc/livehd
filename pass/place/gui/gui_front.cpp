// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// The front door of the agent channel: what every command shares, and the verbs composed from the others.
//
//   reply shaping   fields=a,b.c on any command returns only those values; "state" is brief unless full=true
//   help            an overview; help topic=COMMAND|GROUP|target for arguments; help all=true for everything
//   try             where (a target) + action -> matched A/B fork -> one verdict (criteria are fixed when the try is submitted)
//   keep/drop/view  act on a try
//
// A command handler lives in gui_agent.cpp (agent_dispatch). To add an action to "try", add a row to kActions below:
// an action turns its arguments into one candidate of an engine, and the fork, the wait and the verdict are shared.
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <thread>

#include "core/metadata.hpp"
#include "gui_session.hpp"
#include "gui_target.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

namespace livehd::placement::gui {
namespace {
using Doc = rapidjson::Document;
using Val = rapidjson::Value;

// Insertion order, so a reply reads top-down: ok, then what was asked.
std::string dump(const Val& value) {
  rapidjson::StringBuffer                    buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  value.Accept(writer);
  return {buffer.GetString(), buffer.GetSize()};
}
Val text(std::string_view s, Doc::AllocatorType& a) { return Val(s.data(), rapidjson::SizeType(s.size()), a); }
std::string refusal(std::string_view why) {
  Doc out(rapidjson::kObjectType);
  out.AddMember("ok", false, out.GetAllocator()).AddMember("error", text(why, out.GetAllocator()), out.GetAllocator());
  return dump(out);
}
Doc parse(const std::string& json) {
  Doc d;
  d.Parse<rapidjson::kParseFullPrecisionFlag>(json.c_str());
  return d;
}
bool ok(const Val& reply) { return reply.IsObject() && (!reply.HasMember("ok") || (reply["ok"].IsBool() && reply["ok"].GetBool())); }
std::string string_of(const Val& object, const char* key, std::string fallback = {}) {
  return object.IsObject() && object.HasMember(key) && object[key].IsString()
             ? std::string(object[key].GetString(), object[key].GetStringLength())
             : fallback;
}
std::string_view trimmed(std::string_view s) {
  const auto first = s.find_first_not_of(" \t"), last = s.find_last_not_of(" \t");
  return first == std::string_view::npos ? std::string_view{} : s.substr(first, last - first + 1);
}

// ---- reply shaping -------------------------------------------------------------------------------------------------
struct Field {
  std::string name, path;
};
bool parse_fields(const Val& value, std::vector<Field>& out) {
  const auto add = [&](std::string_view item) {
    item = trimmed(item);
    const auto eq = item.find('=');
    out.push_back({std::string(item.substr(0, eq)), std::string(eq == std::string_view::npos ? item : item.substr(eq + 1))});
    return !out.back().name.empty() && !out.back().path.empty();
  };
  if (value.IsString()) {
    std::string_view rest(value.GetString(), value.GetStringLength());
    for (;;) {
      const auto comma = rest.find(',');
      if (!add(rest.substr(0, comma))) {
        return false;
      }
      if (comma == std::string_view::npos) {
        return true;
      }
      rest.remove_prefix(comma + 1);
    }
  }
  if (!value.IsArray() || value.Empty()) {
    return false;
  }
  return std::ranges::all_of(value.GetArray(), [&](const Val& v) { return v.IsString() && add({v.GetString(), v.GetStringLength()}); });
}
const Val* walk(const Val& root, std::string_view path) {
  const Val* at = &root;
  while (!path.empty()) {
    const auto dot = path.find('.');
    const auto key = path.substr(0, dot);
    path           = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    if (at->IsObject()) {
      const auto member = at->FindMember(Val(rapidjson::StringRef(key.data(), rapidjson::SizeType(key.size()))));
      if (member == at->MemberEnd()) {
        return nullptr;
      }
      at = &member->value;
    } else if (at->IsArray()) {
      unsigned index = 0;
      if (const auto [p, ec] = std::from_chars(key.data(), key.data() + key.size(), index);
          ec != std::errc{} || p != key.data() + key.size() || index >= at->Size()) {
        return nullptr;
      }
      at = &(*at)[index];
    } else {
      return nullptr;
    }
  }
  return at;
}
// Only the named values of a reply. An error reply passes through; a path the reply does not have is named, so a
// misspelled field is not read as "absent".
std::string project(const std::string& reply, const std::vector<Field>& fields, bool name_unknown) {
  const Doc in = parse(reply);
  if (in.HasParseError() || !in.IsObject() || !ok(in)) {
    return reply;
  }
  Doc   out(rapidjson::kObjectType);
  auto& a = out.GetAllocator();
  out.AddMember("ok", true, a);
  Val unknown(rapidjson::kArrayType);
  for (const auto& field : fields) {
    if (const auto* value = walk(in, field.path)) {
      out.AddMember(text(field.name, a), Val(*value, a), a);
    } else if (name_unknown) {
      unknown.PushBack(text(field.path, a), a);
    }
  }
  if (!unknown.Empty()) {
    out.AddMember("unknown_fields", unknown, a);
  }
  return dump(out);
}
// What "where is the flow and how good is it" needs. Everything else of the state is one fields= away.
constexpr const char* kBriefState
    = "frame,epoch,phase,state,gate,paused,finished,iter,hpwl,wns,tns,period,"
      "frequency_mhz=summary.timing.endpoints.frequency_mhz,adder_trial=adder_trial.status,pending,note,error";

// ---- try: metrics, criteria, verdict -------------------------------------------------------------------------------
// One vocabulary for every engine: the criteria are written with these names and the verdict reports them.
struct Metric {
  const char* name;  // in keep_if
  const char* key;   // in the verdict
  bool        higher_is_better;
};
constexpr Metric kMetrics[] = {{"wns", "wns_ps", true},       {"tns", "tns_ps", true},   {"frequency", "frequency_mhz", true},
                               {"hpwl", "hpwl_um", false},    {"failing", "failing", false}, {"area", "area_um2", false}};
using Metrics = std::map<std::string, double>;  // by Metric::name; absent: not measured

void take(Metrics& out, const char* name, const Val* value) {
  if (value && value->IsNumber() && std::isfinite(value->GetDouble())) {
    out[name] = value->GetDouble();
  }
}
// A trial branch row ({"state":"done","result":{"summary":...}}).
Metrics trial_metrics(const Val& row) {
  Metrics out;
  take(out, "wns", walk(row, "result.summary.timing.wns_ps"));
  take(out, "tns", walk(row, "result.summary.timing.tns_ps"));
  take(out, "frequency", walk(row, "result.summary.timing.endpoints.frequency_mhz"));
  take(out, "failing", walk(row, "result.summary.timing.endpoints.total.failing"));
  take(out, "hpwl", walk(row, "result.summary.metrics.hpwl.value"));
  take(out, "area", walk(row, "result.summary.metrics.cell_area.value"));
  return out;
}
// One side of an adder comparison ({"wns_ps":..,"tns_ps":..,"hpwl_um":..,"frequency_mhz":..}).
Metrics adder_metrics(const Val& side) {
  Metrics out;
  for (const auto& metric : kMetrics) {
    take(out, metric.name, walk(side, metric.key));
  }
  return out;
}
Val metrics_json(const Metrics& m, Doc::AllocatorType& a) {
  Val out(rapidjson::kObjectType);
  for (const auto& metric : kMetrics) {
    if (const auto found = m.find(metric.name); found != m.end()) {
      out.AddMember(rapidjson::StringRef(metric.key), found->second, a);
    }
  }
  return out;
}
Metrics delta(const Metrics& control, const Metrics& candidate) {
  Metrics out;
  for (const auto& [name, value] : candidate) {
    if (const auto found = control.find(name); found != control.end()) {
      out[name] = value - found->second;
    }
  }
  return out;
}

// keep_if="wns>=5, tns>=0, hpwl<=1%": each term bounds candidate minus control (a % is of the control's value).
struct Criterion {
  std::string metric, op, text;
  double      bound   = 0;
  bool        percent = false;
};
bool parse_criteria(std::string_view spec, std::vector<Criterion>& out, std::string& error) {
  while (!spec.empty()) {
    const auto comma = spec.find(',');
    auto       item  = trimmed(spec.substr(0, comma));
    spec             = comma == std::string_view::npos ? std::string_view{} : spec.substr(comma + 1);
    Criterion  c;
    c.text           = std::string(item);
    const auto at    = item.find_first_of("<>");
    if (at == std::string_view::npos || at == 0) {
      error = std::format("criterion '{}' is not METRIC OP VALUE (wns>=5, hpwl<=1%)", c.text);
      return false;
    }
    c.metric = std::string(trimmed(item.substr(0, at)));
    c.op     = std::string(item.substr(at, at + 1 < item.size() && item[at + 1] == '=' ? 2 : 1));
    auto number = trimmed(item.substr(at + c.op.size()));
    if (number.ends_with('%')) {
      c.percent = true;
      number.remove_suffix(1);
    }
    if (number.starts_with('+')) {
      number.remove_prefix(1);
    }
    const auto* end = number.data() + number.size();
    if (const auto [p, ec] = std::from_chars(number.data(), end, c.bound); ec != std::errc{} || p != end || !std::isfinite(c.bound)) {
      error = std::format("criterion '{}' needs a number after {}", c.text, c.op);
      return false;
    }
    if (const auto known = std::ranges::find_if(kMetrics, [&](const auto& m) { return c.metric == m.name || c.metric == m.key; });
        known != std::end(kMetrics)) {
      c.metric = known->name;  // wns_ps, as the verdict spells it, is wns
    } else {
      error = std::format("criterion '{}': metrics are wns, tns (ps), frequency (MHz), hpwl (um), failing (endpoints), area (um2)", c.text);
      return false;
    }
    out.push_back(std::move(c));
  }
  return true;
}
// The criteria a candidate misses. An unmeasured metric is a miss: a criterion is never met by absence of evidence.
std::vector<std::string> missed(const std::vector<Criterion>& criteria, const Metrics& control, const Metrics& change) {
  std::vector<std::string> out;
  for (const auto& c : criteria) {
    const auto d = change.find(c.metric);
    const auto r = control.find(c.metric);
    if (d == change.end() || (c.percent && (r == control.end() || r->second == 0))) {
      out.push_back(c.text + " (not measured)");
      continue;
    }
    const double v    = c.percent ? 100.0 * d->second / std::abs(r->second) : d->second;
    const bool   pass = c.op == ">" ? v > c.bound : c.op == ">=" ? v >= c.bound : c.op == "<" ? v < c.bound : v <= c.bound;
    if (!pass) {
      out.push_back(c.text);
    }
  }
  return out;
}

struct Candidate {
  std::string name, state = "done", error;  // state: done, running, refused
  Metrics     metrics;
};
}  // namespace

Target_nodes Session::target_nodes(const rapidjson::Value& target) const {
  Target_nodes             out;
  std::vector<std::string> selection, path;
  {
    std::lock_guard lock(m_);
    out.scene = scene_;
    out.frame = frame_;
    selection = selection_;
    path      = worst_path_;
  }
  if (!out.scene) {
    out.error = "no design yet";
    return out;
  }
  if (target.IsArray()) {
    for (const auto& name : target.GetArray()) {
      const int i = name.IsString() ? out.scene->node_index(name.GetString()) : -1;
      if (i < 0) {
        out.error = "unknown instance in target: " + (name.IsString() ? std::string(name.GetString()) : std::string("(not a string)"));
        return out;
      }
      out.nodes.push_back(i);
    }
    return out;
  }
  if (!target.IsString()) {
    out.error = "where is a target: a selector string (help topic=target) or an array of instance names";
    return out;
  }
  const auto terms = parse_target({target.GetString(), target.GetStringLength()}, out.error);
  if (!out.error.empty()) {
    return out;
  }
  Target_view view{*out.scene};
  if (out.frame && out.frame->x.size() == out.scene->nodes.size() && out.frame->y.size() == out.scene->nodes.size()) {
    view.x = out.frame->x;
    view.y = out.frame->y;
  }
  view.selection = &selection;
  view.path      = &path;
  out.nodes      = resolve_target(view, terms, out.error);
  return out;
}

std::string Session::help_call(const rapidjson::Value& request) {
  const Doc full = parse(agent_dispatch(R"({"cmd":"help"})", 0));
  if (!full.IsObject() || !full.HasMember("commands") || !full.HasMember("overview")) {
    return refusal("help is unavailable");
  }
  if (request.HasMember("all") && request["all"].IsBool() && request["all"].GetBool()) {
    return dump(full);
  }
  Doc   out(rapidjson::kObjectType);
  auto& a = out.GetAllocator();
  out.AddMember("ok", true, a);
  const auto topic = string_of(request, "topic");
  if (topic.empty()) {
    for (const auto* key : {"client", "overview", "loop"}) {
      if (full.HasMember(key)) {
        out.AddMember(rapidjson::StringRef(key), Val(full[key], a), a);
      }
    }
    out.AddMember("more", "help topic=COMMAND or GROUP: arguments. help topic=target: how to name objects. help all=true: everything", a);
    return dump(out);
  }
  out.AddMember("topic", text(topic, a), a);
  if (topic == "target") {
    out.AddMember("target", Val(parse(target_help()), a), a);
    return dump(out);
  }
  Val        found(rapidjson::kObjectType);
  const auto add = [&](std::string_view name) {  // a reference key may document several commands: "adder_a,adder_b"
    for (const auto& entry : full["commands"].GetObject()) {
      std::string_view names(entry.name.GetString(), entry.name.GetStringLength());
      for (bool more = true; more;) {
        const auto comma = names.find(',');
        if (names.substr(0, comma) == name && !found.HasMember(entry.name)) {
          found.AddMember(Val(entry.name, a), Val(entry.value, a), a);
        }
        more = comma != std::string_view::npos;
        names.remove_prefix(more ? comma + 1 : names.size());
      }
    }
  };
  add(topic);
  if (const auto group = full["overview"].FindMember(topic.c_str()); group != full["overview"].MemberEnd() && group->value.IsArray()) {
    for (const auto& name : group->value.GetArray()) {
      add({name.GetString(), name.GetStringLength()});
    }
  }
  if (topic == "try") {
    out.AddMember("actions", Val(parse(try_help()), a), a);
  }
  if (found.ObjectEmpty()) {
    std::string groups;
    for (const auto& group : full["overview"].GetObject()) {
      if (group.value.IsArray()) {
        groups += (groups.empty() ? "" : ", ") + std::string(group.name.GetString());
      }
    }
    return refusal(std::format("no help for '{}': give a command, target, or a group ({})", topic, groups));
  }
  out.AddMember("commands", found, a);
  return dump(out);
}

std::string Session::agent_call(const std::string& json, int timeout_ms) {
  Doc d = parse(json);
  if (d.HasParseError() || !d.IsObject() || !d.HasMember("cmd") || !d["cmd"].IsString()) {
    return agent_dispatch(json, timeout_ms);  // it words the refusal
  }
  const std::string  cmd(d["cmd"].GetString(), d["cmd"].GetStringLength());
  std::vector<Field> fields;
  const bool         asked = d.HasMember("fields");
  if (asked) {
    if (!parse_fields(d["fields"], fields)) {
      return refusal("fields is a comma-separated string or an array of dotted paths; name=path renames one");
    }
    d.RemoveMember("fields");
  }
  std::string reply;
  if (cmd == "help") {
    reply = help_call(d);
  } else if (cmd == "try" || cmd == "keep" || cmd == "drop" || cmd == "view") {
    reply = try_call(d, cmd);
  } else {
    const bool brief = cmd == "state" && !asked && !(d.HasMember("full") && d["full"].IsBool() && d["full"].GetBool());
    reply            = agent_dispatch(asked ? dump(d) : json, timeout_ms);
    if (brief) {
      Val spec(kBriefState, d.GetAllocator());
      parse_fields(spec, fields);
      return project(reply, fields, false);
    }
  }
  return asked ? project(reply, fields, true) : reply;
}

// ---- try ----------------------------------------------------------------------------------------------------------
namespace {
// What one action contributes: an engine and the candidate it hands to that engine.
struct Action_context {
  Session&                     session;
  const Val&                   request;    // the try (or one entry of its candidates)
  const Target_nodes* target;     // resolved, or null when the try has no target
  Doc::AllocatorType&          a;
  std::string_view             tier;       // of a placement try
  std::string*                 note;       // what the action adjusted, for the verdict
};
struct Action {
  const char* name;
  const char* engine;  // "trial": a placement fork with a matched control. "adder": the placed adder A/B
  const char* args;
  // The engine's candidate (a trial branch, or {"adder":KIND}); a refusal goes to error.
  Val (*build)(const Action_context&, std::string& error);
};
double number_of(const Val& object, const char* key, double fallback) {
  return object.HasMember(key) && object[key].IsNumber() ? object[key].GetDouble() : fallback;
}
const Action kActions[] = {
    {"move", "trial", "dx_um?, dy_um? (a translation) or to_um:[x,y] (the lower-left corner of the target's bounding box). With tier=T2 the translation snaps to whole sites and row pairs",
     [](const Action_context& c, std::string& error) {
       Val branch(rapidjson::kObjectType), moves(rapidjson::kArrayType);
       if (!c.target || c.target->nodes.empty() || !c.target->frame || c.target->frame->x.size() != c.target->scene->nodes.size()) {
         error = "move needs where=TARGET with at least one object on a published frame";
         return branch;
       }
       const auto&  scene = *c.target->scene;
       const auto&  frame = *c.target->frame;
       const double um    = scene.dbu_per_um > 0 ? scene.dbu_per_um : 1;
       double       dx = number_of(c.request, "dx_um", 0) * um, dy = number_of(c.request, "dy_um", 0) * um;
       if (c.request.HasMember("to_um")) {
         const auto& to = c.request["to_um"];
         if (!to.IsArray() || to.Size() != 2 || !to[0].IsNumber() || !to[1].IsNumber() || c.request.HasMember("dx_um") || c.request.HasMember("dy_um")) {
           error = "to_um is [x,y] in um, instead of dx_um/dy_um";
           return branch;
         }
         double xl = std::numeric_limits<double>::infinity(), yl = xl;
         for (const int i : c.target->nodes) {
           xl = std::min(xl, frame.x[size_t(i)]);
           yl = std::min(yl, frame.y[size_t(i)]);
         }
         dx = to[0].GetDouble() * um - xl;
         dy = to[1].GetDouble() * um - yl;
       } else if (dx == 0 && dy == 0) {
         error = "move needs dx_um, dy_um or to_um";
         return branch;
       }
       if (c.tier != "T0" && c.tier != "T1") {
         // A re-placement starts from legal poses: the translation is a whole number of sites and of row pairs (a row
         // pair keeps every cell's orientation). At least one step in each requested direction.
         const auto snap = [](double v, double pitch) {
           const double steps = std::round(v / pitch);
           return pitch <= 0 || v == 0 ? v : (steps == 0 ? std::copysign(1.0, v) : steps) * pitch;
         };
         const double sx = snap(dx, scene.site_width), sy = snap(dy, 2 * scene.row_height);
         if ((sx != dx || sy != dy) && c.note) {
           *c.note += std::format("{}move snapped to the placement lattice: dx {} um, dy {} um", c.note->empty() ? "" : "; ", sx / um, sy / um);
         }
         dx = sx;
         dy = sy;
       }
       for (const int i : c.target->nodes) {
         Val move(rapidjson::kObjectType);
         move.AddMember("name", text(scene.nodes[size_t(i)].name, c.a), c.a)
             .AddMember("x_dbu", int64_t(std::llround(frame.x[size_t(i)] + dx)), c.a)
             .AddMember("y_dbu", int64_t(std::llround(frame.y[size_t(i)] + dy)), c.a);
         moves.PushBack(move, c.a);
       }
       branch.AddMember("moves", moves, c.a);
       return branch;
     }},
    {"branch", "trial", "branch:{moves|mesh|copy|clock} exactly as the trial command takes it: any edit the fork engine knows",
     [](const Action_context& c, std::string& error) {
       if (!c.request.HasMember("branch") || !c.request["branch"].IsObject()) {
         error = "action branch needs a branch object (help topic=trial)";
         return Val(rapidjson::kObjectType);
       }
       return Val(c.request["branch"], c.a);
     }},
    {"adder", "adder", "adder:rca|cska|cla|prefix|brent, with where=src:FILE:LINE (or scope=ID of state.adder_trial.scopes)",
     [](const Action_context& c, std::string& error) {
       Val out(rapidjson::kObjectType);
       if (string_of(c.request, "adder").empty()) {
         error = "action adder needs adder=rca|cska|cla|prefix|brent";
       } else {
         out.AddMember("adder", Val(c.request["adder"], c.a), c.a);
       }
       return out;
     }},
};
const Action* action_named(std::string_view name) {
  const auto found = std::ranges::find_if(kActions, [&](const auto& row) { return name == row.name; });
  return found == std::end(kActions) ? nullptr : found;
}
}  // namespace

std::string Session::try_help() {
  std::string rows;
  for (const auto& action : kActions) {
    rows += std::format(R"({}"{}":"[{}] {}")", rows.empty() ? "" : ",", action.name, action.engine, action.args);
  }
  return "{" + rows + "}";
}

std::string Session::wait_command(uint64_t sequence, int wait_ms) const {
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
  for (;;) {
    {
      std::lock_guard lock(m_);
      if (const auto found = command_results_.find(sequence); found != command_results_.end()) {
        return found->second;
      }
      if (exit_.load()) {
        return refusal("session closed");
      }
    }
    if (std::chrono::steady_clock::now() >= until) {
      return {};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

std::string Session::try_call(const rapidjson::Value& request, std::string_view command) {
  const auto started = std::chrono::steady_clock::now();
  const auto run     = [&](const Val& query) { return parse(agent_dispatch(dump(query), 65000)); };
  const auto submit_wait = [&](const std::string& json, int wait_ms, std::string& error) {  // a queued command, to its result
    uint64_t sequence = 0;
    if (error = submit(json, &sequence); !error.empty()) {
      return false;
    }
    if (!sequence) {
      return true;
    }
    const auto result = wait_command(sequence, wait_ms);
    if (result.empty()) {
      error = "still running after wait_ms";
      return false;
    }
    const Doc status = parse(result);
    if (string_of(status, "status") != "applied") {
      error = string_of(status, "reason", string_of(status, "error", "rejected"));
      return false;
    }
    return true;
  };
  std::string bad;
  int         wait_ms = 60000;
  if (request.HasMember("wait_ms")) {
    if (!request["wait_ms"].IsInt() || request["wait_ms"].GetInt() < 0 || request["wait_ms"].GetInt() > 600000) {
      return refusal("wait_ms must be an integer in [0,600000]");
    }
    wait_ms = request["wait_ms"].GetInt();
  }
  const auto until = started + std::chrono::milliseconds(wait_ms);

  // ---- keep / drop / view: act on a try ----
  if (command != "try") {
    std::string id = string_of(request, "try");
    Try_record  record;
    {
      std::lock_guard lock(tries_.mutex);
      if (id.empty()) {
        id = tries_.last;
      }
      const auto found = tries_.records.find(id);
      if (found == tries_.records.end()) {
        return refusal(id.empty() ? "no try yet" : "unknown try " + id);
      }
      record = found->second;
    }
    if (record.closed) {
      return refusal("try " + id + " is closed: it was kept or dropped, or it was refused and forked nothing");
    }
    const auto close = [&] {
      std::lock_guard lock(tries_.mutex);
      tries_.records[id].closed = true;
    };
    Doc   out(rapidjson::kObjectType);
    auto& a = out.GetAllocator();
    out.AddMember("ok", true, a).AddMember("try", text(id, a), a);
    std::string error;
    if (command == "view") {
      const auto side = string_of(request, "side");
      if (record.engine != "adder" || (side != "a" && side != "b")) {
        return refusal(record.engine == "adder" ? "view needs side=a (the reference) or side=b (the candidate)"
                                             : "a placement try is shown by its trial: explore_begin, or keep it and undo");
      }
      if (!submit_wait(side == "a" ? R"({"cmd":"adder_a"})" : R"({"cmd":"adder_b"})", wait_ms, error)) {
        return refusal(error);
      }
      out.AddMember("view", text(side, a), a);
      return dump(out);
    }
    if (command == "drop") {
      if (record.engine == "adder") {
        if (!submit_wait(R"({"cmd":"adder_discard"})", wait_ms, error) && error != "No adder preview is ready") {
          return refusal(error);
        }
      } else {
        Doc query(rapidjson::kObjectType);
        query.AddMember("cmd", "discard", a).AddMember("trial", text(record.trial, a), a).AddMember("tier", text(record.tier, a), a);
        if (const Doc reply = run(query); !ok(reply)) {
          return refusal(string_of(reply, "error", "discard failed"));
        }
      }
      close();
      out.AddMember("dropped", true, a);
      return dump(out);
    }
    // keep
    auto candidate = string_of(request, "candidate", record.candidates.size() == 1 ? record.candidates[0] : std::string{});
    if (std::ranges::find(record.candidates, candidate) == record.candidates.end()) {
      return refusal("keep needs candidate=NAME: one of this try's candidates");
    }
    if (const auto passed = record.passed.find(candidate); passed != record.passed.end() && !passed->second) {
      // The criteria were fixed before the measurement. The agent channel cannot waive them afterwards.
      return refusal(std::format("{} does not meet the criteria fixed when the try was submitted ({}); a person can accept it in the page",
                              candidate, record.criteria));
    }
    if (record.engine == "adder") {
      if (!submit_wait(R"({"cmd":"adder_apply"})", wait_ms, error)) {
        return refusal(error);
      }
    } else {
      if (record.tier != "T2") {
        return refusal("a " + record.tier + " try measures the edit without re-placing around it: run it with tier=T2 to keep the result");
      }
      Doc query(rapidjson::kObjectType);
      query.AddMember("cmd", "apply", a).AddMember("trial", text(record.trial, a), a).AddMember("branch", text(candidate, a), a)
          .AddMember("tier", text(record.tier, a), a).AddMember("wait_ms", std::clamp(wait_ms, 1000, 60000), a);
      const Doc  reply  = run(query);
      const auto status = string_of(reply, "status");
      if (!ok(reply) || (status != "applied" && status != "unchanged" && status != "restarting")) {  // post_cts re-runs
        return refusal(string_of(reply, "error", string_of(reply, "reason", status.empty() ? "still applying after wait_ms" : "apply was " + status)));
      }
      out.AddMember("status", text(status, a), a);
    }
    close();
    out.AddMember("kept", text(candidate, a), a);
    return dump(out);
  }

  // ---- try: read the request ----
  Doc   work(rapidjson::kObjectType);  // owns what is built here
  auto& a = work.GetAllocator();
  std::vector<Criterion> criteria;
  const auto             criteria_text = string_of(request, "keep_if");
  if (request.HasMember("keep_if") && (!request["keep_if"].IsString() || !parse_criteria(criteria_text, criteria, bad))) {
    return refusal(bad.empty() ? "keep_if is a string such as \"wns>=5, hpwl<=1%\"" : bad);
  }
  const bool automatic = request.HasMember("auto") && request["auto"].IsBool() && request["auto"].GetBool();
  if (automatic && criteria.empty()) {
    return refusal("auto needs keep_if: the criteria that decide");
  }
  std::optional<Target_nodes> target;
  if (request.HasMember("where")) {
    target = target_nodes(request["where"]);
    if (!target->error.empty()) {
      return refusal(target->error);
    }
  }
  // One candidate (action and its arguments at the top level) or several named ones against one control.
  std::vector<std::pair<std::string, const Val*>> entries;
  if (request.HasMember("candidates")) {
    if (!request["candidates"].IsObject() || request["candidates"].ObjectEmpty() || request.HasMember("action")) {
      return refusal("candidates is an object of named {action,...} entries, instead of a top-level action");
    }
    for (const auto& entry : request["candidates"].GetObject()) {
      if (!entry.value.IsObject() || std::string_view(entry.name.GetString()) == "control") {
        return refusal("each candidate is an object with an action; 'control' names the unchanged reference");
      }
      entries.emplace_back(entry.name.GetString(), &entry.value);
    }
  } else {
    entries.emplace_back("b", &request);
  }
  const Action* first = nullptr;
  Val           built(rapidjson::kObjectType);
  std::string   note;
  const auto    tier_text = string_of(request, "tier", "T1");
  for (const auto& [name, entry] : entries) {
    const auto* action = action_named(string_of(*entry, "action"));
    if (!action) {
      std::string names;
      for (const auto& row : kActions) {
        names += (names.empty() ? "" : ", ") + std::string(row.name);
      }
      return refusal("try needs action=" + names + " (help topic=try)");
    }
    if (first && std::string_view(first->engine) != action->engine) {
      return refusal("the candidates of one try share an engine: placement edits together, an adder alone");
    }
    first = action;
    std::string error;
    auto        candidate = action->build(Action_context{*this, *entry, target ? &*target : nullptr, a, tier_text, &note}, error);
    if (!error.empty()) {
      return refusal(name == "b" && entries.size() == 1 ? error : name + ": " + error);
    }
    built.AddMember(text(name, a), candidate, a);
  }
  const std::string engine = first->engine;
  if (engine == "adder" && entries.size() != 1) {
    return refusal("the adder engine holds one candidate at a time: try them one after the other");
  }

  Try_record record;
  record.engine     = engine;
  record.criteria   = criteria_text;
  record.hypothesis = string_of(request, "hypothesis");
  record.target     = request.HasMember("where") && request["where"].IsString() ? string_of(request, "where") : std::string{};
  for (const auto& [name, entry] : entries) {
    record.candidates.push_back(name);
  }
  std::string id;
  {
    std::lock_guard lock(tries_.mutex);
    id = std::format("y{}", tries_.next++);
  }
  Metrics                control;
  std::vector<Candidate> measured;
  std::string            estimator;
  uint64_t               frame = 0;

  if (engine == "adder") {
    // ---- the placed adder A/B: needs the accepted placement of a finished flow ----
    Doc scopes;
    {
      std::lock_guard lock(m_);
      if (!finished_ || !frame_ || !adder_provider_) {
        return refusal("action adder compares on the accepted placement: let the flow finish first (continue past its gates)");
      }
      if (adder_trial_) {
        return refusal("an adder preview is open: keep or drop it first");
      }
      scopes = parse(adder_scopes_);
      frame  = frame_->id;
    }
    // The occurrences to try: scope=ID, or every occurrence of the target's source line.
    std::vector<std::pair<std::string, std::string>> chosen;  // id, description
    std::string                                      wanted = string_of(request, "scope"), listing;
    if (request.HasMember("scope") && request["scope"].IsUint64()) {  // scope=2 on a command line is a number
      wanted = std::to_string(request["scope"].GetUint64());
    }
    std::string                                      source;
    if (wanted.empty() && !record.target.empty()) {
      std::string ignored;
      for (const auto& term : parse_target(record.target, ignored)) {
        if (term.key == "src" && !term.negate) {
          source = term.value;
        }
      }
    }
    if (scopes.IsArray()) {
      for (const auto& scope : scopes.GetArray()) {
        const auto sid = string_of(scope, "id"), src = string_of(scope, "source"), where = string_of(scope, "occurrence");
        listing += std::format("{}{}={}@{}", listing.empty() ? "" : ", ", sid, src, where);
        const bool by_source = !source.empty() && (src == source || source.ends_with("/" + src) || src.starts_with(source + ":"));
        if (wanted.empty() ? by_source : sid == wanted) {
          chosen.emplace_back(sid, src + " @" + where);
        }
      }
    }
    if (chosen.empty()) {
      return refusal("action adder needs where=src:FILE:LINE of an adder, or scope=ID. Adders here: " + (listing.empty() ? "none" : listing));
    }
    const auto adder = string_of(built["b"], "adder");
    Candidate  candidate{.name = "b", .state = "refused"};
    for (const auto& [scope, where] : chosen) {
      std::string error;
      const auto  json = std::format(R"({{"cmd":"adder_preview","scope":"{}","adder":"{}","expect":{{"frame":{}}}}})", scope, adder, frame);
      const auto  left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
      if (submit_wait(json, int(std::max<long long>(left, 1000)), error)) {
        std::lock_guard lock(m_);
        if (adder_trial_) {
          const Doc comparison = parse(adder_trial_->comparison);
          if (comparison.IsObject() && comparison.HasMember("a") && comparison.HasMember("b")) {
            control           = adder_metrics(comparison["a"]);
            candidate.metrics = adder_metrics(comparison["b"]);
          }
          candidate.state = "done";
          candidate.error.clear();
          note = "adder " + adder + " on " + where;
          break;
        }
        error = adder_error_.empty() ? "the preview produced no comparison" : adder_error_;
      }
      candidate.error += std::format("{}{}: {}", candidate.error.empty() ? "" : "; ", where, error);
    }
    estimator   = candidate.state == "done" ? "placement_rc" : "";
    record.tier = "adder";
    measured.push_back(std::move(candidate));
  } else {
    // ---- a placement fork: the trial command, its control, and the wait ----
    Doc query(rapidjson::kObjectType);
    auto& qa = query.GetAllocator();
    record.tier = string_of(request, "tier", "T1");
    query.AddMember("cmd", "trial", qa).AddMember("tier", text(record.tier, qa), qa).AddMember("branches", Val(built, qa), qa)
        .AddMember("wait_ms", std::min(wait_ms, 60000), qa);
    for (const auto* key : {"scope", "budget", "capture", "maps", "policy", "set", "until", "worker", "replay_reference", "hypothesis", "expect"}) {
      if (request.HasMember(key)) {
        query.AddMember(rapidjson::StringRef(key), Val(request[key], qa), qa);
      }
    }
    Doc reply = run(query);
    if (!ok(reply) || !reply.HasMember("trial") || !reply.HasMember("branches")) {
      return refusal(string_of(reply, "error", "the trial was not accepted"));
    }
    record.trial = string_of(reply, "trial");
    const auto terminal = [](const Val& row) {
      const auto state = string_of(row, "state", "rejected");
      return state != "queued" && state != "starting" && state != "configuring" && state != "running" && state != "ready";
    };
    const auto complete = [&](const Doc& status) {
      return std::ranges::all_of(status["branches"].GetObject(), [&](const auto& branch) { return terminal(branch.value); });
    };
    while (!complete(reply) && std::chrono::steady_clock::now() < until) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
      Doc        watch(rapidjson::kObjectType);
      watch.AddMember("cmd", "trials", watch.GetAllocator()).AddMember("trial", text(record.trial, watch.GetAllocator()), watch.GetAllocator())
          .AddMember("tier", text(record.tier, watch.GetAllocator()), watch.GetAllocator())
          .AddMember("wait_ms", int(std::clamp<long long>(left, 1, 60000)), watch.GetAllocator());
      Doc next = run(watch);
      if (!ok(next) || !next.HasMember("branches")) {
        break;
      }
      reply = std::move(next);
    }
    frame = reply.HasMember("frame") && reply["frame"].IsUint64() ? reply["frame"].GetUint64() : 0;
    const auto& branches = reply["branches"];
    if (branches.HasMember("control")) {
      control   = trial_metrics(branches["control"]);
      estimator = string_of(branches["control"], "estimator");
    }
    for (const auto& name : record.candidates) {
      Candidate candidate{.name = name};
      if (!branches.HasMember(name.c_str())) {
        candidate.state = "refused";
        candidate.error = "the trial did not admit this branch";
      } else {
        const auto& row = branches[name.c_str()];
        const auto  state = string_of(row, "state", "rejected");
        candidate.metrics = trial_metrics(row);
        candidate.error   = string_of(row, "error", string_of(row, "reason"));
        candidate.state   = !terminal(row) ? "running" : state == "done" ? "done" : "refused";
        if (candidate.state == "refused" && candidate.error.empty()) {
          candidate.error = state;
        }
      }
      measured.push_back(std::move(candidate));
    }
  }

  // ---- the verdict: the same shape whatever the engine ----
  Doc   out(rapidjson::kObjectType);
  auto& oa = out.GetAllocator();
  out.AddMember("ok", true, oa).AddMember("try", text(id, oa), oa).AddMember("engine", text(engine, oa), oa);
  const bool running = std::ranges::any_of(measured, [](const auto& c) { return c.state == "running"; });
  const bool any     = std::ranges::any_of(measured, [](const auto& c) { return c.state == "done"; });
  out.AddMember("state", text(running ? "running" : any ? "done" : "refused", oa), oa).AddMember("frame", frame, oa);
  if (target) {
    Val t(rapidjson::kObjectType);
    if (!record.target.empty()) {
      t.AddMember("spec", text(record.target, oa), oa);
    }
    t.AddMember("count", uint64_t(target->nodes.size()), oa);
    out.AddMember("target", t, oa);
  }
  if (!record.hypothesis.empty()) {
    out.AddMember("hypothesis", text(record.hypothesis, oa), oa);
  }
  out.AddMember("control", metrics_json(control, oa), oa);
  Val         rows(rapidjson::kObjectType);
  std::string best;
  double      best_gain = 0;
  for (const auto& candidate : measured) {
    Val row(rapidjson::kObjectType);
    row.AddMember("state", text(candidate.state, oa), oa);
    if (!candidate.error.empty()) {
      row.AddMember("error", text(candidate.error, oa), oa);
    }
    if (candidate.state == "done") {
      const auto change = delta(control, candidate.metrics);
      row.AddMember("metrics", metrics_json(candidate.metrics, oa), oa).AddMember("delta", metrics_json(change, oa), oa);
      bool pass = true;
      if (!criteria.empty()) {
        const auto misses = missed(criteria, control, change);
        pass              = misses.empty();
        record.passed[candidate.name] = pass;
        row.AddMember("pass", pass, oa);
        if (!pass) {
          Val list(rapidjson::kArrayType);
          for (const auto& miss : misses) {
            list.PushBack(text(miss, oa), oa);
          }
          row.AddMember("missed", list, oa);
        }
      }
      // Best: the largest worst-slack gain among those the criteria admit (all of them when there are none).
      const auto gain = change.find("wns");
      if (pass && gain != change.end() && (best.empty() ? gain->second > 0 || !criteria.empty() : gain->second > best_gain)) {
        best      = candidate.name;
        best_gain = gain->second;
      } else if (pass && best.empty() && !criteria.empty()) {
        best = candidate.name;
      }
    }
    rows.AddMember(text(candidate.name, oa), row, oa);
  }
  out.AddMember("candidates", rows, oa);
  if (!criteria.empty()) {
    out.AddMember("criteria", text(criteria_text, oa), oa);
  }
  if (!best.empty()) {
    out.AddMember("best", text(best, oa), oa);
  }
  if (!estimator.empty()) {
    out.AddMember("estimator", text(estimator, oa), oa);
  }
  if (!note.empty()) {
    out.AddMember("note", text(note, oa), oa);
  }
  if (!any && !running) {
    record.closed = true;  // nothing was forked: nothing to keep or drop
  }
  {
    std::lock_guard lock(tries_.mutex);
    tries_.records[id] = record;
    tries_.last        = id;
  }
  // auto: the criteria decide, as they were written before the run.
  if (automatic && !running && any) {
    Doc decide(rapidjson::kObjectType);
    decide.AddMember("try", text(id, decide.GetAllocator()), decide.GetAllocator());
    if (!best.empty()) {
      decide.AddMember("candidate", text(best, decide.GetAllocator()), decide.GetAllocator());
    }
    const Doc done = parse(try_call(decide, best.empty() ? "drop" : "keep"));
    out.AddMember("decision", text(!ok(done) ? "open" : best.empty() ? "dropped" : "kept", oa), oa);
    if (!ok(done)) {
      out.AddMember("decision_error", text(string_of(done, "error"), oa), oa);
    }
  } else if (any || running) {
    out.AddMember("next", text(running ? "try again later: trials trial=" + record.trial
                                       : engine == "adder" ? std::string("keep | drop | view side=a|b") : std::string("keep candidate=NAME (a T2 try) | drop"),
                               oa), oa);
  }
  if (!record.trial.empty()) {
    out.AddMember("trial", text(record.trial, oa), oa);
  }
  out.AddMember("tool_s", std::round(std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() * 100) / 100, oa);
  const auto verdict = dump(out);
  if (!running) {  // the evidence of the experiment: what was asked, expected and measured
    record_trial_event("try", record.trial.empty() ? id : record.trial, record.tier, verdict);
  }
  return verdict;
}
}  // namespace livehd::placement::gui
