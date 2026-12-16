// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "core/metadata.hpp"
#include "file_utils.hpp"
#include "graph_library_singleton.hpp"
#include "hhds/graph.hpp"
#include "lhd.hpp"
#include "node_util.hpp"
#include "prp2lnast.hpp"
#include "prp_import.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "woothash.hpp"

namespace lhd {

namespace fs = std::filesystem;

namespace {

void append_file_content(std::string& buf, const std::string& path) {
  // A missing file appends nothing: the run itself reports missing_file with a
  // proper diagnostic.
  // A graph library contains many files. Stream each into the existing
  // hash input without allocating a growing stringstream per file.
  std::ifstream input(path, std::ios::binary);
  char block[32768];
  while (input) {
    input.read(block, sizeof(block));
    buf.append(block, static_cast<size_t>(input.gcount()));
  }
}

// Hash a directory input (a design blob) deterministically: sorted relative
// paths + file bytes.
void append_dir_content(std::string& buf, const std::string& dir) {
  std::vector<std::string> rels;
  std::error_code ec;
  for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); ++it) {
    if (it->is_regular_file()) {
      rels.emplace_back(it->path().lexically_relative(dir).string());
    }
  }
  std::sort(rels.begin(), rels.end());
  for (const auto& r : rels) {
    buf += r;
    buf += '\0';
    append_file_content(buf, (fs::path(dir) / r).string());
  }
}

// Hash only the `top` slice of an hhds graph-library directory: the resolved
// top graph(s) plus every graph reachable through Sub instances — bodies AND
// IO declarations (port name/id/bits/sign live ONLY in library.txt, and lec
// pairs pins by name, so they are proof inputs; bodyless black-box stubs
// contribute their decls). A whole-design library holds every module of the
// design; a proof scoped to one subtree must not change run_id when an
// unrelated module changes. Known approximation: the hierarchical driver
// today also entity-pairs defs that are not Sub-reachable from the top (stale
// whole-design leftovers) — those are outside the slice until load_side_graphs
// itself narrows to the top cone. Returns false when the slice cannot be
// resolved (no top, not a graph library, top absent or bodyless everywhere,
// or any library error) — the caller falls back to whole-directory hashing.
bool append_lg_slice_content(std::string& buf, const std::string& dir, const std::string& top) {
  std::error_code ec;
  if (top.empty() || !fs::exists(fs::path(dir) / "library.txt", ec) || ec) {
    return false;
  }
  const auto initial_size = buf.size();
  try {
    auto& lib = livehd::Hhds_graph_library::instance(dir);

    // Resolve `top` like lec's pick(): exact full name, else the entity
    // (post-'.') name. Ambiguous entity matches hash the UNION of their
    // slices — whether ambiguity is an error stays a lec-side decision.
    std::vector<hhds::Gid> roots;
    if (auto gio = lib.find_io(top); gio) {
      roots.push_back(gio->get_gid());
    } else {
      auto entity = [](std::string_view n) {
        auto d = n.rfind('.');
        return d == std::string_view::npos ? n : n.substr(d + 1);
      };
      for (const hhds::Gid id : lib.all_io_gids()) {
        if (auto g = lib.find_io(id); g && entity(g->get_name()) == entity(top)) {
          roots.push_back(id);
        }
      }
    }
    // A top that only resolves to bodyless stubs is not this library's design
    // top (lec's pick() would reject it): whole-dir fallback, and never
    // get_graph() a bodyless gid (it asserts on dbg builds).
    const bool any_body = std::any_of(roots.begin(), roots.end(), [&lib](hhds::Gid id) { return lib.has_graph(id); });
    if (roots.empty() || !any_body) {
      return false;
    }

    // DFS over Sub targets. Materializes bodies for the slice only; fast_class
    // + subnode is a pure structure walk, so edge overflow stays deferred.
    // Bodyless decl-only gids stay in the cone (their interface hashes below).
    absl::flat_hash_set<hhds::Gid> seen(roots.begin(), roots.end());
    std::vector<hhds::Gid> stack = roots;
    std::vector<hhds::Gid> cone;
    while (!stack.empty()) {
      const hhds::Gid id = stack.back();
      stack.pop_back();
      cone.push_back(id);
      if (!lib.has_graph(id)) {
        continue;  // declared interface without a body: nothing to walk
      }
      auto g = lib.get_graph(id);
      if (!g) {
        continue;
      }
      namespace gu = livehd::graph_util;
      for (auto node : g->body().nodes()) {
        if (gu::type_op_of(node) != Ntype_op::Sub) {
          continue;
        }
        auto sio = node.get_subnode_io();
        if (!sio) {
          continue;  // target has no decl in this library (resolved elsewhere)
        }
        const hhds::Gid child = sio->get_gid();
        if (seen.insert(child).second) {
          stack.push_back(child);
        }
      }
    }

    // Append directly to the run ID input. Roll back a partial slice before the directory fallback.
    std::sort(cone.begin(), cone.end());
    buf += "lgslice";
    buf += '\0';
    for (const hhds::Gid id : cone) {
      buf += std::format("g{}", id);  // gid is the name hash: renames change the slice
      buf += '\0';
      if (auto gio = lib.find_io(id); gio) {
        auto decls = [&buf](std::string_view tag, const auto& pins) {
          for (const auto& d : pins) {
            buf += std::format("{} {} {} {} {} {}", tag, d.name, d.port_id, d.bits, d.unsign ? 1 : 0, d.loop_break ? 1 : 0);
            buf += '\0';
          }
        };
        decls("i", gio->get_input_pin_decls());
        decls("o", gio->get_output_pin_decls());
      }
      append_dir_content(buf, (fs::path(dir) / std::format("graph_{}", id)).string());
    }
    return true;
  } catch (...) {
    buf.resize(initial_size);
    return false;  // any library/load hiccup: the whole-dir hash still works
  }
}

