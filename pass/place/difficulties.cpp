// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "difficulties.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <set>
#include <tuple>

#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "inou/lefdef/index_union_find.hpp"
#include "place_internal.hpp"
#include "rapidjson/prettywriter.h"
#include "rapidjson/stringbuffer.h"

namespace livehd::placement {
namespace {
using V = rapidjson::Value;
using Alloc = rapidjson::Document::AllocatorType;
using Difficulty = Difficulties::Difficulty;
using Settings = Difficulties::Settings;

constexpr size_t kRuns = 8, kPlaces = 32, kNames = 8;
// What counts as a difficulty although the run may get past it. Runs that route stay well inside these shares.
constexpr double kWireGrowth = 1.75;   // wires at the end over the wires when half of the overflow was gone
constexpr double kStall = 2;           // overflow at the end over the stop threshold
constexpr double kRipped = .01;        // nets that the detailed router ripped up
constexpr double kNearShortest = 1.1;  // wires that are still as good as the short ones
constexpr double kBetter = .9;         // of the places left: an adjustment that gets there has helped
constexpr double kChannelArea = .1;    // of the die: the most that one step to wider channels may cost
constexpr double kWider = 1.1;         // a channel that is not wider than this is not worth a run
constexpr const char* kStages[] = {"global_placement", "global_route", "detailed_route"};
constexpr const char* kLists[] = {"runs", "difficulties", "adjustments"};
constexpr const char* kEdges[] = {"left edge of the die", "right edge of the die", "bottom edge of the die", "top edge of the die"};
constexpr const char* kFloorplan = "synth.place.floorplan";
constexpr const char* kChannel = "synth.place.macro.channel_tracks";
constexpr const char* kSpread = "synth.place.spread";

// The stage that measures a kind. A run that did not get there says nothing about it.
Difficulties::Stage stage_of(std::string_view kind) {
  if (kind == "wires" || kind == "stall") {
    return Difficulties::global_placement;
  }
  return kind == "open" || kind == "rule" || kind == "rip_up" ? Difficulties::detailed_route : Difficulties::global_route;
}

V str(std::string_view s, Alloc& a) { return V(s.data(), rapidjson::SizeType(s.size()), a); }
// Three decimals, and counts without any.
V real(double v) {
  const double r = std::isfinite(v) ? std::round(v * 1000) / 1000 : 0;
  return r == std::trunc(r) && std::abs(r) < 1e15 ? V(int64_t(r)) : V(r);
}
const V* member(const V& o, const char* key) {
  if (!o.IsObject()) {
    return nullptr;
  }
  const auto it = o.FindMember(key);
  return it == o.MemberEnd() ? nullptr : &it->value;
}
std::string_view text(const V& o, const char* key) {
  const auto* v = member(o, key);
  return v && v->IsString() ? std::string_view{v->GetString(), v->GetStringLength()} : std::string_view{};
}
double number(const V& o, const char* key) {
  const auto* v = member(o, key);
  return v && v->IsNumber() ? v->GetDouble() : 0;
}
int integer(const V& o, const char* key) {
  const auto* v = member(o, key);
  return v && v->IsInt() ? v->GetInt() : 0;
}
std::vector<int> integers(const V& o, const char* key) {
  std::vector<int> out;
  if (const auto* v = member(o, key); v && v->IsArray()) {
    for (const auto& i : v->GetArray()) {
      if (i.IsInt()) {
        out.push_back(i.GetInt());
      }
    }
  }
  return out;
}
std::map<std::string, double> numbers(const V& o, const char* key) {
  std::map<std::string, double> out;
  if (const auto* v = member(o, key); v && v->IsObject()) {
    for (const auto& m : v->GetObject()) {
      if (m.value.IsNumber()) {
        out.emplace(m.name.GetString(), m.value.GetDouble());
      }
    }
  }
  return out;
}
// Sets one member. The others stay, whoever wrote them.
void put(V& o, const char* key, V value, Alloc& a) {
  if (const auto it = o.FindMember(key); it != o.MemberEnd()) {
    it->value = value;
  } else {
    o.AddMember(V(key, a), value, a);
  }
}
void put(V& o, const char* key, const char* literal, Alloc& a) { put(o, key, V(rapidjson::StringRef(literal)), a); }
template <class T>
V array(const T& items, Alloc& a, const auto& make) {
  V out(rapidjson::kArrayType);
  for (const auto& item : items) {
    out.PushBack(make(item), a);
  }
  return out;
}
V options_json(const Settings& options, Alloc& a) {
  V out(rapidjson::kObjectType);
  for (const auto& [key, value] : options) {
    put(out, key.c_str(), str(value, a), a);
  }
  return out;
}
std::optional<ph::Rect> box_of(const V& difficulty) {
  const auto* b = member(difficulty, "box_um");
  if (!b || !b->IsArray() || b->Size() != 4 || !std::ranges::all_of(b->GetArray(), [](const V& v) { return v.IsNumber(); })) {
    return {};
  }
  return ph::Rect{(*b)[0].GetDouble(), (*b)[1].GetDouble(), (*b)[2].GetDouble(), (*b)[3].GetDouble()};
}
const V* by_number(const V& list, const char* key, int number) {
  for (const auto& e : list.GetArray()) {
    if (integer(e, key) == number) {
      return &e;
    }
  }
  return nullptr;
}
int next_number(const V& list, const char* key) {
  int last = 0;
  for (const auto& e : list.GetArray()) {
    last = std::max(last, integer(e, key));
  }
  return last + 1;
}

// The value of an option, empty when it is not set.
std::string option(const Settings& options, std::string_view key) {
  std::string value;
  for (const auto& [name, v] : options) {
    if (name == key) {
      value = v;
    }
  }
  return value;
}
Settings joined(Settings options, const Settings& more) {
  options.insert(options.end(), more.begin(), more.end());
  return options;
}
std::string line(const Settings& options) {
  return absl::StrJoin(options, " ", [](std::string* out, const auto& o) { *out += o.first + "=" + o.second; });
}

// The share by which a place needs more than it has. Where there is nothing it lacks all.
double shortage(const Difficulty& d) { return d.have > 0 ? d.need / d.have - 1 : 1; }

struct Macro {
  std::string name;
  ph::Rect body;
};
ph::Rect microns(const ph::Rect& r, double dbu) { return {r.xl / dbu, r.yl / dbu, r.xh / dbu, r.yh / dbu}; }
std::vector<Macro> hard_macros(const ph::Floorplan& frame, const ph::Technology& tech) {
  std::vector<Macro> out;
  for (const auto& c : frame.components) {
    const auto m = tech.macros.find(c.macro);
    if (m != tech.macros.end() && ph::hard_macro(m->second) && ph::placement_mask(c, tech) == ph::Placement_mask::none) {
      const auto body = ph::placed_rect(m->second, c.place, frame.dbu, {0, 0, m->second.width, m->second.height});
      out.emplace_back(c.name.str(), microns(body, double(frame.dbu)));
    }
  }
  return out;
}
ph::Rect die_of(const ph::Floorplan& frame) { return microns(frame.die, double(frame.dbu)); }

// The widest channel that the next run may ask for. The core is sized for macros with their channels, so one step may
// cost a tenth of the die more than the channel that all macros keep now, and each macro has to fit with it.
double widest_channel(const std::vector<Macro>& macros, const ph::Rect& die) {
  const double width = die.xh - die.xl, height = die.yh - die.yl, n = double(macros.size());
  double sides = 0, fits = std::min(width, height), kept = fits;
  for (size_t i = 0; i < macros.size(); ++i) {
    const auto& a = macros[i].body;
    sides += a.xh - a.xl + a.yh - a.yl;
    fits = std::min({fits, width - (a.xh - a.xl), height - (a.yh - a.yl)});
    kept = std::min({kept, 2 * (a.xl - die.xl), 2 * (die.xh - a.xh), 2 * (a.yl - die.yl), 2 * (die.yh - a.yh)});  // half of it towards an edge
    for (size_t j = 0; j < i; ++j) {
      const auto& b = macros[j].body;
      kept = std::min(kept, std::max({a.xl - b.xh, b.xl - a.xh, a.yl - b.yh, b.yl - a.yh}));
    }
  }
  if (macros.empty()) {
    return 0;
  }
  kept = std::max(0., kept);
  const double area = sides * kept + n * kept * kept + kChannelArea * width * height;  // = sides c + n c^2
  return std::min(fits, (std::sqrt(sides * sides + 4 * n * area) - sides) / (2 * n));
}

// In words that a person finds on the floorplan: the macros or die edges next to the worst place.
void name_place(Difficulty& d, const std::vector<Macro>& macros, const ph::Rect& die) {
  struct Side {
    double at;
    std::string_view name;
    double width = std::numeric_limits<double>::infinity();  // of the macro, across the gap
    bool macro = false;
  };
  Side left{die.xl, kEdges[0]}, right{die.xh, kEdges[1]}, below{die.yl, kEdges[2]}, above{die.yh, kEdges[3]};
  const double x = (d.worst.xl + d.worst.xh) / 2, y = (d.worst.yl + d.worst.yh) / 2;
  for (const auto& [name, r] : macros) {
    const bool in_x = x > r.xl && x < r.xh;
    const bool in_y = y > r.yl && y < r.yh;
    if (in_x && in_y) {
      d.where = std::format("over {}", name);
      d.between = {name, {}};
      return;
    }
    const auto nearer = [&](Side& side, double at, bool closer, double width) {
      if (closer) {
        side = Side{at, name, width, true};
      }
    };
    if (in_y) {
      nearer(left, r.xh, r.xh <= x && r.xh > left.at, r.xh - r.xl);
      nearer(right, r.xl, r.xl >= x && r.xl < right.at, r.xh - r.xl);
    } else if (in_x) {
      nearer(below, r.yh, r.yh <= y && r.yh > below.at, r.yh - r.yl);
      nearer(above, r.yl, r.yl >= y && r.yl < above.at, r.yh - r.yl);
    }
  }
  const bool beside = left.macro || right.macro, stacked = below.macro || above.macro;
  if (!beside && !stacked) {
    const auto third = [](double at, double low, double high) { return size_t(std::clamp(3 * (at - low) / std::max(1e-9, high - low), 0., 2.)); };
    d.where = std::format("{} {} of the die, no macro beside it", std::array{"lower", "middle", "upper"}[third(y, die.yl, die.yh)],
                          std::array{"left", "center", "right"}[third(x, die.xl, die.xh)]);
    return;
  }
  // Wires that run up and down need width, those that run sideways need height. Cells and pins take either.
  const double gap_x = right.at - left.at, gap_y = above.at - below.at;
  const bool in_x = beside && (!stacked || d.kind == "route_v" || (d.kind != "route_h" && gap_x <= gap_y));
  const auto &low = in_x ? left : below, &high = in_x ? right : above;
  d.gap = in_x ? gap_x : gap_y;
  d.between = {std::string(low.name), std::string(high.name)};
  d.where = std::format("between {} ({}) and {} ({}), {:.2f} um apart", low.name, in_x ? "left" : "below", high.name, in_x ? "right" : "above", d.gap);
  // A channel is narrower than the macros that form it, and it is short only if its width is what is missing.
  if (d.gap < std::min(low.width, high.width) && d.kind != (in_x ? "route_h" : "route_v")) {
    d.axis = in_x ? 'x' : 'y';
  }
}

void locate(std::span<Difficulty> found, const ph::Floorplan& frame, const ph::Technology& tech) {
  const auto macros = hard_macros(frame, tech);
  for (auto& d : found) {
    if (d.box) {
      name_place(d, macros, die_of(frame));
    }
  }
}

// Neighbors of one kind become one difficulty, the worst first.
std::vector<Difficulty> merge(std::vector<Difficulty> places, double tile_w, double tile_h) {
  std::ranges::stable_sort(places, std::ranges::greater{}, shortage);  // a group starts with its worst place
  ph::Index_union_find sets(places.size());
  std::map<std::tuple<std::string_view, int64_t, int64_t>, size_t> grid;
  for (size_t i = 0; i < places.size(); ++i) {
    const auto index = [](double low, double high, double tile) { return int64_t(std::floor((low + high) / 2 / tile)); };
    // All places of a kind that have no position are one.
    const auto r = places[i].box.value_or(ph::Rect{-1e12, -1e12, -1e12, -1e12});
    const auto col = index(r.xl, r.xh, tile_w), row = index(r.yl, r.yh, tile_h);
    for (int near = 0; near < 9; ++near) {  // corners included
      if (const auto it = grid.find({places[i].kind, col + near % 3 - 1, row + near / 3 - 1}); it != grid.end()) {
        sets.merge(it->second, i);
      }
    }
    grid.try_emplace({places[i].kind, col, row}, i);
  }
  std::vector<Difficulty> out;
  std::map<size_t, size_t> group;  // set -> index in `out`
  for (size_t i = 0; i < places.size(); ++i) {
    auto p = places[i];
    p.excess = shortage(p) * p.places;
    const auto [it, first] = group.try_emplace(sets.find(i), out.size());
    if (first) {
      p.nets.resize(std::min(kNames, p.nets.size()));
      p.worst = p.box.value_or(ph::Rect{});
      out.push_back(std::move(p));
      continue;
    }
    auto& d = out[it->second];
    if (d.box) {
      d.box = d.box->hull(*p.box);
    }
    d.places += p.places;
    d.excess += p.excess;
    d.tiles.insert(d.tiles.end(), p.tiles.begin(), p.tiles.end());
    for (auto& net : p.nets) {
      if (d.nets.size() < kNames && !std::ranges::contains(d.nets, net)) {
        d.nets.push_back(std::move(net));
      }
    }
  }
  std::ranges::stable_sort(out, std::ranges::greater{}, &Difficulty::excess);
  return out;
}

// The difficulties that have a part of each tile.
std::map<int, std::vector<size_t>> by_tile(const std::vector<Difficulty>& found) {
  std::map<int, std::vector<size_t>> out;
  for (size_t i = 0; i < found.size(); ++i) {
    for (const int t : found[i].tiles) {
      out[t].push_back(i);
    }
  }
  return out;
}
// The names with the largest weight.
template <class Name, class Weight>
void add_names(std::vector<std::string>& to, std::vector<std::pair<Weight, Name>> ranked) {
  std::ranges::sort(ranked, [](const auto& a, const auto& b) { return std::tie(b.first, a.second) < std::tie(a.first, b.second); });
  for (const auto& [weight, name] : std::span(ranked).first(std::min(kNames, ranked.size()))) {
    to.emplace_back(name);
  }
}
}  // namespace

// A grid over the die, in microns. A position beside the grid counts at its border, as in the routing grid.
struct Difficulties::Tiles {
  double x0, y0, w, h;
  int cols, rows;
  int at(double x, double y) const {
    const auto index = [](double v, int n) { return int(std::clamp(std::floor(v), 0., std::max(0., n - 1.))); };
    return index((y - y0) / h, rows) * cols + index((x - x0) / w, cols);
  }
  std::vector<int> under(const ph::Rect& r) const {
    const int low = at(r.xl, r.yl), high = at(r.xh, r.yh);
    std::vector<int> out;
    for (int row = low / cols; row <= high / cols; ++row) {
      for (int col = low % cols; col <= high % cols; ++col) {
        out.push_back(row * cols + col);
      }
    }
    return out;
  }
};

std::string Difficulties::Difficulty::text() const {
  return box ? std::format("{}: {:.0f} {} for {:.0f}", where, need, unit, have) : std::format("{:.0f} {} {}", need, unit, kind);
}

std::vector<Difficulty> Difficulties::places(const ph::Floorplan& frame, const ph::Technology& tech, const Legroute_plan_report& plan) {
  const double w = double(std::max<int64_t>(1, plan.tile_width_dbu)) / double(frame.dbu);
  const double h = double(std::max<int64_t>(1, plan.tile_height_dbu)) / double(frame.dbu);
  std::vector<Difficulty> found;
  for (const auto& g : plan.full_gcells) {
    found.push_back({
        .kind = g.term,
        .unit = g.term.starts_with("route") ? "tracks"
                : g.term == "density"       ? "sites"
                                            : "pins",
        .box = ph::Rect{g.x_um - w / 2, g.y_um - h / 2, g.x_um + w / 2, g.y_um + h / 2},
        .need = g.need,
        .have = g.have,
        .tiles = {g.row * plan.cols + g.col}
    });
  }
  if (const auto nets = plan.failures.size()) {
    auto& d = found.emplace_back(Difficulty{.kind = "unconnected", .unit = "nets", .need = double(nets), .places = unsigned(nets)});
    for (const auto& f : std::span(plan.failures).first(std::min(kNames, nets))) {
      d.nets.push_back(f.net_name);
    }
  }
  found = merge(std::move(found), w, h);
  locate(found, frame, tech);
  return found;
}

rapidjson::Document Difficulties::load() {
  rapidjson::Document doc;
  std::error_code ec;
  if (fs::is_regular_file(file_, ec)) {
    const auto bytes = file_utils::read_file(file_.string());
    if (bytes) {
      doc.Parse<rapidjson::kParseFullPrecisionFlag | rapidjson::kParseTrailingCommasFlag>(bytes->c_str());
    }
    const auto usable = [&] { return doc.IsObject() && std::ranges::all_of(kLists, [&](const char* key) { return !member(doc, key) || doc[key].IsArray(); }); };
    if (!usable()) {
      if (!broken_) {
        broken_ = true;
        diag::warn("pass.place", "place-difficulties", "io")
            .msg("{} is not a readable record of difficulties. This run ignores it", file_.string())
            .hint("correct the JSON text, or remove the file; the next record moves it to " + file_.string() + ".broken")
            .emit();
      }
      doc.SetObject();
    }
  } else {
    doc.SetObject();
  }
  auto& a = doc.GetAllocator();
  if (!member(doc, "schema_version")) {
    doc.AddMember("schema_version", 1, a);
    doc.AddMember("about",
                  "What each lhd synth run of this directory struggled with. `adjustments` are options for the next run: set `status` to active or off, "
                  "or add an entry with your own `source` (user or agent). An option on the command line always wins.",
                  a);
  }
  for (const auto* key : kLists) {
    if (!member(doc, key)) {
      doc.AddMember(rapidjson::StringRef(key), V(rapidjson::kArrayType), a);
    }
  }
  auto& adjustments = doc["adjustments"];
  for (auto& e : adjustments.GetArray()) {
    if (e.IsObject() && !integer(e, "id")) {
      put(e, "id", V(next_number(adjustments, "id")), a);
    }
  }
  return doc;
}

// What a run with these additions is asked to do, as one number.
std::string Difficulties::recipe(const Settings& added) const {
  std::map<std::string, std::string> all;  // the last value of an option counts
  for (const auto& [key, value] : joined(given_, added)) {
    if (!key.starts_with("lhd.")) {
      all[key] = rules_.meaning ? rules_.meaning(key, value) : value;
    }
  }
  auto h = hash_text(rules_.design);
  for (const auto& [key, value] : all) {
    h = hash_text(std::format("\n{}={}", key, value), h);
  }
  return std::format("{:016x}", h);
}

const V* Difficulties::last_run(const rapidjson::Document& doc, const Settings& added) const {
  const auto wanted = recipe(added);
  const V* last = nullptr;
  for (const auto& r : doc["runs"].GetArray()) {
    if (text(r, "recipe") == wanted) {
      last = &r;
    }
  }
  return last;
}

// `to` with the options of an adjustment that the command leaves open. What no run can take is skipped as a whole.
Settings Difficulties::with(const V& adjustment, const Settings& to) {
  const auto* options = member(adjustment, "options");
  if (!options || !options->IsObject()) {
    return to;
  }
  auto out = to;
  std::string why;
  for (const auto& o : options->GetObject()) {
    std::pair setting{std::string(o.name.GetString(), o.name.GetStringLength()), std::string{}};
    auto& [key, value] = setting;
    if (o.value.IsString()) {
      value.assign(o.value.GetString(), o.value.GetStringLength());
    } else {
      rapidjson::StringBuffer buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      o.value.Accept(writer);
      value.assign(buffer.GetString(), buffer.GetSize());
    }
    if (key.starts_with("lhd.")) {
      why = key + " takes effect before this file is read";
    }
    // The macros of a floorplan stay where they are, and a run stops when they are closer than the channel.
    const bool fixed = key == kChannel && text(adjustment, "source") == "flow" && !option(given_, kFloorplan).empty();
    if (fixed || std::ranges::contains(given_, key, &Settings::value_type::first) || std::ranges::contains(out, setting)) {
      continue;
    }
    std::erase_if(out, [&](const auto& t) { return t.first == key; });  // a later adjustment replaces an earlier one
    out.push_back(std::move(setting));
  }
  if (why.empty() && out != to && rules_.refusal) {
    why = rules_.refusal(joined(given_, out));
    if (!why.empty() && why == rules_.refusal(joined(given_, to))) {
      why.clear();  // not the fault of the adjustment, and the run will say it
    }
  }
  if (why.empty()) {
    return out;
  }
  if (const int id = integer(adjustment, "id"); refused_.insert(id).second) {
    diag::warn("pass.place", "place-difficulties", "io").msg("{}: adjustment {} is skipped: {}", file_.string(), id, why).emit();
  }
  return to;
}

Difficulties::Start Difficulties::pick(const rapidjson::Document& doc) {
  Start start;
  const auto& adjustments = doc["adjustments"];
  for (const bool flow : {true, false}) {  // so that the entry of a person replaces that of the flow
    for (const auto& e : adjustments.GetArray()) {
      if (text(e, "status") != "active" || (text(e, "source") == "flow") != flow) {
        continue;
      }
      if (auto more = with(e, start.active); more != start.active) {
        start.active = std::move(more);
        start.applied.push_back(integer(e, "id"));
      }
    }
  }
  start.options = start.active;
  const auto failed = [&](const Settings& added) {
    const auto* run = last_run(doc, added);
    return run && text(*run, "verdict") == "failed" ? integer(*run, "run") : 0;
  };
  start.failed = failed(start.active);
  for (const auto& e : adjustments.GetArray()) {
    if (!start.failed || text(e, "source") != "flow" || text(e, "status") != "proposed") {
      continue;
    }
    if (auto more = with(e, start.active); more != start.active && !failed(more)) {
      start.options = std::move(more);
      start.applied.push_back(integer(e, "id"));
      start.trial = true;
      break;
    }
  }
  return start;
}

Settings Difficulties::choose(const Settings& given) {
  given_ = given;
  const auto doc = load();
  const auto start = pick(doc);
  added_ = start.options;
  applied_ = start.applied;
  // The command did not ask for these options, so the log names them.
  if (!start.active.empty()) {
    std::fprintf(stderr, "placement: options from earlier runs: %s (%s)\n", line(start.active).c_str(), file_.c_str());
  }
  if (start.trial) {
    against_ = start.failed;
    auto trial = start.options;
    std::erase_if(trial, [&](const auto& o) { return std::ranges::contains(start.active, o); });
    std::fprintf(stderr, "placement: run %d failed with these settings, trying %s (%s)\n", against_, line(trial).c_str(), file_.c_str());
  } else if (start.failed) {
    diag::warn("pass.place", "place-difficulties-repeat", "unsupported")
        .msg("run {} of this directory failed with the same settings, and no other adjustment is left to try", start.failed)
        .hint("see `difficulties` in " + file_.string() + ", then change an option or add an adjustment")
        .emit();
  }
  if (const auto* run = last_run(doc, added_); run && text(*run, "verdict") == "unfinished") {
    diag::warn("pass.place", "place-difficulties-unfinished", "unsupported")
        .msg("run {} of this directory had the same settings and did not finish: it was stopped, or it still runs", integer(*run, "run"))
        .hint("see `runs` in " + file_.string())
        .emit();
  }
  return added_;
}

Settings Difficulties::repeat(const Settings& given) {
  given_ = given;
  const auto doc = load();
  const auto& runs = doc["runs"];
  if (runs.Empty()) {
    return {};
  }
  const auto& last = runs[runs.Size() - 1];
  for (const int id : integers(last, "applied")) {
    const auto* e = by_number(doc["adjustments"], "id", id);
    if (auto more = e ? with(*e, added_) : added_; more != added_) {
      added_ = std::move(more);
      applied_.push_back(id);
      status_ = text(*e, "status");
    }
  }
  if (!added_.empty()) {
    std::fprintf(stderr, "placement: options from run %d: %s (%s)\n", integer(last, "run"), line(added_).c_str(), file_.c_str());
  }
  if (text(last, "recipe") == recipe(added_)) {
    run_ = integer(last, "run");
    against_ = integer(last, "against");
    effort_ = numbers(last, "effort");
    result_ = numbers(last, "result");
    more_ = numbers(last, "not_listed");
  }
  return added_;
}

void Difficulties::solved(std::span<const Sample> history, double stop_overflow, std::optional<unsigned> padded) {
  if (history.empty()) {
    return;
  }
  started_ = true;
  if (padded) {
    effort_["padded_cells"] = *padded;
  }
  measured_[global_placement] = true;
  auto& found = found_[global_placement];
  found.clear();
  stop_at_.reset();
  const auto& end = history.back();
  result_["wire_length_um"] = end.wires;
  if (stop_overflow > 0 && end.overflow > kStall * stop_overflow) {
    found.push_back({.kind = "stall", .unit = "overflow", .need = end.overflow, .have = stop_overflow});
  }
  // The start pile has short wires that mean nothing. Compare with the wires when half of the overflow was gone.
  const auto half = std::ranges::find_if(history, [](const Sample& s) { return s.overflow <= .5; });
  if (half != history.end() && end.wires > kWireGrowth * half->wires) {
    found.push_back({.kind = "wires", .unit = "um", .need = end.wires, .have = half->wires});
    for (auto s = half; s != history.end(); ++s) {
      if (s->wires <= kNearShortest * half->wires && s->overflow > stop_overflow) {
        stop_at_ = std::ceil(s->overflow * 1000) / 1000;
      }
    }
  }
}

// What a stage found: the worst places are listed, the others are counted. Names the colors with the most cells in each.
void Difficulties::keep(Stage stage, std::vector<Difficulty> found, const ph::Floorplan& frame, const Tiles& tiles, const Color_of& color) {
  started_ = true;
  stage_ = stage;
  measured_[stage] = true;
  std::erase_if(more_, [&](const auto& m) { return stage_of(m.first) == stage; });
  for (size_t i = kPlaces; i < found.size(); ++i) {
    more_[found[i].kind] += found[i].places;
  }
  found.resize(std::min(found.size(), kPlaces));
  const auto at = by_tile(found);
  const auto spread = option(joined(given_, added_), kSpread);
  const std::set<std::string> roomy = absl::StrSplit(spread, ',', absl::SkipEmpty());
  double spread_cells = 0;
  std::vector<std::map<std::string, int>> cells(found.size());
  for (size_t i = 0; color && (!at.empty() || !roomy.empty()) && i < frame.components.size(); ++i) {
    const auto& p = frame.components[i].place;
    const double u = double(frame.dbu);
    const auto here = at.find(tiles.at((double(p.x) + double(p.width) / 2) / u, (double(p.y) + double(p.height) / 2) / u));
    if (here == at.end() && roomy.empty()) {
      continue;
    }
    const auto name = color(i);
    spread_cells += roomy.contains(name);
    if (here != at.end() && !name.empty()) {
      for (const auto g : here->second) {
        ++cells[g][name];
      }
    }
  }
  for (size_t g = 0; g < found.size(); ++g) {
    std::vector<std::pair<int, std::string>> ranked;
    for (const auto& [name, count] : cells[g]) {
      ranked.emplace_back(count, name);
    }
    add_names(found[g].colors, std::move(ranked));
  }
  no_cell_ = color && !roomy.empty() && spread_cells == 0;
  if (color && !roomy.empty()) {
    effort_["spread_cells"] = spread_cells;
  }
  found_[stage] = std::move(found);
}

void Difficulties::planned(const ph::Floorplan& frame, const ph::Technology& tech, const Legroute_plan_report& plan, bool failed, unsigned rounds,
                           const Color_of& color, const gcell::Hints* routes) {
  failed_ = failed;
  if (rounds) {  // a placement of its own, without what the detailed route of an earlier one left
    effort_["gate_rounds"] = rounds;
    effort_["placements"] += 1;
    measured_[detailed_route] = false;
    found_[detailed_route].clear();
    std::erase_if(more_, [](const auto& m) { return stage_of(m.first) == detailed_route; });
    result_.erase("open_nets");
    result_.erase("rule_findings");
  }
  auto found = places(frame, tech, plan);
  if (const auto& starved = plan.buffer_demand.starved_nets; failed && !starved.empty()) {
    auto& d = found.emplace_back(Difficulty{.kind = "no_repeaters", .unit = "nets", .need = double(starved.size()), .places = unsigned(starved.size())});
    d.excess = d.need;
    for (const auto n : std::span(starved).first(std::min(kNames, starved.size()))) {
      d.nets.push_back(frame.nets.at(n).name.str());
    }
    std::ranges::stable_sort(found, std::ranges::greater{}, &Difficulty::excess);
  }
  if (routes && routes->cols == plan.cols && routes->rows == plan.rows) {  // the nets that share the tracks there
    const auto at = by_tile(found);
    std::vector<std::vector<std::pair<float, std::string_view>>> nets(found.size());
    for (const auto& [name, net] : routes->nets) {
      std::set<size_t> crossed;
      for (const int t : net.pressure > 1 ? std::span<const int>(net.gcells) : std::span<const int>{}) {
        if (const auto here = at.find(t); here != at.end()) {
          crossed.insert(here->second.begin(), here->second.end());
        }
      }
      for (const auto g : crossed) {
        if (found[g].unit == "tracks") {
          nets[g].emplace_back(net.pressure, name);
        }
      }
    }
    for (size_t g = 0; g < found.size(); ++g) {
      add_names(found[g].nets, std::move(nets[g]));
    }
  }
  const auto gcells = size_t(plan.cols) * size_t(plan.rows);
  double need = 0, have = 0;  // over all gcells that are short of sites
  for (const auto& g : plan.full_gcells) {
    if (g.term == "density") {
      need += g.need;
      have += g.have;
    }
  }
  core_full_ = 2 * plan.density_full_gcells > gcells && have > 0;
  result_.erase("sites_short");
  if (core_full_) {
    result_["sites_short"] = need / have - 1;
  }
  result_["overflow_tracks"] = double(plan.overflow_tracks);
  result_["unconnected_nets"] = double(plan.unrouted);
  pitch_ = ph::signal_track_pitch(tech);
  widest_ = widest_channel(hard_macros(frame, tech), die_of(frame));
  // The routing grid starts at the first row. Any of its gcells tells where that is.
  const auto size = [&](int64_t dbu) { return double(std::max<int64_t>(1, dbu)) / double(frame.dbu); };
  Tiles tiles{0, 0, size(plan.tile_width_dbu), size(plan.tile_height_dbu), plan.cols, plan.rows};
  if (!plan.full_gcells.empty()) {
    const auto& g = plan.full_gcells.front();
    tiles.x0 = g.x_um - (g.col + .5) * tiles.w;
    tiles.y0 = g.y_um - (g.row + .5) * tiles.h;
  }
  // An unfinished route has no congested tile to identify its colors. Use the endpoints of the named nets.
  if (color && !plan.failures.empty()) {
    std::set<std::string_view> endpoints;
    for (const auto& failure : plan.failures) {
      if (failure.net_index < frame.nets.size()) {
        for (const auto& pin : frame.nets[failure.net_index].connections) {
          endpoints.insert(pin.instance.view());
        }
      }
    }
    for (auto& d : found) {
      if (d.kind != "unconnected") {
        continue;
      }
      std::set<std::string> colors;
      for (size_t i = 0; i < frame.components.size() && colors.size() < kNames; ++i) {
        if (endpoints.contains(frame.components[i].name.view())) {
          if (auto name = color(i); !name.empty()) {
            colors.insert(std::move(name));
          }
        }
      }
      d.colors.assign(colors.begin(), colors.end());
    }
  }
  keep(global_route, std::move(found), frame, tiles, color);
  propose();
  save();
  const auto& listed = found_[global_route];
  const auto narrow = std::ranges::find_if(listed, [](const auto& d) { return d.axis != 0; });
  if (failed && core_full_) {
    diag::warn("pass.place", "place-difficulties-core", "unsupported")
        .msg("the core is too small for the cells: {} of {} gcells are over their sites, by {:.0f}% on average", plan.density_full_gcells, gcells,
             100 * (need / have - 1))
        .hint("enlarge the core or shrink the netlist, no placement option makes room")
        .emit();
  } else if (failed && narrow != listed.end() && !option(given_, kFloorplan).empty()) {
    diag::warn("pass.place", "place-difficulties-gap", "unsupported")
        .msg("the floorplan leaves too little room {}: {:.0f} {} where {:.0f} fit, about {:.2f} um short", narrow->where, narrow->need, narrow->unit,
             narrow->have, narrow->gap * shortage(*narrow))
        .emit();
  }
}

void Difficulties::routed(const ph::Floorplan& frame, const ph::Technology& tech, std::vector<Difficulty> places, const std::string& stats, bool failed,
                          const Color_of& color) {
  failed_ = failed;
  rapidjson::Document doc;
  doc.Parse(stats.c_str());
  for (const auto* key : {"ripped_nets", "ripup_rounds", "budget_exhausted", "cell_moves", "expansions"}) {
    effort_[key] = number(doc, key);
  }
  result_["open_nets"] = double(std::ranges::count(places, "open", &Difficulty::kind));
  result_["rule_findings"] = double(std::ranges::count(places, "rule", &Difficulty::kind));
  // The router has no grid of its own: a position counts for a tile around it.
  const auto die = die_of(frame);
  const Tiles tiles{die.xl, die.yl, std::max(1e-3, (die.xh - die.xl) / 64), std::max(1e-3, (die.yh - die.yl) / 64), 64, 64};
  for (auto& d : places) {
    if (d.kind == "rip_up") {
      d.need = effort_["ripped_nets"];
      d.have = kRipped * (number(doc, "nets_routed") + number(doc, "nets_failed"));
    }
    if (d.box) {
      const double x = (d.box->xl + d.box->xh) / 2, y = (d.box->yl + d.box->yh) / 2;
      d.box = d.box->hull({x - tiles.w / 2, y - tiles.h / 2, x + tiles.w / 2, y + tiles.h / 2});
      d.tiles = tiles.under(*d.box);
    }
  }
  std::erase_if(places, [](const auto& d) { return d.need <= d.have; });
  auto found = merge(std::move(places), tiles.w, tiles.h);
  locate(found, frame, tech);
  keep(detailed_route, std::move(found), frame, tiles, color);
  propose();
  save();
}

void Difficulties::stopped(std::string_view why) {
  if (!started_ || failed_.value_or(false)) {
    return;  // nothing was placed, or the record already says what failed
  }
  why_ = why.substr(0, 400);
  if (!measured_[detailed_route]) {  // an error behind a clean detailed route is not one of the placement
    failed_ = true;
    propose();
  }
  save();
}

void Difficulties::close() {
  if (run_ && why_.empty()) {
    save(true);
  }
}

// What could answer the difficulties of a failed run, cheapest first. The next runs try one after the other.
void Difficulties::propose() {
  proposals_.clear();
  if (!failed_.value_or(false) || core_full_ || std::ranges::all_of(found_, [](const auto& found) { return found.empty(); })) {
    return;
  }
  const auto propose_one = [&](const char* key, std::string value, std::string reason, std::vector<std::string> kinds) {
    Settings options{
        {key, std::move(value)}
    };
    if (option(given_, key).empty() && !std::ranges::contains(added_, options.front())) {
      proposals_.push_back({std::move(options), std::move(reason), std::move(kinds)});
    }
  };
  // One value holds for all macros, and towards an edge of the die they keep half of it.
  const auto widen = [&] {
    const Difficulty* most = nullptr;
    double channel = 0;
    for (const auto& d : found_[global_route]) {
      const double sides = std::ranges::contains(kEdges, d.between[0]) || std::ranges::contains(kEdges, d.between[1]) ? 2 : 1;
      const double value = d.axis ? std::min(sides * d.gap * (1 + shortage(d)), widest_) : 0;
      if (value > std::max(channel, kWider * sides * d.gap)) {
        most = &d;
        channel = value;
      }
    }
    if (most && pitch_ > 0 && option(given_, kFloorplan).empty()) {
      propose_one(kChannel, std::format("{:.3f}", channel / pitch_), most->text(), {most->kind});
    }
  };
  if (stop_at_) {
    propose_one("synth.place.stop_overflow", std::format("{}", *stop_at_), "the wires grew after this overflow: stop there", {"wires"});
  }
  const bool fixed_core = !option(given_, "synth.place.die").empty() || !option(given_, "synth.place.core").empty();
  if (fixed_core) {
    widen();
  }
  std::set<std::string> colors;  // of the worst places, those of the last stage first
  for (const auto stage : {detailed_route, global_route}) {
    for (const auto& d : found_[stage]) {
      for (const auto& c : d.colors) {
        if (colors.size() < kNames) {
          colors.insert(c);
        }
      }
    }
  }
  if (!colors.empty()) {
    propose_one(kSpread, absl::StrJoin(colors, ","), "more room for the pins and cells of the colors in the worst places",
                {"route_h", "route_v", "density", "pins", "hard_pins", "unconnected", "open", "rule", "rip_up"});
  }
  if (!fixed_core) {
    widen();  // last, because a generated core grows with it
  }
}

std::string Difficulties::advice() {
  if (!run_ || !failed_.value_or(false)) {
    return {};
  }
  const auto doc = load();
  const auto* run = by_number(doc["runs"], "run", run_);
  const double places = run ? number(*run, "places") : 0;
  auto out = places > 0 ? std::format("{:.0f} place{} fell short, see {}", places, places == 1 ? "" : "s", file_.string())
                        : std::format("this failure is recorded in {}", file_.string());
  if (followed_) {
    const auto next = pick(doc);
    auto trial = next.options;
    std::erase_if(trial, [&](const auto& o) { return std::ranges::contains(next.active, o); });
    out += next.trial ? ". The next full run of this command tries " + line(trial) : ". No adjustment is left to try";
  }
  return out;
}

bool Difficulties::waiting() { return run_ && followed_ && failed_.value_or(false) && pick(load()).trial; }

void Difficulties::save(bool finished) {
  auto doc = load();
  auto& a = doc.GetAllocator();
  auto &runs = doc["runs"], &list = doc["difficulties"], &adjustments = doc["adjustments"];
  const auto whole = [](int n) { return V(n); };
  if (!run_) {
    run_ = next_number(runs, "run");
  }
  if (!by_number(runs, "run", run_)) {
    V fresh(rapidjson::kObjectType);
    fresh.AddMember("run", run_, a);
    runs.PushBack(fresh, a);
  }
  for (rapidjson::SizeType i = 0; runs.Size() > kRuns && i < runs.Size();) {
    if (against_ && integer(runs[i], "run") == against_) {
      ++i;  // needed to judge this run
    } else {
      runs.Erase(runs.Begin() + i);
    }
  }
  const int oldest = integer(runs[0], "run");
  const bool failed = failed_.value_or(false);

  // The difficulties: the same place keeps its entry over the runs.
  std::vector<char> kept(list.Size(), 0);
  std::vector<std::pair<std::string_view, int>> ids;  // kind and number, worst first
  double places = 0;
  for (const auto& [kind, count] : more_) {
    places += count;
  }
  for (const auto& found : found_) {
    for (const auto& d : found) {
      const auto same = [&](const V& old) {
        if (text(old, "kind") != d.kind) {
          return false;
        }
        const auto* between = member(old, "between");
        if (d.axis && between && between->IsArray() && between->Size() == 2) {
          return (*between)[0] == d.between[0].c_str() && (*between)[1] == d.between[1].c_str();
        }
        const auto box = box_of(old);
        return d.box && box ? d.box->overlaps(*box) : !d.box && !box;
      };
      rapidjson::SizeType at = 0;
      while (at < list.Size() && (kept[at] || !same(list[at]))) {
        ++at;
      }
      if (at == list.Size()) {
        V fresh(rapidjson::kObjectType);
        fresh.AddMember("id", next_number(list, "id"), a);
        list.PushBack(fresh, a);
        kept.push_back(0);
      }
      kept[at] = 1;
      auto& e = list[at];
      ids.emplace_back(d.kind, integer(e, "id"));
      places += d.places;
      const auto name = [&](const std::string& s) { return str(s, a); };
      put(e, "kind", str(d.kind, a), a);
      put(e, "status", "open", a);
      put(e, "where", str(d.where, a), a);
      put(e, "need", real(d.need), a);
      put(e, "have", real(d.have), a);
      put(e, "unit", str(d.unit, a), a);
      put(e, "places", V(d.places), a);
      put(e, "excess", real(d.excess), a);
      if (d.box) {
        put(e, "box_um", array(std::array{d.box->xl, d.box->yl, d.box->xh, d.box->yh}, a, real), a);
        put(e, "worst_um", array(std::array{(d.worst.xl + d.worst.xh) / 2, (d.worst.yl + d.worst.yh) / 2}, a, real), a);
      }
      for (const auto* key : {"axis", "gap_um", "short_um", "between"}) {
        e.EraseMember(key);
      }
      if (d.axis) {
        put(e, "axis", str({&d.axis, 1}, a), a);
        put(e, "gap_um", real(d.gap), a);
        put(e, "short_um", real(d.gap * shortage(d)), a);
        put(e, "between", array(d.between, a, name), a);
      }
      put(e, "colors", array(d.colors, a, name), a);
      put(e, "nets", array(d.nets, a, name), a);
      auto seen = integers(e, "runs");
      std::erase_if(seen, [&](int r) { return r < oldest || r == run_; });
      seen.push_back(run_);
      put(e, "runs", array(seen, a, whole), a);
      put(e, "got_past", V(!failed), a);
    }
  }
  // Those that did not come back in a run that got far enough, that came back as a part of a larger place, and those of
  // runs that are no longer listed.
  const auto untried = [](const V& e) { return text(e, "source") == "flow" && text(e, "status") == "proposed" && !member(e, "result"); };
  std::set<int> named;
  for (const auto& e : adjustments.GetArray()) {
    for (const int id : untried(e) ? std::vector<int>{} : integers(e, "for")) {
      named.insert(id);
    }
  }
  for (rapidjson::SizeType i = list.Size(); i-- > 0;) {
    auto& e = list[i];
    if (kept[i] || !e.IsObject()) {
      continue;
    }
    const auto seen = integers(e, "runs");
    const auto stage = stage_of(text(e, "kind"));
    const bool here = measured_[stage];
    const bool only_this_run = here && seen == std::vector{run_};  // an earlier placement of the same run
    const auto box = box_of(e);
    const bool part
        = box && std::ranges::any_of(found_[stage], [&](const Difficulty& d) { return d.kind == text(e, "kind") && d.box && d.box->overlaps(*box); });
    if ((part || only_this_run || (!seen.empty() && seen.back() < oldest)) && !named.contains(integer(e, "id"))) {
      list.Erase(list.Begin() + i);
    } else if (here && !part && text(e, "status") == "open") {
      put(e, "status", "resolved", a);
    }
  }

  auto& run = const_cast<V&>(*by_number(runs, "run", run_));
  Settings options = joined(given_, added_);
  std::erase_if(options, [](const auto& o) { return !o.first.starts_with("synth.place."); });
  put(run, "recipe", str(recipe(added_), a), a);
  put(run, "options", options_json(options, a), a);
  put(run, "applied", array(applied_, a, whole), a);
  if (against_) {
    put(run, "against", V(against_), a);
  }
  const char* verdict = failed ? "failed" : finished ? "passed" : "unfinished";
  put(run, "stage", kStages[stage_], a);
  put(run, "verdict", verdict, a);
  run.EraseMember("stopped");
  if (!why_.empty()) {
    put(run, "stopped", str(why_, a), a);
  }
  put(run, "places", real(places), a);
  for (const auto& [key, values] : {
           std::pair{    "effort", &effort_},
           std::pair{    "result", &result_},
           std::pair{"not_listed",   &more_}
  }) {
    run.EraseMember(key);
    V counts(rapidjson::kObjectType);
    for (const auto& [name, value] : *values) {
      put(counts, name.c_str(), real(value), a);
    }
    if (!counts.ObjectEmpty()) {
      put(run, key, std::move(counts), a);
    }
  }

  // What the adjustments of this run did. Only the flow's own proposal changes its status.
  const auto* before = against_ ? by_number(runs, "run", against_) : nullptr;
  const auto* start = before ? before : &run;  // the settings from which the next run starts
  for (auto& e : adjustments.GetArray()) {
    if (!std::ranges::contains(applied_, integer(e, "id"))) {
      continue;
    }
    V result(rapidjson::kObjectType);
    result.AddMember("run", run_, a).AddMember("stage", rapidjson::StringRef(kStages[stage_]), a);
    result.AddMember("verdict", rapidjson::StringRef(verdict), a).AddMember("places", real(places), a);
    if (before && integer(e, "id") == applied_.back()) {
      const double places_before = number(*before, "places");
      result.AddMember("against", against_, a).AddMember("places_before", real(places_before), a);
      // The last placement of the run decides. A pass of an earlier stage than the one that failed says nothing yet, and
      // neither does room for colors that no cell has.
      const auto then = size_t(std::ranges::find(kStages, text(*before, "stage"), [](const char* s) { return std::string_view{s}; }) - kStages);
      const auto* tried = member(e, "options");
      const bool idle = no_cell_ && tried && member(*tried, kSpread);
      const bool open = idle || (!failed && stage_ < then);
      const bool better = !failed || stage_ > then || (stage_ == then && measured_[stage_] && places <= kBetter * places_before);
      if (text(e, "status") == status_) {
        status_ = open ? "proposed" : better ? "active" : "off";
        put(e, "status", str(status_, a), a);
      }
      start = better && !open ? &run : before;
    }
    put(e, "result", std::move(result), a);
  }
  // The newest failure replaces what was proposed before and never tried. A pass takes back what was proposed for it.
  const auto failure = text(*start, "recipe");
  const auto command = recipe({});
  for (rapidjson::SizeType i = adjustments.Size(); i-- > 0;) {
    auto& e = adjustments[i];
    if (!untried(e)) {
      continue;
    }
    if (!proposals_.empty() || core_full_ || (!failed && text(e, "recipe") == failure)) {
      adjustments.Erase(adjustments.Begin() + i);
    } else {  // it stays without the places that only an earlier placement of this run had
      auto cures = integers(e, "for");
      std::erase_if(cures, [&](int id) { return !by_number(list, "id", id); });
      put(e, "for", array(cures, a, whole), a);
    }
  }
  for (const auto& p : proposals_) {
    // What these settings tried in vain, or a person switched off, does not come back with another value.
    const auto over = [&](const V& e) {
      const auto* tried = member(e, "options");
      return text(e, "source") == "flow" && text(e, "status") == "off" && tried && member(*tried, p.options.front().first.c_str())
             && (!member(e, "result") || text(e, "recipe") == failure || text(e, "recipe") == command);
    };
    if (std::ranges::any_of(adjustments.GetArray(), over)) {
      continue;
    }
    std::vector<int> cures;
    for (const auto& [kind, id] : ids) {
      if (cures.size() < kNames && std::ranges::contains(p.kinds, kind)) {
        cures.push_back(id);
      }
    }
    V e(rapidjson::kObjectType);
    e.AddMember("id", next_number(adjustments, "id"), a).AddMember("status", "proposed", a).AddMember("source", "flow", a);
    e.AddMember("options", options_json(p.options, a), a).AddMember("reason", str(p.reason, a), a);
    e.AddMember("for", array(cures, a, whole), a).AddMember("recipe", str(failure, a), a);
    adjustments.PushBack(e, a);
  }

  rapidjson::StringBuffer buffer;
  rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  writer.SetIndent(' ', 2);
  writer.SetFormatOptions(rapidjson::kFormatSingleLineArray);
  doc.Accept(writer);
  std::error_code ec;
  if (broken_) {
    fs::rename(file_, file_.string() + ".broken", ec);
    broken_ = false;
  }
  if (!ec) {
    ec = file_utils::write_file_atomic(file_.string(), std::string(buffer.GetString(), buffer.GetSize()) + "\n");
  }
  if (ec) {
    diag::warn("pass.place", "place-difficulties-write", "io").msg("cannot write {}: {}", file_.string(), ec.message()).emit();
  }
}

}  // namespace livehd::placement
