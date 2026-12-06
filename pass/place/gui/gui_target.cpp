// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "gui_target.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <unordered_set>
#include <utility>

#include "re2/re2.h"

namespace livehd::placement::gui {
namespace {
using Mask = std::vector<char>;
struct Eval {
  const Target_view& view;
  const std::string& value;
  Mask& hit;
  std::string& error;
  const Scene& scene() const { return view.scene; }
  size_t size() const { return view.scene.nodes.size(); }
  bool fail(std::string why) const {
    error = std::move(why);
    return false;
  }
  bool geometry() const {
    return view.x.size() == size() && view.y.size() == size() ? true : fail("this target needs a published frame (box, side and near are geometric)");
  }
  double cx(size_t i) const { return view.x[i] + view.scene.nodes[i].w / 2; }
  double cy(size_t i) const { return view.y[i] + view.scene.nodes[i].h / 2; }
};

bool instance(const Node& n) { return n.kind == Kind::cell || n.kind == Kind::macro || n.kind == Kind::fixed; }

std::vector<double> numbers(std::string_view text) {
  std::vector<double> out;
  while (!text.empty()) {
    const auto comma = text.find(',');
    const auto item = text.substr(0, comma);
    double v = 0;
    const auto* end = item.data() + item.size();
    if (const auto [p, ec] = std::from_chars(item.data(), end, v); ec != std::errc{} || p != end || !std::isfinite(v)) {
      return {};
    }
    out.push_back(v);
    text = comma == std::string_view::npos ? std::string_view{} : text.substr(comma + 1);
  }
  return out;
}

bool regex(Eval& e, bool name, bool master) {
  RE2::Options options;  // linear time: a pattern cannot hold the caller for long
  options.set_log_errors(false);
  options.set_max_mem(16 << 20);
  options.set_never_capture(true);
  const RE2 re(e.value, options);
  if (!re.ok()) {
    return e.fail("bad regex (RE2 syntax, no backreferences or lookaround): " + re.error());
  }
  for (size_t i = 0; i < e.size(); ++i) {
    const auto& n = e.scene().nodes[i];
    e.hit[i] = (name && RE2::PartialMatch(n.name, re)) || (master && RE2::PartialMatch(n.master, re));
  }
  return true;
}

// Names, or "instance:pin" labels of a timing path.
bool listed(Eval& e, const std::vector<std::string>* names, const char* what) {
  if (!names) {
    return e.fail(std::string(what) + " is not known here");
  }
  for (const auto& name : *names) {
    int i = e.scene().node_index(name);
    if (const auto colon = name.rfind(':'); i < 0 && colon != std::string::npos) {
      i = e.scene().node_index(name.substr(0, colon));
    }
    if (i >= 0) {
      e.hit[size_t(i)] = 1;
    }
  }
  return true;
}

bool members(Eval& e, const std::map<std::string, std::vector<int>>& sets, const char* what) {
  const auto found = sets.find(e.value);
  if (found == sets.end()) {
    return e.fail(std::format("unknown {} '{}'", what, e.value));
  }
  for (const int i : found->second) {
    if (i >= 0 && size_t(i) < e.size()) {
      e.hit[size_t(i)] = 1;
    }
  }
  return true;
}

struct Kind_row {
  const char* name;
  bool (*is)(const Node&);
};
const Kind_row kKinds[] = {
    {"instances",                                    [](const Node& n) { return instance(n); }},
    {    "cells",                           [](const Node& n) { return n.kind == Kind::cell; }},
    {     "comb",                 [](const Node& n) { return n.kind == Kind::cell && !n.seq; }},
    {     "regs",                  [](const Node& n) { return n.kind == Kind::cell && n.seq; }},
    {   "macros", [](const Node& n) { return n.kind == Kind::macro || n.kind == Kind::fixed; }},
    {       "io",                             [](const Node& n) { return n.kind == Kind::io; }},
    {  "movable",                                      [](const Node& n) { return n.movable; }},
    {    "fixed",               [](const Node& n) { return !n.movable && n.kind != Kind::io; }},
};
const Kind_row* kind_row(std::string_view name) {
  const auto found = std::ranges::find_if(kKinds, [&](const auto& row) { return name == row.name; });
  return found == std::end(kKinds) ? nullptr : found;
}

std::string_view base_name(std::string_view path) {
  const auto slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

struct Selector {
  const char* key;
  const char* value;  // what follows "key:"; empty: a bare word
  const char* help;
  bool (*eval)(Eval&);
};
const Selector kSelectors[] = {
    {   "all",                                                  "",                                               "every instance and IO terminal",
     [](Eval& e) {
     std::ranges::fill(e.hit, 1);
     return true;
     }                                                                                                                                                                                                                       },
    {  "name",                                             "REGEX",                                      "instance name matches (RE2, unanchored)",                             [](Eval& e) { return regex(e, true, false); }},
    {"master",                                             "REGEX",                                           "library cell or macro name matches",                             [](Eval& e) { return regex(e, false, true); }},
    {   "any",                                             "REGEX",                                              "instance name or master matches",                              [](Eval& e) { return regex(e, true, true); }},
    {  "kind", "instances|cells|comb|regs|macros|io|movable|fixed",                   "object class; the class alone works too (regs & hier:core)",
     [](Eval& e) {
     const auto* row = kind_row(e.value);
     if (!row) {
     return e.fail("kind is one of instances, cells, comb, regs, macros, io, movable, fixed");
     }
     for (size_t i = 0; i < e.size(); ++i) {
     e.hit[i] = row->is(e.scene().nodes[i]);
     }
     return true;
     }                                                                                                                                                                                                                       },
    {   "src",                                       "FILE[:LINE]", "synthesized from that source file (a path suffix) and, when given, that line",
     [](Eval& e) {
     std::string_view file = e.value;
     uint32_t line = 0;
     if (const auto colon = file.rfind(':'); colon != std::string_view::npos && colon + 1 < file.size()) {
     const auto* end = file.data() + file.size();
     if (const auto [p, ec] = std::from_chars(file.data() + colon + 1, end, line); ec == std::errc{} && p == end) {
     file = file.substr(0, colon);
     } else {
     line = 0;
     }
     }
     const std::string suffix = "/" + std::string(file);
     for (size_t i = 0; i < e.size(); ++i) {
     const auto& n = e.scene().nodes[i];
     const auto have = e.scene().source_file(n);
     e.hit[i] = !have.empty() && (have == file || have.ends_with(suffix)) && (!line || n.source_line == line);
     }
     return true;
     }                                                                                                                                                                                                                       },
    {  "hier",                                          "INSTANCE",                                        "that instance and everything below it",
     [](Eval& e) {
     const std::string_view h = e.value;
     for (size_t i = 0; i < e.size(); ++i) {
     const std::string_view name = e.scene().nodes[i].name;
     e.hit[i] = name == h || (name.size() > h.size() && name.starts_with(h) && (name[h.size()] == '.' || name[h.size()] == '/'));
     }
     return true;
     }                                                                                                                                                                                                                       },
    { "chunk",                                                "ID",                                 "members of a floorplan chunk (physical home)",      [](Eval& e) { return members(e, e.scene().chunk_members, "chunk"); }},
    { "group",                                              "NAME",                                    "members of a centroid group of this phase",             [](Eval& e) { return members(e, e.scene().groups, "group"); }},
    {   "sel",                                                  "",                                                 "what is selected in the page", [](Eval& e) { return listed(e, e.view.selection, "the page selection"); }},
    {  "path",                                                  "",                    "instances of the worst setup path of the last full timing",
     [](Eval& e) {
     return e.view.path && !e.view.path->empty() ? listed(e, e.view.path, "the worst path")
     : e.fail("no worst setup path yet: it comes with a full timing (evaluate)");
     }                                                                                                                                                                                                                       },
    {  "cone",                                  "INSTANCE[:DEPTH]",   "combinational fanin of an instance, up to earlier registers, macros and IO",
     [](Eval& e) {
       std::string name = e.value;
       int depth = 64;
       int root = e.scene().node_index(name);
       if (const auto colon = name.rfind(':'); root < 0 && colon != std::string::npos) {
         const auto tail = numbers(std::string_view(name).substr(colon + 1));
         if (tail.size() == 1 && tail[0] >= 1 && tail[0] <= 64) {
           depth = int(tail[0]);
           name.resize(colon);
           root = e.scene().node_index(name);
         }
       }
       if (root < 0 || e.scene().fanin_offsets.size() != e.size() + 1) {
         return e.fail("cone needs a known instance on a frame with directed connectivity");
       }
       std::vector<std::pair<int, int>> pending{
           {                                                                           root,                                                                     0}};
                                                                     e.hit[size_t(root)] = 1;
                                                                     for (size_t head = 0; head < pending.size(); ++head) {
                                                                     const auto [i, level] = pending[head];
                                                                     const auto& node = e.scene().nodes[size_t(i)];
                                                                     if ((i != root && (node.seq || node.kind != Kind::cell)) || level == depth) {
                                                                     continue;
                                                                     }
                                                                     for (int k = e.scene().fanin_offsets[size_t(i)]; k < e.scene().fanin_offsets[size_t(i) + 1]; ++k) {
                                                                     const int driver = e.scene().fanin_nodes[size_t(k)];
                                                                     if (!e.hit[size_t(driver)]) {
                                                                     e.hit[size_t(driver)] = 1;
                                                                     pending.emplace_back(driver, level + 1);
                                                                     }
                                                                     }
                                                                     }
                                                                     return true;
                                                                     }                                                                                                                                                                                                                             },
    {   "box",                                       "XL,YL,XH,YH",                                                   "centre inside a box, in um",
     [](Eval& e) {
     const auto b = numbers(e.value);
     if (b.size() != 4 || b[0] >= b[2] || b[1] >= b[3]) {
     return e.fail("box needs xl,yl,xh,yh in um");
     }
     if (!e.geometry()) {
     return false;
     }
     const double um = e.scene().dbu_per_um > 0 ? e.scene().dbu_per_um : 1;
     for (size_t i = 0; i < e.size(); ++i) {
     const double x = e.cx(i) / um, y = e.cy(i) / um;
     e.hit[i] = x >= b[0] && x <= b[2] && y >= b[1] && y <= b[3];
     }
     return true;
     }},
    {  "side",                             "north|south|east|west",                                    "nearest edge of the die (io & side:south)",
     [](Eval& e) {
     static constexpr std::string_view sides[] = {"west", "east", "south", "north"};
     const auto side = std::ranges::find(sides, std::string_view(e.value));
     if (side == std::end(sides)) {
     return e.fail("side is north, south, east or west");
     }
     if (!e.geometry()) {
     return false;
     }
     const auto& s = e.scene();
     const Box die = s.frame_die.xh > s.frame_die.xl && s.frame_die.yh > s.frame_die.yl ? s.frame_die : s.die;
     for (size_t i = 0; i < e.size(); ++i) {
     const std::array distance{e.cx(i) - die.xl, die.xh - e.cx(i), e.cy(i) - die.yl, die.yh - e.cy(i)};
     e.hit[i] = std::ranges::min_element(distance) - distance.begin() == side - sides;
     }
     return true;
     }                                                                                                                                                       },
    {  "near",                                       "INSTANCE:UM",                                   "centre within that distance of an instance",
     [](Eval& e) {
     const auto colon = e.value.rfind(':');
     const auto radius = colon == std::string::npos ? std::vector<double>{} : numbers(std::string_view(e.value).substr(colon + 1));
     const int root = colon == std::string::npos ? -1 : e.scene().node_index(e.value.substr(0, colon));
     if (root < 0 || radius.size() != 1 || radius[0] <= 0) {
     return e.fail("near needs a known instance and a distance in um (near:ram0:12.5)");
     }
     if (!e.geometry()) {
     return false;
     }
     const double r = radius[0] * (e.scene().dbu_per_um > 0 ? e.scene().dbu_per_um : 1);
     for (size_t i = 0; i < e.size(); ++i) {
     e.hit[i] = std::hypot(e.cx(i) - e.cx(size_t(root)), e.cy(i) - e.cy(size_t(root))) <= r;
     }
     return true;
     }},
};
const Selector* selector(std::string_view key) {
  const auto found = std::ranges::find_if(kSelectors, [&](const auto& row) { return key == row.key; });
  return found == std::end(kSelectors) ? nullptr : found;
}
}  // namespace

std::vector<Target_term> parse_target(std::string_view spec, std::string& error) {
  std::vector<Target_term> terms;
  std::string term;
  const auto flush = [&] {
    const auto first = term.find_first_not_of(" \t"), last = term.find_last_not_of(" \t");
    if (first == std::string::npos) {
      error = "empty target term (terms are joined by '&'; write \\& for a literal one)";
      return false;
    }
    Target_term out;
    std::string_view text = std::string_view(term).substr(first, last - first + 1);
    if (text.starts_with('!')) {
      out.negate = true;
      text.remove_prefix(1);
    }
    const auto colon = text.find(':');
    out.key = std::string(text.substr(0, colon));
    out.value = colon == std::string_view::npos ? std::string{} : std::string(text.substr(colon + 1));
    if (out.key == "selected" || out.key == "selection") {
      out.key = "sel";
    }
    if (colon == std::string_view::npos && kind_row(out.key)) {
      out.value = std::exchange(out.key, "kind");
    }
    const auto* known = selector(out.key);
    if (!known) {
      error = std::format("unknown target selector '{}' (help topic=target)", out.key);
      return false;
    }
    if (out.value.empty() != (known->value[0] == 0)) {
      error = known->value[0] ? std::format("{} needs a value: {}:{}", out.key, out.key, known->value) : std::format("{} takes no value", out.key);
      return false;
    }
    terms.push_back(std::move(out));
    term.clear();
    return true;
  };
  for (size_t i = 0; i < spec.size(); ++i) {
    if (spec[i] == '\\' && i + 1 < spec.size() && spec[i + 1] == '&') {
      term += '&';
      ++i;
    } else if (spec[i] == '&') {
      if (!flush()) {
        return {};
      }
    } else {
      term += spec[i];
    }
  }
  if (!flush()) {
    return {};
  }
  return terms;
}

std::vector<int> resolve_target(const Target_view& view, const std::vector<Target_term>& terms, std::string& error) {
  const auto& nodes = view.scene.nodes;
  Mask keep(nodes.size()), hit(nodes.size());
  for (size_t i = 0; i < nodes.size(); ++i) {
    keep[i] = nodes[i].kind != Kind::blockage && !nodes[i].exclusion;
  }
  for (const auto& term : terms) {
    const auto* known = selector(term.key);
    if (!known) {
      error = std::format("unknown target selector '{}' (help topic=target)", term.key);
      return {};
    }
    std::ranges::fill(hit, 0);
    Eval e{view, term.value, hit, error};
    if (!known->eval(e)) {
      return {};
    }
    for (size_t i = 0; i < nodes.size(); ++i) {
      keep[i] = keep[i] && (bool(hit[i]) != term.negate);
    }
  }
  std::vector<int> out;
  for (size_t i = 0; i < nodes.size(); ++i) {
    if (keep[i]) {
      out.push_back(int(i));
    }
  }
  return out;
}

bool target_group_known(std::string_view by) { return by == "src" || by == "file" || by == "hier" || by == "master" || by == "kind"; }

std::string target_group_key(const Scene& scene, int node, std::string_view by) {
  const auto& n = scene.nodes[size_t(node)];
  if (by == "master") {
    return n.master;
  }
  if (by == "kind") {
    return n.kind == Kind::io ? "io" : n.kind != Kind::cell ? "macro" : n.seq ? "reg" : "comb";
  }
  if (by == "hier") {
    const auto dot = n.name.find_first_of("./");
    return dot == std::string::npos ? std::string{} : n.name.substr(0, dot);
  }
  const auto file = base_name(scene.source_file(n));
  if (file.empty()) {
    return {};
  }
  return by == "src" && n.source_line ? std::format("{}:{}", file, n.source_line) : std::string(file);
}

std::string target_help() {
  std::string rows;
  for (const auto& row : kSelectors) {
    rows += std::format(R"({}"{}{}{}":"{}")", rows.empty() ? "" : ",", row.key, row.value[0] ? ":" : "", row.value, row.help);
  }
  return std::format(
      R"({{"syntax":"where=TARGET on a command. Terms joined by & (all must hold); !term negates; \\& is a literal &. A JSON array of instance names is a target too","examples":["src:FILE.prp:LINE","regs & hier:core.rob","path & !name:rebuffer","io & side:south"],"accepted_by":["find","highlight","select","members","try","mesh members and trial scopes as {{\"where\":...}}"],"selectors":{{{}}}}})",
      rows);
}
}  // namespace livehd::placement::gui