// The on-disk Pyrope import closure of the `.prp` files in `seeds` (path, the
// bytes already read): each file's import strings come from the lexer (what
// `lhd scan` reports) and resolve with the compile driver's own
// importer-relative resolver (prp_import.hpp), to a fixpoint. A file the
// command line already names is not repeated, and every file is read once.
// Rows are (logical import name, path, bytes), sorted by name then path; only
// the name and the bytes are hashed, never the path. A file that does not lex
// contributes no imports: the compile reports it.
struct Prp_import_row {
  std::string name;
  std::string path;
  std::string bytes;
};
std::vector<Prp_import_row> prp_import_closure(const std::vector<std::pair<std::string, std::string>>& seeds) {
  livehd::prp_import::Resolver resolver;
  std::set<std::string> visited;                                    // absolute paths
  std::vector<std::pair<std::string, const std::string*>> pending;  // path, its bytes
  std::deque<Prp_import_row> found;                                 // stable: `pending` points into it
  for (const auto& [path, bytes] : seeds) {
    if (visited.insert(livehd::prp_import::abspath_of(path)).second) {
      pending.emplace_back(path, &bytes);
    }
  }
  while (!pending.empty()) {
    const auto [importer, bytes] = std::move(pending.back());
    pending.pop_back();
    // No import keyword can occur without these literal bytes. The compiler still diagnoses malformed sources.
    if (bytes->find("import") == std::string::npos) {
      continue;
    }
    std::vector<std::string> imports;
    try {
      imports = Prp2lnast::imports_for_run_id(importer, *bytes);
    } catch (...) {
      continue;
    }
    const auto dir = livehd::prp_import::dir_of(importer);
    for (const auto& raw : imports) {
      if (raw.starts_with("lg:") || raw.starts_with("ln:")) {
        continue;  // artifact imports are not source files
      }
      for (const auto& name : livehd::prp_import::candidates(raw)) {
        auto path = resolver.find(dir, name);
        if (path.empty()) {
          continue;
        }
        if (visited.insert(livehd::prp_import::abspath_of(path)).second) {
          auto content = livehd::file_utils::read_file(path);
          auto& row = found.emplace_back(Prp_import_row{name, path, content ? std::move(*content) : std::string{}});
          pending.emplace_back(row.path, &row.bytes);
        }
        break;
      }
    }
  }
  std::vector<Prp_import_row> closure(std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
  std::sort(closure.begin(), closure.end(),
            [](const Prp_import_row& x, const Prp_import_row& y) { return std::tie(x.name, x.path) < std::tie(y.name, y.path); });
  return closure;
}

// SOURCE_DATE_EPOCH (reproducible-builds.org): the only timestamp the kernel
// ever embeds. Returns empty when unset/invalid -> timestamps are omitted.
std::string source_date_epoch_iso() {
  const char* env = std::getenv("SOURCE_DATE_EPOCH");
  if (env == nullptr || *env == '\0') {
    return "";
  }
  char* end = nullptr;
  long long epoch = std::strtoll(env, &end, 10);
  if (end == nullptr || *end != '\0' || epoch < 0) {
    return "";
  }
  std::time_t t = static_cast<std::time_t>(epoch);
  std::tm tm{};
  if (gmtime_r(&t, &tm) == nullptr) {
    return "";
  }
  char buf[32];
  if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) {
    return "";
  }
  return buf;
}

// ---- pretty qor rendering ---------------------------------------------------
// A pass's structured qor payload (embed_qor_sidecar) rendered as a short
// human report per `kind` instead of the raw JSON blob. jsonl mode embeds the
// payload untouched; an unknown/unparseable kind keeps the raw dump.

std::string json_str(const rapidjson::Value& v, const char* key) {
  auto it = v.FindMember(key);
  if (it == v.MemberEnd() || !it->value.IsString()) {
    return {};
  }
  return {it->value.GetString(), it->value.GetStringLength()};
}

bool json_num(const rapidjson::Value& v, const char* key, double& out) {
  auto it = v.FindMember(key);
  if (it == v.MemberEnd() || !it->value.IsNumber()) {
    return false;
  }
  out = it->value.GetDouble();
  return true;
}

// kind:"sta" (pass.opentimer timing.json): an OpenSTA-style report per design
// — max-delay summary, the critical-path Delay/Time/Description table, and
// the worst-endpoint arrivals, each source-attributed when a src is present.
bool write_pretty_sta(const rapidjson::Value& d, bool stats) {
  auto dit = d.FindMember("designs");
  if (dit == d.MemberEnd() || !dit->value.IsArray()) {
    return false;
  }
  const std::string unit = json_str(d, "time_unit");
  for (const auto& des : dit->value.GetArray()) {
    if (!des.IsObject()) {
      continue;
    }
    std::string head = std::format("  sta: {}", json_str(des, "module"));
    if (double md = 0; json_num(des, "max_delay", md)) {
      head += std::format("  max delay {:.3f}{}{}", md, unit.empty() ? "" : " ", unit);
    }
    std::print("{}\n", head);
    if (auto it = des.FindMember("critical"); it != des.MemberEnd() && it->value.IsObject()) {
      double marked = 0, nodes = 0, margin = 0;
      if (json_num(it->value, "marked", marked) && json_num(it->value, "nodes", nodes) && json_num(it->value, "margin_percent", margin)) {
        std::print("    critical nodes: {:.0f}/{:.0f} (setup slack within {:g}% of target period)\n", marked, nodes, margin);
      }
    }
    if (auto cp = json_str(des, "critical_pin"); !cp.empty()) {
      auto src = json_str(des, "critical_src");
      std::print("    critical pin: {}{}\n", cp, src.empty() ? std::string{} : std::format("  ({})", src));
    }
    if (auto pit = des.FindMember("path"); pit != des.MemberEnd() && pit->value.IsArray() && !pit->value.Empty()) {
      const auto path = pit->value.GetArray();
      std::print("\n       Delay      Time   Description\n");
      std::print("    ------------------------------------------------------------\n");
      double last_at = 0;
      for (rapidjson::SizeType i = 0; i < path.Size(); ++i) {
        const auto& p = path[i];
        if (!p.IsObject()) {
          continue;
        }
        double at = 0;
        double delay = 0;
        json_num(p, "at", at);
        json_num(p, "delay", delay);
        last_at = at;
        auto dir = json_str(p, "dir");
        char mark = dir == "rise" ? '^' : (dir == "fall" ? 'v' : ' ');
        auto cell = json_str(p, "cell");
        auto src = json_str(p, "src");

        std::string desc = json_str(p, "pin");
        if (!cell.empty()) {
          desc += std::format(" ({})", cell);
        } else if (i == 0) {
          desc += " (in)";  // module input or a flop/memory-boundary arrival
        } else if (i + 1 == path.Size()) {
          desc += " (out)";
        }
        if (!src.empty()) {
          desc += std::format("  {}", src);
        }
        std::print("    {:>8.3f}  {:>8.3f} {} {}\n", delay, at, mark, desc);
      }
      std::print("              {:>8.3f}   data arrival time\n", last_at);
    }
    if (auto eit = des.FindMember("endpoints"); eit != des.MemberEnd() && eit->value.IsArray() && !eit->value.Empty()) {
      std::print("\n    worst endpoints:\n");
      for (const auto& e : eit->value.GetArray()) {
        if (!e.IsObject()) {
          continue;
        }
        double delay = 0;
        json_num(e, "delay", delay);
        auto src = json_str(e, "src");
        std::print("    {:>8.3f}  {}{}\n", delay, json_str(e, "pin"), src.empty() ? std::string{} : std::format("  ({})", src));
      }
    }
    if (stats) {
      if (auto cit = des.FindMember("colors"); cit != des.MemberEnd() && cit->value.IsArray()) {
        for (const auto& c : cit->value.GetArray()) {
          if (!c.IsObject()) {
            continue;
          }
          double color = 0;
          double cells = 0;
          double resynth = 0;
          json_num(c, "color", color);
          json_num(c, "cells", cells);
          json_num(c, "resynth", resynth);
          std::string line = std::format("  sta[stats]: module='{}' color={:.0f} cells={:.0f}", json_str(c, "module"), color, cells);
          if (double arrival = 0; json_num(c, "max_arrival", arrival)) {
            line += std::format(" max_arrival={:.3f}{}{}", arrival, unit.empty() ? "" : " ", unit);
            if (auto pin = json_str(c, "critical_pin"); !pin.empty()) {
              line += std::format(" critical_pin='{}'", pin);
            }
            if (auto src = json_str(c, "critical_src"); !src.empty()) {
              line += std::format(" @ {}", src);
            }
          } else {
            line += " max_arrival=n/a";
          }
          line += std::format(" resynth={:.0f}", resynth);
          std::print("{}\n", line);
        }
      }
    }
  }
  return true;
}

bool write_pretty_usyn(const rapidjson::Value& d, bool stats) {
  const auto totals = d.FindMember("totals");
  if (totals == d.MemberEnd() || !totals->value.IsObject()) {
    return false;
  }
  double regions = 0, registers = 0, endpoints = 0, cells = 0;
  json_num(totals->value, "regions", regions);
  json_num(totals->value, "register_bits", registers);
  json_num(totals->value, "eligible_endpoints", endpoints);
  json_num(totals->value, "selected_cells", cells);
  std::print("  qor: usyn '{}' ({}): {:.0f} definition region(s), {:.0f} register bits, {:.0f} endpoints, {:.0f} selected cells\n", json_str(d, "top"),
             json_str(d, "output"), regions, registers, endpoints, cells);
  if (stats) {
    if (auto rows = d.FindMember("regions"); rows != d.MemberEnd() && rows->value.IsArray()) {
      for (const auto& row : rows->value.GetArray()) {
        if (!row.IsObject()) {
          continue;
        }
        double before = 0, after = 0;
        if (auto c = row.FindMember("before"); c != row.MemberEnd() && c->value.IsObject()) {
          json_num(c->value, "total", before);
        }
        if (auto c = row.FindMember("after"); c != row.MemberEnd() && c->value.IsObject()) {
          json_num(c->value, "total", after);
        }
        std::print("  usyn[stats]: module='{}' estimated_cost={:.0f}->{:.0f}\n", json_str(row, "module"), before, after);
      }
    }
  }
  return true;
}

// kind:"technology-map" (pass.abc and pass.usyn qor.json, one shared core): the one-line summary from `total`
// (the same shape as the pass's own step-log line), then one tmap[stats] row per region under --stats.
bool write_pretty_tmap(const rapidjson::Value& d, bool stats) {
  const auto rows = d.FindMember("regions");
  if (rows == d.MemberEnd() || !rows->value.IsArray()) {
    return false;
  }
  double regions = rows->value.Size(), gates = 0, area = 0;
  auto tit = d.FindMember("total");
  const bool has_total = tit != d.MemberEnd() && tit->value.IsObject();
  std::string line;
  if (has_total) {
    const auto& t = tit->value;
    json_num(t, "regions", regions);
    json_num(t, "gates", gates);
    json_num(t, "area", area);
  }
  const auto provider = json_str(d, "provider");
  line = std::format("  qor: technology-map '{}' provider={}: {:.0f} region(s), {:.0f} gates, area {:.2f}", json_str(d, "top"),
                     provider.empty() ? std::string{"abc"} : provider, regions, gates, area);
  if (has_total) {
    const auto& t = tit->value;
    if (double md = 0; json_num(t, "max_delay", md)) {
      line += std::format(", max delay {:.2f}", md);
      std::string crit;
      if (auto r = json_str(t, "critical_region"); !r.empty()) {
        crit += std::format("region '{}'", r);
      }
      if (auto o = json_str(t, "critical_output"); !o.empty()) {
        crit += std::format("{}output '{}'", crit.empty() ? "" : " ", o);
      }
      if (auto s = json_str(t, "critical_src"); !s.empty()) {
        crit += std::format(" @ {}", s);
      }
      if (!crit.empty()) {
        line += std::format(" ({})", crit);
      }
    }
    if (double depth = 0; json_num(t, "max_region_depth", depth)) {
      line += std::format(", max region depth {:.0f}", depth);
    }
    if (double bb = 0; json_num(t, "div_blackbox", bb) && bb > 0) {
      line += std::format("  [PARTIAL: {:.0f} blackboxed div/mod cone(s) unscored]", bb);
    }
  }
  std::print("{}\n", line);
  if (stats) {
    for (const auto& r : rows->value.GetArray()) {
      if (!r.IsObject()) {
        continue;
      }
      double region_gates = 0, region_area = 0;
      json_num(r, "gates", region_gates);
      json_num(r, "area", region_area);
      std::string row = std::format("  tmap[stats]: module='{}'", json_str(r, "module"));
      // Fields only one mapper reports are printed when present.
      for (const auto* key : {"color", "input_nodes", "input_ge"}) {
        if (double v = 0; json_num(r, key, v)) {
          row += std::format(" {}={:.0f}", key, v);
        }
      }
      row += std::format(" gates={:.0f} area={:.2f}", region_gates, region_area);
      if (double depth = 0; json_num(r, "logic_depth", depth)) {
        row += std::format(" logic_depth={:.0f}", depth);
      }
      if (double delay = 0; json_num(r, "delay", delay)) {
        row += std::format(" delay={:.3f}", delay);
      } else {
        row += " delay=n/a";
      }
      if (double ms = 0; json_num(r, "ms", ms)) {
        row += std::format(" ms={:.1f}", ms);
      }
      if (double resynth = 0; json_num(r, "resynth", resynth)) {
        row += std::format(" resynth={:.0f}", resynth);
      }
      std::print("{}\n", row);
    }
  }
  return true;
}

void write_pretty_qor(const std::string& qor_json, bool stats) {
  rapidjson::Document d;
  d.Parse(qor_json.data(), qor_json.size());
  bool rendered = false;
  if (!d.HasParseError() && d.IsObject()) {
    const auto kind = json_str(d, "kind");
    if (kind == "sta") {
      rendered = write_pretty_sta(d, stats);
    } else if (kind == "abc-map") {  // a report stored by an older binary (replayed from a workdir)
      rendered = write_pretty_tmap(d, stats);
    } else if (kind == "usyn") {
      rendered = write_pretty_usyn(d, stats);
    } else if (kind == "technology-map") {
      rendered = write_pretty_tmap(d, stats);
    } else if (kind == "synth") {
      if (d.HasMember("place") && d["place"].IsObject() && d["place"].HasMember("global_route")) {
        const auto& route = d["place"]["global_route"];
        std::print("  global route {}  buffers {} ({})", json_str(route, "verdict"), json_str(route, "buffer_realization"),
                   route["inserted_buffers"].GetUint());
        if (route.HasMember("capacity")) {
          const auto& capacity = route["capacity"];
          std::print("  overflow {} tracks on {} edges  disconnected {}", capacity["overflow_tracks"].GetUint64(), capacity["overflow_edges"].GetUint64(),
                     capacity["unrouted"].GetUint64());
        }
        if (route.HasMember("power_grid_budget") && !route["power_grid_budget"].GetBool()) {
          std::print("  congestion excludes power grid");
        }
        if (route["timing_excludes_ties"].GetBool()) {
          std::print("  timing and congestion exclude {} untied loads", route["untied_loads"].GetUint64());
        }
        std::print("\n");
      }
      // Logical selection, optional mapping and optional STA have separate
      // reports. Render each just as its standalone pass would.
      rendered = true;
      if (auto u = d.FindMember("usyn"); u != d.MemberEnd() && u->value.IsObject()) {
        rendered = write_pretty_usyn(u->value, stats) && rendered;
      }
      if (auto a = d.FindMember("abc"); a != d.MemberEnd() && a->value.IsObject()) {
        rendered = write_pretty_tmap(a->value, stats) && rendered;
      }
      if (auto s = d.FindMember("sta"); s != d.MemberEnd() && s->value.IsObject()) {
        rendered = write_pretty_sta(s->value, stats) && rendered;
      }
    }
  }
  if (!rendered) {
    std::print("  qor: {}\n", qor_json);
  }
}

// --diag-fmt pretty: a short human status block on stdout instead of the JSON
// envelope. --result-json files always carry JSON; stderr already renders the
// per-diagnostic clang-style text, so this only summarizes the step result.
void write_pretty(const Options& opts, const Result& res) {
  bool color = ::isatty(STDOUT_FILENO) != 0;
  const char* good = color ? "\033[1;32m" : "";
  const char* bad = color ? "\033[1;31m" : "";
  const char* off = color ? "\033[0m" : "";

  auto plural = [](size_t n) { return n == 1 ? "" : "s"; };

  std::string head = std::format("lhd {}: {}{}{} — {} error{}, {} warning{}", res.command, res.status == "pass" ? good : bad, res.status, off, res.n_errors,
                                 plural(res.n_errors), res.n_warnings, plural(res.n_warnings));
  if (!res.run_id.empty()) {
    head += std::format("  (run {})", res.run_id);
  }
  std::print("{}\n", head);

  if (opts.verbose) {
    // Show the timings next to the steps they belong to. A phase name is the
    // BARE step name and both lists are in execution order, so walk them
    // together: for each step, take the next not-yet-shown phase of that name.
    // Phases with no recipe step of their own (lg.save, sim.hostbuild,
    // inou.prp.imports, lec.load, …) print after, so the rows always add up to
    // the same total the JSON "phases" carries — a partial view would be worse
    // than none.
    std::vector<bool> shown(res.phase_ms.size(), false);
    size_t next = 0;
    double total = 0;
    for (const auto& [name, ms] : res.phase_ms) {
      total += ms;
    }
    for (const auto& step : res.recipe_steps) {
      const std::string_view bare{step.data(), std::min(step.find(' '), step.size())};
      size_t hit = res.phase_ms.size();
      for (size_t i = next; i < res.phase_ms.size(); ++i) {
        if (!shown[i] && res.phase_ms[i].first == bare) {
          hit = i;
          break;
        }
      }
      if (hit == res.phase_ms.size()) {
        std::print("  step: {}\n", step);
      } else {
        shown[hit] = true;
        next = hit + 1;
        std::print("  step: {}  ({:.3f} ms)\n", step, res.phase_ms[hit].second);
      }
    }
    for (size_t i = 0; i < res.phase_ms.size(); ++i) {
      if (!shown[i]) {
        std::print("  phase: {}  ({:.3f} ms)\n", res.phase_ms[i].first, res.phase_ms[i].second);
      }
    }
    if (!res.phase_ms.empty()) {
      std::print("  phases: {} timed, {:.3f} ms total\n", res.phase_ms.size(), total);
    }
  }
  for (const auto& out : res.outputs) {
    std::print("  out: {}\n", out);
  }
  if (!res.scan_json.empty()) {
    std::print("  scan: {}\n", res.scan_json);
  }
  if (opts.verbose && !res.sim_tests_json.empty()) {
    std::print("  tests: {}\n", res.sim_tests_json);
  }
  if (!res.sim_debug_json.empty()) {  // --list-signals/--probe/--break-when: explicitly requested, always shown
    std::print("  debug: {}\n", res.sim_debug_json);
  }
  if (!res.sim_query_json.empty()) {  // --query: same always-shown policy — the answers ARE the output
    std::print("  query: {}\n", res.sim_query_json);
  }
  if (!res.sim_tune_note.empty()) {  // `lhd sim`: the applied tune vector, what was learned, what is next
    std::print("  sim.tune: {}\n", res.sim_tune_note);
  }
  if (!res.qor_json.empty()) {
    write_pretty_qor(res.qor_json, opts.stats);
  }
  if (opts.stats && !res.satopt_json.empty()) {
    // One row per stage that ran: state, cost, proofs and rewrites.
    rapidjson::Document d;
    d.Parse(res.satopt_json.data(), res.satopt_json.size());
    if (!d.HasParseError() && d.IsObject() && d.HasMember("stages") && d["stages"].IsObject()) {
      std::string row;
      for (const auto& st : d["stages"].GetObject()) {
        const auto& v = st.value;
        const auto state = v.HasMember("state") && v["state"].IsString() ? std::string_view{v["state"].GetString()} : "";
        if (state == "disabled" || state == "inapplicable") {
          continue;
        }
        const auto num = [&](const char* k) { return v.HasMember(k) && v[k].IsNumber() ? v[k].GetDouble() : 0.0; };
        row += std::format(" {}={}({:.1f}ms work={:.0f} queries={:.0f} proven={:.0f} applied={:.0f} skips={:.0f})", st.name.GetString(), state, num("ms"),
                           num("work"), num("queries"), num("proven"), num("applied"), num("budget_skips"));
      }
      std::print("  satopt[stats]:{}\n", row.empty() ? " nothing ran" : row);
    }
  }
  if (opts.stats) {
    // The reuse tiers and where the time went -- the rows a stats report
    // builder wants, printed in the same `<what>[stats]:` shape as the
    // per-color rows above (the JSON twin is the envelope's `incremental` and
    // `phases` members).
    if (res.compile_cache.present) {
      std::print("  incremental[stats]: compile enabled={} hits={} misses={} redone={:.1f}ms refused={} store_failed={}\n", res.compile_cache.enabled,
                 res.compile_cache.hits, res.compile_cache.misses, res.compile_cache.redone_ms, res.compile_cache.refused, res.compile_cache.store_failed);
    }
    if (res.abc_incr.present) {
      std::print("  incremental[stats]: abc enabled={} regions={} hits={} misses={} hit={:.1f}ms miss={:.1f}ms store_failed={}\n", res.abc_incr.enabled,
                 res.abc_incr.regions, res.abc_incr.hits, res.abc_incr.misses, res.abc_incr.hit_ms, res.abc_incr.miss_ms, res.abc_incr.store_failed);
    }
    if (res.sta_incr.present) {
      std::print("  incremental[stats]: sta enabled={} hits={} misses={} digestable={} lookup={:.1f}ms\n", res.sta_incr.enabled, res.sta_incr.hits,
                 res.sta_incr.misses, res.sta_incr.digestable, res.sta_incr.lookup_ms);
    }
    if (!res.phase_ms.empty()) {
      // One row, execution order, duplicates summed (a step that ran twice
      // is one number here, as the JSON consumer is told to sum it).
      std::vector<std::pair<std::string, double>> rows;
      double total = 0;
      for (const auto& [name, ms] : res.phase_ms) {
        total += ms;
        auto it = std::find_if(rows.begin(), rows.end(), [&](const auto& r) { return r.first == name; });
        if (it == rows.end()) {
          rows.emplace_back(name, ms);
        } else {
          it->second += ms;
        }
      }
      std::string line = "  phases[stats]:";
      for (const auto& [name, ms] : rows) {
        line += std::format(" {}={:.1f}ms", name, ms);
      }
      line += std::format(" total={:.1f}ms", total);
      std::print("{}\n", line);
    }
  }
  if (res.status != "pass") {
    std::print("  {}error[{}]{}: {}\n", bad, res.error_category.empty() ? res.error_class : res.error_category, off, res.error_message);
    if (!res.error_hint.empty()) {
      std::print("  help: {}\n", res.error_hint);
    }
  }
  std::fflush(stdout);
}

}  // namespace

std::string compute_run_id(const Options& opts) {
  std::string buf;
  buf += "lhd-";
  buf += kVersion;
  buf += '|';
  buf += opts.command;
  buf += ' ';
  buf += opts.language;
  buf += std::format("|top={}|reader={}|pipeline=cprop,bitwidth", opts.top, opts.reader);

  if (opts.metadata) {
    rapidjson::Document records;
    const auto text = opts.metadata->json();
    records.Parse<rapidjson::kParseFullPrecisionFlag>(text.c_str());
    std::vector<std::string> canonical;
    for (const auto& record : records.GetArray()) {
      canonical.push_back(livehd::metadata::canonical(record));
    }
    std::sort(canonical.begin(), canonical.end());
    canonical.erase(std::unique(canonical.begin(), canonical.end()), canonical.end());
    for (const auto& record : canonical) {
      buf += "|metadata:" + std::to_string(record.size()) + ":" + record;
    }
  }

  auto sets = opts.sets;
  std::sort(sets.begin(), sets.end());
  for (const auto& [k, v] : sets) {
    buf += std::format("|set:{}={}", k, v);
  }

  // Raw `--` args (verilog reader flags, e.g. `-F filelist.f`) change what gets
  // read, so they belong in the run_id. Order-significant (slang argv order).
  for (const auto& a : opts.raw_args) {
    buf += std::format("|raw:{}", a);
  }

  if (opts.command == "route") {
    buf += route_input_identity(opts);
    return std::format("{:016x}", lh::woothash64(buf.data(), buf.size(), 1021));
  }

  // Each input carries the kind and top that scope it: a lec --impl/--ref
  // lg: side is read only from its (per-side) top down, so its hash covers
  // just that slice; every other input — including --lib model libraries,
  // which the proof flattens through — is read whole and hashes whole. The
  // per-side top and the side's role are part of every impl/ref row (a
  // file-typed side proves a different obligation under a different
  // --impl-top, and swapping --impl and --ref is a different proof).
  struct Run_input {
    std::string path;
    std::string role;  // "impl"/"ref" for a lec side, "" otherwise
    std::string kind;  // impl/ref side kind: "lg" enables slice hashing
    std::string top;
  };
  std::vector<Run_input> inputs;
  for (const auto& f : opts.files) {
    inputs.push_back({f, "", "", ""});
  }
  for (const auto& in : opts.ins) {
    inputs.push_back({in.path, "", "", ""});
  }
  for (const auto& in : opts.in_dirs) {
    inputs.push_back({in.path, "", "", ""});
  }
  for (const auto& l : opts.libs) {
    inputs.push_back({l.path, "", "", ""});
  }
  if (!opts.impl_path.empty()) {
    inputs.push_back({opts.impl_path, "impl", opts.impl_kind, opts.impl_top.empty() ? opts.top : opts.impl_top});
  }
  if (!opts.ref_path.empty()) {
    inputs.push_back({opts.ref_path, "ref", opts.ref_kind, opts.ref_top.empty() ? opts.top : opts.ref_top});
  }
  std::sort(inputs.begin(), inputs.end(),
            [](const Run_input& a, const Run_input& b) { return std::tie(a.path, a.role, a.kind, a.top) < std::tie(b.path, b.role, b.kind, b.top); });

  // Hash input BYTES only (ordinal-separated), never the path strings: the
  // same sources under a different sandbox/exec-root path must produce the
  // same run_id (future_cli.md: no absolute path leaks into an artifact).
  // Each row is ordinal + role + per-side top + a mode tag (lgslice/dir/file),
  // so slice, whole-dir and file byte streams can never alias each other.
  std::vector<std::pair<std::string, std::string>> prp_seeds;  // the named .prp files and their bytes
  for (size_t idx = 0; idx < inputs.size(); ++idx) {
    const auto& [f, role, kind, eff_top] = inputs[idx];
    buf += '|';
    buf += std::format("{}", idx);
    buf += '\0';
    buf += std::format("role={}", role);
    buf += '\0';
    buf += std::format("top={}", eff_top);
    buf += '\0';
    if (fs::is_directory(f)) {
      // Slice only a true lg: side: an ln:/pyrope: DIRECTORY side may share
      // its db dir with a (stale) graph library, but lec reads the sources.
      if (kind != "lg" || !append_lg_slice_content(buf, f, eff_top)) {
        buf += "dir";
        buf += '\0';
        append_dir_content(buf, f);
      }
    } else {
      buf += "file";
      buf += '\0';
      // A missing file appends nothing: the run itself reports missing_file.
      if (auto content = livehd::file_utils::read_file(f)) {
        buf += *content;
        if (f.ends_with(".prp")) {
          prp_seeds.emplace_back(f, std::move(*content));
        }
      }
    }
  }

  // A Pyrope source reads the files its imports resolve to (transitively),
  // so their bytes are inputs of the run just like the named files.
  for (const auto& row : prp_import_closure(prp_seeds)) {
    buf += "|import";
    buf += '\0';
    buf += row.name;
    buf += '\0';
    buf += row.bytes;
  }

  return std::format("{:016x}", lh::woothash64(buf.data(), buf.size(), 1021));
}

namespace {

// The last line of a run whose lint.json (listed in the outputs) has at least one issue.
void warn_lint_findings(const Result& res) {
  for (const auto& out : res.outputs) {
    if (fs::path(out).filename() != "lint.json") {
      continue;
    }
    const auto content = livehd::file_utils::read_file(out);
    if (!content) {
      continue;
    }
    rapidjson::Document doc;
    doc.Parse(content->c_str());
    if (doc.HasParseError() || !doc.IsObject()) {
      continue;
    }
    const auto issues = doc.FindMember("issues");
    if (issues != doc.MemberEnd() && issues->value.IsArray() && !issues->value.Empty()) {
      std::print(stderr, "warning: {} has some suggestions for improving synthesis\n", out);
    }
  }
}

}  // namespace

void write_result(const Options& opts, const Result& res) {
  // tool (cat/grep/diff/tree) owns stdout (its payload IS the protocol, like
  // lsp): on success the envelope is written only to an explicit --result-json.
  // On failure it is the error report and prints as usual.
  if (opts.command == "tool" && opts.result_json.empty() && res.status == "pass") {
    return;
  }

  rapidjson::StringBuffer sb;
  rapidjson::Writer<rapidjson::StringBuffer> w(sb);

  w.StartObject();
  w.Key("schema_version");
  w.Uint(1);
  w.Key("tool");
  w.String("lhd");
  w.Key("command");
  w.String(res.command.c_str());
  w.Key("status");
  w.String(res.status.c_str());
  w.Key("run_id");
  w.String(res.run_id.c_str());
  w.Key("exit_code");
  w.Int(res.exit_code);

  if (res.synthesis_invocation.present) {
    const auto& observation = res.synthesis_invocation;
    w.Key("synthesis_invocation");
    w.StartObject();
    w.Key("scope");
    w.String("main_entry_to_result_emission");
    w.Key("wall_ms");
    w.Double(observation.wall_ms);
    w.Key("parent_peak_rss_bytes");
    if (observation.parent_peak_rss_bytes) {
      w.Uint64(observation.parent_peak_rss_bytes);
    } else {
      w.Null();
    }
    w.Key("memory_scope");
    w.String("parent_process_peak_rss");
    w.Key("process_tree_peak_bytes");
    w.Null();  // Do not add independent parent/child high-water marks.
    w.EndObject();
  }

  if (auto iso = source_date_epoch_iso(); !iso.empty()) {
    w.Key("started_at");
    w.String(iso.c_str());
    w.Key("ended_at");
    w.String(iso.c_str());
  }

  w.Key("recipe");
  w.StartArray();
  for (const auto& s : res.recipe_steps) {
    w.String(s.c_str());
  }
  w.EndArray();

  // Flow steps (lhd synth, lhd.steps): absent unless on, so the default envelope keeps its bytes.
  if (!res.steps_json.empty()) {
    w.Key("steps");
    w.RawValue(res.steps_json.c_str(), res.steps_json.size(), rapidjson::kObjectType);
  }

  // Per-phase wall clock, in execution order. ABSENT (not []) when nothing was
  // timed, so a command that records no phase keeps its old envelope byte for
  // byte. A name repeats when the step ran twice — the consumer sums.
  if (!res.phase_ms.empty()) {
    w.Key("phases");
    w.StartArray();
    // process CPU per row ("cpu_ms"), where the row's Phase_timer measured it
    std::vector<double> cpu(res.phase_ms.size(), -1);
    for (const auto& [row, cpu_ms] : res.phase_cpu_ms) {
      if (row < cpu.size()) {
        cpu[row] = cpu_ms;
      }
    }
    for (size_t row = 0; row < res.phase_ms.size(); ++row) {
      const auto& [name, ms] = res.phase_ms[row];
      w.StartObject();
      w.Key("name");
      w.String(name.c_str());
      w.Key("ms");
      // Fixed 3 decimals: rapidjson's shortest round-trip would print raw
      // steady_clock noise (41234.512000000002) into a schema that says ms.
      const auto ms_txt = std::format("{:.3f}", ms);
      w.RawValue(ms_txt.data(), ms_txt.size(), rapidjson::kNumberType);
      if (cpu[row] >= 0) {
        w.Key("cpu_ms");
        const auto cpu_txt = std::format("{:.3f}", cpu[row]);
        w.RawValue(cpu_txt.data(), cpu_txt.size(), rapidjson::kNumberType);
      }
      w.EndObject();
    }
    w.EndArray();
  }

  // Incremental-reuse telemetry, one object per tier (`lhd.incremental`). The
  // compile tier is the kernel's own; pass.abc's counters ride the embedded
  // "qor" member (its `incremental` object) and the formal verdict cache its
  // own report lines.
  if (res.compile_cache.present || res.abc_incr.present || res.sta_incr.present) {
    w.Key("incremental");
    w.StartObject();
    if (res.compile_cache.present) {
      w.Key("compile");
      w.StartObject();
      w.Key("enabled");
      w.Bool(res.compile_cache.enabled);
      w.Key("hits");
      w.Uint64(res.compile_cache.hits);
      w.Key("misses");
      w.Uint64(res.compile_cache.misses);
      w.Key("redone_ms");
      const auto redone_txt = std::format("{:.3f}", res.compile_cache.redone_ms);
      w.RawValue(redone_txt.data(), redone_txt.size(), rapidjson::kNumberType);
      w.Key("store_failed");
      w.Uint64(res.compile_cache.store_failed);
      w.Key("refused");
      w.Uint64(res.compile_cache.refused);
      w.EndObject();
    }
    if (res.abc_incr.present) {
      // Mirrors the technology-map report's own `incremental` object (qor.abc),
      // so a report builder keys on ONE member for every tier.
      w.Key("abc");
      w.StartObject();
      w.Key("enabled");
      w.Bool(res.abc_incr.enabled);
      w.Key("hits");
      w.Uint64(res.abc_incr.hits);
      w.Key("misses");
      w.Uint64(res.abc_incr.misses);
      w.Key("hit_ms");
      const auto hit_txt = std::format("{:.3f}", res.abc_incr.hit_ms);
      w.RawValue(hit_txt.data(), hit_txt.size(), rapidjson::kNumberType);
      w.Key("miss_ms");
      const auto miss_txt = std::format("{:.3f}", res.abc_incr.miss_ms);
      w.RawValue(miss_txt.data(), miss_txt.size(), rapidjson::kNumberType);
      w.Key("regions");
      w.Uint64(res.abc_incr.regions);
      w.Key("store_failed");
      w.Uint64(res.abc_incr.store_failed);
      w.EndObject();
    }
    if (res.sta_incr.present) {
      // Mirrors the sta report's own `incremental` object (qor.sta).
      w.Key("sta");
      w.StartObject();
      w.Key("enabled");
      w.Bool(res.sta_incr.enabled);
      w.Key("hits");
      w.Uint64(res.sta_incr.hits);
      w.Key("misses");
      w.Uint64(res.sta_incr.misses);
      w.Key("digestable");
      w.Bool(res.sta_incr.digestable);
      w.Key("lookup_ms");
      const auto look_txt = std::format("{:.3f}", res.sta_incr.lookup_ms);
      w.RawValue(look_txt.data(), look_txt.size(), rapidjson::kNumberType);
      w.EndObject();
    }
    w.EndObject();
  }

  if (res.lec.present) {
    // The PROOF, separate from the process `status`: a timeout exits 0 too, so
    // a consumer that reads only `status` would record it as a proof (see
    // Result::Lec_verdict).
    w.Key("lec");
    w.StartObject();
    w.Key("verdict");
    w.String(res.lec.verdict.c_str());
    if (res.lec.verdict == "tested-sampled") {
      w.Key("vectors");  // the N of TESTED-sampled(N)
      w.Uint64(res.lec.vectors);
    }
    w.Key("work_units");  // deterministic counted work (formal.work_budget = 250,000 units each)
    w.Int64(res.lec.work_units);
    if (!res.lec.effort.empty()) {
      w.Key("effort");
      w.String(res.lec.effort.c_str());
    }
    if (res.lec.sampled) {
      w.Key("sampling");
      w.StartObject();
      w.Key("effort_reached");
      w.String(res.lec.effort_reached.c_str());
      w.Key("vectors");
      w.Uint64(res.lec.sample_vectors);
      w.Key("traces");
      w.Uint64(res.lec.sample_traces);
      w.Key("partial");
      w.Uint64(res.lec.sample_partial);
      w.Key("queries");
      w.Uint64(res.lec.sample_queries);
      w.Key("capped");  // queries that hit their per-query cap
      w.Uint64(res.lec.sample_capped);
      w.Key("solve_us");
      w.Uint64(res.lec.sample_solve_us);
      w.EndObject();
    }
    if (!res.lec.solver.empty()) {
      w.Key("solver");
      w.String(res.lec.solver.c_str());
    }
    if (!res.lec.crosscheck_verdict.empty()) {
      w.Key("crosscheck");
      w.StartObject();
      w.Key("solver");
      w.String("lgyosys");
      w.Key("verdict");
      w.String(res.lec.crosscheck_verdict.c_str());
      w.Key("exit_code");
      w.Int(res.lec.crosscheck_exit_code);
      // Always explicit: a reader that sees `verdict:proven` with no `bounded`
      // key cannot tell an unbounded proof from an older lhd.
      w.Key("bounded");
      w.Bool(res.lec.crosscheck_bounded);
      if (res.lec.crosscheck_bounded) {
        w.Key("bound");
        w.Int64(res.lec.crosscheck_bound);
      }
      w.EndObject();
    }
    w.Key("bounded");
    w.Bool(res.lec.bounded);
    if (res.lec.bounded) {
      w.Key("bound");
      w.Int64(res.lec.bound);
    }
    if (res.lec.verdict == "proven-full" || res.lec.bounded) {
      const auto write_names = [&](const char* key, const std::vector<std::string>& names) {
        w.Key(key);
        w.StartArray();
        for (const auto& name : names) {
          w.String(name.c_str());
        }
        w.EndArray();
      };
      write_names("trusted_definitions", res.lec.trusted_definitions);
      write_names("ignored_memories", res.lec.ignored_memories);
    }
    if (!res.lec.unpaired_state.empty()) {
      w.Key("unpaired_state");
      w.StartArray();
      for (const auto& u : res.lec.unpaired_state) {
        w.StartObject();
        w.Key("def");
        w.String(u.def.c_str());
        w.Key("side");
        w.String(u.side.c_str());
        w.Key("name");
        w.String(u.name.c_str());
        w.Key("bits");
        w.Int64(u.bits);
        w.Key("reason");
        w.String(u.reason.c_str());
        w.EndObject();
      }
      w.EndArray();
    }
    if (!res.lec.suggested_match.empty()) {
      w.Key("suggested_match");
      w.String(res.lec.suggested_match.c_str());
    }
    if (!res.lec.induction_cex.empty()) {
      w.Key("induction_cex");
      w.String(res.lec.induction_cex.c_str());
    }
    w.EndObject();
  }

  if (res.formal.present) {
    // `lhd formal verify`'s run verdict (Result::Formal_verdict).
    w.Key("formal");
    w.StartObject();
    w.Key("verdict");
    w.String(res.formal.verdict.c_str());
    w.Key("bounded");
    w.Bool(res.formal.bounded);
    if (res.formal.bounded) {
      w.Key("bound");
      w.Int64(res.formal.bound);
    }
    w.EndObject();
  }

  w.Key("inputs");
  w.StartArray();
  for (const auto& s : res.inputs) {
    w.String(s.c_str());
  }
  w.EndArray();

  w.Key("outputs");
  w.StartArray();
  for (const auto& s : res.outputs) {
    w.String(s.c_str());
  }
  w.EndArray();

  w.Key("diagnostics_count");
  w.StartObject();
  w.Key("errors");
  w.Uint64(res.n_errors);
  w.Key("warnings");
  w.Uint64(res.n_warnings);
  w.EndObject();

  if (!res.scan_json.empty()) {
    w.Key("scan");
    w.RawValue(res.scan_json.data(), res.scan_json.size(), rapidjson::kArrayType);
  }

  if (!res.sim_tests_json.empty()) {
    w.Key("tests");
    w.RawValue(res.sim_tests_json.data(), res.sim_tests_json.size(), rapidjson::kArrayType);
  }

  if (!res.sim_debug_json.empty()) {
    w.Key("debug");
    w.RawValue(res.sim_debug_json.data(), res.sim_debug_json.size(), rapidjson::kObjectType);
  }

  if (!res.sim_query_json.empty()) {
    w.Key("query");
    w.RawValue(res.sim_query_json.data(), res.sim_query_json.size(), rapidjson::kObjectType);
  }

  // Built with a rapidjson Writer (lhd_sim_tune.cpp), never string glue: RawValue
  // does not validate, and it carries user paths and vectors.
  if (!res.sim_tune_json.empty()) {
    w.Key("sim_tune");
    w.RawValue(res.sim_tune_json.data(), res.sim_tune_json.size(), rapidjson::kObjectType);
  }

  if (!res.qor_json.empty()) {
    w.Key("qor");
    w.RawValue(res.qor_json.data(), res.qor_json.size(), rapidjson::kObjectType);
  }

  if (!res.satopt_json.empty()) {  // written by satopt::Report::json (run_satopt_step)
    w.Key("satopt");
    w.RawValue(res.satopt_json.data(), res.satopt_json.size(), rapidjson::kObjectType);
  }

  if (res.status != "pass") {
    w.Key("error");
    w.StartObject();
    w.Key("class");
    w.String(res.error_class.c_str());
    if (!res.error_category.empty()) {
      w.Key("category");
      w.String(res.error_category.c_str());
    }
    w.Key("message");
    w.String(res.error_message.c_str());
    if (!res.error_hint.empty()) {
      w.Key("hint");
      w.String(res.error_hint.c_str());
    }
    w.EndObject();
  }

  w.EndObject();

  // A declared diagnostics output must exist even when no diagnostic fired
  // (the sink creates the file lazily on first emit).
  for (const auto& e : opts.emits) {
    if (e.kind == "diagnostics" && !fs::exists(e.path)) {
      std::ofstream touch(e.path);
    }
  }

  if (opts.result_json.empty()) {
    if (opts.diag_fmt == Diag_fmt::pretty) {
      write_pretty(opts, res);
    } else {
      std::fputs(sb.GetString(), stdout);
      std::fputc('\n', stdout);
    }
  } else if (std::ofstream ofs(opts.result_json); ofs.is_open()) {
    // A --result-json file always carries the JSON envelope, whatever the
    // display mode (it is the machine record of the run).
    ofs << sb.GetString() << '\n';
  } else {
    std::fputs(sb.GetString(), stdout);
    std::fputc('\n', stdout);
  }
  std::fflush(stdout);  // the lint warning goes to stderr and must come after the report
  if (!opts.quiet) {
    warn_lint_findings(res);
  }
}

}  // namespace lhd
