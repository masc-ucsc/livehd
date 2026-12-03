//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// `lhd synth`: the one-shot synthesis flow.
//
//   compile -> optional pass.color reduce -> pass.color synth -> pass.abc -> pass.opentimer
//
// over ONE in-memory design. Reduction is experimental and disabled by default.
// The steps, including optional reduction, run by hand as
//
//   lhd compile cpu.prp --top Cpu --emit-dir lg:L --workdir W
//   lhd pass color reduce --top Cpu.Cpu lg:L --workdir W
//   lhd pass color synth --top Cpu.Cpu lg:L --workdir W
//   lhd pass abc   --top Cpu.Cpu lg:L --emit-dir lg:N --workdir W
//   lhd pass opentimer --top Cpu.Cpu lg:N cells.lib --workdir W
//
// and the manual steps stay the way to run a DIFFERENT coloring or to inspect
// the intermediates. What the fused command changes:
//
//   * --top is resolved ONCE (a bare entity name is enough) and every pass
//     gets the full internal `file.entity` name;
//   * the coloring is `synth`, always: per-(def, color) regions are what keep
//     a big design inside ABC's memory budget and what make pass.abc's
//     per-region reuse possible (`flat` fuses the design into one region by
//     construction). Other colorings are the manual steps;
//   * a user-supplied lg: input is READ-ONLY — the coloring happens on the
//     in-memory graphs (pass color alone rewrites its input in place);
//   * one Liberty (`synth.liberty`) feeds both pass.abc and pass.opentimer;
//   * --workdir is optional. With one, <workdir>/synth/ keeps the compiled
//     design (`lg/`), the mapped netlist (`net/`), `qor.json` and
//     `timing.json`, and the incremental tiers (compile cache, abc_cache/)
//     are live under the same `lhd.incremental` switch every command shares.
//     Without one, the flow runs in a scratch dir and only --emit-dir lg:/
//     verilog:/report: and the printed report survive.
//
// Reuse is a speedup, never an oracle: a warm run produces the same netlist
// as a cold one (the abc region digest is content-based, the coloring is
// seeded and deterministic).

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "attrs.hpp"
#include "coloring_info.hpp"
#include "compile_salt.hpp"
#include "core/hash_util.hpp"
#include "core/job_manager.hpp"
#include "debug_env.hpp"
#include "diag.hpp"
#include "domino_bundle.hpp"
#include "export_file.hpp"
#include "file_utils.hpp"
#include "graph_library_singleton.hpp"
#include "inou/lefdef/mapped_graph.hpp"
#include "inou/lefdef/route_store.hpp"
#include "job_manager.hpp"
#include "lhd_kernel_internal.hpp"
#include "liberty_dff.hpp"
#include "liberty_text.hpp"
#include "node_util.hpp"
#include "pass.hpp"
#include "pass/abc/abc_salt.hpp"
#include "pass/domplace/timing/domino_liberty.hpp"
#include "pass/domplace/timing/stage_timing.hpp"
#include "pass/domplace/timing/stage_timing_salt.hpp"
#include "pass/opentimer/pass_opentimer.hpp"
#include "pass/opentimer/sta_salt.hpp"
#include "pass/place/chunk_jobs.hpp"
#include "pass/place/chunk_memory.hpp"
#include "pass/place/chunk_refine.hpp"
#include "pass/place/custom_sizing.hpp"
#include "pass/place/growth_budget.hpp"
#include "pass/place/gui/gui_session.hpp"
#include "pass/place/io_timing.hpp"
#include "pass/place/macro_tracks.hpp"
#include "pass/place/pcrs/clock_census.hpp"
#include "pass/place/place.hpp"
#include "pass/place/placement_hints.hpp"
#include "pass/place/placement_technology.hpp"
#include "pass/place/preroute_host.hpp"
#include "pass/place/repair.hpp"
#include "pass/place/post_route_size.hpp"
#include "pass/place/resize_engine.hpp"
#include "pass/place/routed_rc.hpp"
#include "pass/place/steiner_topology.hpp"
#include "pass/place/technology_rc.hpp"
#include "pass/place/terminal_legalize.hpp"
#include "pass/route/route.hpp"
#include "pass/semdiff/semdiff.hpp"
#include "pass/synth/sram_macro.hpp"
#include "pass/timing/physical_rank.hpp"
#include "physical_cache.hpp"
#include "physical_salt.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "report.hpp"
#include "satopt_stages.hpp"
#include "synth_policy.hpp"
#include "woothash.hpp"

extern char** environ;

namespace lhd {

namespace {

constexpr std::string_view placement_timing_weights_class = "livehd.placement.timing_weights";

bool truthy(std::string_view v) { return !v.empty() && v != "false" && v != "0" && v != "off"; }

// Wire ledger (todo/livehd/3p-pnrflow.html, A3): the half-perimeter wire after each placement stage, measured one way
// for every stage: LEF pin shape 0 centres in each instance's orientation, ports at their DEF position. Nets with a pin
// of LEF USE CLOCK are reported apart. Statistics only, written to place/wire_ledger.json: nothing reads them back.
struct Wire_ledger_row {
  std::string stage;
  double      hpwl_um = 0, clock_hpwl_um = 0, cell_area_um2 = 0, macro_area_um2 = 0;
  double      flute_um = 0, clock_flute_um = 0;  // FLUTE's shortest tree on the same pins (HPWL where it throws)
  size_t      nets = 0, clock_nets = 0, pins = 0, cells = 0, macros = 0, flute_failures = 0;
};

Wire_ledger_row wire_ledger_row(std::string stage, const livehd::physical::Technology& tech,
                                const livehd::physical::Floorplan& fp) {
  Wire_ledger_row row;
  row.stage                                                                    = std::move(stage);
  const double                                                             dbu = fp.dbu > 0 ? double(fp.dbu) : 1000.0;
  std::unordered_map<std::string_view, const livehd::physical::Component*> components;
  std::unordered_map<std::string_view, const livehd::physical::Terminal*>  terminals;
  components.reserve(fp.components.size());
  for (const auto& c : fp.components) {
    components.emplace(std::string_view(c.name), &c);
    const auto m = tech.macros.find(c.macro);
    if (m == tech.macros.end()) {
      continue;
    }
    const double area = m->second.width * m->second.height;
    if (m->second.klass.starts_with("CORE")) {
      if (m->second.klass.find("SPACER") == std::string::npos && m->second.klass.find("WELLTAP") == std::string::npos) {
        row.cell_area_um2 += area;
        ++row.cells;
      }
    } else if (!m->second.klass.starts_with("PAD") && !m->second.klass.starts_with("COVER")) {
      row.macro_area_um2 += area;
      ++row.macros;
    }
  }
  for (const auto& t : fp.terminals) {
    terminals.emplace(std::string_view(t.name), &t);
  }
  livehd::placement::initialize_flute_tables();
  std::vector<std::pair<double, double>>           points;
  std::vector<livehd::placement::Steiner_location> locations;
  for (const auto& net : fp.nets) {
    if (net.connections.size() < 2 || (!net.use.empty() && net.use != "SIGNAL" && net.use != "CLOCK")) {
      continue;
    }
    bool   clock = net.use == "CLOCK";
    double xl = INFINITY, yl = INFINITY, xh = -INFINITY, yh = -INFINITY;
    size_t pins = 0;
    points.clear();
    for (const auto& conn : net.connections) {
      double x = 0, y = 0;
      if (std::string_view(conn.instance) == "PIN") {
        const auto t = terminals.find(std::string_view(conn.pin));
        if (t == terminals.end()) {
          continue;
        }
        x = double(t->second->x);
        y = double(t->second->y);
      } else {
        const auto c = components.find(std::string_view(conn.instance));
        if (c == components.end()) {
          continue;
        }
        const auto& comp = *c->second;
        x                = double(comp.place.x);
        y                = double(comp.place.y);
        const auto m     = tech.macros.find(comp.macro);
        if (m != tech.macros.end()) {
          const auto p = m->second.pins.find(conn.pin);
          if (p != m->second.pins.end() && !p->second.shapes.empty()) {
            const auto [ox, oy]
                = livehd::physical::oriented_center(m->second, p->second.shapes.front().rect, comp.place.orientation);
            x     += ox * dbu;
            y     += oy * dbu;
            clock  = clock || p->second.use == "CLOCK";
          }
        }
      }
      xl = std::min(xl, x);
      xh = std::max(xh, x);
      yl = std::min(yl, y);
      yh = std::max(yh, y);
      points.emplace_back(x, y);
      ++pins;
    }
    if (pins < 2) {
      continue;
    }
    const double hp                            = (xh - xl + yh - yl) / dbu;
    (clock ? row.clock_hpwl_um : row.hpwl_um) += hp;
    ++(clock ? row.clock_nets : row.nets);
    row.pins    += pins;
    double tree  = hp;
    locations.clear();
    for (const auto& [x, y] : points) {  // relative to the box, as the routers do with the grid origin
      locations.emplace_back(std::llround(x - xl), std::llround(y - yl));
    }
    try {
      const auto st  = livehd::placement::steiner_topology(locations);
      int64_t    sum = 0;
      for (const auto& [a, b] : st.edges) {
        sum += std::llabs(st.locations[a].first - st.locations[b].first)
               + std::llabs(st.locations[a].second - st.locations[b].second);
      }
      tree = double(sum) / dbu;
    } catch (const std::exception&) {
      ++row.flute_failures;
    }
    (clock ? row.clock_flute_um : row.flute_um) += tree;
  }
  return row;
}

void write_wire_ledger(const std::vector<Wire_ledger_row>& rows, const std::string& path) {
  std::ofstream out(path);
  if (!out) {
    return;
  }
  out << "{\"schema_version\":1,\"kind\":\"wire_ledger\",\"units\":\"um\",\"stages\":[";
  for (size_t i = 0; i < rows.size(); ++i) {
    const auto& r = rows[i];
    out << std::format(
        "{}\n{{\"stage\":\"{}\",\"hpwl_um\":{:.3f},\"clock_hpwl_um\":{:.3f},\"nets\":{},\"clock_nets\":{},\"pins\":{},"
        "\"cells\":{},\"cell_area_um2\":{:.3f},\"macros\":{},\"macro_area_um2\":{:.3f},\"flute_um\":{:.3f},"
        "\"clock_flute_um\":{:.3f},\"flute_failures\":{}}}",
        i ? "," : "",
        r.stage,
        r.hpwl_um,
        r.clock_hpwl_um,
        r.nets,
        r.clock_nets,
        r.pins,
        r.cells,
        r.cell_area_um2,
        r.macros,
        r.macro_area_um2,
        r.flute_um,
        r.clock_flute_um,
        r.flute_failures);
  }
  out << "\n]}\n";
}

std::string physical_descriptor(const Options& opts, const livehd::placement::Options& place_options, const std::string& top) {
  rapidjson::StringBuffer                    buffer;
  rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  w.StartArray();
  w.Uint64(kPhysicalSrcSalt);
  w.String(top.c_str());
  const std::array<std::string_view, 7> metadata_classes{"livehd.physical.power_grid",
                                                         "livehd.placement.hints",
                                                         "livehd.placement.state",
                                                         "livehd.placement.constraints",
                                                         "livehd.placement.chunk_guidance",
                                                         "livehd.placement.chunk_plan",
                                                         placement_timing_weights_class};
  w.String(place_options.metadata ? place_options.metadata->identity(metadata_classes, top).c_str() : "[]");
  w.String(opts.seed.c_str());
  w.Uint(opts.jobs);
  // Report-only stage timing reruns on every restore and never changes the
  // placement, so it is not placement identity -- unless domino sizing
  // optimizes against it: then its settings and its code salt are.
  const bool sizing = truthy(synth_set(opts, "place.domino_sizing", "false"));
  if (sizing) {
    w.Uint64(livehd::domplace::timing::kStageTimingSalt);
  }
  for (const auto& [key, value] : opts.sets) {
    if (key == "synth.pcrs.clock_report") {
      continue;  // Synthesis-only reporting is independent of placement reuse.
    }
    if (!sizing && (key == "synth.place.stage_timing" || key.starts_with("synth.place.stage_timing."))) {
      continue;
    }
    w.StartArray();
    w.String(key.c_str());
    w.String(value.c_str());
    w.EndArray();
  }
  // Experimental process-level overrides must not silently replay a different
  // physical/synthesis policy. Normal runs leave these unset.
  const std::pair<const char*, const char*> env_overrides[] = {
      {"LHD_ABC_INCR_COMPARE_ONLY", livehd::debug::env<"LHD_ABC_INCR_COMPARE_ONLY">()},
      { "LHD_ABC_INCR_NO_BLACKBOX",  livehd::debug::env<"LHD_ABC_INCR_NO_BLACKBOX">()},
      {"LHD_ABC_INCR_NO_TRAVERSAL", livehd::debug::env<"LHD_ABC_INCR_NO_TRAVERSAL">()},
      {        "LHD_RESIZE_PHASES",         livehd::debug::env<"LHD_RESIZE_PHASES">()},
      {          "OMP_NUM_THREADS",                    std::getenv("OMP_NUM_THREADS")},
  };
  for (const auto& [name, value] : env_overrides) {
    w.String(name);
    w.String(value ? value : "");
  }
  w.EndArray();
  return buffer.GetString();
}

std::string restored_io_report(const std::string& text) {
  rapidjson::Document old, out;
  old.Parse(text.c_str());
  out.SetObject();
  auto& a = out.GetAllocator();
  out.AddMember("schema", 1, a);
  if (!old.HasParseError() && old.IsObject() && old.HasMember("percent")) {
    out.AddMember("percent", rapidjson::Value(old["percent"], a), a);
  }
  for (const auto* key : {"restarts", "checked", "fired", "accepted", "rejected", "warnings"}) {
    out.AddMember(rapidjson::Value(key, a).Move(), 0, a);
  }
  out.AddMember("seconds", 0.0, a);
  out.AddMember("restarted_stage", "", a);
  out.AddMember("reused_final_state", true, a);
  std::map<std::string, const rapidjson::Value*> final;
  if (!old.HasParseError() && old.IsObject() && old.HasMember("colors") && old["colors"].IsArray()) {
    for (const auto& sample : old["colors"].GetArray()) {
      if (sample.IsObject() && sample.HasMember("module") && sample["module"].IsString() && sample.HasMember("placed")) {
        final[sample["module"].GetString()] = &sample;
      }
    }
  }
  rapidjson::Value colors(rapidjson::kArrayType);
  for (const auto& [module, sample] : final) {
    rapidjson::Value row(rapidjson::kObjectType);
    row.AddMember("module", rapidjson::Value(module.c_str(), a), a);
    row.AddMember("stage", "restored_final", a);
    row.AddMember("decision", "restored repaired netlist and boundary timing", a);
    row.AddMember("checked", false, a);
    row.AddMember("automatic", false, a);
    row.AddMember("fired", false, a);
    row.AddMember("accepted", false, a);
    row.AddMember("tightening_ps", 0.0, a);
    row.AddMember("used", rapidjson::Value((*sample)["placed"], a), a);
    row.AddMember("placed", rapidjson::Value((*sample)["placed"], a), a);
    colors.PushBack(row, a);
  }
  out.AddMember("colors", colors, a);
  rapidjson::StringBuffer                    buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  out.Accept(writer);
  return buffer.GetString();
}

namespace stage = livehd::domplace::timing;
// The stage-timing clock (2d-domplace E): synth.place.stage_timing.clock_port,
// else pass.usyn.domino_clock, else the SDC's one clock port. Period, name and
// waveform are those of the SDC clock on that port; an SDC with one clock
// whose port cannot be resolved lends its period. With several clocks and
// none (or more than one) on the port, the spec is left unresolved: a
// saved-SDC-subset SDC still times, anything else is refused at timing. The
// domino schedule is a fixed T/2, so a waveform it cannot read or a non-50%
// one is a usage error before synthesis.
stage::Clock_spec stage_timing_clock(const std::string& port, const Eprp_var::Eprp_dict& usyn_sets, const std::string& sdc,
                                     const std::string& liberty) {
  const auto        clocks = sdc.empty() ? std::vector<Sdc_clock>{} : sdc_clocks(sdc);
  stage::Clock_spec spec;
  spec.port = port;
  if (const auto it = usyn_sets.find("domino_clock"); spec.port.empty() && it != usyn_sets.end() && !it->second.empty()) {
    spec.port = it->second;
  } else if (spec.port.empty() && clocks.size() == 1 && clocks.front().port_resolved) {
    spec.port = clocks.front().port;
  }
  if (spec.port.empty()) {
    throw Lhd_error{"usage",
                    "synth.place.stage_timing needs one resolvable clock port",
                    "set synth.place.stage_timing.clock_port, or give synth.sdc one create_clock on one port"};
  }
  const Sdc_clock* match   = nullptr;
  size_t           on_port = 0;
  for (const auto& clock : clocks) {
    if (clock.port_resolved && clock.port == spec.port) {
      match = &clock;
      ++on_port;
    }
  }
  if (on_port != 1) {
    // The one clock of the SDC, on a port the scan cannot resolve, is taken
    // as the clock on `port`.
    match = clocks.size() == 1 && !clocks.front().port_resolved ? &clocks.front() : nullptr;
  }
  if (clocks.empty() || (match && !match->period)) {
    throw Lhd_error{"usage",
                    "synth.place.stage_timing needs a resolvable SDC clock period",
                    "set synth.sdc with create_clock -period"};
  }
  if (!match) {
    spec.unresolved = std::format("the SDC has {} clock{} and {} on port {}",
                                  clocks.size(),
                                  clocks.size() == 1 ? "" : "s",
                                  on_port == 0 ? "none resolves" : "several resolve",
                                  spec.port);
    return spec;
  }
  const double to_ps = liberty_sdc_units(liberty).time_ps;
  spec.name          = match->name;
  spec.period_ps     = *match->period * to_ps;
  if (match->waveform) {
    spec.waveform_ps = std::array{(*match->waveform)[0] * to_ps, (*match->waveform)[1] * to_ps};
  }
  try {
    stage::check_clock_spec(spec);
  } catch (const std::exception& error) {
    throw Lhd_error{"usage", std::string("synth.place.stage_timing: ") + error.what(), ""};
  }
  return spec;
}
// The stage timer of this run (2d-domplace E): the Liberty, the bundle's
// provisional cells, the SDC or the clock spec and the placement LEFs, built
// once for the report and every domino sizing trial. A native memory is placed
// as a virtual proxy macro (pass/place/memory_proxy.cpp) declared only in
// `<place_dir>/memory_proxies.lef`; the bit-level DEF import of a netlist that
// keeps the memory's word-valued ports needs that LEF too.
std::unique_ptr<stage::Stage_timer> make_stage_timer(const std::string& liberty, const std::string& sdc, const std::string& top,
                                                     const std::string& bundle, std::vector<std::string> lefs,
                                                     const std::string& place_dir, const stage::Clock_spec& clock,
                                                     double clock_uncertainty_ps, double output_load_ff) {
  if (const auto proxy_lef = fs::path(place_dir) / "memory_proxies.lef"; fs::is_regular_file(proxy_lef)) {
    lefs.push_back(proxy_lef.string());
  }
  stage::Stage_timer_inputs inputs;
  std::string               first_liberty;
  for (const auto path : absl::StrSplit(liberty, absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
    const auto contents = livehd::liberty::read_liberty_file(std::string(path));
    if (!contents) {
      throw Lhd_error{"io", "stage timing cannot read the Liberty", std::string(path)};
    }
    if (first_liberty.empty()) {
      first_liberty = std::string(path);
    }
    inputs.liberty += *contents;
    inputs.liberty += '\n';
  }
  if (!bundle.empty()) {
    inputs.bundle = bundle;
  }
  if (!sdc.empty()) {
    inputs.sdc = livehd::file_utils::read_file(sdc);
  }
  inputs.design               = top;
  inputs.units                = liberty_sdc_units(first_liberty);
  inputs.clock                = clock;
  inputs.clock_uncertainty_ps = clock_uncertainty_ps;
  inputs.output_load_ff       = output_load_ff;
  try {
    inputs.technology = livehd::physical::read_lef(lefs);
    return std::make_unique<stage::Stage_timer>(std::move(inputs));
  } catch (const std::exception& error) {
    throw Lhd_error{"unsupported", std::string("stage timing failed: ") + error.what(), ""};
  }
}
// The bundle's domino cells as a Liberty library next to the run's other
// artifacts (pass/domplace/timing/domino_liberty.hpp): OpenTimer reads Liberty
// only, and placement resizing, buffer repair and timing-driven placement run
// on its timing. The rail capture is written for the SDC clock `period_ps`.
std::string write_domino_liberty(const std::string& liberty, const std::string& bundle, double period_ps, const std::string& path) {
  std::string base_text;
  for (const auto file : absl::StrSplit(liberty, absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
    const auto contents = livehd::liberty::read_liberty_file(std::string(file));
    if (!contents) {
      throw Lhd_error{"io", "the domino Liberty cannot read the cell Liberty", std::string(file)};
    }
    base_text += *contents;
    base_text += '\n';
  }
  std::string why;
  const auto  view = livehd::domplace::timing::read_domino_timing(bundle, &why);
  if (!view) {
    throw Lhd_error{"internal", "pass.usyn published no usable domino timing view", why};
  }
  if (view->variants.empty()) {
    return {};  // nothing converted: no domino cell exists to time
  }
  try {
    const auto text = livehd::domplace::timing::domino_liberty(*view, livehd::liberty::timing::parse(base_text), period_ps);
    std::ofstream(path) << text;
  } catch (const std::exception& error) {
    throw Lhd_error{"unsupported",
                    std::string("domino cells cannot be timed by OpenTimer: ") + error.what(),
                    "use synth.timing=false, or fix the bundle's stage coefficients"};
  }
  return path;
}
// Bumped whenever the fast report's content changes for the same inputs: stale sta_cache records then miss.
constexpr std::string_view kFastReportSalt = "fast-report-4";

// synth.wire_rc: auto (derive from the tech LEF), `R,C` in ohm/um and fF/um (`0` = no wire), or a technology RC file
// (literal set_wire_rc / set_layer_rc data, as OpenROAD's setRC.tcl).
struct Wire_rc_setting {
  bool        automatic = true;
  double      res_ohm_um = -1, cap_ff_um = -1;  // explicit R,C (>= 0) when set
  std::string file;
};
Wire_rc_setting wire_rc_setting(const Options& opts) {
  Wire_rc_setting out;
  const auto      text = synth_set(opts, "wire_rc", "auto");
  if (text == "auto" || text.empty()) {
    return out;
  }
  out.automatic = false;
  if (text == "0") {
    out.res_ohm_um = out.cap_ff_um = 0;
    return out;
  }
  char*        end = nullptr;
  const double r   = std::strtod(text.c_str(), &end);
  if (end != text.c_str() && *end == ',') {
    const char*  cap = end + 1;
    const double c   = std::strtod(cap, &end);
    if (end == cap || *end != '\0' || !std::isfinite(r) || !std::isfinite(c) || r < 0 || c < 0) {
      throw Lhd_error{"usage", "invalid synth.wire_rc: " + text, "expected auto, nonnegative ohm/um,fF/um, 0, or an RC file"};
    }
    out.res_ohm_um = r;
    out.cap_ff_um  = c;
    return out;
  }
  check_inputs_exist({text});
  out.file = text;
  return out;
}

// The synthesis wire estimate of the timing report (no placement yet): an average wire R and C per um and a
// fanout -> length predictor. The R and C come from the tech LEF (synth.lef, else the $LHD_TECH_DIR default), else
// from the Liberty's default_wire_load model; the lengths from that model's fanout_length table, else from sky130hd's
// "Small" table expressed in placement-row heights and scaled to this technology's row. Nothing known: zero wire.
livehd::liberty::Wire_load_model synth_wire_estimate(const Options& opts, const std::string& liberty) {
  livehd::liberty::Wire_load_model wire;
  const auto                       setting = wire_rc_setting(opts);
  // The fanout -> length predictor: the Liberty default_wire_load table (its lengths; its per-length R and C are
  // not trusted -- sky130's are 74.5 ohm/um and 0.014 fF/um).
  if (const auto model = livehd::liberty::default_wire_load(liberty)) {
    wire.length_um = model->length_um;
    wire.slope_um  = model->slope_um;
  }
  if (!setting.automatic && setting.file.empty()) {
    wire.res_ohm_um = setting.res_ohm_um;
    wire.cap_ff_um  = setting.cap_ff_um;
  }
  std::string lefs = synth_set(opts, "lef", "");
  if (lefs.empty()) {
    if (const char* tech = std::getenv("LHD_TECH_DIR"); tech != nullptr && *tech != '\0') {
      const auto t = (fs::path(tech) / "../techlef/sky130_fd_sc_hd__nom.tlef").string();
      const auto c = (fs::path(tech) / "../lef/sky130_fd_sc_hd.lef").string();
      if (fs::exists(t) && fs::exists(c)) {
        lefs = t + "," + c;
      }
    }
  }
  if (!lefs.empty()) {
    try {
      std::vector<std::string> files;
      for (const auto f : absl::StrSplit(lefs, ',', absl::SkipEmpty())) {
        files.emplace_back(f);
      }
      const auto tech = livehd::physical::read_lef(files);
      if (setting.automatic || !setting.file.empty()) {
        const auto rc = livehd::placement::technology_wire_rc(tech, liberty, setting.file);
        if (rc.horizontal_c + rc.vertical_c > 0) {
          wire.cap_ff_um  = (rc.horizontal_c + rc.vertical_c) / 2;
          wire.res_ohm_um = (rc.horizontal_r + rc.vertical_r) / 2;
        }
      }
      if (wire.length_um.empty()) {
        // sky130hd "Small" (row 2.72 um): fanout -> length in rows, scaled to this technology's core row.
        double row = 0;
        for (const auto& [name, site] : tech.sites) {
          if (site.height > 0 && (row == 0 || site.height < row)) {
            row = site.height;
          }
        }
        if (row > 0) {
          constexpr double kRefRow = 2.72;
          for (const auto& [fanout, um] :
               std::map<unsigned, double>{{1, 23.2746}, {2, 32.1136}, {3, 48.4862}, {4, 64.0974}, {5, 86.2649}}) {
            wire.length_um[fanout] = um / kRefRow * row;
          }
          wire.slope_um = 8.3631 / kRefRow * row;
        }
      }
    } catch (const std::exception&) {
      // An unreadable LEF: no LEF-derived R, C or row.
    }
  }
  if (wire.cap_ff_um < 0 || wire.res_ohm_um < 0) {
    wire.cap_ff_um = wire.res_ohm_um = 0;  // auto without a tech LEF: no wire
  }
  return wire;
}

// Native stage timing of the final placed netlist: the same timer for every
// arm, with the bundle's provisional cells when the domino profile is on. A
// netlist that keeps word-valued ports is timed on its bit-level DEF import.
// Writes the stage_timing.json report and returns the timing.
stage::Stage_timing stage_timing_report(const stage::Stage_timer& timer, const hhds::Graph& graph,
                                        const livehd::physical::Parasitics* rc, const std::string& def,
                                        const std::string& report_path) {
  try {
    std::optional<livehd::physical::Floorplan> floorplan;
    if (stage::word_valued_ports(graph)) {
      floorplan = livehd::physical::read_def(def);
    }
    auto          timing = timer.evaluate(graph, rc, floorplan ? &*floorplan : nullptr, {});
    std::ofstream report(report_path);
    report << timing.json;
    report.close();
    if (!report) {
      throw Lhd_error{"io", "cannot write the stage timing report", report_path};
    }
    return timing;
  } catch (const Lhd_error&) {
    throw;
  } catch (const std::exception& error) {
    throw Lhd_error{"unsupported", std::string("stage timing failed: ") + error.what(), ""};
  }
}

double placement_number(const Options& opts, std::string_view key, std::string_view fallback) {
  const auto   text  = synth_set(opts, key, fallback);
  char*        end   = nullptr;
  const double value = std::strtod(text.c_str(), &end);
  if (end != text.c_str() + text.size() || end == text.c_str() || !std::isfinite(value)) {
    throw Lhd_error{"usage", "invalid synth." + std::string(key) + ": " + text, "expected a finite number"};
  }
  return value;
}

void set_placement_timing_weights(const Options& opts, livehd::placement::Options& out) {
  const rapidjson::Value* record = nullptr;
  if (out.metadata) {
    const auto records = out.metadata->select(placement_timing_weights_class, opts.top);
    if (records.size() > 1) {
      throw Lhd_error{"config", "multiple placement timing weight records match this design", "keep one record per design"};
    }
    if (!records.empty()) {
      record = records.front();
    }
  }
  const auto weight = [&](const char* field, std::string_view fallback) {
    const auto option = std::format("place.timing_{}", field);
    if (record && record->HasMember(field)) {
      const auto& value = (*record)[field];
      if (!value.IsNumber()) {
        throw Lhd_error{"config", std::format("placement timing weight '{}' must be numeric", field), ""};
      }
      return placement_number(opts, option, std::format("{}", value.GetDouble()));
    }
    return placement_number(opts, option, fallback);
  };
  out.timing_max_weight = weight("max_weight", "2");
  out.timing_min_weight = weight("min_weight", "0.5");
  out.timing_margin     = weight("margin", "0.2");
  out.timing_exponent   = weight("exponent", "1");
  if (out.timing_max_weight < 1 || out.timing_max_weight > livehd::placement::max_net_weight || out.timing_min_weight <= 0
      || out.timing_min_weight > 1 || out.timing_margin < 0 || out.timing_margin > 1 || out.timing_exponent <= 0 || out.timing_exponent > 8) {
    throw Lhd_error{"usage", "invalid synth.place timing/density tuning controls", "check lhd describe synth for allowed values"};
  }
}

livehd::placement::Options placement_options(const Options& opts) {
  livehd::placement::Options out;
  out.metadata = opts.metadata;
  const auto number = [&](std::string_view key, std::string_view fallback) { return placement_number(opts, key, fallback); };
  // auto -> -1 (the placer resolves it per technology), else a nonnegative number
  auto auto_number = [&](std::string_view key) {
    if (synth_set(opts, key, "auto") == "auto") {
      return -1.0;
    }
    const double value = number(key, "auto");
    if (value < 0) {
      throw Lhd_error{"usage", "invalid synth." + std::string(key), "expected auto or a nonnegative number"};
    }
    return value;
  };
  // auto -> the internal `sentinel` (0 = derive/inherit), else a positive number; the sentinel itself is refused
  // so it can never be mistaken for a real value.
  auto auto_value = [&](std::string_view key, double sentinel) {
    if (synth_set(opts, key, "auto") == "auto") {
      return sentinel;
    }
    const double value = number(key, "auto");
    if (value == sentinel) {
      throw Lhd_error{"usage", std::format("synth.{}={} is no longer the automatic value", key, value), "use auto"};
    }
    return value;
  };
  auto integer = [&](std::string_view key, std::string_view fallback) {
    const double value = number(key, fallback);
    if (value < 0 || value > 1000000 || std::floor(value) != value) {
      throw Lhd_error{"usage", "invalid synth." + std::string(key), "expected a nonnegative integer <= 1000000"};
    }
    return static_cast<int>(value);
  };
  std::string lefs = synth_set(opts, "lef", "");
  if (lefs.empty()) {
    const char* tech = std::getenv("LHD_TECH_DIR");
    if (tech == nullptr || *tech == '\0') {
      throw Lhd_error{"missing_file", "placement needs synth.lef or $LHD_TECH_DIR", "set synth.lef=tech.lef,cells.lef"};
    }
    lefs = (fs::path(tech) / "../techlef/sky130_fd_sc_hd__nom.tlef").string() + ","
           + (fs::path(tech) / "../lef/sky130_fd_sc_hd.lef").string();
  }
  size_t begin = 0;
  for (;;) {
    const auto comma = lefs.find(',', begin);
    auto       path  = lefs.substr(begin, comma == std::string::npos ? comma : comma - begin);
    if (path.empty()) {
      throw Lhd_error{"usage", "empty entry in synth.lef", "expected tech.lef,cells.lef"};
    }
    out.lefs.push_back(path);
    if (comma == std::string::npos) {
      break;
    }
    begin = comma + 1;
  }
  check_inputs_exist(out.lefs);
  out.floorplan = synth_set(opts, "place.floorplan", "");
  out.seed_file = synth_set(opts, "place.start_map", "");
  if (!out.seed_file.empty()) {
    check_inputs_exist({out.seed_file});
  }
  if (!out.floorplan.empty()) {
    check_inputs_exist({out.floorplan});
  }
  const auto mode = synth_set(opts, "place.mode", "full");
  if (mode != "full" && mode != "gp") {
    throw Lhd_error{"usage", "synth.place.mode must be full or gp", ""};
  }
  out.full                    = mode == "full";
  out.fp_timing_interval      = static_cast<int>(integer("place.fp.timing_interval", "50"));
  out.fp_timing_movement      = number("place.fp.timing_movement", "0");
  out.fp_timing_after_density = truthy(synth_set(opts, "place.fp.timing_after_density", "false"));
  out.eco_connectivity_weight = number("place.legalize.eco_connectivity_weight", "0");
  if (out.eco_connectivity_weight < 0 || out.eco_connectivity_weight > 100) {
    throw Lhd_error{"usage", "invalid ECO connectivity weight", "expected 0..100"};
  }
  out.legalize_timing_corrections = integer("place.legalize.timing_corrections", "0");
  {
    auto& anchor            = out.macro_anchor;
    anchor.enabled          = truthy(synth_set(opts, "place.macro.anchor", "false"));
    anchor.weight           = number("place.macro.anchor.weight", "0.5");
    anchor.gate             = number("place.macro.anchor.gate", "1");
    anchor.start_overflow   = number("place.macro.anchor.start_overflow", "0.3");
    anchor.refresh_interval = static_cast<int>(integer("place.macro.anchor.refresh_interval", "30"));
    anchor.ramp             = static_cast<int>(integer("place.macro.anchor.ramp", "3"));
    anchor.max_refreshes    = static_cast<int>(integer("place.macro.anchor.max_refreshes", "40"));
    anchor.final_weight     = number("place.macro.anchor.final_weight", "2");
    anchor.settle           = static_cast<int>(integer("place.macro.anchor.settle", "20"));
    anchor.swaps            = truthy(synth_set(opts, "place.macro.anchor.swaps", "false"));
    anchor.swap_tolerance   = number("place.macro.anchor.swap_tolerance", "0.05");
    anchor.swap_lock        = static_cast<int>(integer("place.macro.anchor.swap_lock", "2"));
    anchor.inflate          = number("place.macro.anchor.inflate", "0");
    anchor.swap_jump        = truthy(synth_set(opts, "place.macro.anchor.swap_jump", "true"));
    anchor.dead_space_refreshes
        = parse_macro_anchor_dead_space_refreshes(synth_set(opts, "place.macro.anchor.dead_space_refreshes", "2"));
    anchor.select            = synth_set(opts, "place.macro.anchor.select", "edge+random");
    anchor.edge_weight       = number("place.macro.anchor.edge_weight", "4");
    anchor.random_weight     = number("place.macro.anchor.random_weight", "1");
    anchor.random_fraction   = number("place.macro.anchor.random_fraction", "0.25");
    anchor.edge_gate         = truthy(synth_set(opts, "place.macro.anchor.edge_gate", "false"));
    anchor.edge_chain        = truthy(synth_set(opts, "place.macro.anchor.edge_chain", "true"));
    anchor.final_targets     = truthy(synth_set(opts, "place.macro.anchor.final_targets", "true"));
    anchor.spring_length     = number("place.macro.anchor.spring_length", "0.1");
    anchor.target_hysteresis = number("place.macro.anchor.target_hysteresis", "0.5");
    anchor.milestones        = parse_macro_anchor_milestones(synth_set(opts, "place.macro.anchor.milestones", "0.15,0.1"));
    try {
      livehd::placement::validate_macro_anchor_options(anchor);
    } catch (const std::invalid_argument& error) {
      throw Lhd_error{"usage", error.what(), ""};
    }
  }
  out.region.max_cells = integer("place.region.max_cells", "10000");
  out.mesh_variant     = integer("place.mesh_variant", "0");  // no effect (the legroute regional retry was removed)
  out.area_search      = truthy(synth_set(opts, "place.area_search", "false"));  // set by the driver's search
  out.region.merge_um  = auto_number("place.region.merge_um");
  out.region.cut       = synth_set(opts, "place.region.cut", "macro");
  livehd::placement::validate_region_options(out.region);
  out.boundarypins.enabled             = truthy(synth_set(opts, "place.region.boundarypins", "false"));
  out.boundarypins.split               = truthy(synth_set(opts, "place.region.boundarypins.split", "true"));
  out.boundarypins.order               = truthy(synth_set(opts, "place.region.boundarypins.order", "false"));
  out.boundarypins.iterations          = integer("place.region.boundarypins.iterations", "50");
  out.boundarypins.max_displacement_um = auto_number("place.region.boundarypins.max_displacement_um");
  out.boundarypins.settle_iterations   = integer("place.region.boundarypins.settle_iterations", "20");
  out.boundarypins.pitch_um            = auto_value("place.region.boundarypins.pitch_um", 0);
  out.boundarypins.align               = truthy(synth_set(opts, "place.region.pinalign", "false"));
  out.boundarypins.align_near          = number("place.region.pinalign.near", "0");
  out.boundarypins.clean_cuts          = truthy(synth_set(opts, "place.region.cleancuts", "false"));
  // with legroute the region refinement makes clean cuts (no net dipping into a region through one side with 0 or 1
  // cell there) unless set: kept from the regional flow so the placement the plan rounds start from is unchanged
  if (truthy(synth_set(opts, "place.legroute", "true")) && synth_set(opts, "place.region.cleancuts", "").empty()) {
    out.boundarypins.clean_cuts      = true;
    out.boundarypins.clean_cuts_auto = true;  // kept only when the legroute probe measures overflow
  }
  // bus order across region edges is the boundary-pin flow with ordered, spaced, fixed virtual pins
  if (truthy(synth_set(opts, "place.region.busorder", "true"))) {
    out.boundarypins.enabled = out.boundarypins.split = out.boundarypins.order = true;
  }
  livehd::placement::validate_boundary_pin_options(out.boundarypins);
  out.legroute                             = truthy(synth_set(opts, "place.legroute", "true"));
  out.legroute_options.capacity_share      = auto_number("place.legroute.capacity_share");  // -1: the placer derives it
  out.legroute_options.route_escape        = truthy(synth_set(opts, "place.legroute.route_escape", "true"));
  out.legroute_options.global_margin       = integer("place.legroute.global_margin", "8");
  out.legroute_options.pin_charge          = std::max(0.0, number("place.legroute.pin_charge", "1"));
  out.legroute_options.cell_density_limit  = std::max(0.0, number("place.legroute.cell_density_limit", "0.9"));
  if (const auto soft = synth_set(opts, "place.legroute.local_soft", "false"); soft == "keep_hard_pins") {
    out.legroute_options.local_soft = out.legroute_options.local_soft_keep_hard = true;
  } else if (soft == "true" || soft == "false") {
    out.legroute_options.local_soft = soft == "true";
  } else {
    throw Lhd_error{"usage", "place.legroute.local_soft must be false, true or keep_hard_pins", ""};
  }
  for (const auto& [key, field] : {std::pair{"place.legroute.internal_pin_limit", &out.legroute_options.internal_pin_limit},
                                   std::pair{"place.legroute.external_pin_limit", &out.legroute_options.external_pin_limit}}) {
    if (const auto v = synth_set(opts, key, "auto"); v != "auto") {
      *field = std::max(0.0, number(key, "auto"));
    }
  }
  if (const auto limit = synth_set(opts, "place.legroute.hard_pin_limit", "11"); limit == "auto") {
    out.legroute_options.hard_pin_limit = -1;
  } else {
    out.legroute_options.hard_pin_limit = std::max(0.0, number("place.legroute.hard_pin_limit", "11"));
  }
  if (const auto share = synth_set(opts, "place.legroute.maze_gate_share", "off"); share != "off") {
    out.legroute_options.maze_gate_share = std::max(0.0, number("place.legroute.maze_gate_share", "off"));
  }
  out.legroute_options.tile_rows           = std::max(1u, static_cast<unsigned>(integer("place.legroute.tile_rows", "4")));
  out.legroute_options.tile_flops          = std::max(1u, static_cast<unsigned>(integer("place.legroute.tile_flops", "2")));
  out.legroute_options.global_rounds       = static_cast<unsigned>(integer("place.legroute.global_rounds", "16"));
  out.legroute_options.global_pattern      = truthy(synth_set(opts, "place.legroute.global_pattern", "true"));
  out.legroute_options.global_astar_weight = number("place.legroute.global_astar_weight", "1");
  out.legroute_options.global_rip_window   = static_cast<unsigned>(std::min(2, integer("place.legroute.global_rip_window", "0")));
  if (const auto model = synth_set(opts, "place.legroute.capacity_model", "legacy"); model == "real") {
    out.legroute_options.pg_partial_tracks  = true;
    out.legroute_options.share_from_profile = out.legroute_options.capacity_share <= 0;  // an explicit share wins
  } else if (model != "legacy") {
    throw Lhd_error{"usage", "place.legroute.capacity_model must be legacy or real", ""};
  }
  if (const auto v = synth_set(opts, "place.legroute.real_share", "auto"); v != "auto") {
    out.legroute_options.real_share = number("place.legroute.real_share", "auto");
    if (!(out.legroute_options.real_share > 0 && out.legroute_options.real_share <= 1)) {
      throw Lhd_error{"usage", "place.legroute.real_share must be auto or in (0, 1]", ""};
    }
  }
  if (out.legroute) {
    out.placement_session = std::make_shared<livehd::placement::Placement_session>();
  }
  out.legroute_plan.local_tiles    = integer("place.legroute.plan.local_tiles", "0");
  out.legroute_plan.route_model    = synth_set(opts, "place.legroute.plan.route_model", "legacy");
  out.legroute_plan.route_interval = integer("place.legroute.plan.route_interval", "50");
  out.legroute_plan.route_net_pops = integer("place.legroute.plan.route_net_pops", "2000");
  if ((out.legroute_plan.route_model != "legacy" && out.legroute_plan.route_model != "coarse") || !out.legroute_plan.route_interval
      || !out.legroute_plan.route_net_pops) {
    throw Lhd_error{"usage", "legroute.plan route_model must be legacy or coarse with positive route budgets", ""};
  }
  out.legroute_plan.rounds             = integer("place.legroute.plan.rounds", "2");
  out.legroute_plan.iterations         = integer("place.legroute.plan.iterations", "400");
  out.legroute_plan.min_iterations     = integer("place.legroute.plan.min_iterations", "0");
  out.legroute_plan.timing_interval    = integer("place.legroute.plan.timing_interval", "0");
  out.legroute_plan.net_pops           = integer("place.legroute.plan.net_pops", "100000");
  out.legroute_plan.max_inflate        = number("place.legroute.plan.max_inflate", "1.5");
  out.legroute_plan.inflate            = synth_set(opts, "place.legroute.plan.inflate", "tile");
  if (out.legroute_plan.inflate != "pressure" && out.legroute_plan.inflate != "tile") {
    throw Lhd_error{"usage", "place.legroute.plan.inflate must be pressure or tile", ""};
  }
  out.legroute_plan.tile_min_congestion = number("place.legroute.plan.tile_min_congestion", "0.95");
  out.legroute_plan.tile_exponent       = number("place.legroute.plan.tile_exponent", "2");
  out.legroute_plan.tile_max_ratio      = number("place.legroute.plan.tile_max_ratio", "3");
  out.legroute_plan.tile_budget         = number("place.legroute.plan.tile_budget", "0.90");
  out.legroute_plan.tile_patience       = static_cast<unsigned>(integer("place.legroute.plan.tile_patience", "5"));
  out.legroute_plan.tile_budget_parts   = std::max(1u, static_cast<unsigned>(integer("place.legroute.plan.tile_budget_parts", "18")));
  out.legroute_plan.tile_rounds         = static_cast<unsigned>(integer("place.legroute.plan.tile_rounds", "30"));
  out.legroute_plan.accept_hpwl         = number("place.legroute.plan.accept_hpwl", "0");
  out.legroute_plan.tile_cell_max       = number("place.legroute.plan.tile_cell_max", "16");
  out.legroute_plan.local_rounds        = static_cast<unsigned>(integer("place.legroute.plan.local_rounds", "0"));
  out.legroute_plan.accept_hpwl_fits    = truthy(synth_set(opts, "place.legroute.plan.accept_hpwl_fits", "false"));
  out.legroute_plan.local_select        = truthy(synth_set(opts, "place.legroute.plan.local_select", "false"));
  if (!std::isfinite(out.legroute_plan.accept_hpwl) || out.legroute_plan.accept_hpwl < 0
      || (out.legroute_plan.accept_hpwl > 0 && out.legroute_plan.accept_hpwl < 1) || !std::isfinite(out.legroute_plan.tile_cell_max)
      || out.legroute_plan.tile_cell_max < 0 || (out.legroute_plan.tile_cell_max > 0 && out.legroute_plan.tile_cell_max < 1)) {
    throw Lhd_error{"usage", "legroute.plan.accept_hpwl and tile_cell_max expect 0 (off) or a ratio >= 1", ""};
  }
  if (synth_set(opts, "place.legroute.plan.max_degradation_ps", "off") == "off") {
    out.legroute_plan.max_degradation_ps = -1;
  } else {
    out.legroute_plan.max_degradation_ps = number("place.legroute.plan.max_degradation_ps", "off");
    if (out.legroute_plan.max_degradation_ps < 0) {
      throw Lhd_error{"usage", "invalid synth.place.legroute.plan.max_degradation_ps", "expected off or a nonnegative number"};
    }
  }
  if (!std::isfinite(out.legroute_plan.max_degradation_ps)
      || (out.legroute_plan.max_degradation_ps < 0 && out.legroute_plan.max_degradation_ps != -1)) {
    throw Lhd_error{"usage", "legroute.plan.max_degradation_ps must be -1 (disabled) or finite and nonnegative", ""};
  }
  if (out.legroute
      && (!out.legroute_plan.rounds || !out.legroute_plan.iterations
          || out.legroute_plan.min_iterations > out.legroute_plan.iterations || !out.legroute_plan.net_pops
          || !std::isfinite(out.legroute_plan.max_inflate) || out.legroute_plan.max_inflate <= 1)) {
    throw Lhd_error{"usage", "legroute requires positive plan budgets (rounds, iterations, net_pops) and plan.max_inflate > 1", ""};
  }
  try {
    auto checked = out.legroute_options;
    if (checked.capacity_share < 0) {
      checked.capacity_share = 1;  // auto: derived from the route layer adjustment by the placer
    }
    livehd::placement::validate_legroute_options(checked);
  } catch (const std::invalid_argument& error) {
    throw Lhd_error{"usage", error.what(), ""};
  }
  auto& terminal                  = out.terminal_legalize_options;
  terminal.max_density = number("place.legalize.bin.max_density", "0.8");
  if (const auto grid = synth_set(opts, "place.legalize.bin.grid", "route"); grid != "route") {
    out.legalize_bins = integer("place.legalize.bin.grid", grid);
    if (out.legalize_bins < 1 || out.legalize_bins > 1024) {
      throw Lhd_error{"usage", "invalid synth.place.legalize.bin.grid", "expected route or 1..1024 bins per axis"};
    }
  }
  terminal.critical_fraction      = number("place.legalize.critical_fraction", "0.1");
  terminal.local_pair_fraction    = number("place.legalize.local_pair_fraction", "0.5");
  terminal.padding_sites          = integer("place.legalize.padding_sites", "1");
  terminal.remainder_wire_weight  = number("place.legalize.remainder_wire_weight", "4");
  terminal.padding_max_extra_rows = integer("place.legalize.padding_max_extra_rows", "0");
  terminal.critical_padding_sites = integer("place.legalize.critical_padding_sites", "0");
  terminal.pin_density            = number("place.legalize.pin_density", "0");
  terminal.pin_padding_max        = integer("place.legalize.pin_padding_max", "3");
  terminal.pin_padding_rows       = integer("place.legalize.pin_padding_rows", "4");
  terminal.pin_footprint          = number("place.legalize.pin_footprint", "0");
  terminal.pin_padding_critical   = truthy(synth_set(opts, "place.legalize.pin_padding_critical", "false"));
  if (!(terminal.pin_density >= 0) || !(terminal.pin_footprint >= 0) || terminal.pin_padding_max > 16) {
    throw Lhd_error{"usage",
                    "invalid synth.place.legalize.pin_density, pin_footprint or pin_padding_max",
                    "expected pins per um2 >= 0 and at most 16 sites"};
  }
  terminal.critical_fanin_depth   = integer("place.legalize.critical_fanin_depth", "0");
  terminal.joint_minimize_total   = truthy(synth_set(opts, "place.legalize.joint_minimize_total", "true"));
  terminal.candidates             = integer("place.legalize.candidates", "12");
  terminal.pair_move_sites        = integer("place.legalize.pair_move_sites", "4");
  terminal.pair_move_rows         = integer("place.legalize.pair_move_rows", "1");
  terminal.critical_pair_limit    = integer("place.legalize.critical_pair_limit", "256");
  terminal.local_pair_limit       = integer("place.legalize.local_pair_limit", "0");
  if (out.legalize_timing_corrections > 2) {
    throw Lhd_error{"usage", "timing corrections expect 0..2", ""};
  }
  out.legalize_timing_strength  = number("place.legalize.timing_strength", "0");
  out.legalize_timing_threshold = number("place.legalize.timing_threshold", "0");
  if (out.legalize_timing_strength < 0 || out.legalize_timing_strength > 99 || out.legalize_timing_threshold < 0
      || out.legalize_timing_threshold > 1) {
    throw Lhd_error{"usage", "invalid timing legalization controls", "strength: 0..99, threshold: 0..1"};
  }
  out.timing_spread_weight   = number("place.timing_spread_weight", "0");
  out.macro_timing_interval  = static_cast<int>(integer("place.macro.timing_interval", "50"));
  out.timing_smoothing       = number("place.timing_smoothing", "0.5");
  out.fp_timing_max_updates  = integer("place.fp.timing_max_updates", "10");
  out.stop_overflow          = number("place.stop_overflow", "0.1");
  out.initial_density_weight = number("place.initial_density_weight", "0.01");
  out.seed                   = static_cast<uint32_t>(integer("place.gp_seed", "1000"));
  if (out.timing_smoothing < 0 || out.timing_smoothing > 1 || out.fp_timing_max_updates < 2 || out.stop_overflow < 0
      || out.stop_overflow > 1 || out.initial_density_weight <= 0 || out.macro_timing_interval < 0
      || out.timing_spread_weight < 0 || out.timing_spread_weight > 1) {
    throw Lhd_error{"usage", "invalid synth.place timing/density tuning controls", "check lhd describe synth for allowed values"};
  }
  out.snapshots = truthy(synth_set(opts, "place.snapshots", "false"));
  out.cohesion  = number("place.cohesion", "0");
  if (out.cohesion < 0) {
    throw Lhd_error{"usage", "synth.place.cohesion must be nonnegative", ""};
  }
  out.centroid_strength = number("place.centroid_strength", "0.1");
  if (!std::isfinite(out.centroid_strength) || out.centroid_strength < 0) {
    throw Lhd_error{"usage", "synth.place.centroid_strength must be nonnegative", ""};
  }
  out.utilization         = number("place.utilization", "0.30");
  out.requested_utilization  = out.utilization;
  out.allow_increase_area = truthy(synth_set(opts, "place.allow_increase_area", "true"));
  out.area_restarts       = integer("place.area_restarts", "12");
  out.legroute_area_restarts = integer("place.legroute.area_restarts", "1");
  out.legroute_continue_on_failure = truthy(synth_set(opts, "place.legroute.continue_on_failure", "false"));
  out.legroute_short_demand  = number("place.legroute.short_demand", "0.85");
  out.legroute_short_edges   = number("place.legroute.short_edges", "0.05");
  if (!(out.legroute_short_demand > 0) || !(out.legroute_short_edges > 0) || !std::isfinite(out.legroute_short_demand)
      || !std::isfinite(out.legroute_short_edges)) {
    throw Lhd_error{"usage", "synth.place.legroute.short_demand and short_edges must be positive", ""};
  }
  out.area_step           = number("place.area_step", "0.92");
  if (!(out.area_step > 0 && out.area_step < 1)) {
    throw Lhd_error{"usage", "synth.place.area_step must be in (0, 1)", ""};
  }
  {
    const auto area = synth_set(opts, "place.area", "fixed");
    if (area != "fixed" && area != "auto") {
      throw Lhd_error{"usage", "synth.place.area must be fixed or auto", ""};
    }
    auto& fit           = out.area_fit;
    fit.enabled         = area == "auto";
    fit.min_fraction    = number("place.area.min_fraction", "0.5");
    fit.max_utilization = number("place.area.max_utilization", "0.9");
    fit.tolerance       = number("place.area.tolerance", "0.03");
    fit.probes          = static_cast<unsigned>(integer("place.area.probes", "4"));
    fit.overflow_slack  = number("place.area.overflow_slack", "0.05");
    fit.overflow_floor  = number("place.area.overflow_floor", "0.001");
    fit.anchor          = synth_set(opts, "place.area.anchor", "io");
    fit.oracle          = synth_set(opts, "place.area.oracle", "legroute");
    try {
      livehd::placement::validate_area_fit_options(fit);
    } catch (const std::invalid_argument& e) {
      throw Lhd_error{"usage", std::string("synth.") + e.what(), ""};
    }
  }
  out.aspect = number("place.aspect", "1");
  if (const auto margin = synth_set(opts, "place.core_margin", "auto"); margin != "auto") {
    out.core_margin = number("place.core_margin", "auto");
    if (!(out.core_margin >= 0)) {
      throw Lhd_error{"usage", "invalid synth.place.core_margin: " + margin, "expected auto or microns >= 0"};
    }
  }
  for (const auto& [key, frame] : {
           std::pair<const char*, std::vector<double>*>{ "place.die",  &out.die},
           std::pair<const char*, std::vector<double>*>{"place.core", &out.core}
  }) {
    const auto text = synth_set(opts, key, "");
    if (text.empty()) {
      continue;
    }
    std::string spaced = text;
    std::replace(spaced.begin(), spaced.end(), ',', ' ');
    std::istringstream words(spaced);
    for (std::string word; words >> word;) {
      char*        end   = nullptr;
      const double value = std::strtod(word.c_str(), &end);
      if (end != word.c_str() + word.size() || !std::isfinite(value)) {
        throw Lhd_error{"usage", "invalid synth." + std::string(key) + ": " + text, "expected xl,yl,xh,yh in microns"};
      }
      frame->push_back(value);
    }
    if (frame->size() != 4 || (*frame)[2] <= (*frame)[0] || (*frame)[3] <= (*frame)[1] || (*frame)[0] < 0 || (*frame)[1] < 0) {
      throw Lhd_error{"usage",
                      "invalid synth." + std::string(key) + ": " + text,
                      "expected xl,yl,xh,yh in microns with xh>xl, yh>yl"};
    }
  }
  if (!out.floorplan.empty() && (!out.die.empty() || !out.core.empty())) {
    throw Lhd_error{"usage", "synth.place.die/core cannot be combined with synth.place.floorplan", "supply one frame source"};
  }
  // nested placement calls (repair, timing trials) start from a previous frame: the user's frame decides core growth
  out.generated_core = out.floorplan.empty() && out.die.empty() && out.core.empty();
  if (out.area_fit.enabled && out.floorplan.empty()) {
    std::fprintf(stderr,
                 "lhd synth: synth.place.area=auto applies to an imported synth.place.floorplan; %s\n",
                 out.generated_core ? "a generated core is sized by synth.place.utilization (0: the routability search)"
                                    : "synth.place.die/core frames place in the whole core");
  }
  out.density = number("place.density", "0.5");
  // utilization 0: the driver searches for the core by bisection (synth_command); this run is its first point
  if (out.utilization <= 0) {
    if (!out.legroute || !out.allow_increase_area || !out.generated_core) {
      throw Lhd_error{"usage",
                      "synth.place.utilization=0 searches for the core: it needs synth.place.legroute=true, "
                      "synth.place.allow_increase_area=true and a generated core",
                      "set a utilization in (0,1) or enable legroute"};
    }
    out.area_search = true;
    out.utilization = number("place.area_search.start", "0.8");
    out.requested_utilization = out.utilization;
    out.density     = placement_search_density(out.utilization, terminal.max_density);
  } else if (out.density <= 0) {
    out.density
        = out.legroute ? placement_search_density(out.utilization, terminal.max_density) : std::min(1.0, out.utilization + .05);
  }
  out.iterations            = integer("place.iterations", "1500");
  out.min_iterations        = integer("place.min_iterations", "40");
  out.post_density_factor   = number("place.post_density_factor", "4");
  out.convergence_tolerance = number("place.convergence_tolerance", "0.01");
  out.detailed_iterations   = integer("place.detailed_iterations", "2");
  out.macro_detailed_place  = truthy(synth_set(opts, "place.macro.detailed", "true"));
  out.macro_legalize_cells  = truthy(synth_set(opts, "place.macro.legalize_cells", "true"));
  out.handoff_taps          = truthy(synth_set(opts, "place.handoff.taps", "false"));
  out.pg                    = synth_set(opts, "place.pg", "none");
  if (!synth_set(opts, "place.pg.channel.max_ir_drop", "").empty()) {
    out.pg_channel_max_ir_drop_v = number("place.pg.channel.max_ir_drop", "");
    if (*out.pg_channel_max_ir_drop_v < 0) {
      throw Lhd_error{"usage", "synth.place.pg.channel.max_ir_drop must be nonnegative", "units are volts"};
    }
  }
  try {
    out.pg_channels                   = livehd::placement::parse_pg_channels(synth_set(opts, "place.pg.channel.patches", ""));
    // Routing needs a result: a macro whose own supply pins overlap in its LEF is an input defect to warn about.
    out.pg_tolerate_macro_pin_overlap = truthy(synth_set(opts, "place.pg.macro_pin_overlap", truthy(synth_set(opts, "route", "false")) ? "true" : "false"));
  } catch (const std::invalid_argument& e) {
    throw Lhd_error{"usage", std::string("invalid synth.place.pg.channel.patches: ") + e.what(), ""};
  }
  out.preroute.enabled         = truthy(synth_set(opts, "place.preroute", "false"));
  out.retain_preroute_design   = out.preroute.enabled;
  out.preroute.setup_margin_ps = auto_number("place.preroute.setup_margin");
  out.preroute.hold_margin_ps  = auto_number("place.preroute.hold_margin");
  out.preroute.nominal_slew_ps = auto_number("place.preroute.nominal_slew");
  out.preroute.hold_buffer     = synth_set(opts, "place.preroute.hold_buffer", "auto");
  out.preroute.budget_ms       = integer("place.preroute.budget_ms", "10");
  out.preroute.stage_budget_ms = integer("place.preroute.stage_budget_ms", "10000");
  out.preroute.bins            = integer("place.preroute.bins", "64");
  out.preroute.max_rows        = integer("place.preroute.max_rows", "0");
  out.preroute.max_sites       = integer("place.preroute.max_sites", "0");
  if (out.preroute.max_rows < 0 || out.preroute.max_sites < 0) {
    throw Lhd_error{"usage", "invalid pre-route span cap", "max_rows and max_sites must be nonnegative; 0 is unlimited"};
  }
  out.preroute.capacity_fraction = number("place.preroute.capacity", "0.30");
  if (out.preroute.capacity_fraction < 0 || out.preroute.capacity_fraction > 1) {
    throw Lhd_error{"usage", "invalid synth.place.preroute.capacity", "expected a fraction in 0..1"};
  }
  out.final_independent_timing = truthy(synth_set(opts, "place.final.independent_timing", "false"));
  out.final_timing_start       = integer("place.final.timing_start", "200");
  out.final_timing_schedule    = synth_set(opts, "place.final.timing_schedule", "fixed");
  {
    out.timing_milestones.clear();
    const auto text = synth_set(opts, "place.timing_milestones", "0.5,0.3,0.2,0.1");
    for (size_t at = 0; at < text.size();) {
      const auto end = std::min(text.find(',', at), text.size());
      const auto one = text.substr(at, end - at);
      double     m   = 0;
      try {
        m = std::stod(one);
      } catch (const std::exception&) {
        throw Lhd_error{"usage", std::format("place.timing_milestones: '{}' is not a number", one), "a descending list in (0,1]"};
      }
      if (m <= 0 || m > 1 || (!out.timing_milestones.empty() && m >= out.timing_milestones.back())) {
        throw Lhd_error{"usage", "place.timing_milestones must descend within (0,1]", "e.g. 0.5,0.3,0.2,0.1"};
      }
      out.timing_milestones.push_back(m);
      at = end + 1;
    }
  }
  if (out.final_timing_schedule != "fixed" && out.final_timing_schedule != "late") {
    throw Lhd_error{"usage", "synth.place.final.timing_schedule expects fixed or late", ""};
  }
  if (out.final_timing_start < 0) {
    throw Lhd_error{"usage", "synth.place.final.timing_start must be nonnegative", "use a GP iteration count"};
  }
  out.satlegalize       = truthy(synth_set(opts, "place.satlegalize", "false"));
  out.satlegalize_route = truthy(synth_set(opts, "place.satlegalize.route", "false"));
  if (out.satlegalize_route && !out.satlegalize) {
    throw Lhd_error{"usage", "synth.place.satlegalize.route requires synth.place.satlegalize", ""};
  }
  out.satlegalize_pg_after = truthy(synth_set(opts, "place.satlegalize.route.pg_after", "false"));
  if (out.satlegalize_pg_after && !out.satlegalize_route) {
    throw Lhd_error{"usage", "synth.place.satlegalize.route.pg_after requires synth.place.satlegalize.route", ""};
  }
  out.satlegalize_route_vias = truthy(synth_set(opts, "place.satlegalize.route.vias", "false"));
  if (out.satlegalize_route_vias && !out.satlegalize_route) {
    throw Lhd_error{"usage", "synth.place.satlegalize.route.vias requires synth.place.satlegalize.route", ""};
  }
  out.satlegalize_route_critical_fraction = number("place.satlegalize.route.critical_fraction", "0.10");
  if (!std::isfinite(out.satlegalize_route_critical_fraction) || out.satlegalize_route_critical_fraction < 0
      || out.satlegalize_route_critical_fraction > 1) {
    throw Lhd_error{"usage", "invalid synth.place.satlegalize.route.critical_fraction", "expected a fraction in 0..1"};
  }
  out.preroute.enabled       |= out.satlegalize_route;
  out.retain_preroute_design |= out.satlegalize_route;
  auto& sat                   = out.satlegalize_options;
  sat.backend                 = synth_set(opts, "place.satlegalize.backend", "cadical");
  sat.encoding                = synth_set(opts, "place.satlegalize.encoding", "candidate");
  if ((sat.backend != "cadical" && sat.backend != "cms-cnf" && sat.backend != "cms-xor")
      || (sat.encoding != "candidate" && sat.encoding != "binary")) {
    throw Lhd_error{"usage",
                    "invalid synth.place.satlegalize backend or encoding",
                    "expected cadical|cms-cnf|cms-xor and candidate|binary"};
  }
  const auto sat_limit = [&](const char* key, const char* fallback, int maximum, bool zero = false) {
    // Not integer(): its 1e6 cap would hide the larger conflicts budget.
    const double value = number(key, fallback);
    if (value < (zero ? 0 : 1) || value > maximum || std::floor(value) != value) {
      throw Lhd_error{"usage", std::string("invalid synth.") + key, "SAT budget out of range"};
    }
    return static_cast<unsigned>(value);
  };
  sat.max_cells            = sat_limit("place.satlegalize.max_cells", "24", 65536);
  sat.max_candidates       = sat_limit("place.satlegalize.max_candidates", "12", 128);
  sat.max_windows          = sat_limit("place.satlegalize.max_windows", "8", 1024);
  sat.max_pairs            = sat_limit("place.satlegalize.max_pairs", "32", 1024);
  sat.max_pairs_per_window = sat_limit("place.satlegalize.max_pairs_per_window", "0", 1024, true);
  sat.check_packing        = truthy(synth_set(opts, "place.satlegalize.check_packing", "false"));
  sat.max_moved_cells      = sat_limit("place.satlegalize.max_moved_cells", "0", 128, true);
  sat.move_sites           = sat_limit("place.satlegalize.move_sites", "4", 128, true);
  sat.move_rows            = sat_limit("place.satlegalize.move_rows", "1", 16, true);
  const auto sat_grid      = synth_set(opts, "place.satlegalize.bin.grid", "none");
  if (sat_grid != "none" && sat_grid != "route") {
    throw Lhd_error{"usage", "invalid synth.place.satlegalize.bin.grid: " + sat_grid, "expected none or route"};
  }
  sat.route_grid       = sat_grid == "route";
  sat.route_guidance   = truthy(synth_set(opts, "place.satlegalize.route_guidance", "true"));
  sat.route_peak_floor = number("place.satlegalize.route_peak_floor", "0");
  if (!std::isfinite(sat.route_peak_floor) || sat.route_peak_floor < 0 || sat.route_peak_floor > 1) {
    throw Lhd_error{"usage", "invalid synth.place.satlegalize.route_peak_floor", "expected 0..1"};
  }
  sat.spill_neighbors       = truthy(synth_set(opts, "place.satlegalize.spill_neighbors", "false"));
  sat.spill_slack_margin_ps = number("place.satlegalize.spill_slack_margin_ps", "0");
  if (!std::isfinite(sat.spill_slack_margin_ps) || sat.spill_slack_margin_ps < 0) {
    throw Lhd_error{"usage", "invalid synth.place.satlegalize.spill_slack_margin_ps", "expected a finite nonnegative margin in ps"};
  }
  sat.conflicts       = sat_limit("place.satlegalize.conflicts", "10000", 1000000000);
  sat.milliseconds    = sat_limit("place.satlegalize.milliseconds", "50", 60000);
  sat.skip_conflicts  = truthy(synth_set(opts, "place.satlegalize.skip_conflicts", "true"));
  sat.boundary_growth = number("place.satlegalize.boundary_growth", "0.05");
  if (sat.boundary_growth < 0 || sat.boundary_growth > 1) {
    throw Lhd_error{"usage", "invalid synth.place.satlegalize.boundary_growth", "expected 0..1"};
  }

  out.density_upper_bound        = truthy(synth_set(opts, "place.density_upper_bound", "false"));
  out.fixed_macro_overlap_weight = number("place.fixed_macro_overlap", "0");
  if (out.min_iterations < 0 || out.post_density_factor < 0 || out.post_density_factor > 100 || out.convergence_tolerance < 0
      || out.convergence_tolerance > 1 || out.detailed_iterations < 1 || out.detailed_iterations > 100
      || out.fixed_macro_overlap_weight < 0) {
    throw Lhd_error{"usage", "invalid synth.place cell-placement controls", ""};
  }
  // place.macro=h2d is the native hierarchical macro algorithm: the movable-macro GP controls (pin adjustment, alignment,
  // snapping) and the native repulsion experiment controls (macro/density scaling, routability, IO and schedule
  // iterations, overlap, jitter) belong to the plain flow, so under h2d they default off. Turning one on explicitly is
  // still an error (the placement says which one conflicts).
  const bool h2d_macro    = synth_set(opts, "place.macro", "none") == "h2d";
  const auto plain        = [&](const char* on) { return h2d_macro ? "false" : on; };
  out.bins                = integer("place.grid.density", "64");
  const auto density_mode = synth_set(opts, "place.grid.density_mode", "auto");
  if (density_mode != "fixed" && density_mode != "dynamic" && density_mode != "macro" && density_mode != "auto") {
    throw Lhd_error{"usage", "invalid synth.place.grid.density_mode: " + density_mode, "expected auto, fixed, dynamic or macro"};
  }
  out.dynamic_bins   = density_mode == "dynamic";
  out.auto_bins      = density_mode == "auto";
  out.automatic_bins = density_mode == "macro";
  if (const auto route = synth_set(opts, "place.grid.route", "inherit"); route != "inherit") {
    out.route_bins = integer("place.grid.route", route);
    if (out.route_bins < 2 || out.route_bins > 1024) {
      throw Lhd_error{"usage", "invalid synth.place.grid.route", "expected inherit or 2..1024 bins per axis"};
    }
  }
  out.macro_fill_cell_space       = truthy(synth_set(opts, "place.macro.fill_cell_space", "false"));
  out.macro_filler_fraction       = auto_value("place.macro.filler_fraction", 0);
  out.virtual_fillers             = truthy(synth_set(opts, "place.virtual_fillers", "true"));
  out.virtual_filler_max_count    = integer("place.virtual_filler_max_count", "0");
  out.virtual_filler_fraction     = number("place.virtual_filler_fraction", "1");
  out.virtual_filler_cell_scale   = number("place.virtual_filler_cell_scale", "2");
  out.virtual_filler_bin_fraction = number("place.virtual_filler_bin_fraction", "0.25");
  out.bin_max                     = integer("place.grid.density_max", "512");
  out.local_density_weight        = number("place.local_density_weight", "0");
  out.local_density_target        = auto_number("place.local_density_target");
  out.local_density_bins          = integer("place.grid.local", "512");
  out.local_density_range         = number("place.local_density_range", "4");
  out.local_density_reach         = number("place.local_density_reach", "1.5");
  out.cell_repulsion_weight       = number("place.cell_repulsion_weight", "1");
  out.cell_repulsion_reach        = number("place.cell_repulsion_reach", "1.5");
  out.cell_repulsion_start        = static_cast<int>(integer("place.cell_repulsion_start", "100"));
  out.local_density_jitter        = number("place.local_density_jitter", "0.01");
  out.macro_cell_density_weight   = number("place.macro.cell_density_weight", "0");
  out.macro_cell_density_reach    = number("place.macro.cell_density_reach", "2");
  out.macro_density_pull_weight   = number("place.macro.density_pull_weight", "0");
  out.macro_density_pull_range    = number("place.macro.density_pull_range", "4");
  out.scale_macro_density         = truthy(synth_set(opts, "place.scale_macro_density", plain("true")));
  out.exact_macro_density         = truthy(synth_set(opts, "place.exact_macro_density", plain("true")));
  out.adaptive_density            = truthy(synth_set(opts, "place.adaptive_density", plain("true")));
  const auto unknown_const        = synth_set(opts, "place.unknown_const", "error");
  if (unknown_const != "error" && unknown_const != "zero") {
    throw Lhd_error{"usage", "synth.place.unknown_const must be error or zero", ""};
  }
  out.unknown_const_zero     = unknown_const == "zero";
  out.preserve_imported_ties = truthy(synth_set(opts, "place.preserve_imported_ties", "false"));
  out.routability            = truthy(synth_set(opts, "place.routability", plain("true")));
  out.route_model            = synth_set(opts, "place.route.model", "rsmt");
  out.route_degree           = integer("place.route.degree", "40");
  out.route_accuracy         = integer("place.route.accuracy", "3");
  out.route_pin_capacity     = auto_number("place.route.pin_capacity");
  out.tile_spread            = truthy(synth_set(opts, "place.tile_spread", "true"));
  {
    // auto: the value an ORFS fastroute.tcl gives set_global_routing_layer_adjustment (the largest when it sets
    // several), else the ORFS asap7 0.25
    const auto adjustment_text = synth_set(opts, "place.route.layer_adjustment", "auto");
    const auto fastroute       = synth_set(opts, "place.route.fastroute", "");
    if (adjustment_text != "auto") {
      out.route_layer_adjustment = number("place.route.layer_adjustment", "auto");
    } else if (!fastroute.empty()) {
      std::ifstream in(fastroute);
      if (!in) {
        throw Lhd_error{"usage", "cannot read synth.place.route.fastroute: " + fastroute, ""};
      }
      const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      const std::regex  rule(R"(set_global_routing_layer_adjustment\s+\S+\s+([0-9]*\.?[0-9]+))");
      double            found = -1;
      for (auto it = std::sregex_iterator(text.begin(), text.end(), rule); it != std::sregex_iterator(); ++it) {
        found = std::max(found, std::stod((*it)[1].str()));
      }
      if (found >= 0) {
        out.route_layer_adjustment = found;
      }
    }
    if (!(out.route_layer_adjustment >= 0 && out.route_layer_adjustment < 1)) {
      throw Lhd_error{"usage", "synth.place.route.layer_adjustment must be in [0, 1)", ""};
    }
  }
  const auto read_route = [&](livehd::placement::Stage_route& stage, const std::string& name) {
    const auto prefix            = "place." + name + ".route.";
    stage.model                  = synth_set(opts, prefix + "model", "inherit");
    stage.policy.switch_overflow = number(prefix + "switch", "0.05");
    stage.policy.target_overflow = number(prefix + "target", "0.000000001");
    stage.policy.hold            = integer(prefix + "hold", "1");
    const auto probe             = synth_set(opts, prefix + "probe", "false");
    if (probe != "false" && probe != "true" && probe != "0" && probe != "1" && probe != "rsmt") {
      throw Lhd_error{"usage", "invalid synth." + prefix + "probe", "use false, true or rsmt"};
    }
    stage.policy.probe            = probe == "true" || probe == "1" || probe == "rsmt";
    stage.policy.probe_iterations = integer(prefix + "probe_iterations", "100");
    const auto model              = stage.model == "inherit" ? out.route_model : stage.model;
    if ((model != "off" && model != "rudy" && model != "rsmt" && model != "auto")
        || stage.policy.switch_overflow < stage.policy.target_overflow || stage.policy.target_overflow < 0 || stage.policy.hold < 1
        || stage.policy.hold > 1000 || stage.policy.probe_iterations < 1 || stage.policy.probe_iterations > 10000) {
      throw Lhd_error{"usage", "invalid synth." + prefix + " controls", "target must be <= switch; model off/rudy/rsmt/auto"};
    }
  };
  if (out.route_model != "off" && out.route_model != "rudy" && out.route_model != "rsmt" && out.route_model != "auto") {
    throw Lhd_error{"usage", "invalid synth.place.route.model", "use off, rudy, rsmt or auto"};
  }
  read_route(out.fp_route, "fp");
  read_route(out.macro_route, "macro");
  read_route(out.final_route, "final");
  bool uses_flute = false;
  for (const auto* stage : {&out.fp_route, &out.macro_route, &out.final_route}) {
    const auto model  = stage->model == "inherit" ? out.route_model : stage->model;
    uses_flute       |= model == "rsmt" || model == "auto" || (model != "off" && stage->policy.probe);
  }
  if (out.route_degree < 2 || out.route_degree > 1000 || out.route_accuracy < 1 || out.route_accuracy > 10
      || (!uses_flute && std::any_of(opts.sets.begin(), opts.sets.end(), [](const auto& kv) {
           return kv.first == "synth.place.route.degree" || kv.first == "synth.place.route.accuracy";
         }))) {
    throw Lhd_error{"usage",
                    "invalid FLUTE route options",
                    "degree 2..1000, accuracy 1..10, and an rsmt/auto/probe stage required"};
  }
  out.routability_charge_compensation = truthy(synth_set(opts, "place.routability_charge_compensation", "true"));
  out.routability_fixed_charge_level  = truthy(synth_set(opts, "place.routability_fixed_charge_level", "true"));
  out.runaway_plateau_samples         = std::stoi(synth_set(opts, "place.runaway_plateau_samples", "0"));
  out.routability_macro_weight        = number("place.routability_macro_weight", "1");
  out.routability_macro_range         = number("place.routability_macro_range", "2");
  if (out.routability_macro_weight < 0 || out.routability_macro_range <= 0 || out.routability_macro_range > 16) {
    throw Lhd_error{"usage", "invalid synth.place macro routing pressure controls", "weight >= 0; range in (0,16]"};
  }
  out.macro_overlap_weight = number("place.macro_overlap", h2d_macro ? "0" : "50");
  out.macro_jitter         = number("place.macro_jitter", h2d_macro ? "0" : "0.01");
  out.io_iterations        = integer("place.io_iterations", h2d_macro ? "0" : "500");
  out.schedule_iterations  = integer("place.schedule_iterations", h2d_macro ? "0" : "500");
  if (out.macro_overlap_weight < 0 || out.macro_jitter < 0 || out.macro_jitter > .1 || out.schedule_iterations < 0
      || out.io_iterations < 0) {
    throw Lhd_error{"usage", "invalid synth.place repulsion controls", ""};
  }
  // lhd.jobs is the one concurrency knob; DREAMPlace threads only when built with OpenMP
  // (--define=dreamplace_openmp=true). Serial placement also keeps the GUI's native-GP snapshots available.
  out.threads = LHD_DREAMPLACE_OPENMP ? static_cast<int>(std::max(1u, livehd::Job_manager::global().ceiling())) : 1;
  const auto parse_halo = [](const std::string& value, const char* name) {
    const auto invalid
        = [&]() { return Lhd_error{"usage", std::string("invalid synth.") + name, "expected nonnegative microns: H or X,Y"}; };
    char*      end = nullptr;
    const auto x   = std::strtod(value.c_str(), &end);
    if (end == value.c_str()) {
      throw invalid();
    }
    auto y = x;
    if (*end == ',') {
      const auto* y_begin = end + 1;
      y                   = std::strtod(y_begin, &end);
      if (end == y_begin) {
        throw invalid();
      }
    }
    if (*end != '\0' || !std::isfinite(x) || !std::isfinite(y) || x < 0 || y < 0) {
      throw invalid();
    }
    return std::pair{x, y};
  };
  const auto halo_text = synth_set(opts, "place.halo", "auto");
  if (halo_text != "auto") {
    const auto halo = parse_halo(halo_text, "place.halo");
    out.halo_x      = halo.first;
    out.halo_y      = halo.second;
  }
  const auto channel_text = synth_set(opts, "place.macro.channel", "auto");
  if (channel_text != "auto") {
    out.macro_channel = parse_halo(channel_text, "place.macro.channel");
  }
  out.macro_pdn = synth_set(opts, "place.macro.pdn", "auto");
  if (out.macro_pdn != "auto" && out.macro_pdn != "align" && out.macro_pdn != "gap" && out.macro_pdn != "off") {
    throw Lhd_error{"usage", "invalid synth.place.macro.pdn", "expected auto, align, gap or off"};
  }
  if (const auto origin_text = synth_set(opts, "place.macro.pdn_origin", "core"); origin_text != "core") {
    char*      end   = nullptr;
    const auto x     = std::strtod(origin_text.c_str(), &end);
    const bool comma = end != origin_text.c_str() && *end == ',';
    const auto y     = comma ? std::strtod(end + 1, &end) : 0.0;
    if (!comma || *end != '\0' || !std::isfinite(x) || !std::isfinite(y)) {
      throw Lhd_error{"usage", "invalid synth.place.macro.pdn_origin", "expected core or X,Y microns"};
    }
    out.macro_pdn_origin = std::pair{x, y};
  }
  const auto edge_snap_text = synth_set(opts, "place.macro.edge_snap", "off");
  if (edge_snap_text == "auto") {
    out.macro_edge_snap = std::pair{-1.0, -1.0};
  } else if (edge_snap_text == "off") {
    out.macro_edge_snap.reset();
  } else {
    out.macro_edge_snap = parse_halo(edge_snap_text, "place.macro.edge_snap");
  }
  out.macro_slivers    = truthy(synth_set(opts, "place.macro.slivers", "true"));
  if (const auto strip = synth_set(opts, "place.macro.row_strip", "auto"); strip == "auto") {
    out.macro_row_strip = -1;
  } else {
    out.macro_row_strip = number("place.macro.row_strip", "auto");
    if (!std::isfinite(out.macro_row_strip) || out.macro_row_strip < 0) {
      throw Lhd_error{"usage", "invalid synth.place.macro.row_strip", "expected auto, 0 or a nonnegative number of microns"};
    }
  }
  out.macro_dead_space = livehd::placement::parse_dead_space_options(synth_set(opts, "place.macro.dead_space", "off"));
  for (const auto& [key, fallback, target] : {
           std::tuple{    "place.macro.refine_rounds",  "0",     &out.macro_refine_rounds},
           std::tuple{"place.macro.refine_iterations", "30", &out.macro_refine_iterations}
  }) {
    const auto text         = synth_set(opts, key, fallback);
    unsigned   value        = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
      throw Lhd_error{"usage", std::string("synth.") + key + " expects a nonnegative integer", ""};
    }
    *target = value;
  }
  const auto cell_halo = synth_set(opts, "place.cell_halo", "");
  if (!cell_halo.empty()) {
    out.cell_halo = parse_halo(cell_halo, "place.cell_halo");
    if ((out.halo_x >= 0 && out.cell_halo->first > out.halo_x) || (out.halo_y >= 0 && out.cell_halo->second > out.halo_y)) {
      throw Lhd_error{"usage", "invalid synth.place.cell_halo", "each axis must not exceed synth.place.halo"};
    }
  }
  const auto sat_region = synth_set(opts, "place.satlegalize.bin.size_um", "");
  if (!sat_region.empty()) {
    const auto dimensions = parse_halo(sat_region, "place.satlegalize.bin.size_um");
    sat.region_width_um   = dimensions.first;
    sat.region_height_um  = dimensions.second;
    if (sat.region_width_um <= 0 || sat.region_height_um <= 0) {
      throw Lhd_error{"usage", "invalid synth.place.satlegalize.bin.size_um", "expected positive width,height in microns"};
    }
  }
  if (sat.route_grid
      && (!sat_region.empty() || !out.routability || out.automatic_bins
          || livehd::placement::resolve_route_policy(out, out.final_route).model != DreamPlace::native::RouteModel::rsmt)) {
    throw Lhd_error{"usage",
                    "invalid synth.place.satlegalize.bin.grid=route",
                    "requires explicit final rsmt, routability, a non-macro density grid and no bin.size_um"};
  }
  if (sat.spill_neighbors && sat_region.empty() && !sat.route_grid) {
    throw Lhd_error{"usage",
                    "synth.place.satlegalize.spill_neighbors requires fixed SAT bins",
                    "set synth.place.satlegalize.bin.size_um or synth.place.satlegalize.bin.grid=route"};
  }
  out.final_cells           = truthy(synth_set(opts, "place.final", "true"));
  out.final_iterations      = integer("place.final.iterations", "0");
  const auto fp_mode        = synth_set(opts, "place.fp", "auto");
  if (fp_mode != "true" && fp_mode != "false" && fp_mode != "1" && fp_mode != "0" && fp_mode != "on" && fp_mode != "off"
      && fp_mode != "auto" && fp_mode != "centroid" && fp_mode != "chunks") {
    throw Lhd_error{"usage", "invalid synth.place.fp: " + fp_mode, "expected true, false, on, off, auto, chunks or centroid"};
  }
  // lhd.ram_budget_mb (validated by check_known_set_passes) is the soft target a chunk is sized to.
  const double chunk_bytes = opts.ram_budget_mb * 1048576.0;
  const auto chunk_run = synth_set(opts, "place.chunk.run", "flow");
  out.chunk_require_fit
      = truthy(synth_set(opts, "place.chunk.require_fit", chunk_run != "flow" && chunk_bytes > 0 ? "true" : "false"));
  out.chunk_seed_detail  = truthy(synth_set(opts, "place.chunk.seed_detail", "true"));
  out.chunk_seed_cache   = synth_set(opts, "place.chunk.seed_cache", "off");
  try {
    (void)livehd::placement::Chunk_seed_store::parse_mode(out.chunk_seed_cache);
  } catch (const std::invalid_argument& e) {
    throw Lhd_error{"usage", e.what(), "use off, exact or translate"};
  }
  if (out.chunk_seed_cache != "off" && !opts.workdir.empty()) {
    out.chunk_seed_dir = opts.workdir + "/chunk_seed_cache";  // beside place_cache, which a GUI restart removes: this survives it
  }
  out.chunk_memory_bytes = static_cast<uint64_t>(chunk_bytes);
  // Explicit centroid experiment settings still select the experimental solver.
  const bool centroid_options
      = std::any_of(opts.sets.begin(), opts.sets.end(), [](const auto& kv) { return kv.first.starts_with("synth.place.fp."); });
  const bool chunk_budget_set
      = std::any_of(opts.sets.begin(), opts.sets.end(), [](const auto& kv) { return kv.first == "lhd.ram_budget_mb"; });
  out.fp_chunks = truthy(fp_mode) && fp_mode != "centroid" && (!centroid_options || fp_mode == "chunks" || chunk_budget_set);
  if (out.chunk_require_fit && (!out.fp_chunks || out.chunk_memory_bytes == 0)) {
    throw Lhd_error{"usage", "chunk.require_fit requires a chunk floorplan and a positive memory budget", ""};
  }
  out.chunk_repeated_scopes = truthy(synth_set(opts, "place.chunk.repeated_scopes", "false"));
  out.chunk_pack_scopes = truthy(synth_set(opts, "place.chunk.pack_scopes", "false"));
  out.chunk_route_layers = synth_set(opts, "place.chunk.route_layers", "");
  int rank               = std::stoi(synth_set(opts, "place.chunk.shape_rank", "0"));
  if (rank < 0) {
    throw Lhd_error{"usage", "place.chunk.shape_rank must be nonnegative", ""};
  }
  out.io_spread = truthy(synth_set(opts, "place.io.spread", "false"));
  out.io_macro_detour   = truthy(synth_set(opts, "place.io.macro_detour", "true"));
  out.chunk_area_weight = std::stod(synth_set(opts, "place.chunk.area_weight", "0"));
  if (!(out.chunk_area_weight >= 0 && out.chunk_area_weight <= 1)) {
    throw Lhd_error{"usage", "place.chunk.area_weight must be between 0 and 1", ""};
  }
  out.chunk_shape_rank = rank;
  out.chunk_target     = std::stoi(synth_set(opts, "place.chunk.target", "0"));
  if (out.chunk_target < 0) {
    throw Lhd_error{"usage", "place.chunk.target must be nonnegative", ""};
  }
  out.chunk_connectivity = truthy(synth_set(opts, "place.chunk.connectivity", "true"));
  out.chunk_only = synth_set(opts, "place.chunk.only", "");
  if (!out.chunk_only.empty() && chunk_run == "flow") {
    throw Lhd_error{"usage", "chunk.only requires chunk.run=feedback or export", ""};
  }
  if (chunk_run != "flow") {
    if ((chunk_run != "export" && chunk_run != "feedback") || !out.fp_chunks || !out.full || opts.workdir.empty()) {
      throw Lhd_error{"usage",
                      "chunk.run requires feedback or export, a full chunk floorplan, and a named workdir",
                      "use --set synth.place.fp=chunks --workdir W"};
    }
    for (const auto& e : opts.emit_dirs) {
      if (e.kind == "def") {
        throw Lhd_error{"usage", "a chunk feedback run cannot emit a whole-design DEF", "use the saved per-home placements"};
      }
    }
    out.chunk_manifest = (fs::absolute(opts.workdir) / "synth/place/chunks.json").string();
  }
  out.explicit_chunk_gate = out.fp_chunks && (fp_mode != "auto" || chunk_budget_set);
  out.fp_auto             = !out.fp_chunks && fp_mode == "auto";
  out.fp_place            = !out.fp_chunks && !out.fp_auto && truthy(fp_mode);
  out.fp_auto_options = {.share          = number("place.fp.auto_share", "0.2"),
                         .min_copies     = static_cast<int>(integer("place.fp.auto_min_copies", "2")),
                         .min_copy_share = number("place.fp.auto_min_copy_share", "0.02"),
                         .tolerance      = number("place.fp.auto_tolerance", "0.05"),
                         .candidates     = truthy(synth_set(opts, "place.fp.auto_candidates", "true"))};
  try {
    out.fp_auto_options.validate();
  } catch (const std::invalid_argument& e) {
    throw Lhd_error{"usage", "invalid synth.place.fp.auto_* controls", e.what()};
  }
  out.fp_snap_enabled       = truthy(synth_set(opts, "place.fp.snap", "true"));
  out.fp_colors             = truthy(synth_set(opts, "place.fp.colors", "false"));
  out.fp_color_source       = synth_set(opts, "place.fp.color_source", "synthesis");
  out.fp_color_minimum      = auto_number("place.fp.color_minimum");
  out.fp_color_maximum      = number("place.fp.color_maximum", "30000");
  out.preserve_imported_io  = truthy(synth_set(opts, "place.preserve_imported_io", "false"));
  out.fp_pin_adjust         = truthy(synth_set(opts, "place.fp.pin_adjust", "true"));
  out.fp_pin_interval       = integer("place.fp.pin_interval", "50");
  out.fp_pin_step           = number("place.fp.pin_step", "0.01");
  out.fp_pin_improvement    = number("place.fp.pin_improvement", "0.001");
  out.macro_pin_adjust      = truthy(synth_set(opts, "place.macro.pin_adjust", h2d_macro ? "false" : "true"));
  out.macro_pin_interval    = integer("place.macro.pin_interval", "50");
  out.macro_pin_step        = number("place.macro.pin_step", "0.01");
  out.macro_pin_improvement = number("place.macro.pin_improvement", "0.001");
  if (out.macro_pin_interval < 1 || out.macro_pin_step <= 0 || out.macro_pin_step > .5 || out.macro_pin_improvement < 0
      || out.macro_pin_improvement >= 1) {
    throw Lhd_error{"usage",
                    "invalid macro pin adjustment settings",
                    "positive interval, step in (0, 0.5], gain in [0, 1) required"};
  }
  if ((out.fp_color_source != "synthesis" && out.fp_color_source != "placement" && out.fp_color_source != "memory_first")
      || (out.fp_color_minimum < 0 && out.fp_color_minimum != -1) || out.fp_color_maximum <= 0 || out.fp_pin_interval < 1
      || out.fp_pin_step <= 0 || out.fp_pin_step > .5 || out.fp_pin_improvement < 0 || out.fp_pin_improvement >= 1) {
    throw Lhd_error{"usage", "invalid FP color/pin adjustment settings", ""};
  }
  out.resize_engine = synth_set(opts, "place.resize.engine", "legacy");
  out.resize_pick   = synth_set(opts, "place.resize.pick", "cover");
  out.resize_design_rules = truthy(synth_set(opts, "place.resize.design_rules", "false"));
  out.repair_electrical_any_wns = truthy(synth_set(opts, "place.repair_electrical.any_wns", "true"));
  out.repair_electrical_sizing  = truthy(synth_set(opts, "place.repair_electrical.sizing", "true"));
  {
    const auto limit        = integer("place.repair_electrical.fanout_limit", "200");
    const auto cluster      = integer("place.repair_electrical.fanout_limit.cluster", "32");
    if (limit < 0 || cluster < 2) {
      throw Lhd_error{"usage",
                      "synth.place.repair_electrical.fanout_limit expects 0 (off) or a sink count, and .cluster at least 2",
                      ""};
    }
    out.repair_fanout_limit   = static_cast<unsigned>(limit);
    out.repair_fanout_cluster = static_cast<unsigned>(cluster);
  }
  if (out.resize_pick != "fastest" && out.resize_pick != "cover") {
    throw Lhd_error{"usage", "invalid synth.place.resize.pick: " + out.resize_pick, "expected fastest or cover"};
  }
  if (out.resize_engine != "new" && out.resize_engine != "legacy") {
    throw Lhd_error{"usage", "invalid synth.place.resize.engine: " + out.resize_engine, "expected new or legacy"};
  }
  out.eval_budget     = static_cast<unsigned>(std::max<int64_t>(4, integer("place.eval_budget", "6")));
  out.growth_fraction = number("place.growth", "0.05");
  out.growth_sizing_share = number("place.growth.sizing_share", "0.3");
  out.growth_electrical   = number("place.growth.electrical", "0.3");
  if (!std::isfinite(out.growth_electrical) || out.growth_electrical < 0 || out.growth_electrical > 4) {
    throw Lhd_error{"usage", "synth.place.growth.electrical expects a fraction in [0,4]", ""};
  }
  {
    const auto iterations = integer("place.repair.iterations", "3");
    if (iterations < 0 || iterations > 8) {
      throw Lhd_error{"usage", "synth.place.repair.iterations expects an integer in [0,8]", ""};
    }
    out.repair_iterations = static_cast<unsigned>(iterations);
  }
  if (!std::isfinite(out.growth_sizing_share) || out.growth_sizing_share <= 0 || out.growth_sizing_share > 1) {
    throw Lhd_error{"usage", "synth.place.growth.sizing_share expects a fraction in (0,1]", ""};
  }
  if (!std::isfinite(out.growth_fraction) || out.growth_fraction < 0 || out.growth_fraction > 4) {
    throw Lhd_error{"usage", "synth.place.growth expects a fraction in [0,4]", ""};
  }
  out.tie_masters    = {synth_set(opts, "place.tie_low", ""), synth_set(opts, "place.tie_high", "")};
  out.resize_vt_swap = truthy(synth_set(opts, "place.resize.vt_swap", "false"));
  for (const auto& pattern : absl::StrSplit(synth_set(opts, "place.resize.dont_use", ""), ',', absl::SkipWhitespace())) {
    out.resize_dont_use.emplace_back(pattern);
  }
  {
    // A reset tree is ordinary logic: its cap per driver is the design's net fanout cap, synth.max_fanout
    // (0 there disables the mapper's buffering tail; the reset tree still needs a cap, so it keeps 16).
    const auto fanout = integer("max_fanout", "16");
    out.reset_fanout  = fanout >= 2 ? static_cast<unsigned>(fanout) : 16U;
    // The virtual buffer trees keep the mapper's fanout cap as their requirement.
    out.virtual_buffer_fanout = out.reset_fanout;
    out.virtual_buffers       = truthy(synth_set(opts, "place.virtual_buffers", "true"));
    out.virtual_buffer_route_fanout
        = static_cast<unsigned>(std::max<int64_t>(0, std::stoll(synth_set(opts, "place.virtual_buffers.route_fanout", "0"))));
    out.pcrs          = truthy(synth_set(opts, "place.pcrs", "true"));
    // Routing needs the clock tree before it: on unless the frame brings its own (todo/livehd/3p-pnrflow.html).
    out.clock_retained_reach_um = std::stod(synth_set(opts, "place.pcrs.retained_reach", "250"));
    out.clock_tree = truthy(synth_set(opts, "place.pcrs.clock",
                                      truthy(synth_set(opts, "route", "false")) && synth_set(opts, "place.floorplan", "").empty()
                                          ? "true"
                                          : "false"));
    out.clock_source_fork     = truthy(synth_set(opts, "place.pcrs.source_fork", "false"));
    if (out.clock_source_fork && !out.clock_tree) {
      throw Lhd_error{"usage", "synth.place.pcrs.source_fork requires synth.place.pcrs.clock=true", ""};
    }
    const auto raise_trials = integer("place.pcrs.gate_raise_trials", "0");
    if (raise_trials < 0 || (raise_trials && !out.clock_tree)) {
      throw Lhd_error{"usage", "invalid PCRS gate raise budget", "use a nonnegative budget and enable clock synthesis"};
    }
    out.clock_gate_raise_trials = static_cast<unsigned>(raise_trials);
    out.clock_gate_merge_trials = static_cast<unsigned>(integer("place.pcrs.gate_merge_trials", "0"));
    out.clock_gate_clone_trials = static_cast<unsigned>(integer("place.pcrs.gate_clone_trials", "0"));
    if (out.clock_gate_clone_trials && !out.clock_tree) {
      throw Lhd_error{"usage", "positive synth.place.pcrs.gate_clone_trials requires synth.place.pcrs.clock=true", ""};
    }
    out.clock_gate_leaf_trials = static_cast<unsigned>(integer("place.pcrs.gate_leaf_trials", "0"));
    if (out.clock_gate_leaf_trials && !out.clock_tree) {
      throw Lhd_error{"usage", "positive synth.place.pcrs.gate_leaf_trials requires synth.place.pcrs.clock=true", ""};
    }
    if (out.clock_gate_merge_trials && !out.clock_tree) {
      throw Lhd_error{"usage", "positive synth.place.pcrs.gate_merge_trials requires synth.place.pcrs.clock=true", ""};
    }
    const auto skew_rounds = integer("place.pcrs.skew_rounds", "0");
    if (skew_rounds && !out.clock_tree) {
      throw Lhd_error{"usage", "positive synth.place.pcrs.skew_rounds requires synth.place.pcrs.clock=true", ""};
    }
    out.clock_leaf_pull = number("place.pcrs.leaf_pull", "0");
    if (!std::isfinite(out.clock_leaf_pull) || out.clock_leaf_pull < 0 || (out.clock_leaf_pull > 0 && !out.clock_tree)) {
      throw Lhd_error{"usage",
                      "invalid PCRS clock leaf pull",
                      "use a nonnegative number and enable PCRS clock synthesis for leaf centroids"};
    }
    out.clock_hold_area_um2  = number("place.pcrs.hold_area_um2", "0");
    out.clock_hold_batch     = truthy(synth_set(opts, "place.pcrs.hold_batch", "false"));
    out.clock_hold_target_ps = number("place.pcrs.hold_target_ps", "0");
    if (!std::isfinite(out.clock_hold_target_ps) || out.clock_hold_target_ps < 0) {
      throw Lhd_error{"usage", "invalid PCRS hold target", "use a nonnegative synth.place.pcrs.hold_target_ps"};
    }
    if (out.clock_hold_area_um2 < 0 || (out.clock_hold_area_um2 > 0 && !out.clock_tree)) {
      throw Lhd_error{"usage",
                      "invalid PCRS hold area budget",
                      "use a nonnegative area and enable PCRS clock synthesis for hold repair"};
    }
    out.clock_hold_area_frac = number("place.pcrs.hold_area_frac", "0");
    {
      const auto cells = integer("place.pcrs.hold_max_cells", "0");
      if (!std::isfinite(out.clock_hold_area_frac) || out.clock_hold_area_frac < 0 || out.clock_hold_area_frac > 1 || cells < 0) {
        throw Lhd_error{"usage",
                        "invalid PCRS hold caps",
                        "synth.place.pcrs.hold_area_frac is a fraction in [0,1] and hold_max_cells a nonnegative count"};
      }
      out.clock_hold_max_cells = static_cast<unsigned>(cells);
    }
    out.clock_reset_follow_sinks   = truthy(synth_set(opts, "place.pcrs.reset_follow_sinks", "false"));
    out.clock_skew_rounds          = static_cast<unsigned>(skew_rounds);
    out.clock_skew_period_fraction = number("place.pcrs.skew_period_fraction", "0.05");
    if (synth_set(opts, "place.pcrs.skew_hold_margin_ps", "auto") != "auto") {
      out.clock_skew_hold_margin_ps = number("place.pcrs.skew_hold_margin_ps", "0");
    }
    if (out.clock_skew_period_fraction < 0 || out.clock_skew_period_fraction > 1
        || out.clock_skew_hold_margin_ps.value_or(0.) < 0) {
      throw Lhd_error{"usage", "invalid PCRS skew bounds", "period fraction must be in [0,1] and hold margin must be nonnegative"};
    }
    out.clock_incremental_trials = truthy(synth_set(opts, "place.pcrs.incremental_trials", "true"));
    {
      // true: balance, accepted by timing where it can be checked and kept where it cannot; verified: only by timing.
      const auto balance           = synth_set(opts, "place.pcrs.balance", "true");
      out.clock_balance            = balance == "verified" || truthy(balance);
      out.clock_balance_unverified = balance != "verified" && truthy(balance);
    }
    if (const auto path = synth_set(opts, "place.pcrs.gate_activity", ""); !path.empty()) {
      const auto          contents = livehd::file_utils::read_file(path);
      rapidjson::Document doc;
      if (!contents || doc.Parse(contents->data(), contents->size()).HasParseError() || !doc.IsObject()) {
        throw Lhd_error{"usage", "invalid PCRS gate activity " + path, "expected a JSON object keyed by clock net"};
      }
      for (const auto& entry : doc.GetObject()) {
        if (!entry.name.GetStringLength() || !entry.value.IsNumber()
            || !(entry.value.GetDouble() >= 0 && entry.value.GetDouble() <= 1)
            || !out.clock_activity.emplace(entry.name.GetString(), entry.value.GetDouble()).second) {
          throw Lhd_error{"usage",
                          "invalid PCRS gate activity " + path,
                          "expected unique clock net names with fractions from zero to one"};
        }
      }
    }
    if (const auto path = synth_set(opts, "place.pcrs.arrival_targets", ""); !path.empty()) {
      const auto          contents = livehd::file_utils::read_file(path);
      rapidjson::Document doc;
      if (!contents || doc.Parse(contents->data(), contents->size()).HasParseError() || !doc.IsObject()) {
        throw Lhd_error{"usage", "invalid PCRS arrival targets " + path, "expected a JSON object keyed by physical sink pin"};
      }
      for (const auto& member : doc.GetObject()) {
        const auto& pin = member.value;
        if (!member.name.GetStringLength() || !pin.IsObject() || (!pin.HasMember("insertion_ps") && !pin.HasMember("wanted_ps"))) {
          throw Lhd_error{"usage", "invalid PCRS arrival target " + path, "expected insertion_ps or wanted_ps on each pin"};
        }
        auto value = [&](const char* key) -> std::optional<double> {
          if (!pin.HasMember(key)) {
            return std::nullopt;
          }
          if (!pin[key].IsNumber() || !std::isfinite(pin[key].GetDouble())) {
            throw Lhd_error{"usage", "invalid PCRS arrival target " + path, std::format("expected finite {}", key)};
          }
          return pin[key].GetDouble();
        };
        auto times = std::pair{value("insertion_ps"), value("wanted_ps").value_or(0.)};
        if ((times.first && *times.first < 0) || !out.clock_arrival_targets.emplace(member.name.GetString(), times).second) {
          throw Lhd_error{"usage", "invalid PCRS arrival target " + path, "expected unique pins and nonnegative insertion delays"};
        }
      }
    }
    out.clock_leaf_fanout    = integer("place.pcrs.leaf_fanout", "24");
    out.clock_leaf_radius_um = number("place.pcrs.leaf_radius_um", "0");
    if (out.clock_leaf_fanout < 2 || out.clock_leaf_fanout > 30 || out.clock_leaf_radius_um < 0) {
      throw Lhd_error{"usage", "invalid PCRS leaf grouping limits", "fanout must be 2 to 30 and radius nonnegative"};
    }
    out.clock_layers = synth_set(opts, "place.pcrs.clock_layers", "auto");
    {
      const auto steps = synth_set(opts, "place.pcrs.trunk_drive_steps", "all");
      if (steps == "all") {
        out.clock_trunk_drive_steps = std::numeric_limits<unsigned>::max();
      } else {
        unsigned value = 0;
        const auto [end, ec] = std::from_chars(steps.data(), steps.data() + steps.size(), value);
        if (ec != std::errc{} || end != steps.data() + steps.size() || value > 64) {
          throw Lhd_error{"usage",
                          "invalid synth.place.pcrs.trunk_drive_steps: " + steps,
                          "expected all or an integer from 0 to 64"};
        }
        out.clock_trunk_drive_steps = value;
      }
    }
    out.clock_max_slew_ps = number("place.pcrs.max_slew_ps", "400");
    if (out.clock_max_slew_ps < 0) {
      throw Lhd_error{"usage", "invalid PCRS clock transition target", "synth.place.pcrs.max_slew_ps must be nonnegative (0 keeps the library limit)"};
    }
    if (const auto path = synth_set(opts, "place.pcrs.clock_rc_fit", ""); !path.empty()) {
      const auto          contents = livehd::file_utils::read_file(path);
      rapidjson::Document fit;
      if (!contents || fit.Parse(contents->data(), contents->size()).HasParseError() || !fit.IsObject()) {
        throw Lhd_error{"usage", "invalid PCRS clock RC fit " + path, "expected a clock_rc_fit profile"};
      }
      const auto scales = [&](const char* group) {
        std::array<double, 2> factors{};
        for (size_t i = 0; i < factors.size(); ++i) {
          const char* key = i == 0 ? "ohm_scale" : "ff_scale";
          if (!fit.HasMember(group) || !fit[group].IsObject() || !fit[group].HasMember(key) || !fit[group][key].IsNumber()
              || !(fit[group][key].GetDouble() > 0) || !std::isfinite(fit[group][key].GetDouble())) {
            throw Lhd_error{"usage", "invalid PCRS clock RC fit " + path, std::format("expected a positive {}.{}", group, key)};
          }
          factors[i] = fit[group][key].GetDouble();
        }
        return factors;
      };
      out.clock_leaf_rc_scale  = scales("leaf");
      out.clock_trunk_rc_scale = scales("trunk");
    }
    out.clock_leaf_drive_steps = static_cast<unsigned>(integer("place.pcrs.leaf_drive_steps", "0"));
    out.clock_source_upsize    = synth_set(opts, "place.pcrs.source_upsize", "true") != "false";
    out.clock_source_buffer    = truthy(synth_set(opts, "place.pcrs.source_buffer", "true"));
    out.clock_source_root_um   = number("place.pcrs.source_root_um", "500");
    if (!std::isfinite(out.clock_source_root_um) || out.clock_source_root_um < 0) {
      throw Lhd_error{"usage",
                      "invalid PCRS source root distance",
                      "synth.place.pcrs.source_root_um must be a nonnegative micron distance (0: off)"};
    }
    out.clock_tree_nets        = truthy(synth_set(opts, "place.pcrs.tree_nets", "true"));
    out.clock_enable_with_gate = truthy(synth_set(opts, "place.pcrs.enable_with_gate", "true"));
    out.clock_score_half_cycle = truthy(synth_set(opts, "place.pcrs.score_half_cycle", "false"));
    out.clock_windows          = truthy(synth_set(opts, "place.pcrs.windows", "false"));
    if (const auto pad = synth_set(opts, "place.pcrs.pad_limit_ps", "off"); pad == "off") {
      out.clock_pad_limit_ps = -1;
    } else if (pad != "auto") {
      out.clock_pad_limit_ps = number("place.pcrs.pad_limit_ps", "0");
      if (!(out.clock_pad_limit_ps >= 0) || !std::isfinite(out.clock_pad_limit_ps)) {
        throw Lhd_error{"usage", "invalid synth.place.pcrs.pad_limit_ps", "expected auto, off or a nonnegative delay in ps"};
      }
    }
    if (const auto path = synth_set(opts, "place.pcrs.leaf_schedule", ""); !path.empty()) {
      if (!out.clock_tree) {
        throw Lhd_error{"usage", "a clock leaf schedule requires synth.place.pcrs.clock=true", ""};
      }
      const auto          contents = livehd::file_utils::read_file(path);
      rapidjson::Document schedule;
      if (!contents || schedule.Parse(contents->data(), contents->size()).HasParseError() || !schedule.IsObject()) {
        throw Lhd_error{"usage",
                        "invalid clock leaf schedule " + path,
                        "expected a JSON object of physical clock pins and unsigned drive steps"};
      }
      for (const auto& member : schedule.GetObject()) {
        const std::string pin(member.name.GetString(), member.name.GetStringLength());
        unsigned          steps = out.clock_leaf_drive_steps;
        if (member.value.IsUint()) {
          steps = member.value.GetUint();
        } else if (member.value.IsObject() && !member.value.ObjectEmpty()) {
          std::set<std::string> fields;
          for (const auto& field : member.value.GetObject()) {
            const std::string key(field.name.GetString(), field.name.GetStringLength());
            if (!fields.insert(key).second) {
              throw Lhd_error{"usage", "duplicate clock leaf schedule field on " + pin, key};
            }
            if (key == "steps" && field.value.IsUint()) {
              steps = field.value.GetUint();
            } else if (key == "delay_ps" && field.value.IsNumber() && std::isfinite(field.value.GetDouble())
                       && field.value.GetDouble() >= 0) {
              out.clock_leaf_delays_ps.emplace(pin, field.value.GetDouble());
            } else {
              throw Lhd_error{"usage",
                              "invalid clock leaf schedule field on " + pin,
                              "expected unsigned steps or nonnegative delay_ps"};
            }
          }
        } else {
          throw Lhd_error{"usage",
                          "invalid clock leaf schedule for " + pin,
                          "expected unsigned steps or an object with steps or delay_ps"};
        }
        if (pin.empty() || !out.clock_leaf_schedule.emplace(pin, steps).second) {
          throw Lhd_error{"usage", "empty or duplicate pin in clock leaf schedule " + path, pin};
        }
      }
    }
    out.pcrs_depth    = std::make_shared<livehd::pcrs::Depth_state>();
    if (!truthy(synth_set(opts, "place.pcrs.reset_pipeline", "true"))) {
      out.pcrs_depth->max_depth = 0;
    }
    const auto rails = integer("place.domino_rail_fanout", "32");
    if (rails < 0 || rails == 1) {
      throw Lhd_error{"usage",
                      std::format("invalid synth.place.domino_rail_fanout: {}", rails),
                      "expected 0 (off) or an integer >= 2: loads per buffer"};
    }
    out.domino_rail_fanout = static_cast<unsigned>(rails);
  }
  out.control_ports = synth_set(opts, "place.control_ports", "");
  {
    const auto cap = integer("place.buffer_cleanup.max_fanout", "256");
    if (cap < 0) {
      throw Lhd_error{"usage", "invalid synth.place.buffer_cleanup.max_fanout", "expected 0 (no cap) or a positive load count"};
    }
    out.buffer_cleanup_max_fanout = static_cast<unsigned>(cap);
  }
  out.flatten_clock_gates = truthy(synth_set(opts, "place.clock_gate_flatten", "true"));
  out.fp_iterations   = integer("place.fp.iterations", "1500");
  out.fp_minimum      = number("place.fp.minimum", "3000");
  out.fp_min_copies   = integer("place.fp.min_copies", "4");
  out.fp_min_macros   = integer("place.fp.min_macros", "2");
  out.fp_attraction   = number("place.fp.attraction", "0.25");
  out.fp_repulsion    = number("place.fp.repulsion", "5");
  out.fp_align_weight = number("place.fp.align_weight", "0");
  out.fp_align_sigma  = number("place.fp.align_sigma", "0.25");
  out.fp_align_start  = integer("place.fp.align_start", "100");
  out.fp_align_full   = integer("place.fp.align_full", "500");
  if (out.fp_align_weight < 0 || out.fp_align_sigma < 0
      || (out.fp_align_weight > 0 && (out.fp_align_start < 0 || out.fp_align_start >= out.fp_align_full))) {
    throw Lhd_error{"usage", "invalid synth.place.fp alignment controls", "nonnegative weight/sigma and start < full required"};
  }
  out.fp_parent_weight            = number("place.fp.parent_weight", "0");
  out.fp_parent_outside           = number("place.fp.parent_outside", "4");
  out.fp_anchor_macros_only       = truthy(synth_set(opts, "place.fp.anchor_macros_only", "false"));
  out.fp_anchor                   = number("place.fp.anchor", "0.25");
  out.fp_distance_attraction      = truthy(synth_set(opts, "place.fp.distance_attraction", "true"));
  out.fp_attraction_outside       = number("place.fp.attraction_outside", "4");
  out.fp_snap.alignment_tolerance = number("place.fp.alignment", "1");
  out.fp_snap.spacing_tolerance   = number("place.fp.spacing_tolerance", "0.25");
  out.fp_snap.spacing_penalty     = number("place.fp.spacing_penalty", "0.02");
  out.fp_snap.symmetry_tolerance  = number("place.fp.symmetry", "1");
  out.fp_snap.max_displacement    = number("place.fp.max_displacement", "1");
  if (out.fp_min_macros < 0) {
    throw Lhd_error{"usage",
                    "synth.place.fp.min_macros must be at least 0",
                    "a candidate needs more than this many movable macros"};
  }
  if (out.fp_min_copies < 2) {
    throw Lhd_error{"usage", "synth.place.fp.min_copies must be at least 2", "copies are counted separately per hierarchy parent"};
  }
  if (out.fp_minimum < 0 || out.fp_attraction <= 0 || out.fp_repulsion <= 0 || out.fp_anchor < 0 || out.fp_attraction_outside < 0
      || out.fp_parent_weight < 0 || out.fp_parent_outside < 0 || out.fp_snap.alignment_tolerance < 0
      || out.fp_snap.spacing_tolerance < 0 || out.fp_snap.spacing_penalty < 0 || out.fp_snap.symmetry_tolerance < 0
      || out.fp_snap.max_displacement < 0) {
    throw Lhd_error{"usage",
                    "invalid synth.place.fp controls",
                    "expected nonnegative values; attraction/repulsion must be positive"};
  }
  out.macro_mode = synth_set(opts, "place.macro", "none");
  if (!out.chunk_manifest.empty() && out.macro_mode != "none") {
    throw Lhd_error{"usage", "independent chunk placement requires synth.place.macro=none", ""};
  }
  if (out.fp_place && out.macro_mode == "h2d") {
    throw Lhd_error{"usage", "synth.place.fp requires the native plain placer", "use synth.place.macro=none"};
  }
  if (out.macro_mode != "none" && out.macro_mode != "h2d") {
    throw Lhd_error{"usage", "synth.place.macro must be none or h2d", ""};
  }
  out.macro_align_weight               = number("place.macro.align_weight", out.macro_mode == "h2d" ? "0" : "25");
  out.macro_align_sigma                = number("place.macro.align_sigma", "0.25");
  out.macro_align_overlap_boost        = number("place.macro.align_overlap_boost", "0");
  out.macro_align_start                = integer("place.macro.align_start", "100");
  out.macro_align_full                 = integer("place.macro.align_full", "500");
  out.macro_align_nearest              = truthy(synth_set(opts, "place.macro.align_nearest", "false"));
  out.macro_align_global               = truthy(synth_set(opts, "place.macro.align_global", "true"));
  out.macro_magnet.enabled             = truthy(synth_set(opts, "place.macro.magnet", "false"));
  out.macro_magnet.before_snap         = truthy(synth_set(opts, "place.macro.magnet_before_snap", "false"));
  out.macro_magnet.start_displacement  = number("place.macro.magnet_start_displacement", "0.10");
  out.macro_magnet.settle_window       = integer("place.macro.magnet_settle_window", "10");
  out.macro_magnet.settle_displacement = number("place.macro.magnet_settle_displacement", "0.05");
  out.macro_magnet.max_gap             = number("place.macro.magnet_max_gap", "1");
  out.macro_magnet.density_fraction    = number("place.macro.magnet_density_fraction", "0.25");
  out.macro_magnet.max_per_round       = integer("place.macro.magnet_max_per_round", "0");
  out.macro_magnet.max_rounds          = integer("place.macro.magnet_max_rounds", "0");
  try {
    out.macro_magnet.validate();
  } catch (const std::invalid_argument& error) {
    throw Lhd_error{"usage", error.what(), "check synth.place.macro.magnet_* controls"};
  }
  if (out.macro_magnet.enabled && (out.macro_mode != "none" || !out.full)) {
    throw Lhd_error{"usage",
                    "macro magnet requires native full placement",
                    "use synth.place.macro=none; final=false stops after macro_plan"};
  }
  out.macro_snap                             = truthy(synth_set(opts, "place.macro.snap", out.full && out.macro_mode != "h2d" ? "true" : "false"));
  out.macro_snap_mode                        = synth_set(opts, "place.macro.snap_mode", "alignment");
  out.macro_snap_options.alignment_tolerance = number("place.macro.snap_alignment", "1");
  out.macro_snap_options.spacing_tolerance   = number("place.macro.snap_spacing_tolerance", "0.25");
  out.macro_snap_options.spacing_penalty     = number("place.macro.snap_spacing_penalty", "0.02");
  out.macro_snap_options.symmetry_tolerance  = number("place.macro.snap_symmetry", "1");
  out.macro_snap_options.max_displacement    = number("place.macro.snap_displacement", "1");
  if ((out.macro_snap_mode != "alignment" && out.macro_snap_mode != "symmetry") || out.macro_snap_options.alignment_tolerance < 0
      || out.macro_snap_options.spacing_tolerance < 0 || out.macro_snap_options.spacing_penalty < 0
      || out.macro_snap_options.symmetry_tolerance < 0 || out.macro_snap_options.max_displacement < 0) {
    throw Lhd_error{"usage",
                    "invalid macro snap mode or regularity controls",
                    "expected alignment or symmetry and nonnegative controls"};
  }
  out.macro_snap_tolerance = number("place.macro.snap_tolerance", "0.25");
  out.macro_snap_weight    = integer("place.macro.snap_weight", "100");
  if (out.macro_align_weight < 0 || out.macro_align_sigma < 0 || out.macro_align_overlap_boost < 0
      || (out.macro_align_weight > 0 && out.macro_align_start >= out.macro_align_full) || out.macro_snap_tolerance < 0
      || out.macro_snap_weight == 0) {
    throw Lhd_error{"usage", "invalid synth.place.macro alignment/snap controls", "alignment requires start < full"};
  }
  if ((out.macro_align_weight > 0 || out.macro_snap || out.macro_pin_adjust) && out.macro_mode == "h2d") {
    throw Lhd_error{"usage",
                    "macro alignment/snap/pin adjustment requires synth.place.macro=none",
                    "they are off by default under place.macro=h2d; do not set place.macro.align_weight>0, place.macro.snap=true or "
                    "place.macro.pin_adjust=true with it"};
  }
  if (out.macro_snap && !out.full) {
    throw Lhd_error{"usage", "macro snapping requires full placement", "use synth.place.mode=full"};
  }
  if (out.macro_mode == "h2d" && !out.full) {
    throw Lhd_error{"usage", "H2D requires synth.place.mode=full", "macro realization includes legal cell placement"};
  }
  namespace mp = DreamPlace::native::macro;
  try {
    for (const auto& spec : mp::parameter_specs()) {
      const std::string key   = "place.macro." + std::string(spec.name);
      auto              value = synth_set(opts, key, spec.default_value);
      if (spec.kind == mp::ParameterKind::boolean) {
        if (value != "true" && value != "false" && value != "1" && value != "0" && value != "on" && value != "off") {
          throw std::invalid_argument("expected boolean for " + key);
        }
        value = truthy(value) ? "true" : "false";
      }
      mp::set_parameter(out.macro_parameters, spec.name, value);
    }
    // Explicit global placement grid/worker settings are inherited unless a
    // corresponding H2D-specific setting was supplied.
    if (!std::any_of(opts.sets.begin(), opts.sets.end(), [](const auto& s) { return s.first == "synth.place.macro.bins"; })) {
      out.macro_parameters.bins = out.bins;
    }
    if (!std::any_of(opts.sets.begin(), opts.sets.end(), [](const auto& s) { return s.first == "synth.place.macro.threads"; })) {
      out.macro_parameters.threads = out.threads;
    }
    if (!opts.gui_worker_id.empty()) {
      out.macro_parameters.threads = std::clamp(out.macro_parameters.threads, 1, out.threads);
    }
    out.macro_parameters.validate();
  } catch (const std::invalid_argument& error) {
    throw Lhd_error{"usage", "invalid synth.place.macro parameter", error.what()};
  }
  out.tracks_file = synth_set(opts, "place.tracks", "");
  if (!out.tracks_file.empty()) {
    check_inputs_exist({out.tracks_file});
  }
  out.rc_pessimism = number("place.rc_pessimism", "1");
  if (!std::isfinite(out.rc_pessimism) || out.rc_pessimism < 1) {
    throw Lhd_error{"usage", "invalid synth.place.rc_pessimism", "expected a finite multiplier >=1"};
  }
  {
    const auto wire = wire_rc_setting(opts);  // synth.wire_rc: one wire RC for synthesis and placement
    out.tech_rc_file = wire.file;
    if (!wire.automatic && wire.file.empty()) {
      out.resistance_ohm_um = wire.res_ohm_um;
      out.capacitance_ff_um = wire.cap_ff_um;
    }
  }

  return out;
}

// The timing target the run was asked to meet against what STA measured, so a
// reader (and the delay-driven decisions that feed on it) can tell "target met",
// "slightly missed" and "out of reach at this partition" apart. The target is the
// mapper's explicit `synth.delay` budget (ps) when set, else the first
// `create_clock -period` of the SDC (Liberty time units). Achieved is STA's
// worst endpoint delay of the top design. Empty when there is nothing to compare.
std::string timing_target_json(const std::string& abc_qor, const std::string& sta_qor, const std::string& sdc_path) {
  if (sta_qor.empty()) {
    return {};
  }
  rapidjson::Document sta;
  sta.Parse(sta_qor.c_str());
  if (sta.HasParseError() || !sta.IsObject() || !sta.HasMember("designs") || !sta["designs"].IsArray() || sta["designs"].Empty()
      || !sta.HasMember("time_unit") || !sta["time_unit"].IsString()) {
    return {};
  }
  const std::string unit  = sta["time_unit"].GetString();
  const double      to_ps = unit == "ns" ? 1e3 : unit == "us" ? 1e6 : unit == "ps" ? 1.0 : unit == "fs" ? 1e-3 : 0.0;
  const auto&       top   = sta["designs"][0];
  if (to_ps == 0.0 || !top.IsObject() || !top.HasMember("max_delay") || !top["max_delay"].IsNumber()) {
    return {};
  }
  const double achieved = top["max_delay"].GetDouble() * to_ps;
  double       target   = 0.0;
  std::string  source   = "none";
  if (!abc_qor.empty()) {
    rapidjson::Document abc;
    abc.Parse(abc_qor.c_str());
    // The technology-map report carries `delay_target_ps` (number or null); a
    // usyn report without a Liberty delay model says delay_unit=logic-levels.
    if (!abc.HasParseError() && abc.IsObject() && abc.HasMember("delay_target_ps") && abc["delay_target_ps"].IsNumber()
        && (!abc.HasMember("delay_unit") || !abc["delay_unit"].IsString()
            || std::string_view(abc["delay_unit"].GetString()) == "ps")) {
      const double v = abc["delay_target_ps"].GetDouble();
      if (v > 0) {
        target = v;
        source = "synth.delay";
      }
    }
  }
  if (source == "none" && !sdc_path.empty()) {
    std::ifstream     in(sdc_path);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    if (const auto at = text.find("-period"); at != std::string::npos) {
      char*        end = nullptr;
      const char*  b   = text.c_str() + at + 7;
      const double v   = std::strtod(b, &end);
      if (end != b && v > 0) {
        target = v * to_ps;
        source = "sdc";
      }
    }
  }
  if (source == "none") {
    return std::format(R"({{"source":"none","achieved_ps":{:.1f}}})", achieved);
  }
  const double slack       = target - achieved;
  const bool   met         = slack >= 0;
  // Beyond 25 % over, the timing objective is degenerate: every adder/shifter
  // choice lands on the same path, so trials rank on noise.
  const bool   unreachable = achieved > target * 1.25;
  if (unreachable) {
    livehd::diag::outcome("synth", "synth-target-unreachable", "unsupported")
        .msg(
            "timing target {:.0f} ps ({}) is out of reach: achieved {:.0f} ps (+{:.0f} %); delay-driven choices "
            "are degenerate here -- relax the target or compare designs by delay instead",
            target,
            source,
            achieved,
            (achieved / target - 1.0) * 100.0)
        .emit();
  }
  return std::format(R"({{"source":"{}","target_ps":{:.1f},"achieved_ps":{:.1f},"slack_ps":{:.1f},"met":{},"unreachable":{}}})",
                     source,
                     target,
                     achieved,
                     slack,
                     met ? "true" : "false",
                     unreachable ? "true" : "false");
}

// One JSON value from a sidecar file ("" when absent/empty), trailing
// whitespace stripped so it can ride RawValue into the envelope.
std::string slurp_json(const std::string& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return {};
  }
  std::string j((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  while (!j.empty() && (j.back() == '\n' || j.back() == '\r' || j.back() == ' ' || j.back() == '\t')) {
    j.pop_back();
  }
  return j;
}

std::string canon(const std::string& p) {
  std::error_code ec;
  const auto      c = fs::weakly_canonical(p, ec);
  return ec ? p : c.lexically_normal().string();
}

// True when `a` and `b` are the same directory or one lies inside the other.
bool paths_nest(const std::string& a, const std::string& b) {
  const auto ca     = fs::path(canon(a));
  const auto cb     = fs::path(canon(b));
  const auto inside = [](const fs::path& outer, const fs::path& inner) {
    return std::mismatch(outer.begin(), outer.end(), inner.begin(), inner.end()).first == outer.end();
  };
  return inside(ca, cb) || inside(cb, ca);
}

// Drop what an earlier `lhd synth` left under <root> so a reused --workdir
// runs exactly like a fresh one: the compiled library, the default netlist dir
// <root>/net (a run whose --emit-dir lg: relocates the netlist would otherwise
// leave an earlier run's netlist of an older design there), and every sidecar
// a mapper or STA run writes next to qor.json (an earlier run's timing.json or
// mapper report must never be declared, embedded or exported as this run's).
// The netlist dir is purged again right before the mapper fills it, wherever
// --emit-dir lg: puts it. An lg: input that lives under <root>/net (re-mapping
// an earlier run's netlist) is read by the compile first, so that dir is left
// alone here. The incremental caches live outside <root>.
void purge_synth_products(const std::string& root, const std::string& lg_dir, const std::vector<std::string>& lg_inputs) {
  std::error_code ec;
  fs::remove_all(lg_dir, ec);
  if (ec) {
    throw Lhd_error{"config", std::format("could not clear {}: {}", lg_dir, ec.message()), "check --workdir permissions"};
  }
  const std::string        qor = root + "/qor.json";
  std::vector<std::string> stale{qor, qor + ".provenance", root + "/timing.json"};
  const std::string        net = root + "/net";
  if (std::none_of(lg_inputs.begin(), lg_inputs.end(), [&](const std::string& in) { return paths_nest(in, net); })) {
    stale.push_back(net);
  }
  for (const auto& m : kMappers) {
    if (!m.report.empty()) {
      stale.push_back(std::format("{}.{}.json", qor, m.report));
      stale.push_back(std::format("{}.{}.artifacts", qor, m.report));
    }
  }
  for (const auto& p : stale) {
    fs::remove_all(p, ec);
    if (ec) {
      throw Lhd_error{"config", std::format("could not clear {}: {}", p, ec.message()), "check --workdir permissions"};
    }
  }
}

}  // namespace

int parse_macro_anchor_dead_space_refreshes(std::string_view text) {
  int value               = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value < -1 || value > 1000000) {
    throw Lhd_error{"usage", "invalid synth.place.macro.anchor.dead_space_refreshes", "expected an integer in [-1,1000000]"};
  }
  return value;
}

std::vector<double> parse_macro_anchor_milestones(std::string_view text) {
  std::vector<double> values;
  if (text.empty()) {
    return values;
  }
  for (size_t start = 0;;) {
    const auto        end = std::min(text.find(',', start), text.size());
    const std::string item(text.substr(start, end - start));
    char*             parsed_end = nullptr;
    const double      value      = std::strtod(item.c_str(), &parsed_end);
    if (parsed_end == item.c_str() || parsed_end != item.c_str() + item.size() || !std::isfinite(value)) {
      throw Lhd_error{"usage", "invalid synth.place.macro.anchor.milestones", "expected comma-separated finite overflows"};
    }
    values.push_back(value);
    if (end == text.size()) {
      return values;
    }
    start = end + 1;
  }
}

// `--set synth.<flag>` value, else `def` (kSynthSetOptions validated the name).
std::string synth_set(const Options& opts, std::string_view flag, std::string_view def) {
  std::string v{def};
  const auto  key = std::format("synth.{}", flag);
  for (const auto& [k, val] : opts.sets) {
    if (k == key) {
      v = val;
    }
  }
  return v;
}

// Resolve THE Liberty: synth.liberty, else the sky130 default under
// $LHD_TECH_DIR. `synth.liberty` is the ONE spelling every Liberty reader
// shares -- `lhd synth` (pass.abc + pass.opentimer) and the standalone
// `lhd pass abc` / `lhd pass opentimer` all resolve through here, so no two
// of them can ever fall back to a different file. A missing library is a
// directed missing_file error.
std::string resolve_liberty(const Options& opts) {
  std::string lib = synth_liberty_or_default(opts);
  if (lib.empty()) {
    throw Lhd_error{"missing_file",
                    "no Liberty cell library: neither --set synth.liberty nor $LHD_TECH_DIR is set",
                    "pass --set synth.liberty=cells.lib, or point LHD_TECH_DIR at a sky130 PDK (install one with `ciel`)"};
  }
  if (!fs::is_regular_file(lib)) {
    throw Lhd_error{"missing_file",
                    std::format("Liberty cell library not found: {}", lib),
                    "pass --set synth.liberty=cells.lib, or point LHD_TECH_DIR at a sky130 PDK (install one with `ciel`)"};
  }
  return lib;
}

namespace {
void synth_command_once(Options& opts, Result& res, const std::shared_ptr<livehd::placement::Placement_session>& placement_session,
                        bool placement_area_resume, unsigned legroute_area_restarts_used = 0);
}

// legroute can ask for a larger core (its plan rounds leave routing overflow, or the cells do not legalize, on a
// generated core): the whole command runs again at another utilization (synthesis reuses its ABC cache).
// With a utilization given, each restart lowers it as legroute asks, at most area_restarts times.
// With synth.place.utilization=0 the utilization is searched by bisection: the first point is area_search.start; a
// routable placement raises the lower bound and the next point is the middle of what is left above it, a failure
// lowers the upper bound and the next point is the middle below; it stops after area_restarts placements or when
// the bounds are area_search.tolerance apart, and the placement kept is routable (the best point placed once more
// when the last try failed).
static void synth_command_flow(Options& opts, Result& res) {
  const Result   start                 = res;
  const double   base_cells            = std::stod(synth_set(opts, "place.region.max_cells", "10000"));  // the mesh as asked
  const unsigned limit                 = unsigned(std::max(0.0, std::stod(synth_set(opts, "place.area_restarts", "12"))));
  const bool     search                = std::stod(synth_set(opts, "place.utilization", "0.30")) <= 0;
  // Monotonic area/mesh retries continue the same physical optimizer. The
  // bisection search may shrink the core and intentionally keeps independent solves.
  const auto     placement_session     = !search && truthy(synth_set(opts, "place.legroute", "true"))
                                             ? std::make_shared<livehd::placement::Placement_session>()
                                             : nullptr;
  bool           placement_area_resume = false;
  double         lo                    = search ? std::stod(synth_set(opts, "place.area_search.min", "0.4")) : 0;
  double         hi   = search ? std::clamp(std::stod(synth_set(opts, "place.area_search.max", "0.99")), lo, .99) : 1;
  double         cur  = search ? std::clamp(std::stod(synth_set(opts, "place.area_search.start", "0.8")), lo, hi) : 0;
  // the search remembers where it landed (workdir/place_search.txt): the next search starts there, bracketed by
  // a tenth, unless a start is given; an incremental run on the same workdir then confirms the core in two or
  // three placements instead of six
  const auto     memo = fs::path(opts.workdir) / "place_search.txt";
  if (search && !opts.workdir.empty() && fs::exists(memo)
      && std::ranges::none_of(opts.sets, [](const auto& kv) { return kv.first == "synth.place.area_search.start"; })) {
    std::ifstream in(memo);
    std::string   key;
    double        value = 0;
    while (in >> key >> value) {
      if (key == "utilization" && value > 0 && value < 1) {
        cur = std::clamp(value, lo, hi);
        lo  = std::max(lo, cur - .1);
        hi  = std::min(hi, cur + .1);
        std::fprintf(stderr, "lhd synth: core search starts from the remembered utilization %.4f (%s)\n", cur, memo.c_str());
      }
    }
  }
  const double tolerance   = std::stod(synth_set(opts, "place.area_search.tolerance", "0.02"));
  bool         found       = false;                                               // a routable placement exists at lo
  const double given       = std::stod(synth_set(opts, "place.density", "0.5"));  // the GP density as asked (0: follows)
  const double density_cap = std::stod(synth_set(opts, "place.legalize.bin.max_density", "0.8"));
  if (search) {
    opts.sets.emplace_back("synth.place.area_search", "true");
  }
  // The timed phases of a placement that does not finish (an area retry, a core search point) would be dropped by
  // `res = start`: they are carried into every later result, renamed "area_attempt<N>.<phase>", so the wall and CPU
  // of the attempts stay reported (reporting only: nothing reads them back).
  std::vector<std::pair<std::string, double>> carried_phases;
  std::vector<std::pair<size_t, double>>      carried_cpu;  // (index in carried_phases, CPU ms)
  unsigned                                    attempts_carried = 0;

  // the next placement: its utilization, the GP target density following it, and the region mesh variant
  const auto set_point = [&](double u, unsigned variant, const char* why) {
    {
      const size_t        first = std::min(res.phase_ms.size(), start.phase_ms.size() + carried_phases.size());
      std::vector<double> cpu(res.phase_ms.size(), -1);
      for (const auto& [row, cpu_ms] : res.phase_cpu_ms) {
        if (row < cpu.size()) {
          cpu[row] = cpu_ms;
        }
      }
      ++attempts_carried;
      for (size_t row = first; row < res.phase_ms.size(); ++row) {
        if (cpu[row] >= 0) {
          carried_cpu.emplace_back(carried_phases.size(), cpu[row]);
        }
        carried_phases.emplace_back(std::format("area_attempt{}.{}", attempts_carried, res.phase_ms[row].first),
                                    res.phase_ms[row].second);
      }
    }
    res = start;
    for (const auto& [i, cpu_ms] : carried_cpu) {
      res.phase_cpu_ms.emplace_back(res.phase_ms.size() + i, cpu_ms);
    }
    res.phase_ms.insert(res.phase_ms.end(), carried_phases.begin(), carried_phases.end());
    const double density = given > 0 && !search ? std::min(given, u + .05) : placement_search_density(u, density_cap);
    const double scale   = variant == 1 ? 1.25 : variant == 2 ? .8 : 1.0;
    opts.sets.emplace_back("synth.place.utilization", std::format("{:.4f}", u));
    // Four decimal places can round a computed target back up to the hard cap.
    opts.sets.emplace_back("synth.place.density", std::format("{:.17g}", density));
    opts.sets.emplace_back("synth.place.region.max_cells", std::format("{}", std::lround(base_cells * scale)));
    opts.sets.emplace_back("synth.place.mesh_variant", std::format("{}", variant));
    std::fprintf(stderr,
                 "lhd synth: %s: synth.place.utilization=%.4f density=%.17g region.max_cells=%ld (mesh variant %u)\n",
                 why,
                 u,
                 density,
                 std::lround(base_cells * scale),
                 variant);
  };
  // routing growths already taken: each restart rebuilds the placement options, so the count of core growths the
  // plan's leftover overflow asked for (capped by synth.place.legroute.area_restarts) is carried here
  unsigned legroute_area_restarts_used = 0;
  for (unsigned restarts = 0;; ++restarts) {
    bool ok = false;
    try {
      synth_command_once(opts, res, placement_session, placement_area_resume, legroute_area_restarts_used);
      ok = true;
    } catch (const livehd::placement::Placement_area_restart& restart) {
      if (!search) {  // the utilization legroute asks for
        if (restarts >= limit) {
          throw Lhd_error{"unsupported",
                          std::format("not routable: legroute asked for a larger core after {} restarts", restarts),
                          "lower synth.place.utilization, raise synth.place.area_restarts or relax the timing target"};
        }
        if (placement_session) {
          std::fprintf(stderr,
                       "lhd synth: area retry %u retains placement session: cold_starts=%u spent_iterations=%llu "
                       "selected_iteration=%d\n",
                       restarts + 1,
                       placement_session->cold_starts(),
                       placement_session->spent_iterations(),
                       placement_session->iteration());
          if (!opts.workdir.empty()) {
            placement_session->write((fs::path(opts.workdir) / std::format("placement_area_retry{}.json", restarts + 1)).string());
          }
        }
        placement_area_resume = true;
        if (restart.routing) {
          ++legroute_area_restarts_used;
        }
        set_point(restart.utilization, restart.mesh_variant, "restarting for routability");
        continue;
      }
      if (restart.mesh_variant > 0) {  // the same point with another region mesh
        set_point(cur, restart.mesh_variant, "the same point with another region mesh");
        continue;
      }
      hi = std::min(hi, cur);  // a failed point
    }
    if (!search) {
      return;
    }
    if (ok) {
      lo    = std::max(lo, cur);
      found = true;
    }
    std::fprintf(stderr,
                 "lhd synth: core search: utilization %.4f %s; routable up to %.4f, fails from %.4f\n",
                 cur,
                 ok ? "routable" : "not routable",
                 found ? lo : 0.0,
                 hi);
    const auto remember = [&] {  // where the search landed, for the next run on this workdir
      if (!opts.workdir.empty()) {
        std::ofstream out(memo);
        out << "utilization " << std::format("{:.4f}", lo) << "\ndensity "
            << std::format("{:.17g}", placement_search_density(lo, density_cap)) << '\n';
      }
    };
    if (restarts + 1 >= limit || hi - lo <= tolerance) {
      if (ok) {
        remember();
        return;  // the placement kept is this routable one
      }
      if (!found) {
        throw Lhd_error{
            "unsupported",
            std::format("not routable: no utilization between {:.3f} and {:.3f} routes within {} placements", lo, hi, limit),
            "lower synth.place.area_search.min, raise synth.place.area_restarts or relax the timing target"};
      }
      set_point(lo, 0, "core search: the best routable point placed once more");  // the last try failed
      synth_command_once(opts, res, placement_session, placement_area_resume);
      remember();
      return;
    }
    cur = std::clamp((lo + hi) / 2, lo, hi);
    set_point(cur, 0, ok ? "core search: denser" : "core search: sparser");
  }
}

// ---- incremental API: record, replay, and "already done" ---------------------
//
// With a --workdir, `<workdir>/synth/manifest.json` records the invocation (so
// `lhd synth` run inside that directory replays it) and the finished run's
// `synth` entry: a fingerprint of everything the result depends on plus the qor
// report. A rerun whose fingerprint still matches and whose artifacts are on
// disk does NO work and reports the stored qor again (`--stats` expands it).
// Only a replay takes that shortcut: the same full command typed again still
// runs the flow and reports its incremental tiers' hits.
// Reuse stays a speedup, never an oracle: anything the fingerprint cannot see
// (Verilog read through `--` flags/filelists) or that the caller asked to be
// written elsewhere (--emit/--emit-dir) always runs the flow.
namespace {
std::string synth_fingerprint(const Options& opts, const Result& res) {
  if (res.run_id.empty() || !opts.raw_args.empty() || opts.workdir.empty()) {
    return {};
  }
  // Display-only switches (`--stats`) must not make a finished run look new:
  // re-showing the stats is exactly what a replay is for.
  Options base = opts;
  std::erase_if(base.sets, [](const auto& kv) { return kv.first == "lhd.stats"; });
  std::string buf = compute_run_id(base);
  buf += std::format("|salts:{:x}:{:x}:{:x}:{:x}:{:x}",
                     livehd::kCompileSrcSalt,
                     livehd::abc::kAbcSrcSalt,
                     livehd::opentimer::kStaSrcSalt,
                     kPhysicalSrcSalt,
                     livehd::domplace::timing::kStageTimingSalt);
  // Every file named by an option (liberty, sdc, ...) is an input whose CONTENT
  // matters; run_id only sees the option text.
  std::vector<std::pair<std::string, std::string>> sets = opts.sets;
  std::ranges::sort(sets);
  for (const auto& [k, v] : sets) {
    std::error_code ec;
    if (!v.empty() && fs::is_regular_file(v, ec)) {
      const auto bytes = livehd::file_utils::read_file(v).value_or("");
      buf += std::format("|file:{}={:016x}", k, lh::woothash64(bytes.data(), bytes.size(), 1021));
    }
  }
  return std::format("{:016x}", lh::woothash64(buf.data(), buf.size(), 1021));
}
}  // namespace

void synth_command(Options& opts, Result& res) {
  const std::string fingerprint = synth_fingerprint(opts, res);
  std::string       root;
  if (!opts.workdir.empty()) {
    std::error_code ec;
    root = fs::absolute(opts.workdir, ec).string() + "/synth";
  }
  if (synth_set(opts,"place.chunk.run","flow")=="flow" && opts.replayed && !fingerprint.empty() && opts.incremental && opts.emits.empty() && opts.emit_dirs.empty()) {
    std::error_code ec;
    if (const auto entry = manifest_get(root, "synth");
        entry && fs::exists(root + "/qor.json", ec) && fs::exists(root + "/net", ec)
        && (!truthy(synth_set(opts, "route", "false")) || fs::is_regular_file(root + "/route/routed.def", ec))) {
      rapidjson::Document doc;
      doc.Parse(entry->c_str());
      if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("fingerprint") && doc["fingerprint"].IsString()
          && fingerprint == doc["fingerprint"].GetString() && doc.HasMember("qor") && doc["qor"].IsObject()) {
        rapidjson::StringBuffer                    sb;
        rapidjson::Writer<rapidjson::StringBuffer> w(sb);
        doc["qor"].Accept(w);
        res.qor_json = std::string{sb.GetString(), sb.GetSize()};
        res.recipe_steps.push_back(std::format("synth: up to date, nothing re-run ({})", root));
        return;
      }
    }
  }
  try {
    synth_command_flow(opts, res);
  } catch (const livehd::placement::Chunk_jobs_ready& ready) {
    set_crash_context({}, {});
    std::erase_if(res.outputs, [](const auto& path) { return !fs::exists(path); });
    res.outputs.push_back(ready.manifest);
    res.recipe_steps.emplace_back("pass.place.chunk_export");
    if (synth_set(opts, "place.chunk.run", "flow") == "feedback") {
      auto dir = fs::path(ready.manifest).parent_path() / "feedback";
      for (unsigned i = 1; fs::exists(dir); ++i) {
        dir = fs::path(ready.manifest).parent_path() / ("feedback-" + std::to_string(i));
      }
      // wait4 may include the pre-exec image's resident size on Linux.
      // Start a lightweight scheduler so the synthesis heap is never the
      // worker's starting image, even for the first tiny home.
      // A replay changes cwd first, so a relative argv[0] may no longer resolve: prefer the running image.
      std::error_code self_ec;
      const auto      self = fs::read_symlink("/proc/self/exe", self_ec);
      auto  exe = self_ec ? opts.invocation_argv.at(0) : self.string(), manifest = ready.manifest, destination = dir.string();
      char* argv[] = {exe.data(),
                      const_cast<char*>("place-chunks"),
                      manifest.data(),
                      const_cast<char*>("--out"),
                      destination.data(),
                      nullptr};
      pid_t child;
      // stdout carries lhd's result protocol; the scheduler and its workers (DREAMPlace prints to stdout) log to stderr.
      posix_spawn_file_actions_t actions;
      posix_spawn_file_actions_init(&actions);
      posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO);
      int error = posix_spawnp(&child, argv[0], &actions, nullptr, argv, environ);
      posix_spawn_file_actions_destroy(&actions);
      if (error) {
        throw Lhd_error{"io", "could not start chunk scheduler: " + std::string(std::strerror(error)), ""};
      }
      int   status = 0;
      pid_t waited;
      do {
        waited = waitpid(child, &status, 0);
      } while (waited < 0 && errno == EINTR);
      const bool rc = waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0;
      res.outputs.push_back((dir / "metadata.json").string());
      res.recipe_steps.emplace_back("pass.place.chunk_feedback");
      if (rc) {
        throw Lhd_error{"unsupported", "one or more local placements did not pass", "see " + (dir / "metadata.json").string()};
      }
    }
    res.qor_json = R"({"kind":"chunk_handoff","whole_design_placed":false})";
    return;
  }
  if (!root.empty() && !livehd::diag::sink().has_errors() && !res.qor_json.empty()) {
    // A Verilog filelist prevents the whole-flow shortcut, but not replay of
    // the command: the front end must inspect those dependencies again.
    if (!fingerprint.empty()) {
      rapidjson::StringBuffer                    sb;
      rapidjson::Writer<rapidjson::StringBuffer> w(sb);
      w.StartObject();
      w.Key("fingerprint");
      w.String(fingerprint.c_str());
      w.Key("qor");
      w.RawValue(res.qor_json.data(), res.qor_json.size(), rapidjson::kObjectType);
      w.EndObject();
      manifest_put(root, "synth", std::string_view{sb.GetString(), sb.GetSize()});
    }
    record_invocation(opts, "synth", opts.workdir, root);
  }
}

namespace {
// A placement the legalizer cannot close (DREAMPlace: insufficient row space, or macros that find no legal position
// at a high utilization: litepci's fakerams at 75%) on a generated core that may grow is too dense for the core:
// placement runs again at a lower utilization (place.area_step, at most place.area_restarts times). A given
// die/core/floorplan never grows.
bool density_failure(const std::exception& e, const livehd::placement::Options& po) {
  return po.allow_increase_area && po.generated_core
         && (dynamic_cast<const livehd::placement::Macro_placement_no_space*>(&e)
             || std::string_view(e.what()).find("legalization failed") != std::string_view::npos
             || std::string_view(e.what()).find("does not fit core") != std::string_view::npos);
}
// The cause of a density_failure for its log line: a node larger than the core is not a dense core, but the legroute
// widening holds every cell within half the core width (and plan.tile_cell_max caps its ratio), so it is the node's
// own size (a macro with its halo, a cell wider than a small core) and the larger core is the remedy.
std::string density_cause(const std::exception& e) {
  if (std::string_view(e.what()).find("does not fit core") != std::string_view::npos) {
    return " (a movable node, at its own size, is wider or taller than the core; legroute widening stays within half the "
           "core width)";
  }
  return {};
}
void synth_command_once(Options& opts, Result& res, const std::shared_ptr<livehd::placement::Placement_session>& placement_session,
                        bool placement_area_resume, unsigned legroute_area_restarts_used) {
  const double gui_invocation_start_s = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  setup_diag(opts, "synth");

  auto       ir          = gather_ir_inputs(opts, "synth");
  const bool has_sources = !opts.files.empty() || (opts.language == "verilog" && !opts.raw_args.empty());
  if (!has_sources && ir.lg_dirs.empty() && ir.ln_dirs.empty()) {
    throw Lhd_error{"usage",
                    "synth requires source files (.prp/.v/.sv) or ln:/lg: inputs",
                    "e.g. `lhd synth cpu.prp --top Cpu --workdir W` or `lhd synth lg:cpu_lg --top Cpu --emit-dir lg:net`"};
  }

  // ---- the synth.* knobs --------------------------------------------------
  // (`pass.abc.library` is refused for every command by check_known_set_passes:
  // synth.liberty is the one spelling, so no two Liberty readers can disagree.)
  const auto*       mapper        = find_mapper(synth_set(opts, "mapper", "abc"));  // validated by check_known_set_passes
  const auto        mapper_method = std::string{mapper->method};
  const auto        mapped_def    = synth_set(opts, "input_mapped_def", "");
  const bool        input_mapped  = !mapped_def.empty() || truthy(synth_set(opts, "input_mapped", "false"));
  const bool        mapped_output = input_mapped || mapper_maps_cells(opts, mapper_method);
  const std::string liberty       = mapped_output ? resolve_liberty(opts) : std::string{};
  bool              run_sta       = mapped_output && truthy(synth_set(opts, "timing", "true"));
  const bool        run_place     = truthy(synth_set(opts, "place", "false"));
  auto              place_options = run_place ? placement_options(opts) : livehd::placement::Options{};
  const bool isolated = !place_options.chunk_manifest.empty();
  if (!run_place && (synth_set(opts, "place.chunk.run", "flow") != "flow" || !synth_set(opts, "place.chunk.only", "").empty())) {
    throw Lhd_error{"usage", "chunk runs require synth.place=true", ""};
  }
  if(isolated)run_sta=false;
  place_options.liberty        = liberty;
  const bool fast_policy       = truthy(synth_set(opts, "place.policy.fast", "false"));
  place_options.runtime_policy = std::make_shared<livehd::placement::Mutation_policy>(
      livehd::placement::Mutation_policy{fast_policy || truthy(synth_set(opts, "place.policy.no_resynthesis", "false")),
                                         fast_policy || truthy(synth_set(opts, "place.policy.no_sizing", "false")),
                                         fast_policy || truthy(synth_set(opts, "place.policy.no_buffer_edits", "false"))});
  if (run_place && place_options.legroute && placement_session) {
    place_options.placement_session     = placement_session;
    place_options.placement_area_resume = placement_area_resume;
  }
  place_options.legroute_area_restarts_used = legroute_area_restarts_used;
  const auto* optimization_default = run_place && run_sta && place_options.full ? "true" : "false";
  const bool  run_resize           = !isolated && truthy(synth_set(opts, "place.resize", optimization_default));
  bool        run_resynth          = !isolated && truthy(synth_set(opts, "place.resynth", optimization_default));
  place_options.wl_resynth         = truthy(synth_set(opts, "place.wl_resynth", optimization_default));
  // Routing as the last stage: the router owns the final cell sites, so placement keeps the wished positions.
  const bool run_route = truthy(synth_set(opts, "route", "false"));
  if (run_route) {
    if (!run_place || !run_sta || !place_options.full || !place_options.final_cells || isolated) {
      throw Lhd_error{"usage", "synth.route requires full placement with synth.timing", "add synth.place=true"};
    }
    if (!place_options.clock_tree && place_options.floorplan.empty()) {
      throw Lhd_error{"usage", "synth.route needs the clock tree before routing", "drop synth.place.pcrs.clock=false"};
    }
    place_options.route_handoff = true;
  }
  // One legalization for a placement-only run too: optimization on wished positions, legal sites when the placed DEF
  // is produced (todo/livehd/3p-pnrflow.html, stages 2 and 3). Opt-in until it is compared on the HighTide designs.
  place_options.wished = run_route || truthy(synth_set(opts, "place.wished", "false"));
  place_options.wished_spread_new_only = truthy(synth_set(opts, "place.wished_spread_new_only", "false"));
  if (place_options.wished && (!run_place || !place_options.full || isolated)) {
    throw Lhd_error{"usage", "synth.place.wished requires full placement", "add synth.place=true"};
  }
  // Whole-color resynthesis inside the final phase: off unless asked for, and only where the cone step can run.
  place_options.color_resynth               = !isolated && truthy(synth_set(opts, "place.color_resynth", "false"));
  if (place_options.color_resynth) {
    if (!run_place || !run_sta || !place_options.full) {
      throw Lhd_error{"usage", "synth.place.color_resynth requires full placement with synth.timing", ""};
    }
    if (!livehd::synth::has_cone_provider("abc.color")) {
      throw Lhd_error{"usage", "synth.place.color_resynth requires the ABC mapper", "build lhd with ABC"};
    }
    const double percent = std::stod(synth_set(opts, "place.color_resynth.percent", "5"));
    const int    cells   = std::stoi(synth_set(opts, "place.color_resynth.max_cells", "20000"));
    if (!(percent >= 0 && percent <= 100) || cells < 0) {
      throw Lhd_error{"usage",
                      "invalid synth.place.color_resynth.percent or max_cells",
                      "percent is 0..100, max_cells is 0 or more"};
    }
    place_options.color_resynth_trigger   = percent / 100;
    place_options.color_resynth_max_cells = static_cast<unsigned>(cells);
  }
  // 2i-interact: the interactive session serves the whole run and keeps the process alive afterwards.
  std::shared_ptr<livehd::placement::gui::Session> gui_session;
  std::string                                      gui_video_out;
  const std::string gui_replay = synth_set(opts, "place.gui.replay", "");
  if (opts.gui || !gui_replay.empty()) {
    if (!run_place) {
      throw Lhd_error{"usage", "--gui needs placement", "add --set synth.place=true"};
    }
    livehd::placement::gui::Config gc;
    gc.centroid_strength = place_options.centroid_strength;
    // A replay may run later, after an input file was replaced at the same path.
    // Compare the physical inputs by content. Execution shares are local to the worker.
    auto                           inputs = place_options.lefs;
    inputs.insert(inputs.end(), opts.files.begin(), opts.files.end());
    for (const auto& list : {liberty, synth_set(opts, "macro_liberty", "")}) {
      std::istringstream paths(list);
      for (std::string file; std::getline(paths, file, ',');) {
        inputs.push_back(std::move(file));
      }
    }
    for (const auto& file : {mapped_def,
                             synth_set(opts, "place.pcrs.leaf_schedule", ""),
                             synth_set(opts, "place.pcrs.arrival_targets", ""),
                             synth_set(opts, "place.pcrs.clock_rc_fit", ""),
                             synth_set(opts, "place.pcrs.gate_activity", ""),
                             synth_set(opts, "sdc", ""),
                             place_options.floorplan,
                             place_options.seed_file,
                             place_options.tech_rc_file,
                             place_options.tracks_file}) {
      if (!file.empty()) {
        inputs.push_back(file);
      }
    }
    std::ranges::sort(inputs);
    auto hash = kPhysicalSrcSalt;
    for (const auto& file : inputs) {
      if (file.empty()) {
        continue;
      }
      hash = lh::woothash64(file.data(), file.size(), hash);
      if (auto bytes = livehd::file_utils::read_file(file)) {
        hash = lh::woothash64(bytes->data(), bytes->size(), hash);
      }
    }
    gc.source_identity = std::format("{:016x}", hash);
    for (const auto& [key, value] : opts.sets) {
      if (key == "lhd.jobs" || key.starts_with("synth.place.gui.")
          || key.starts_with("synth.place.explore.")) {
        continue;
      }
      hash = lh::woothash64(key.data(), key.size(), hash);
      hash = lh::woothash64(value.data(), value.size(), hash);
    }
    for (const auto& arg : opts.raw_args) {
      hash = lh::woothash64(arg.data(), arg.size(), hash);
    }
    gc.input_identity = std::format("{:016x}", lh::woothash64(opts.seed.data(), opts.seed.size(), hash));
    if (opts.metadata) {
      // The session binds applicable records once it knows the resolved design
      // name. JSON filenames and records belonging to other passes are not inputs.
      gc.intent = opts.metadata->json();
    }
    gc.policy              = *place_options.runtime_policy;
    gc.evaluator_policy    = place_options.runtime_policy;
    const bool resuming    = !opts.gui_replay.empty();  // after "replay from a checkpoint": replay, then interactive
    const bool pure_replay = !gui_replay.empty() && !resuming;
    gc.replay_path  = resuming ? opts.gui_replay : gui_replay;
    if (resuming) {
      const auto colon = opts.gui_resume.rfind(':');
      gc.resume_label  = opts.gui_resume.substr(0, colon);
      gc.resume_nth    = colon == std::string::npos ? 1 : std::atoi(opts.gui_resume.c_str() + colon + 1);
      gc.replay_limit_seq = opts.gui_replay_seq;
    }
    if (!pure_replay) {  // a local agent (an assistant, a script) talks to the page's session through this Unix socket
      gc.controller_executable = opts.invocation_argv.at(0);
      if (opts.gui_worker_socket.empty() && !opts.workdir.empty()) {
        std::filesystem::create_directories(std::filesystem::path(opts.workdir) / "synth/place");
      }
      gc.agent_socket
          = opts.gui_worker_socket.empty() ? livehd::placement::gui::default_agent_socket(opts.workdir) : opts.gui_worker_socket;
      gc.target                = opts.gui_worker_id.empty() ? "main" : opts.gui_worker_id;
      gc.batch_worker = opts.gui_worker_tier.starts_with("T");
      gc.timing_call_limit = opts.gui_timing_call_limit;
      gc.scoped_repair_worker   = opts.gui_worker_tier == "T3-scoped";
      gc.resynthesis_available = livehd::synth::has_cone_provider("abc");
      const bool repair_worker = opts.gui_worker_tier == "T3" || gc.scoped_repair_worker;
      gc.terminal_sizing = repair_worker ? opts.gui_repair_mode.contains("sizing") : run_resize;
      gc.terminal_buffering = repair_worker ? opts.gui_repair_mode.contains("buffering") : run_resize;
      gc.terminal_resynthesis = repair_worker ? opts.gui_repair_mode.contains("resynthesis") : run_resynth;
      gc.repair_limit = repair_worker ? opts.gui_repair_limit : 0;
      gc.repair_available      = place_options.full && place_options.final_cells && run_sta && !place_options.unresolved_def_nets;
      gc.heavy_jobs            = std::clamp(std::atoi(synth_set(opts, "place.explore.heavy_jobs", "1").c_str()), 0, 128);
      gc.explore_timeout       = std::max(1, std::atoi(synth_set(opts, "place.explore.timeout", "600").c_str()));
      gc.explore_worker        = synth_set(opts, "place.explore.worker", "auto");
      if (gc.explore_worker != "auto" && gc.explore_worker != "replay" && gc.explore_worker != "snapshot") {
        throw Lhd_error{"usage", "place.explore.worker expects auto, snapshot or replay", ""};
      }
      gc.snapshot_available = gc.target == "main" && run_sta && synth_set(opts, "timing.engine", "fast") == "fast";
      // auto -> 0 (inherit); an explicit value is a positive integer.
      const auto explore_auto = [&](const std::string& key) {
        const auto text = synth_set(opts, key, "auto");
        if (text == "auto") {
          return 0;
        }
        char*      end   = nullptr;
        const long value = std::strtol(text.c_str(), &end, 10);
        if (end == text.c_str() || *end != '\0' || value < 1 || value > 1000000000) {
          throw Lhd_error{"usage", std::format("synth.{} expects auto or a positive integer, got '{}'", key, text), ""};
        }
        return static_cast<int>(value);
      };
      gc.worker_memory_mb   = explore_auto("place.explore.memory_mb");
      if (opts.gui_worker_id.empty()) {
        const auto mb = explore_auto("place.explore.session_memory_mb");
        gc.session_root_pid = ::getpid();
        gc.session_memory_bytes = mb ? uint64_t(mb) << 20 : livehd::host_resources().ram / 2;
      }
      gc.worker_disk_mb     = std::max(1, std::atoi(synth_set(opts, "place.explore.disk_mb", "4096").c_str()));
      gc.history_result_mb  = std::max(1, std::atoi(synth_set(opts, "place.explore.history_mb", "16").c_str()));
      for (const std::string tier : {"T1", "T2", "T3", "T4", "foreground", "region"}) {
        auto key = tier;
        if (key[0] == 'T') {
          key[0] = 't';
        }
        const auto seconds = explore_auto("place.explore.timeout." + key);
        if (seconds > 0) {
          gc.tier_timeout[tier] = seconds;
        }
      }
      gc.explore_queue = std::clamp(std::atoi(synth_set(opts, "place.explore.queue", "8").c_str()), 1, 1024);
      gc.explore_open  = std::clamp(std::atoi(synth_set(opts, "place.explore.open", "12").c_str()), 1, 1024);
      const auto worker_threads = std::atoi(synth_set(opts, "place.explore.threads", "1").c_str());
      if (worker_threads < 1) {
        throw Lhd_error{"usage", "place.explore.threads requires a positive thread count", ""};
      }
      const auto ceiling = livehd::Job_manager::global().ceiling();
      gc.explore_threads = std::min(unsigned(worker_threads), std::max(1u, ceiling - 1));
      gc.explore_jobs  = std::clamp(std::atoi(synth_set(opts, "place.explore.jobs", "2").c_str()), 0, 128);
      if (opts.gui_worker_id.empty()) {
        const auto scorer = synth_set(opts, "place.explore.scorer", "");
        if (!scorer.empty()) {
          const std::filesystem::path floorplan
              = mapped_def.empty() ? std::filesystem::path{} : std::filesystem::absolute(mapped_def);
          const auto flow = synth_set(opts, "place.explore.flow", "");
          const auto name = floorplan.filename().string();
          if (mapped_def.empty() || flow.empty() || (name != "1_1_u60_floorplan.def" && name != "2_1_floorplan.def")) {
            throw Lhd_error{"usage", "T4 validation needs a PlaceReasoner-Bench mapped DEF and synth.place.explore.flow", ""};
          }
          gc.invocation_start_s = gui_invocation_start_s;
          gc.validation_args    = {"python3",
                                   std::filesystem::absolute(scorer).string(),
                                   floorplan.parent_path().parent_path().string(),
                                   "--flow",
                                   std::filesystem::absolute(flow).string(),
                                   "--aspect",
                                name == "2_1_floorplan.def" ? "2:1" : "1:1",
                                   "--openroad",
                                   synth_set(opts, "place.explore.openroad", "openroad")};
        }
        // Reconstruct normalized inputs; emit slots, result paths and mutable
        // caches are outputs of the parent and never enter the replay recipe.
        gc.worker_args = {gc.controller_executable, "synth", "--reader", opts.reader, "--seed", opts.seed};
        auto& args     = gc.worker_args;
        if (!opts.top.empty()) {
          args.insert(args.end(), {"--top", opts.top});
        }
        args.insert(args.end(), opts.files.begin(), opts.files.end());
        args.insert(args.end(), opts.metadata_files.begin(), opts.metadata_files.end());
        for (const auto& in : ir.lg_dirs) {
          args.push_back("lg:" + in);
        }
        for (const auto& in : ir.ln_dirs) {
          args.push_back("ln:" + in);
        }
        for (const auto& lib : opts.libs) {
          args.insert(args.end(), {"--lib", lib.kind + ":" + lib.path});
        }
        for (const auto& [key, val] : opts.sets) {
          if (key == "synth.place.gui.video" || key == "synth.place.gui.replay") {
            continue;
          }
          args.insert(args.end(), {"--set", key + "=" + val});
        }
        if (!opts.raw_args.empty()) {
          args.push_back("--");
          args.insert(args.end(), opts.raw_args.begin(), opts.raw_args.end());
        }
      }
    }
    {
      rapidjson::StringBuffer                    buf;
      rapidjson::Writer<rapidjson::StringBuffer> w(buf);
      w.StartObject();
      const auto entry = [&](const char* name, const std::string& value) {
        w.Key(name);
        w.String(value.c_str());
      };
      const auto paths = [&](const char* name, const auto& values) {
        w.Key(name);
        w.StartArray();
        for (const auto& value : values) {
          w.String(value.c_str());
        }
        w.EndArray();
      };
      auto cwd  = fs::current_path();
      auto repo = cwd;
      while (repo != repo.root_path() && !fs::exists(repo / ".git")) {
        repo = repo.parent_path();
      }
      entry("version", std::string(kVersion));
      entry("build", std::format("{:016x}", kPhysicalSrcSalt));
      entry("repository", fs::exists(repo / ".git") ? repo.string() : "");
      entry("cwd", cwd.string());
      entry("workdir", fs::absolute(workdir(opts)).string());
      entry("top", opts.top);
      paths("sources", opts.files);
      paths("sidecars", opts.metadata_files);
      paths("lefs", place_options.lefs);
      entry("liberty", liberty);
      entry("macro_liberty", synth_set(opts, "macro_liberty", ""));
      entry("sdc", synth_set(opts, "sdc", ""));
      entry("floorplan", place_options.floorplan);
      paths("argv", opts.invocation_argv);
      w.Key("set");
      w.StartObject();
      for (const auto& [key, value] : opts.sets) {
        entry(key.c_str(), value);
      }
      w.EndObject();
      entry("guide", "pass/place/PLACEREASON.md");
      w.EndObject();
      gc.hello = buf.GetString();
    }
    gc.token = opts.gui_token;  // a restart keeps the page's URL (and so its token); empty: a fresh random one
    const std::string gui_video = synth_set(opts, "place.gui.video", "");
    if (!gui_video.empty() && !gui_replay.empty()) {
      gc.video_dir = gui_video.ends_with(".mp4") ? gui_video + ".frames" : gui_video;
    }
    gui_video_out = gui_video.ends_with(".mp4") ? gui_video : std::string{};
    if (!opts.workdir.empty()) {
      gc.shot_dir = opts.workdir + "/synth/place/gui";
    }
    gc.port         = opts.gui_port;
    gc.open_browser = !opts.gui_no_open;
    gc.interactive  = opts.gui_interactive;
    if (gc.target == "main" && !opts.workdir.empty()) {
      gc.feedback_dir = opts.workdir + "/synth/place/feedback";
      if (!pure_replay) {
        gc.experiment_path = opts.workdir + "/synth/place/experiments.jsonl";
      }
    }
    gc.poll         = std::max(1, std::min(20, std::atoi(synth_set(opts, "place.gui.poll", "10").c_str())));
    gc.min_iters    = std::max(1, std::atoi(synth_set(opts, "place.gui.min_iters", "20").c_str()));
    gc.start_paused = truthy(synth_set(opts, "place.gui.pause", "false"));  // default: run untouched, the page just watches
    gc.history_every = std::max(1, std::atoi(synth_set(opts, "place.gui.history_every", "50").c_str()));
    gc.history_mb    = std::max(1, std::atoi(synth_set(opts, "place.gui.history_mb", "256").c_str()));
    gc.timing_budget = std::clamp(std::atoi(synth_set(opts, "place.gui.timing_budget", "10").c_str()), 0, 100);
    gc.trace_path   = pure_replay ? std::string{} : !opts.gui_trace.empty() ? opts.gui_trace : opts.workdir.empty() ? std::string{} : opts.workdir + "/synth/place/gui_trace.jsonl";
    if (!gc.trace_path.empty()) {
      std::filesystem::create_directories(std::filesystem::path(gc.trace_path).parent_path());
    }
    // Fork a region: the placer wrote its netlist, floorplan and seed positions; start a new `lhd synth --gui` on them
    // (a child process with its own page, port and token, free to run with other flags) and hand back its page.
    if (!opts.workdir.empty() && opts.gui_worker_id.empty()) {
      gc.region_args = {gc.controller_executable, "synth"};
      if (opts.gui_interactive) {
        gc.region_args.emplace_back("--gui-interactive");
      }
      for (const auto& [key, value] : opts.sets) {
        const auto                         bare = key.starts_with("synth.") ? key.substr(6) : key;
        static const std::set<std::string> region_owned{"input_mapped_def",
                                                        "place.die",
                                                        "place.core",
                                                        "place.floorplan",
                                                        "place.start_map",
                                                        "place.utilization",
                                                        "place.aspect",
                                                        "place.core_margin",
                                                        "place.gui.replay",
                                                        "place.gui.video",
                                                        "place.gui.poll",
                                                        "lhd.jobs"};
        if (!region_owned.contains(bare)) {
          gc.region_args.insert(gc.region_args.end(), {"--set", key + "=" + value});
        }
      }
    }
    gc.restart = [worker_id      = opts.gui_worker_id,
                  worker_socket  = opts.gui_worker_socket,
                  worker_tier    = opts.gui_worker_tier,
                  repair_limit   = opts.gui_repair_limit,
                  timing_limit   = opts.gui_timing_call_limit,
                  repair_mode    = opts.gui_repair_mode,
                  invocation     = opts.invocation_argv,
                  work_directory = opts.workdir,
                  trace_path     = gc.trace_path](const livehd::placement::gui::Restart_request& r) -> std::string {
      // Re-run the flow with the recorded actions up to the checkpoint under other flags: re-execute this process (same
      // pid, port and token, so the open page just reconnects). Caches that would skip the placement are removed.
      if (!r.from_start && (work_directory.empty() || trace_path.empty())) {
        return "restart needs --workdir (the action trace is what gets replayed)";
      }
      namespace fs = std::filesystem;
      std::error_code ec;
      const auto      resume_trace = trace_path + ".resume";
      if (!r.from_start) {
        fs::copy_file(trace_path, resume_trace, fs::copy_options::overwrite_existing, ec);
        if (ec) {
          return "cannot save the trace: " + ec.message();
        }
        if ((r.shift_x != 0 || r.shift_y != 0) && !livehd::placement::gui::shift_trace(resume_trace, r.shift_x, r.shift_y)) {
          return "cannot move the recorded actions into the new frame";
        }
      }
      if (!work_directory.empty()) {
        fs::remove_all(fs::path(work_directory) / "place_cache", ec);
        fs::remove_all(fs::path(work_directory) / "physical_cache", ec);
      }
      const auto bare = [](std::string k) { return k.starts_with("synth.") ? k.substr(6) : k; };
      std::vector<std::string> args;
      const auto&              in = invocation;
      args.push_back(in.empty() ? std::string{"lhd"} : in[0]);
      for (size_t i = 1; i < in.size(); ++i) {
        const auto& t = in[i];
        if (t == "--gui" || t == "--gui-no-open") {
          continue;
        }
        if ((t == "--gui-port" || t == "--gui-resume" || t == "--gui-replay" || t == "--gui-replay-seq" || t == "--gui-token") && i + 1 < in.size()) {
          ++i;
          continue;
        }
        if (t == "--set" && i + 1 < in.size()) {
          const auto key = in[i + 1].substr(0, in[i + 1].find('='));
          if (r.set.contains(key) || r.set.contains("synth." + bare(key)) || (key.starts_with("place.") && r.set.contains("synth." + key))) {
            ++i;
            continue;
          }
        }
        args.push_back(t);
      }
      auto                     raw = std::find(args.begin(), args.end(), "--");
      std::vector<std::string> tail(raw, args.end());
      args.erase(raw, args.end());
      for (const auto& [key, value] : r.set) {
        args.push_back("--set");
        args.push_back(key + "=" + value);
      }
      args.insert(args.end(), {"--gui", "--gui-no-open", "--gui-port", std::to_string(r.listen_port), "--gui-token", r.token});
      if (!r.from_start) {
        args.insert(args.end(), {"--gui-resume", r.label + ":" + std::to_string(r.nth), "--gui-replay", resume_trace, "--gui-replay-seq", std::to_string(r.seq)});
      }
      args.insert(args.end(), tail.begin(), tail.end());
      int inherited_table = -1;
      if (!worker_id.empty()) {
        inherited_table = fcntl(livehd::Job_manager::global().shared_fd(), F_DUPFD, 3);
        if (inherited_table < 0) {
          return "could not retain admission table across restart";
        }
        args.insert(args.begin() + 1,
                    {"--placement-worker",
                     std::to_string(getppid()),
                     worker_socket,
                     worker_id,
                     std::to_string(inherited_table),
                     worker_tier,
                     std::to_string(repair_limit),
                     repair_mode,
                     std::to_string(timing_limit)});
      }
      std::vector<char*> cargs;
      for (auto& a : args) {
        cargs.push_back(a.data());
      }
      cargs.push_back(nullptr);
      std::fflush(nullptr);
      ::execv(cargs[0], cargs.data());
      const int error = errno;
      if (inherited_table >= 0) {
        close(inherited_table);
      }
      return std::string("cannot re-execute lhd: ") + std::strerror(error);
    };
    gui_session = std::make_shared<livehd::placement::gui::Session>(gc);

    {  // the flags the page may edit: synth.place.* with the values this run uses
      std::string json = "[";
      bool        first = true;
      for (const auto& opt : kSynthSetOptions) {
        if (opt.name != "place" && !std::string_view{opt.name}.starts_with("place.")) {
          continue;  // exactly what `lhd list options synth.place` lists
        }
        if (std::string_view{opt.help}.starts_with("INTERNAL")) {
          continue;  // driver state, hidden from `list options` and from the panel
        }
        const auto esc = [](std::string_view s) {
          std::string out;
          for (const char c : s) {
            if (c == '"' || c == '\\') {
              out += '\\';
              out += c;
            } else if (c == '\n') {
              out += "\\n";
            } else {
              out += c;
            }
          }
          return out;
        };
        json += std::format(R"({}{{"name":"synth.{}","value":"{}","default":"{}","kind":"{}","ro":{},"help":"{}"}})", first ? "" : ",", opt.name,
                            esc(synth_set(opts, opt.name, opt.default_value)), esc(opt.default_value),
                            opt.kind == Synth_set_option::Kind::boolean ? "boolean" : opt.kind == Synth_set_option::Kind::integer ? "integer" : "text",
                            // synth.place itself must stay on for a placement session; source attributes have no run-wide value
                            opt.kind == Synth_set_option::Kind::source_only || opt.name == "place" ? "true" : "false",
                            esc(opt.help));
        first = false;
      }
      if (!pure_replay) {
        std::string error;
        if (!gui_session->start(&error)) {
          throw Lhd_error{"usage", "--gui: " + error, "check the socket and port"};
        }
      }
      gui_session->set_options_json(json + "]");
    }
    if (!pure_replay) {
      livehd::placement::gui::set_active_session(gui_session);
      gui_session->set_stages({{"fp", true, true}, {"macro", true, true}, {"macro_legalize", true, true}, {"final", true, true}, {"legalize", true, true}, {"edit", false, true}});
      std::fprintf(stderr, "lhd synth --gui: %s\n", gui_session->url().c_str());
      if (!gui_session->agent_socket().empty()) {
        std::fprintf(stderr, "lhd synth --gui agent socket (local, mode 0600): %s   (tools/lhd_gui.py --workdir W help)\n", gui_session->agent_socket().c_str());
        if (!opts.workdir.empty()) {  // where an agent finds it
          std::filesystem::create_directories(std::filesystem::path(opts.workdir) / "synth/place");
          rapidjson::StringBuffer buffer;
          rapidjson::Writer<rapidjson::StringBuffer> pointer(buffer);
          pointer.StartObject();
          pointer.Key("socket");
          pointer.String(gui_session->agent_socket().c_str());
          pointer.Key("pid");
          pointer.Int(int(::getpid()));
          pointer.EndObject();
          const auto path = std::filesystem::path(opts.workdir) / "synth/place/gui_agent.json";
          if (const auto ec = livehd::file_utils::write_file_atomic(path, buffer.GetString()); ec) {
            throw Lhd_error{"io", "cannot publish GUI agent socket: " + ec.message(), path.string()};
          }
        }
      }
      if (gc.open_browser) {
        livehd::placement::gui::open_browser(gui_session->url());
      }
    }
    place_options.gui = gui_session;
  }
  struct Gui_finish {  // the flow is done: keep serving until the user presses finish (not after an error)
    std::shared_ptr<livehd::placement::gui::Session> session;
    int                                              uncaught;
    std::string&                                     video_out;
    std::string                                      workdir;
    ~Gui_finish() {
      if (session && std::uncaught_exceptions() == uncaught) {
        session->wait_finish();
        // Nothing is left to serve: stop the server so that the answer to `finish` is written to its end before
        // the process exits (a handler thread cut off at exit leaves the page with half an answer).
        session->stop_serving();
        if (!workdir.empty()) {
          const auto path = std::filesystem::path(workdir) / "synth/place/gui_agent.json";
          if (const auto record = livehd::file_utils::read_file(path); record) {
            rapidjson::Document pointer;
            pointer.Parse(record->c_str());
            if (pointer.IsObject() && pointer.HasMember("socket") && pointer["socket"] == session->agent_socket().c_str()) {
              std::error_code ignored;
              std::filesystem::remove(path, ignored);
            }
          }
        }
        if (session->replaying() && !video_out.empty() && session->video_frames() > 0
            && !livehd::placement::gui::make_video(session->config().video_dir, video_out)) {
          std::fprintf(stderr, "synth.place.gui.video: ffmpeg not found; the frames are in %s\n", session->config().video_dir.c_str());
        }
      }
    }
  } gui_finish{gui_session, std::uncaught_exceptions(), gui_video_out, opts.workdir};
  place_options.capture_exploration_end = opts.gui_worker_tier == "T2-end";
  place_options.gui_post_cts = opts.gui_worker_tier.empty() && truthy(synth_set(opts, "place.gui.post_cts", "false"));
  place_options.resynth_capture = synth_set(opts, "place.resynth.capture", "");
  if (opts.gui_worker_tier == "T3") {
    place_options.repair_trials = std::make_shared<livehd::placement::Options::Repair_trials>(
        livehd::placement::Options::Repair_trials{opts.gui_repair_limit, 0, false});
  }
  // Timing weights are the normal full-placement objective. Synthesis-only
  // and GP-only commands do not enter the full-placement refinement loop.
  bool       run_timing_place = !isolated && truthy(synth_set(opts, "place.timing_driven", run_place && place_options.full ? "true" : "false"));
  const bool macro_plan_only  = run_place && place_options.full && !place_options.final_cells;
  const bool build_pcrs_clock = run_place && place_options.full && place_options.clock_tree && !macro_plan_only;
  // A first tree switches the timers to a propagated clock for the steps before the final rebuild. By default there is
  // none: those steps time an ideal clock, and the tree is built once, from the optimized positions. On the first,
  // unbalanced tree the paths from input ports (their delay is set against an ideal clock) showed hold violations
  // that made the hold guard refuse every buffer sweep (eyeriss: 161 MHz with the first tree, 378 MHz without;
  // NVDLA O: 490 and 502 MHz).
  const bool initial_pcrs_clock = build_pcrs_clock && truthy(synth_set(opts, "place.pcrs.initial", "false"));
  // The provisional domino profile (pass.usyn.physical=domino_provisional,
  // pass/domplace) is opt-in, and every consumer it does not support is an
  // explicit usage error here: no default moves for it.
  Eprp_var::Eprp_dict usyn_sets;
  merge_sets(opts, "pass.usyn", usyn_sets);
  const bool        domino       = domino_profile(usyn_sets);
  // The profile reads the Liberty for logical output (pass.usyn.tmap=none)
  // too: its reference cells and CMOS estimate come from it.
  const std::string usyn_liberty = domino && liberty.empty() ? resolve_liberty(opts) : liberty;
  if (domino) {
    if (mapper_method != "pass.usyn") {
      throw Lhd_error{"usage", "pass.usyn.physical=domino_provisional needs synth.mapper=usyn", ""};
    }
    // bus order is on by default: two-row cells only refuse an explicit request
    const bool region_requested = !synth_set(opts, "place.region.busorder", "").empty()
                                  || truthy(synth_set(opts, "place.region.boundarypins", "false"))
                                  || truthy(synth_set(opts, "place.region.pinalign", "false"));
    if (run_place && !region_requested) {
      place_options.boundarypins.enabled = place_options.boundarypins.order = false;
    }
    if (run_place && (place_options.boundarypins.enabled || place_options.boundarypins.align)) {
      throw Lhd_error{"usage",
                      "detail-final region placement (busorder, boundarypins) needs single-row cells; the domino profile "
                      "places two-row cells",
                      "leave synth.place.region.busorder and synth.place.region.boundarypins off"};
    }
  }
  const int timing_rounds = std::stoi(synth_set(opts, "place.timing_rounds", "3"));
  if (timing_rounds < 1 || timing_rounds > 8) {
    throw Lhd_error{"usage", "synth.place.timing_rounds expects 1..8", ""};
  }
  if ((run_resize || run_timing_place || run_resynth) && (!run_place || !run_sta || !place_options.full)) {
    throw Lhd_error{"usage", "physical optimization requires placement in full mode and OpenTimer", ""};
  }
  if (run_resynth && !livehd::synth::has_cone_provider("abc")) {
    throw Lhd_error{"unsupported", "cone resynthesis requires the ABC provider", ""};
  }
  if (run_place && !mapped_output) {
    throw Lhd_error{"usage", "placement requires technology-mapped output", "use pass.usyn.tmap=abc"};
  }
  if (find_slot(opts.emit_dirs, "def") && (!run_place || !place_options.full)) {
    throw Lhd_error{"usage", "def: output requires synth.place=true and synth.place.mode=full", ""};
  }
  if (!mapped_output && truthy(synth_set(opts, "timing", ""))) {
    throw Lhd_error{"usage", "logical-only USYN has no cells to time", "use tmap=abc or synth.timing=false"};
  }
  const bool        run_reduce = truthy(synth_set(opts, "reduce", "false"));
  const std::string sdc        = synth_set(opts, "sdc", "");
  const std::string spef       = synth_set(opts, "spef", "");
  if (run_place && !spef.empty()) {
    throw Lhd_error{"usage", "synth.spef cannot be combined with generated placement RC", ""};
  }
  // Native stage timing of the final placement (2d-domplace E): opt-in and
  // report-only, with or without the domino profile, never cached.
  const bool run_stage_timing         = truthy(synth_set(opts, "place.stage_timing", "false"));
  place_options.allow_missing_wire_rc = !run_sta && !run_timing_place && !run_resize && !run_resynth && !run_stage_timing;
  const bool stage_timing_complete    = truthy(synth_set(opts, "place.stage_timing.require_complete", "false"));
  double     stage_timing_uncertainty = 0;
  {
    const auto text          = synth_set(opts, "place.stage_timing.clock_uncertainty_ps", "0");
    char*      end           = nullptr;
    stage_timing_uncertainty = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || end != text.c_str() + text.size() || !std::isfinite(stage_timing_uncertainty)
        || stage_timing_uncertainty < 0) {
      throw Lhd_error{"usage", "synth.place.stage_timing.clock_uncertainty_ps expects a non-negative number of ps", ""};
    }
  }
  const auto stage_timing_port = synth_set(opts, "place.stage_timing.clock_port", "");
  if (!run_stage_timing && (stage_timing_complete || stage_timing_uncertainty != 0 || !stage_timing_port.empty())) {
    throw Lhd_error{"usage",
                    "synth.place.stage_timing.require_complete, clock_uncertainty_ps and clock_port need "
                    "synth.place.stage_timing=true",
                    ""};
  }
  std::optional<stage::Clock_spec>    stage_clock;
  std::unique_ptr<stage::Stage_timer> stage_timer;  // built once the placement LEFs are known
  if (run_stage_timing) {
    if (!run_place || !place_options.full || macro_plan_only) {
      throw Lhd_error{"usage", "synth.place.stage_timing needs a final placement", "set synth.place=true (full placement)"};
    }
    stage_clock = stage_timing_clock(stage_timing_port, usyn_sets, sdc, usyn_liberty);
  }
  // Post-legal domino sizing (2d-domplace G): opt-in, against stage timing.
  const bool                               run_domino_sizing = truthy(synth_set(opts, "place.domino_sizing", "false"));
  bool                                     domino_sizing_ran = false;  // this run wrote place/domino_sizing.json
  livehd::placement::Custom_sizing_options domino_sizing;
  domino_sizing.buffers = truthy(synth_set(opts, "place.domino_sizing.buffers", "true"));
  {
    const auto text         = synth_set(opts, "place.domino_sizing.trials", "64");
    unsigned   value        = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < 1 || value > 4096) {
      throw Lhd_error{"usage", "synth.place.domino_sizing.trials expects an integer in [1,4096]", ""};
    }
    domino_sizing.max_trials = value;
  }
  if (!run_domino_sizing && (!domino_sizing.buffers || domino_sizing.max_trials != 64)) {
    throw Lhd_error{"usage", "synth.place.domino_sizing.buffers and trials need synth.place.domino_sizing=true", ""};
  }
  if (run_domino_sizing && (!domino || !run_stage_timing)) {
    throw Lhd_error{"usage",
                    "synth.place.domino_sizing needs pass.usyn.physical=domino_provisional and synth.place.stage_timing=true",
                    "domino sizing accepts its trials on native stage timing"};
  }
  {
    std::vector<std::string> extra;
    if (!sdc.empty()) {
      extra.push_back(sdc);
    }
    if (!spef.empty()) {
      extra.push_back(spef);
    }
    check_inputs_exist(extra);
    if (!usyn_liberty.empty()) {
      res.inputs.push_back(usyn_liberty);
    }
    for (const auto& f : extra) {
      res.inputs.push_back(f);
    }
  }

  // ---- the workdir layout ---------------------------------------------------
  // <workdir>/synth/{lg,net,qor.json,timing.json}; workdir() mints a scratch dir
  // when the user named none (nothing under it is then a declared artifact).
  const bool user_workdir = !opts.workdir.empty();
  const bool explicit_io_resynth
      = std::any_of(opts.sets.begin(), opts.sets.end(), [](const auto& value) { return value.first == "synth.place.io_resynth"; });
  double io_resynth_percent = 0;
  try {
    const auto text    = synth_set(opts, "place.io_resynth", input_mapped ? "0" : "5");
    size_t     end     = 0;
    io_resynth_percent = std::stod(text, &end);
    if (end != text.size() || !std::isfinite(io_resynth_percent) || io_resynth_percent < 0 || io_resynth_percent > 100) {
      throw std::invalid_argument("percent");
    }
  } catch (const std::exception&) {
    throw Lhd_error{"usage", "synth.place.io_resynth expects a percent in [0,100]", "0 disables whole-color feedback"};
  }
  if (input_mapped && (io_resynth_percent > 0 || domino || run_reduce)) {
    throw Lhd_error{"usage", "synth.input_mapped cannot use mapping, cone reduction or whole-color feedback options", ""};
  }
  if (explicit_io_resynth && io_resynth_percent > 0 && !user_workdir) {
    throw Lhd_error{"usage", "synth.place.io_resynth needs --workdir", "use a separate workdir for each placement configuration"};
  }
  if (explicit_io_resynth && io_resynth_percent > 0
      && (!run_place || !place_options.full || !run_sta || mapper_method != "pass.abc")) {
    throw Lhd_error{"usage", "synth.place.io_resynth requires ABC full placement and OpenTimer", "use 0 to disable"};
  }
  if (gui_session && !sdc.empty()) {
    if (const auto clock_period = sdc_min_clock_period_ps(sdc, liberty)) {
      gui_session->set_clock_period_ps(*clock_period);
    }
  }
  std::shared_ptr<livehd::synth::Io_store> io_store;
  if (!macro_plan_only && io_resynth_percent > 0 && user_workdir && run_place && place_options.full && run_sta
      && mapper_method == "pass.abc") {
    const auto period = sdc.empty() ? std::nullopt : sdc_min_clock_period_ps(sdc, liberty);
    if (!period) {
      throw Lhd_error{"usage", "synth.place.io_resynth needs a resolvable SDC clock period", "set synth.sdc or disable io_resynth"};
    }
    io_store = std::make_shared<livehd::synth::Io_store>(opts.workdir + "/abc_cache",
                                                         *period,
                                                         opts.incremental,
                                                         std::format("{:016x}", livehd::opentimer::kStaSrcSalt));
  }
  const std::string root = workdir(opts) + "/synth";
  ensure_dir(root);
  const std::string lg_dir      = root + "/lg";
  const auto*       lg_emit     = find_slot(opts.emit_dirs, "lg");
  const auto*       report_emit = find_slot(opts.emit_dirs, "report");
  // --emit-dir lg: RELOCATES the mapped netlist (one copy, not two).
  const std::string net_dir     = lg_emit != nullptr ? lg_emit->path : root + "/net";
  if (paths_nest(net_dir, lg_dir)) {
    throw Lhd_error{"usage",
                    std::format("--emit-dir lg:{} is the flow's own compiled-design directory", net_dir),
                    "the mapped netlist goes to <workdir>/synth/net by default; name another directory"};
  }
  for (const auto& in : ir.lg_dirs) {
    if (paths_nest(in, lg_dir)) {
      throw Lhd_error{"usage",
                      std::format("lg:{} is the flow's own compiled-design directory under --workdir", in),
                      "synth never rewrites an lg: input; point it at the design library, or at a different --workdir"};
    }
  }

  // ---- 1. the design ----------------------------------------------------
  // `lhd compile` owns <root>/lg exactly as it owns any `--emit-dir lg:`:
  // sources, ln:, lg: and mixed linking all go through compile_command, and so
  // does the compile cache (a warm run restores the library generation into
  // the dir). The user's own emits are held back: they describe the NETLIST.
  //
  // <root>/lg is rebuilt from scratch every run. A compile MERGES into an
  // existing lg: library (a shared emit dir keeps other compiles' modules), so
  // a previous run's library would leak into this one. tolg now re-declares a
  // module's GraphIO exactly as the source does, but what is left still
  // matters:
  //   - a module the source no longer defines stays in the library and in the
  //     design this flow loads below: a Verilog compile never prunes one, and
  //     a Pyrope compile prunes only the leftovers of its own cache scope;
  //   - such a leftover still instantiating a module whose ports this run
  //     changes makes tolg refuse the compile (`stale-instance`);
  //   - the yosys reader still only ADDS ports, so renaming a top input
  //     `a` -> `a2` keeps both declared on one port id (pass.partition then
  //     refuses the library with `io-port-clash`);
  //   - the stale sidecars and <root>/net go with it (purge_synth_products).
  // Purging before the compile leaves the incremental
  // tiers intact: the compile cache restores its generation into the empty
  // dir (materialize_artifact_files clones each file on macOS and copies it
  // elsewhere, so <root>/lg never shares storage with the cache and removing
  // it never touches the cache), and the region caches live outside <root>.
  //
  // Cost: a warm all-clean run re-materializes the generation every time (the
  // total-restore fast path skips that only while <root>/lg still matches it).
  // On a 302-graph design (macOS clonefile) that is ~10-25 ms more in
  // compile.cache.lg_artifact of a ~240 ms warm synth; elsewhere it is a full
  // data copy. Purging only off the fast path needs compile_sources' own
  // decision, which is not known here before the sources are parsed.
  purge_synth_products(root, lg_dir, ir.lg_dirs);
  const std::vector<Typed_path> user_emits     = opts.emits;
  const std::vector<Typed_path> user_emit_dirs = opts.emit_dirs;
  opts.emits.clear();
  for (const auto& emit : user_emits) {
    if (emit.kind == "diagnostics") {
      opts.emits.push_back(emit);
    }
  }
  opts.emit_dirs = {
      Typed_path{"lg", lg_dir}
  };
  try {
    compile_command(opts, res);
  } catch (...) {
    // Frontend failures still owe the caller its requested diagnostics emit.
    // The temporary compile outputs must not hide that slot during unwinding.
    opts.emits     = user_emits;
    opts.emit_dirs = user_emit_dirs;
    throw;
  }
  opts.emits     = user_emits;
  opts.emit_dirs = user_emit_dirs;
  if (res.status != "pass") {
    return;
  }
  livehd::diag::sink().set_step("synth");

  Eprp_var var;
  load_lg_into_var(lg_dir, var);
  if (var.graphs.empty()) {
    throw Lhd_error{"config",
                    "the design compiled to no LGraphs -- nothing to synthesize",
                    "a type/constant-only unit has no module"};
  }
  if (user_workdir && std::find(res.outputs.begin(), res.outputs.end(), lg_dir) == res.outputs.end()) {
    // compile_command already declared it (the flow hands it `--emit-dir
    // lg:<root>/lg`), so an unconditional push listed the same directory twice
    // in the report and in the envelope's `outputs`.
    res.outputs.push_back(lg_dir);
  }

  // --top, resolved ONCE: a bare entity resolves to the unique `file.entity`
  // (with the standard fallback warning), a sole module needs no --top at all.
  // Every pass below receives the full name and matches it silently.
  auto              top_g = pick_top_graph(var, "", opts.top, "", "synth", "synth");
  const std::string top{top_g->get_name()};
  if (run_place) {
    const auto records = opts.metadata ? opts.metadata->select("livehd.physical.power_grid", top)
                                       : std::vector<const rapidjson::Value*>{};
    const auto pg = synth_set(opts, "place.pg", "");
    const auto taps = synth_set(opts, "place.handoff.taps", "");
    if (records.size() > 1) {
      throw Lhd_error{"config", "multiple power-grid records match this design", "keep one grid per design"};
    }
    const bool native_cts_default = place_options.full && place_options.clock_tree && (taps.empty() || truthy(taps));
    if (pg.empty() && (!records.empty() || (native_cts_default && livehd::physical::detect_tech_profile(
          place_options.technology().lef, livehd::physical::Tech_policy::power_grid)))) {
      place_options.pg = "auto";
      // The grid turned on by the native clock tree is a default, not a request: when a block macro of the LEF has no pin for
      // a grid net it cannot be connected, and failing the whole run for it hides the cause ("too dense"). Say so and run
      // without the grid; synth.place.pg=auto asks for it, and then the macro is reported by name.
      if (records.empty()) {
        const auto&       lef     = place_options.technology().lef;
        const auto* const profile = livehd::physical::detect_tech_profile(lef, livehd::physical::Tech_policy::power_grid);
        const auto        grid    = livehd::placement::power_grid_profile(*profile);
        for (const auto& [name, macro] : lef.macros) {
          if (!macro.klass.starts_with("BLOCK") || !livehd::physical::hard_macro(macro)) {
            continue;
          }
          for (int n = 0; n < 2; ++n) {
            if (std::ranges::none_of(grid.pin_names[n], [&](const auto& pin) { return macro.pins.contains(pin); })) {
              std::fprintf(stderr,
                           "lhd synth: native power grid left off: macro %s has no %s pin; set synth.place.pg=auto to require it\n",
                           name.c_str(),
                           grid.nets[n].c_str());
              place_options.pg = "none";
              break;
            }
          }
          if (place_options.pg == "none") {
            break;
          }
        }
        if (place_options.pg != "none" && !place_options.floorplan.empty()) {
          // A floorplan DEF that already carries its power grid (SPECIALNETS with entries) keeps it: a second grid over it
          // is not a default to turn on, and ended in final legalization as "too dense".
          const auto frame = livehd::physical::read_def(place_options.floorplan);
          if (std::ranges::any_of(frame.special_nets, [](const auto& net) {
                return (net.use == "POWER" || net.use == "GROUND") && !net.wires.empty();
              })) {
            std::fprintf(stderr, "lhd synth: preserving existing DEF power grid in %s\n", place_options.floorplan.c_str());
            place_options.pg = "none";
          }
        }
      }
    }
    if (place_options.pg != "none" && place_options.pg != "off") {
      if (taps.empty()) {
        place_options.handoff_taps = true;
      }
      if (!records.empty()) {
        const auto& tech = livehd::physical::resolve_tech_profile(place_options.technology().lef, place_options.pg,
                                                                  livehd::physical::Tech_policy::power_grid);
        place_options.tuned_pg = std::make_shared<const livehd::placement::Pg_profile>(
            livehd::placement::tuned_power_grid(tech, *records.front()));
      }
    }
  }
  if ((truthy(synth_set(opts, "place.preroute", "false")) || truthy(synth_set(opts, "place.satlegalize.route", "false")))
      && (!run_place || !run_sta || !place_options.full || macro_plan_only || !place_options.handoff_taps
          || place_options.pg == "none" || place_options.pg == "off")) {
    throw Lhd_error{"usage", "pre-routing requires final full placement, timing, handoff taps and native power grid", ""};
  }
  if (synth_set(opts, "place.pg.channel.patches", "").find_first_not_of(" \t\n\r\f\v") != std::string::npos
      && (!run_place || !place_options.full || macro_plan_only || !place_options.handoff_taps || place_options.pg == "none"
          || place_options.pg == "off")) {
    throw Lhd_error{"usage", "PG channels require final full placement, handoff taps and native power grid", ""};
  }
  opts.top = top;
  if (run_place) {
    set_placement_timing_weights(opts, place_options);
  }
  if (run_place && opts.metadata) {
    auto poses = livehd::placement::read_macro_state(*opts.metadata, top);
    if (!poses.empty()) {
      place_options.fixed_macro_poses = std::make_shared<const std::vector<livehd::placement::Macro_pose>>(std::move(poses));
    }
  }

  std::unique_ptr<Physical_cache> physical_cache;
  // An interactive (or replayed) session must run the placement: no whole-flow physical replay, no placement cache.
  if (user_workdir && opts.incremental && run_place && place_options.full && !gui_session) {
    auto        dependencies = place_options.lefs;
    std::string libraries    = liberty + "," + synth_set(opts, "macro_liberty", "");
    std::replace(libraries.begin(), libraries.end(), ',', ' ');
    std::istringstream paths(libraries);
    for (std::string path; paths >> path;) {
      dependencies.push_back(path);
    }
    for (const auto& path : {mapped_def,
                             sdc,
                             place_options.tech_rc_file,
                             place_options.tracks_file,
                             place_options.floorplan,
                             synth_set(opts, "place.pcrs.leaf_schedule", ""),
                             synth_set(opts, "place.pcrs.arrival_targets", ""),
                             synth_set(opts, "place.pcrs.clock_rc_fit", ""),
                             synth_set(opts, "place.pcrs.gate_activity", ""),
                             place_options.seed_file}) {
      if (!path.empty()) {
        dependencies.push_back(path);
      }
    }
    physical_cache = std::make_unique<Physical_cache>(fs::path(opts.workdir) / "physical_cache",
                                                      lg_dir,
                                                      physical_descriptor(opts, place_options, top),
                                                      std::move(dependencies));
  }

  // A small hierarchical design often maps better flat (constants and logic fold across instance ports, one
  // region instead of a wrapper per def); synth.flatten is off by default, so suggest it here.
  if (std::none_of(opts.sets.begin(), opts.sets.end(), [](const auto& kv) { return kv.first == "synth.flatten"; })) {
    constexpr uint64_t                         kSmallFlattenNodes = 10000;
    absl::flat_hash_map<hhds::Gid, hhds::Graph*> by_gid;
    hhds::Graph*                               flat_top = nullptr;
    for (const auto& g : var.graphs) {
      by_gid[g->get_gid()] = g.get();
      if (g->get_name() == top) {
        flat_top = g.get();
      }
    }
    // One view object: begin() and end() of two separate temporary views are not comparable.
    bool hierarchical = false;
    if (flat_top != nullptr) {
      auto instances = flat_top->grouped_hierarchy().instances();
      hierarchical   = instances.begin() != instances.end();
    }
    if (hierarchical) {
      const auto nodes = livehd::graph_util::flat_node_count(flat_top, [&](hhds::Gid gid) -> hhds::Graph* {
        const auto it = by_gid.find(gid);
        return it == by_gid.end() ? nullptr : it->second;
      });
      if (nodes <= kSmallFlattenNodes) {
        livehd::diag::warn("synth", "synth-flatten-small", "unsupported")
            .msg("'{}' is small ({} nodes flattened) and hierarchical: it may map better flat", top, nodes)
            .hint("--set synth.flatten=true (off by default; --set synth.flatten=false silences this)")
            .emit();
      }
    }
  }

  // ---- 2. repeated-cone reduction + coloring ---------------------------------
  // Always `synth`: the per-(def, color) regions are what keep a large design
  // inside pass.abc's memory admission and what its incremental reuse is keyed
  // on. The colors live on the in-memory graphs only — <root>/lg is NOT
  // rewritten: the coloring is seeded and deterministic, pass.abc digests
  // region CONTENT, and <root>/lg stays exactly the compile's output.
  if (run_reduce) {
    Eprp_var::Eprp_dict labels;
    labels["seed"]      = opts.seed;
    labels["top"]       = top;
    labels["min_nodes"] = "1";
    labels["max_nodes"] = "2";
    labels["min_count"] = "3";
    labels["min_win"]   = "1";
    merge_color_sets(opts, labels);
    labels["alg"] = "reduce";  // forced AFTER merge: a user --set color.alg never re-targets this step
    if (opts.stats) {
      labels["stats"] = "true";
    }
    run_step("pass.color", var, labels, opts, res);

    // reduce creates content-addressed pat_* definitions in the same in-memory
    // GraphLibrary. Eprp_var is a snapshot from before that rewrite, so append
    // the new definitions before synth coloring. A separate `lhd pass color`
    // command naturally reloads them from disk; the fused command must expose
    // the identical graph set without saving/reloading the compiled cache.
    absl::flat_hash_set<hhds::Gid> loaded;
    loaded.reserve(var.graphs.size());
    for (const auto& g : var.graphs) {
      if (g) {
        loaded.insert(g->get_gid());
      }
    }
    auto& lib = livehd::Hhds_graph_library::instance(lg_dir);
    for (const auto gid : lib.all_gids()) {
      if (!loaded.contains(gid)) {
        if (auto g = lib.get_graph(gid)) {
          var.add(g);
        }
      }
    }
  }
  // Kept for the join trials below: they color again with the same options.
  Eprp_var::Eprp_dict color_labels;
  if (!input_mapped) {
    Eprp_var::Eprp_dict labels;
    labels["alg"]        = "synth";
    labels["seed"]       = opts.seed;
    labels["top"]        = top;
    // The coloring profile follows the mapper: ABC wants the stop_* cuts (small
    // regions), the unate/domino mapper wants register-to-register colors.
    // Merged BEFORE the user's sets so an explicit pass.color.synth.* wins.
    // synth.partition decouples the region granularity from the mapper: the same
    // coloring profile can be requested for abc and usyn, so a QoR difference is
    // attributable to the mapper and not to a different partition.
    const auto partition = synth_set(opts, "partition", "coarse");
    labels["mapper"]     = partition == "coarse" ? std::string{"usyn"}
                           : partition == "fine" ? std::string{"abc"}
                                                 : std::string{mapper->color_profile};
    // Coarse regions for ABC are register-to-register cones under a SOFT size bound: a color grows past max_gate
    // only where no cut is free (pass/color/README.md). One color per overlapping cone set (flop_to_flop, what the
    // usyn/domino mapper needs) left a CPU as one region of most of the design; the soft bound splits it and is the
    // better result overall -- bp_uno -128 -> +438 ps, partition_c -230 -> -47, partition_p -161 -> -66, with
    // vortex, coralnpu, partition_o and sha3 40-70 ps behind one color. `pass.color.synth.flop_to_flop=true` asks
    // for the one-color form again.
    if (mapper_method == "pass.abc" && partition == "coarse") {
      labels["flop_to_flop"] = "false";
      labels["convex"]       = "true";
    }
    merge_color_sets(opts, labels);
    labels["liberty"] = liberty;
    if (labels["alg"] != "synth") {
      throw Lhd_error{"usage",
                      std::format("synth always colors with `synth` (got --set color.alg={})", labels["alg"]),
                      "another coloring is the manual flow: `lhd pass color <alg>` then `lhd pass abc`"};
    }
    if (opts.stats) {
      labels["stats"] = "true";
    }
    run_step("pass.color", var, labels, opts, res);
    color_labels = labels;
  }

  // The synthesis groups as colored: written now, and again if a join trial
  // changes the coloring.
  const auto write_groups = [&] {
    std::map<hhds::Gid, std::shared_ptr<hhds::Graph>> definitions;
    for (const auto& g : var.graphs) {
      if (g) {
        definitions[g->get_gid()] = g;
      }
    }
    std::map<hhds::Gid, uint64_t>        occurrences;
    std::vector<hhds::Gid>               order;
    std::set<hhds::Gid>                  visited;
    const std::function<void(hhds::Gid)> visit = [&](hhds::Gid id) {
      if (!visited.insert(id).second) {
        return;
      }
      auto it = definitions.find(id);
      if (it == definitions.end()) {
        return;
      }
      for (auto n : it->second->body().nodes()) {
        if (livehd::graph_util::type_op_of(n) == Ntype_op::Sub) {
          if (auto io = n.get_subnode_io()) {
            visit(io->get_gid());
          }
        }
      }
      order.push_back(id);
    };
    for (const auto& [id, g] : definitions) {
      if (g->get_name() == top) {
        occurrences[id] = 1;
        visit(id);
      }
    }
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
      for (auto n : definitions.at(*it)->body().nodes()) {
        if (livehd::graph_util::type_op_of(n) == Ntype_op::Sub) {
          if (auto io = n.get_subnode_io()) {
            occurrences[io->get_gid()] += occurrences[*it];
          }
        }
      }
    }
    std::string groups = "{\"schema_version\":1,\"top\":" + livehd::synth_attr::quote(top) + ",\"definitions\":[";
    bool        first  = true;
    for (const auto& graph : var.graphs) {
      if (!first) {
        groups += ",";
      }
      first      = false;
      groups    += "{\"module\":" + livehd::synth_attr::quote(graph->get_name())
                   + ",\"physical_instances\":" + std::to_string(occurrences[graph->get_gid()]) + ",\"specialized\":"
                   + (graph->get_name().find("__s_") != std::string_view::npos ? "true" : "false") + ",\"coloring\":";
      auto info  = graph->get_input_node().attr(livehd::attrs::coloring_info);
      groups    += info.has() ? std::string(info.get()) : "{}";
      if (auto policy = graph->get_input_node().attr(livehd::attrs::synth_policy); policy.has()) {
        groups += ",\"definition_policy\":" + std::string(policy.get());
      }
      groups            += ",\"members\":[";
      bool member_first  = true;
      for (auto node : graph->body().nodes()) {
        if (!member_first) {
          groups += ",";
        }
        member_first    = false;
        const auto sid  = node.attr(hhds::attrs::srcid).has() ? node.attr(hhds::attrs::srcid).get() : 0;
        groups         += std::format("{{\"node\":{},\"color\":{},\"source_id\":{}",
                                      node.get_debug_nid(),
                                      livehd::graph_util::node_color_of(node),
                                      sid);
        // The source locator turns the id into the file and line a person can open.
        if (sid != 0) {
          const auto span = graph->source_locator().resolve_spans(static_cast<hhds::SourceId>(sid)).primary;
          if (!span.is_null()) {
            groups
                += ",\"file\":" + livehd::synth_attr::quote(span.file) + ",\"line\":" + std::to_string(span.start_line.value_or(0));
          }
        }
        if (auto a = node.attr(livehd::attrs::synth_policy); a.has()) {
          groups += ",\"source_policy\":" + std::string(a.get());
        }
        groups += "}";
      }
      groups += "]}";
    }
    groups          += "]}";
    const auto path  = root + "/synth_groups.json";
    {
      std::ofstream out(path);
      if (!(out << groups << '\n')) {
        throw Lhd_error{"config", "cannot write synth_groups.json", "check workdir permissions"};
      }
    }
    if (user_workdir && std::find(res.outputs.begin(), res.outputs.end(), path) == res.outputs.end()) {
      res.outputs.push_back(path);
    }
  };
  if (!input_mapped) {
    write_groups();
  }

  // ---- 3. ABC tech-map --------------------------------------------------------
  const std::string qor_path = root + "/qor.json";
  var.synthesis_feedback     = io_store;
  std::map<std::string, std::string> io_mapper_options;
  if (input_mapped) {
    if (std::any_of(ir.lg_dirs.begin(), ir.lg_dirs.end(), [&](const auto& in) { return paths_nest(in, net_dir); })) {
      throw Lhd_error{"usage", "mapped output overlaps the input graph library", "choose another --emit-dir lg:"};
    }
    if (paths_nest(lg_dir, net_dir)) {
      throw Lhd_error{"usage", "mapped output overlaps the compiled input library", "choose another --emit-dir lg:"};
    }
    std::error_code ec;
    fs::remove_all(net_dir, ec);
    if (ec) {
      throw Lhd_error{"config", "cannot clear stale mapped output " + net_dir, ec.message()};
    }
    ensure_dir(net_dir);
    auto& output = livehd::Hhds_graph_library::instance(net_dir);
    if (!mapped_def.empty()) {
      if (!run_place) {
        throw Lhd_error{"usage", "synth.input_mapped_def requires placement and LEF technology", "set synth.place=true"};
      }
      const auto frame = livehd::physical::read_def(mapped_def);
      if (frame.design != top) {
        throw Lhd_error{"usage", "DEF DESIGN differs from the selected Verilog top", frame.design + " vs " + top};
      }
      try {
        auto unresolved = std::make_shared<std::vector<livehd::physical::Net>>();
        livehd::physical::mapped_graph(output, frame, place_options.technology().lef, unresolved.get());
        if (!unresolved->empty()) {
          if (run_resize || run_stage_timing || truthy(synth_set(opts, "place.resynth", "false"))
              || truthy(synth_set(opts, "place.wl_resynth", "false"))) {
            throw std::invalid_argument("directed repair or stage timing requires a unique driver on every connected net");
          }
          place_options.unresolved_def_nets = std::move(unresolved);
          run_sta = run_timing_place = run_resynth = place_options.wl_resynth = false;
          const auto message
              = std::format("{} undriven or multiply driven DEF nets retained for placement; directed timing unavailable",
                            place_options.unresolved_def_nets->size());
          livehd::diag::warn("pass.place", "unresolved-physical-net", "unsupported").msg("{}", message).emit();
          if (gui_session) {
            gui_session->set_note(message);
          }
        }
      } catch (const std::exception& error) {
        throw Lhd_error{"unsupported", std::string("exact DEF netlist import failed: ") + error.what(), mapped_def};
      }
      res.inputs.push_back(mapped_def);
    } else if (!livehd::copy_with_callees(output, livehd::Hhds_graph_library::instance(lg_dir), top)) {
      throw Lhd_error{"config", "could not import mapped design " + top, lg_dir};
    }
    livehd::Hhds_graph_library::save(net_dir);
    if (user_workdir || lg_emit != nullptr) {
      res.outputs.push_back(net_dir);
    }
    res.recipe_steps.emplace_back("synth.input_mapped");
  } else {
    std::error_code ec;
    fs::remove_all(net_dir, ec);  // a stale netlist must never shadow a region shell the mapper fills
    ensure_dir(net_dir);
    Eprp_var::Eprp_dict labels;
    labels["top"]             = top;
    labels["out"]             = net_dir;
    labels["qor"]             = qor_path;
    // ABC keeps its independent worker setting; USYN uses shared admission.
    labels["threads"]         = "0";
    labels["specialize"]      = synth_set(opts, "specialize", "true");
    labels["state_sweep"]     = synth_set(opts, "state_sweep", "true");
    labels["merge_registers"] = synth_set(opts, "merge_registers", "true");
    labels["flat_sweep"]      = synth_set(opts, "flat_sweep", "false");
    labels["boundary_bits"]   = synth_set(opts, "boundary_bits", "true");
    // satopt's `boundary` stage reads the final colors, so the mapper runs it on each graph right before it is cut (every
    // other stage ran in the compile step). On with pass.satopt=true when the stage is selected (the default set has it).
    if (satopt_setting(opts).value_or(false)) {
      std::string stages, budget;
      for (const auto& [key, value] : opts.sets) {
        if (key == "pass.satopt.stages") {
          stages = value;
        } else if (key.starts_with("pass.satopt.")) {
          const auto knob = std::string_view{key}.substr(std::string_view{"pass.satopt."}.size());
          if (std::find(livehd::satopt::kBudgetKeys.begin(), livehd::satopt::kBudgetKeys.end(), knob)
              != livehd::satopt::kBudgetKeys.end()) {
            budget += std::format("{}{}={}", budget.empty() ? "" : ",", knob, value);
          }
        }
      }
      if (const auto set = livehd::satopt::parse_stages(stages, livehd::satopt::Profile::shared);
          set && set->has(livehd::satopt::Stage::boundary)) {
        labels["satopt_boundary"] = "true";
        labels["satopt_budget"]   = budget;
      }
    }
    // Clock gating needs the Liberty's integrated clock-gate cell: without one the gated registers' clock would be computed
    // logic and the registers would stay native flops (no mapped DFF, no timing). The library decides, the user can still say
    // false.
    labels["clock_gate"]
        = synth_set(opts, "clock_gate", "true") == "true" && !livehd::liberty::resolve_dff_cells(liberty, "").icg_ladder.empty()
              ? "true"
              : "false";
    labels["clock_gate_min_bits"] = synth_set(opts, "clock_gate_min_bits", "16");
    labels["clock_gate_depth"]    = synth_set(opts, "clock_gate_depth", "1");
    // Each mapper receives its own labels. Native USYN does not inherit
    // ABC optimization settings; standalone dispatch uses the same rule.
    // Several coarse regions meet at ports the mapper buffered blind: with the soft bound the outputs read the
    // root of their buffer chain (synth.port_bypass; vortex -738 -> -177 ps). An explicit setting wins.
    if (mapper_method == "pass.abc" && synth_set(opts, "partition", "coarse") == "coarse" && synth_set(opts, "port_bypass", "").empty()) {
      labels["port_bypass"] = "true";
    }
    merge_mapper_sets(opts, mapper_method, labels);
    labels["library"] = usyn_liberty;  // synth.liberty is the one spelling (pass.abc.library is refused)
    if (domino) {
      // The abstracts use the placement LEFs (synth.lef, or the sky130 default
      // placement resolves); a synthesis-only run takes synth.lef as given.
      std::string lefs = run_place ? std::string{} : synth_set(opts, "lef", "");
      for (const auto& lef : place_options.lefs) {
        lefs += (lefs.empty() ? "" : ",") + lef;
      }
      domino_profile_labels(opts, lefs, labels);
    }
    if (mapper->timing_files) {
      labels["timing_files"] = liberty + (sdc.empty() ? "" : "," + sdc) + (spef.empty() ? "" : "," + spef);
    }
    if (opts.stats) {
      labels["stats"] = "true";
    }
    // Incremental region reuse: the same <workdir>/abc_cache the standalone
    // `lhd pass abc` uses, under the same gate (a user workdir + lhd.incremental).
    if (user_workdir && opts.incremental) {
      labels["cache_dir"] = (fs::path(opts.workdir) / mapper->cache_dir).string();
    }
    for (const auto& [key, value] : labels) {
      io_mapper_options.emplace(key, value);
    }

    // ---- join trials ------------------------------------------------------
    // The coloring lists the few cuts its depth rule could not decide
    // (pass.color.synth.join_trials). Each is mapped both ways -- the design
    // as colored, and with every listed pair folded -- and timed; a pair stays
    // folded only where the worst arrival through it improves by join_gain
    // percent. The region cache makes the second mapping cost the folded
    // regions only, and the final mapping below is then all cache hits.
    struct Join_trial {
      uint32_t a = 0, b = 0;
      int      color_a = 0, color_b = 0, color_joined = 0;
      unsigned depth = 0;
      double   split_ps = 0, joined_ps = 0;
      bool     kept = false;
    };
    const auto top_coloring = [&]() -> rapidjson::Document {
      for (const auto& g : var.graphs) {
        if (g && g->get_name() == top) {
          return livehd::coloring_info::read(*g);
        }
      }
      return {};
    };
    std::vector<Join_trial> join_trials;
    {
      const auto doc = top_coloring();
      if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("join_candidates") && doc["join_candidates"].IsArray()) {
        for (const auto& c : doc["join_candidates"].GetArray()) {
          if (c.IsObject() && c.HasMember("a") && c.HasMember("b") && c.HasMember("color_a") && c.HasMember("color_b")) {
            Join_trial t;
            t.a       = c["a"].GetUint();
            t.b       = c["b"].GetUint();
            t.color_a = c["color_a"].GetInt();
            t.color_b = c["color_b"].GetInt();
            t.depth   = c.HasMember("depth") ? c["depth"].GetUint() : 0;
            join_trials.push_back(t);
          }
        }
      }
    }
    if (!join_trials.empty() && (mapper_method != "pass.abc" || !labels.contains("cache_dir") || !mapped_output)) {
      livehd::diag::warn("synth", "join-trials-skipped", "unsupported")
          .msg("{} undecided cut(s) are not tried: a join trial maps the design twice and needs the ABC mapper with its "
               "region cache",
               join_trials.size())
          .hint("give --workdir and keep lhd.incremental on, or drop pass.color.synth.join_trials")
          .emit();
      join_trials.clear();
    }
    if (!join_trials.empty()) {
      const auto trial_root = root + "/join_trial";
      // The worst arrival in each top-level color of one mapping, by color id.
      const auto map_and_time = [&](const std::string& name) {
        const auto dir = trial_root + "/" + name;
        std::error_code trial_ec;
        fs::remove_all(dir, trial_ec);
        ensure_dir(dir);
        auto trial_labels   = labels;
        trial_labels["out"] = dir + "/net";
        trial_labels["qor"] = dir + "/qor.json";
        ensure_dir(trial_labels["out"]);
        run_step(mapper_method, var, trial_labels, opts, res);
        Eprp_var trial_net;
        load_lg_into_var(trial_labels["out"], trial_net);
        Eprp_var::Eprp_dict sta{
            {"files", liberty + (sdc.empty() ? "" : "," + sdc)}
        };
        sta["top"]   = top;
        sta["qor"]   = dir + "/timing.json";
        sta["stats"] = "true";
        sta["io_load"] = resolve_io_load(opts, liberty);
        merge_sets(opts, "pass.opentimer", sta);
        if (const auto macros = synth_set(opts, "macro_liberty", ""); !macros.empty()) {
          sta["extra_libs"] = macros;
        }
        run_step("pass.opentimer", trial_net, sta, opts, res);
        std::map<int, double> arrival;
        rapidjson::Document   doc;
        doc.Parse(slurp_json(sta["qor"]).c_str());
        if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("designs") && doc["designs"].IsArray()) {
          for (const auto& design : doc["designs"].GetArray()) {
            if (!design.IsObject() || !design.HasMember("colors") || !design["colors"].IsArray()) {
              continue;
            }
            for (const auto& row : design["colors"].GetArray()) {
              if (!row.IsObject() || !row.HasMember("module") || !row.HasMember("color") || !row.HasMember("max_arrival")) {
                continue;
              }
              // A color of the top's (flat) coloring names its region `<top>__...`.
              if (std::string_view{row["module"].GetString()}.starts_with(top + "__")) {
                auto& worst = arrival[row["color"].GetInt()];
                worst       = std::max(worst, row["max_arrival"].GetDouble());
              }
            }
          }
        }
        return arrival;
      };
      const auto recolor = [&](const std::vector<Join_trial>& folded, bool only_kept) {
        auto        again = color_labels;
        std::string pairs;
        for (const auto& t : folded) {
          if (!only_kept || t.kept) {
            pairs += std::format("{}{}:{}", pairs.empty() ? "" : ",", t.a, t.b);
          }
        }
        again["join"]        = pairs;
        again["join_trials"] = "0";  // the trial is the answer: no second round
        run_step("pass.color", var, again, opts, res);
      };

      const auto split = map_and_time("split");
      recolor(join_trials, false);
      {
        const auto doc = top_coloring();
        if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("joined") && doc["joined"].IsArray()) {
          for (const auto& j : doc["joined"].GetArray()) {
            for (auto& t : join_trials) {
              if (j.IsObject() && j.HasMember("a") && j.HasMember("b") && j.HasMember("color") && j["a"].GetUint() == t.a
                  && j["b"].GetUint() == t.b) {
                t.color_joined = j["color"].GetInt();
              }
            }
          }
        }
      }
      const auto joined = map_and_time("joined");
      double     gain   = 5;
      if (auto it = color_labels.find("join_gain"); it != color_labels.end() && !it->second.empty()) {
        gain = std::stod(it->second);
      }
      std::string report;
      for (auto& t : join_trials) {
        const auto sa = split.find(t.color_a);
        const auto sb = split.find(t.color_b);
        const auto jj = joined.find(t.color_joined);
        if (sa != split.end() && sb != split.end() && jj != joined.end() && t.color_joined != 0) {
          t.split_ps  = std::max(sa->second, sb->second);
          t.joined_ps = jj->second;
          t.kept      = t.split_ps > 0 && (t.split_ps - t.joined_ps) * 100.0 >= gain * t.split_ps;
        }
        report += std::format("{}{{\"a\":{},\"b\":{},\"depth\":{},\"color_a\":{},\"color_b\":{},\"color_joined\":{},\"split_ps\":{:.1f},"
                              "\"joined_ps\":{:.1f},\"kept\":{}}}",
                              report.empty() ? "" : ",",
                              t.a,
                              t.b,
                              t.depth,
                              t.color_a,
                              t.color_b,
                              t.color_joined,
                              t.split_ps,
                              t.joined_ps,
                              t.kept);
      }
      const auto kept = std::count_if(join_trials.begin(), join_trials.end(), [](const auto& t) { return t.kept; });
      {
        std::ofstream out(root + "/join_trials.json");
        out << "{\"schema_version\":1,\"gain_percent\":" << gain << ",\"trials\":[" << report << "]}\n";
      }
      if (user_workdir) {
        res.outputs.push_back(root + "/join_trials.json");
      }
      if (opts.stats) {
        std::print("synth[stats]: join trials: {} cut(s) mapped both ways, {} kept joined (gain >= {}%): [{}]\n",
                   join_trials.size(),
                   kept,
                   gain,
                   report);
      }
      res.recipe_steps.emplace_back(std::format("synth.join_trials.tried={}.kept={}", join_trials.size(), kept));
      recolor(join_trials, true);  // the coloring the design keeps
      if (kept != 0) {
        write_groups();
      }
    }
    run_step(mapper_method, var, labels, opts, res);
    const auto regions = apply_region_nesting(net_dir);  // a nested color becomes a submodule of its parent color
    if (user_workdir && !regions.empty()) {
      ensure_dir(root);
      write_color_index(regions, root + "/color_index.json");
      res.outputs.push_back(root + "/color_index.json");
    }
    if (user_workdir || lg_emit != nullptr) {
      Phase_timer phase(res, "lg.save");
      livehd::Hhds_graph_library::save(net_dir);
      res.outputs.push_back(net_dir);
    }
    if (user_workdir && fs::exists(qor_path)) {
      res.outputs.push_back(qor_path);
    }
  }
  const std::string abc_qor         = mapped_output && !input_mapped ? slurp_json(qor_path) : std::string{};
  // The mapper's own report (USYN endpoint selection and residual optimization).
  const bool        has_report      = !mapper->report.empty();
  const std::string report_path     = has_report ? std::format("{}.{}.json", qor_path, mapper->report) : std::string{};
  const std::string provenance_path = qor_path + ".provenance";
  const std::string artifact_path   = mapper_method == "pass.usyn" ? qor_path + ".usyn.artifacts" : std::string{};
  const std::string mapper_qor      = has_report ? slurp_json(report_path) : std::string{};
  // The domino model bundle pass.usyn published beside its report.
  const std::string bundle_path     = domino ? qor_path + ".domino" : std::string{};
  if (user_workdir && !mapper_qor.empty()) {
    res.outputs.push_back(report_path);
    res.outputs.push_back(provenance_path);
    if (!artifact_path.empty()) {
      res.outputs.push_back(artifact_path);
    }
    if (!bundle_path.empty()) {
      res.outputs.push_back(bundle_path);
    }
  }
  // The domino cells' Liberty for OpenTimer (empty without the profile or STA).
  std::string       domino_liberty_path;
  // hard macros (blackbox cells with a LEF MACRO): their Liberty files, read by the timers after synth.liberty
  const std::string macro_liberty = synth_set(opts, "macro_liberty", "");
  std::string       sram_liberty_path;  // the generated SRAM macros' Liberty (synth.memory=sram)
  const auto        extra_libs    = [&] {
    std::string list = domino_liberty_path;
    if (!sram_liberty_path.empty()) {
      list += (list.empty() ? "" : ",") + sram_liberty_path;
    }
    if (!macro_liberty.empty()) {
      list += (list.empty() ? "" : ",") + macro_liberty;
    }
    return list;
  };
  if (domino) {
    std::string why;
    const auto  sidecar = livehd::domplace::read_domino_sidecar(bundle_path, &why);
    if (!sidecar) {
      throw Lhd_error{"internal", "pass.usyn published no usable domino bundle", why};
    }
    if (run_place) {
      // Every LEF reader (placement, routing identity, DEF export) sees the
      // generated abstracts as one more cell LEF, and so does the cache.
      place_options.lefs.push_back(sidecar->lef.string());
      place_options.row_access                = sidecar->row_access;
      // Resize, buffer repair and cone resynthesis re-place their edits around the two-row cells.
      place_options.optimization_multirow_eco = livehd::placement::Multirow_eco_bounds{};
      for (const auto& [macro, halves] : sidecar->templates) {
        // Each master's rail twin: the template of the other start-row parity.
        const auto twin                         = sidecar->rail_twins.find(macro);
        place_options.multirow_templates[macro] = {halves, twin == sidecar->rail_twins.end() ? std::string{} : twin->second};
      }
      // U22: storage reset pins are reset pins of the one reset tree (synth.place.reset_fanout).
      for (const auto& entry : sidecar->catalog) {
        if (!entry.reset_pin.empty()) {
          place_options.reset_pins[entry.name] = {entry.reset_pin};
        }
        place_options.domino_rail_pins[entry.name] = entry.rails;
      }
      if (run_domino_sizing) {
        // The drive variants domino sizing may swap, from the sidecar catalog.
        std::vector<livehd::placement::Custom_variant> variants;
        for (const auto& entry : sidecar->catalog) {
          livehd::placement::Custom_variant v;
          v.name          = entry.name;
          v.family        = entry.family;
          v.register_cell = entry.register_cell;
          v.rank          = entry.rank;
          v.rails         = entry.rails;
          v.rails_ff      = entry.rails_ff;
          if (!entry.reset_pin.empty()) {
            v.rails.push_back(entry.reset_pin);  // the storage reset: one more input of the same interface
            v.rails_ff.push_back(entry.reset_ff);
          }
          v.clock        = stage::kDominoPins.clock;
          v.output       = stage::kDominoPins.output;
          v.area_um2     = entry.a_footprint_um2;
          v.estimate_um2 = entry.a_estimate_um2;
          v.width_dbu    = entry.width_dbu;
          v.clock_ff     = entry.clock_ff;
          v.drive        = entry.drive;
          variants.push_back(std::move(v));
        }
        try {
          place_options.custom_cells = livehd::placement::custom_catalog(std::move(variants));
        } catch (const std::exception& error) {
          throw Lhd_error{"internal", std::string("the domino bundle has no usable variant catalog: ") + error.what(), ""};
        }
      }
      if (physical_cache) {
        physical_cache->add_dependency(sidecar->lef.string());
        physical_cache->add_dependency((fs::path(bundle_path) / livehd::domplace::kBundleSidecar).string());
      }
    }
    if (run_sta) {
      const auto clock = stage_timing_clock(synth_set(opts, "place.stage_timing.clock_port", ""), usyn_sets, sdc, usyn_liberty);
      if (!(clock.period_ps > 0)) {
        throw Lhd_error{"usage",
                        "OpenTimer on a domino netlist needs a resolvable SDC clock period",
                        "set synth.sdc with one create_clock -period on the domino clock"};
      }
      domino_liberty_path = write_domino_liberty(usyn_liberty, bundle_path, clock.period_ps, root + "/domino_timing.lib");
      if (physical_cache && !domino_liberty_path.empty()) {
        physical_cache->add_dependency(domino_liberty_path);
      }
    }
  }

  // The selected logical or mapped netlist in the output library (in memory).
  Eprp_var net;
  load_lg_into_var(net_dir, net);
  if (net.graphs.empty()) {
    throw Lhd_error{"internal", mapper_method + " produced an empty netlist library", ""};
  }
  if (const auto memory_mode = effective_memory_mode(opts); mapped_output && (memory_mode == "sram" || memory_mode == "sram_fit")) {
    livehd::synth::Sram_tech tech;
    // Area, timing, pin loads and voltage scale with the mapped Liberty's smallest NOT
    // (liberty::tech_proxy); an explicit number overrides one quantity.
    std::string proxy_why;
    const auto  proxy = livehd::liberty::tech_proxy(liberty, &proxy_why);
    if (!proxy) {
      throw Lhd_error{"usage", "synth.memory=sram cannot derive the macro model from " + liberty + ": " + proxy_why, ""};
    }
    livehd::synth::scale_to_technology(tech, proxy->not_area, proxy->not_fo4_ps, proxy->not_cin_ff, proxy->voltage);
    const auto explicit_number = [&](const char* key) -> std::optional<double> {
      const auto text = synth_set(opts, key, "auto");
      if (text == "auto") {
        return std::nullopt;
      }
      char*      end   = nullptr;
      const auto value = std::strtod(text.c_str(), &end);
      if (text.empty() || *end != '\0' || !std::isfinite(value) || value <= 0) {
        throw Lhd_error{"usage", std::format("synth.{} must be auto or a positive number, not '{}'", key, text), ""};
      }
      return value;
    };
    if (const auto v = explicit_number("memory.um2_per_bit")) {
      tech.um2_per_bit = *v;
    }
    if (const auto v = explicit_number("memory.access_ns")) {
      tech.clk_to_q_ns = *v;
    } else if (!(proxy->not_fo4_ps > 0)) {
      throw Lhd_error{"usage",
                      std::format("synth.memory=sram: the Liberty NOT {} has no delay tables for an FO4 estimate", proxy->not_cell),
                      "set synth.memory.access_ns"};
    }
    tech.min_bits = memory_max_bits(opts);
    std::fprintf(stderr,
                 "lhd synth: synth.memory=sram: model from %s (%.4g um2, FO4 %.3g ps): %.3g um2/bit, access %.3g ns\n",
                 proxy->not_cell.c_str(), proxy->not_area, proxy->not_fo4_ps, tech.um2_per_bit, tech.clk_to_q_ns);
    const auto sram  = livehd::synth::macro_memories(net.graphs, tech);
    for (const auto& [module, why] : sram.kept) {
      std::fprintf(stderr, "lhd synth: synth.memory=sram: '%s' stays a native memory instance: %s\n", module.c_str(), why.c_str());
    }
    if (!sram.macros.empty()) {
      ensure_dir(root);
      const auto lib_dir = root + "/sram", lef_path = root + "/sram.lef";
      ensure_dir(lib_dir);
      std::string lib_path;  // comma-separated: one file per macro
      {
        std::ofstream table(root + "/sram.txt");
        table << "macro\tbits\tentries\treads\twrites\twidth_um\theight_um\n";
        for (const auto& m : sram.macros) {
          table << m.name << '\t' << m.bits << '\t' << m.size << '\t' << m.read_ports << '\t' << m.write_ports << '\t' << m.width_um << '\t'
                << m.height_um << '\n';
        }
      }
      for (const auto& [macro, text] : sram.liberties) {
        const auto file = lib_dir + "/" + macro + ".lib";
        std::ofstream(file) << text;
        lib_path += (lib_path.empty() ? "" : ",") + file;
      }
      std::ofstream(lef_path) << "VERSION 5.7 ;\nBUSBITCHARS \"[]\" ;\n" << sram.lef << "END LIBRARY\n";
      sram_liberty_path = lib_path;
      if (run_place) {
        place_options.lefs.push_back(lef_path);
      }
      if (physical_cache) {
        for (const auto& [macro, text] : sram.liberties) {
          physical_cache->add_dependency(lib_dir + "/" + macro + ".lib");
        }
        physical_cache->add_dependency(lef_path);
      }
      double area = 0;
      uint64_t bits = 0;
      for (const auto& m : sram.macros) {
        area += m.width_um * m.height_um;
        bits += m.bits * m.size;
      }
      std::fprintf(stderr, "lhd synth: synth.memory=sram: %zu memories became macros (%.0f Kib, %.0f um2): %s/*.lib, %s\n", sram.macros.size(),
                   static_cast<double>(bits) / 1024.0, area, lib_dir.c_str(), lef_path.c_str());
    } else if (const auto lef_path = root + "/sram.lef"; std::filesystem::is_regular_file(lef_path) && std::filesystem::is_regular_file(root + "/sram.txt")) {
      // A warm run restores the mapped netlist from the cache: its memories already ARE the generated macros, so
      // there is nothing left to convert, but the timers and the placer still need the views the cold run wrote
      // (without the LEF, placement's growth inventory meets an unknown master). Reuse them when the restored
      // netlist instantiates any macro listed in sram.txt.
      std::set<std::string> listed;
      {
        std::ifstream table(root + "/sram.txt");
        std::string   line;
        std::getline(table, line);  // header
        while (std::getline(table, line)) {
          listed.insert(line.substr(0, line.find('\t')));
        }
      }
      bool used = false;
      for (const auto& g : net.graphs) {
        for (auto node : g->body().nodes()) {
          if (const auto io = node.get_subnode_io(); io && listed.contains(std::string(io->get_name()))) {
            used = true;
            break;
          }
        }
        if (used) {
          break;
        }
      }
      if (used) {
        std::string lib_path;
        for (const auto& macro : listed) {
          if (const auto file = root + "/sram/" + macro + ".lib"; std::filesystem::is_regular_file(file)) {
            lib_path += (lib_path.empty() ? "" : ",") + file;
          }
        }
        sram_liberty_path = lib_path;
        if (run_place) {
          place_options.lefs.push_back(lef_path);
        }
        if (physical_cache) {
          for (const auto& macro : listed) {
            if (const auto file = root + "/sram/" + macro + ".lib"; std::filesystem::is_regular_file(file)) {
              physical_cache->add_dependency(file);
            }
          }
          physical_cache->add_dependency(lef_path);
        }
        std::fprintf(stderr, "lhd synth: synth.memory=sram: reusing %zu generated macro view(s) from %s\n", listed.size(), root.c_str());
      }
    }
  }

  std::string clock_structure_path;
  if (truthy(synth_set(opts, "pcrs.clock_report", "false"))) {
    if (!mapped_output) {
      throw Lhd_error{"usage", "synth.pcrs.clock_report requires a technology-mapped design", "select a technology mapper"};
    }
    Phase_timer phase(res, "pass.pcrs.clock_report");
    auto found = std::find_if(net.graphs.begin(), net.graphs.end(), [&](const auto& g) { return g && g->get_name() == top; });
    if (found == net.graphs.end()) {
      throw Lhd_error{"internal", "mapped top missing for the PCRS clock report", top};
    }
    std::string contents;
    for (const auto path : absl::StrSplit(liberty + "," + extra_libs(), absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
      auto text = livehd::liberty::read_liberty_file(std::string(path));
      if (!text) {
        throw Lhd_error{"io", "cannot read PCRS clock report Liberty", std::string(path)};
      }
      contents += *text;
      contents += '\n';
    }
    const auto report    = livehd::pcrs::clock_census(**found, contents);
    clock_structure_path = root + "/pcrs_clock_structure.json";
    std::ofstream out(clock_structure_path);
    out << report << '\n';
    out.close();
    if (!out) {
      throw Lhd_error{"io", "cannot write PCRS clock structure", clock_structure_path};
    }
    res.outputs.emplace_back(clock_structure_path);
    res.recipe_steps.emplace_back("pass.pcrs.clock_report");
  }

  std::unique_ptr<livehd::placement::Placement_peak> placement_peak;
  std::string                                        memory_profile_path, memory_context;
  std::shared_ptr<const std::string>                 measured_plan;
  // ---- placement: one persistent flat graph for physical outputs and STA ----
  hhds::GraphLibrary                  placed_library;
  std::unique_ptr<hhds::GraphLibrary> restored_library;
  std::unique_ptr<hhds::GraphLibrary> retry_library;
  std::shared_ptr<hhds::GraphLibrary> preroute_library;
  livehd::placement::Repair_result    repaired;
  livehd::placement::Repair_result    design_repaired;
  std::deque<livehd::placement::Repair_result> repair_loop_keep;  // the graph libraries of every repair-loop iteration, accepted or not
  std::string                         repair_loop_report;           // JSON array, one object per iteration
  livehd::placement::Repair_result    timed_placement;
  livehd::placement::Repair_result    virtual_expanded;  // the post-GP expansion of the virtual buffer trees
  livehd::placement::Repair_result    region_refined;  // keeps its graph library alive for the placement it returned
  livehd::placement::Repair_result    timing_kick;     // timing-driven placement reacting to the region refinement
  livehd::placement::Repair_result    sat_aligned;     // the SAT-legalization step (after resize/repair)
  bool                                sat_step_ran = false;
  livehd::placement::Repair_result    resynthesized;
  livehd::placement::Repair_result    initial_clock_placement;
  livehd::placement::Repair_result    finalized;
  std::vector<livehd::routing::Net_access> clock_access;  // landings of the clock nets the clock stage routed
  livehd::placement::Repair_result    domino_sized;
  std::string                         place_qor;
  std::string                         routed_def;  // synth.route: the routed DEF this command delivers
  std::vector<livehd::routing::Pin_slack> route_pin_slack;  // synth.route: the final placement's pin slacks, for the router
  int64_t                             tie_count = -1, tie_far_count = -1;  // tie cells, and those far from their load
  const std::string                   place_qor_path = root + "/place/qor.json";
  const fs::path                      route_dir = run_route ? fs::path(root) / "route" : fs::path{};
  std::optional<Lhd_error>            unroutable_stop;  // the global router failed (B5): raised once the outputs are written
  const std::string                   clock_sdc_path       = root + "/place/pcrs_clock.sdc";
  bool                                physical_clock_ready = false;
  fs::path                            previous_clock_report;
  if (run_place) {
    bool restored = false;
    if (physical_cache && place_options.chunk_manifest.empty()) {
      Phase_timer phase(res, "pass.place.restore");
      const auto  restored_net = root + "/repaired_net";
      restored                 = physical_cache->restore(restored_net, root + "/place", route_dir);
      if (restored) {
        physical_clock_ready = build_pcrs_clock && fs::is_regular_file(clock_sdc_path);
        for (const auto* suffix : {"/place/macro/metadata.json", "/place/metadata.json"}) {
          const auto               path = root + suffix;
          livehd::metadata::Bundle merged(place_options.metadata ? place_options.metadata->json() : "[]");
          if (fs::is_regular_file(path)) {
            auto cached = livehd::metadata::Bundle::read(path);
            merged.erase_selected("livehd.placement.state", top);
            for (const auto* klass : {"livehd.placement.state", "livehd.placement.hint_results", "livehd.placement.chunk_plan", "livehd.placement.chunk_results", livehd::placement::memory_sample_class}) {
              for (const auto* record : cached.select(klass, top)) {
                merged.replace(*record);
              }
            }
            // Replay advisory diagnostics once, from the final bundle only.
            if (std::string_view(suffix) == "/place/metadata.json") {
              for (const auto* record : cached.select("livehd.placement.hint_results", top)) {
                if (!record->HasMember("hints") || !(*record)["hints"].IsArray()) {
                  continue;
                }
                for (const auto& h : (*record)["hints"].GetArray()) {
                  if (!h.IsObject() || !h.HasMember("status") || !h["status"].IsString()) {
                    continue;
                  }
                  const std::string_view status = h["status"].GetString();
                  if ((status == "discarded" || status == "relaxed") && h.HasMember("id") && h["id"].IsString()
                      && h.HasMember("reason") && h["reason"].IsString()) {
                    livehd::diag::warn("pass.place", "placement-hint", "unsupported")
                        .msg("placement hint '{}': {} (cached {})", h["id"].GetString(), h["reason"].GetString(), status)
                        .emit();
                  }
                }
              }
            }
          }
          merged.write(path);
        }
        restored_library = std::make_unique<hhds::GraphLibrary>();
        restored_library->load(restored_net);
        const auto io = restored_library->find_io(top);
        if (!io || !io->get_graph()) {
          throw Lhd_error{"internal", "completed placement has no repaired top", restored_net};
        }
        net.graphs = {io->get_graph()};
        rapidjson::Document q;
        q.Parse(slurp_json(place_qor_path).c_str());
        if (q.HasParseError() || !q.IsObject()) {
          throw Lhd_error{"internal", "completed placement has invalid QoR", place_qor_path};
        }
        if (place_options.preroute.enabled && q.HasMember("preroute") && q["preroute"].IsObject()
            && q["preroute"].HasMember("accepted_nets") && q["preroute"]["accepted_nets"].IsUint64()
            && q["preroute"]["accepted_nets"].GetUint64() != 0) {
          auto       frame    = livehd::physical::read_def(root + "/place/out.def");
          const auto fixed    = std::count_if(frame.nets.begin(), frame.nets.end(), [](const auto& n) {
            return std::any_of(n.wires.begin(), n.wires.end(), [](const auto& w) { return w.type == "FIXED"; });
          });
          const auto replayed = livehd::physical::replay_routes(*io->get_graph(),
                                                                frame,
                                                                livehd::physical::route_technology_identity(place_options.lefs));
          if (replayed != static_cast<size_t>(fixed)) {
            throw Lhd_error{"internal", "completed placement graph/DEF routes disagree", restored_net};
          }
        }
        restored_library->save(net_dir);
        auto& a = q.GetAllocator();
        if (run_route) {
          routed_def = (route_dir / "routed.def").string();
          q["route"]["routed_def"].SetString(routed_def.c_str(), a);
          res.outputs.push_back(routed_def);
          res.outputs.push_back((route_dir / "findings.tsv").string());
        }
        if (q.HasMember("incremental") && q["incremental"].IsObject()) {
          auto& incremental = q["incremental"];
          if (incremental.HasMember("hit")) {
            incremental["hit"].SetBool(true);
          }
        }
        if (io_store) {
          const auto io_path  = root + "/place/io_resynth.json";
          const auto feedback = restored_io_report(slurp_json(io_path));
          std::ofstream(io_path) << feedback << '\n';
          rapidjson::Document io_report;
          io_report.Parse(feedback.c_str());
          q.RemoveMember("io_resynth");
          q.AddMember("io_resynth", rapidjson::Value(io_report, a), a);
          res.outputs.push_back(io_path);
        }
        q.AddMember("reused_final_state", true, a);
        rapidjson::StringBuffer                    buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        q.Accept(writer);
        place_qor = buffer.GetString();
        res.recipe_steps.emplace_back("pass.place.restore");
        res.outputs.push_back(net_dir);
      }
    }
    if (!restored && physical_cache && place_options.chunk_manifest.empty()
        && physical_cache->reason() != "no completed generation") {
      // A warm run that places again should say why: a full re-place of a large design costs as much as the cold run.
      livehd::diag::warn("synth", "physical-cache-miss", "io")
          .msg("completed placement not restored: {}", physical_cache->reason())
          .emit();
    }
    if (!restored) {
      const auto found
          = std::find_if(net.graphs.begin(), net.graphs.end(), [&](const auto& g) { return g && g->get_name() == top; });
      if (found == net.graphs.end()) {
        throw Lhd_error{"internal", "mapped top missing before placement", ""};
      }
      place_options.output_dir = root + "/place";
      if(place_options.fp_chunks){
        memory_profile_path = synth_set(opts, "place.chunk.profile", "");
        if (memory_profile_path.empty() && user_workdir) {
          memory_profile_path = opts.workdir + "/place_memory.json";
        }
        // Content of all LEF and Liberty views, platform and the downstream schedule.
        // Exclude the budget and metadata paths: one population can train many budgets.
        std::map<std::string, std::string> schedule;
        for (const auto& [key, val] : opts.sets) {
          if ((key.starts_with("synth.place.") || key.starts_with("synth.timing.") || key == "lhd.jobs")
              && !key.starts_with("synth.place.chunk.") && !key.starts_with("synth.place.gui.") && key != "synth.place.fp") {
            schedule[key] = val;
          }
        }
        std::string policy = std::format("placement-rss-v1:{}:{}:{}:{}:{}:{}:{}:{}",
                                         run_sta,
                                         run_timing_place,
                                         run_resize,
                                         run_resynth,
                                         synth_set(opts, "timing.engine", "fast"),
                                         place_options.threads,
                                         place_options.bins,
                                         place_options.macro_mode);
        for (const auto& [key, value] : schedule) {
          policy += std::format(":{}:{}:{}:{}", key.size(), key, value.size(), value);
        }
#ifdef __APPLE__
        policy += ":darwin";
#else
        policy += ":linux";
#endif
        memory_context
            = std::format("{:016x}-{:016x}", place_options.technology().content_hash, livehd::hash_util::fnv1a64(policy));
        if (isolated) {
          memory_context = std::format("home-v1:{:016x}:{}:{}:{}:{}",
                                       place_options.technology().content_hash,
                                       place_options.threads,
                                       place_options.chunk_seed_detail,
                                       place_options.iterations,
#ifdef __APPLE__
                                       "darwin"
#else
                                       "linux"
#endif
          );
        }
        place_options.chunk_predictor = std::make_shared<const livehd::placement::Chunk_predictor>(
            livehd::placement::load_chunk_predictor(memory_context, memory_profile_path, place_options.metadata.get()));
        if (!gui_session && !isolated) {
          placement_peak = std::make_unique<livehd::placement::Placement_peak>();
        }
      }
      if (place_options.full) {
        livehd::placement::initialize_growth_budget(**found, place_options);
        place_options.growth_budget->fraction     = place_options.growth_fraction;
        place_options.growth_budget->sizing_share = place_options.growth_sizing_share;
        place_options.growth_budget->electrical_fraction = place_options.growth_electrical;
      }
      if (physical_cache) {
        fs::path clock_hint;
        const auto hint = physical_cache->placement_hint(build_pcrs_clock ? &clock_hint : nullptr);
        if (!hint.empty()) {
          try {
            auto frame = livehd::physical::read_def(hint.string());
            if (frame.design == top) {
              // Surviving instance names retain useful positions across color
              // edits. restart_seed never inherits fixed status, old nets or RC;
              // new cells and all timing/legality are solved for this design.
              place_options.restart_seed = std::make_shared<livehd::physical::Floorplan>(std::move(frame));
              previous_clock_report      = std::move(clock_hint);
              res.recipe_steps.emplace_back("pass.place.seed");
            }
          } catch (const std::exception&) {
            // A missing/unreadable optional hint must not prevent a cold solve.
          }
        }
      }
      // These optional final-stage reports belong to this invocation, not a
      // prior routing policy in the reused workdir. Cache hits restore their
      // own reports above; recomputation must only publish newly produced ones.
      fs::remove(fs::path(place_options.output_dir) / "preroute.json");
      fs::remove(fs::path(place_options.output_dir) / "power_grid.json");
      fs::remove(fs::path(place_options.output_dir) / "pcrs_clock.json");
      fs::remove(clock_sdc_path);
      if (user_workdir && opts.incremental && !gui_session) {
        place_options.cache_dir = opts.workdir + "/place_cache";
      }
      Eprp_var timing_options;
      timing_options.dict = {
          {"files", liberty + (sdc.empty() ? "" : "," + sdc)},
          {  "top",                                      top},
          { "hier",                                  "false"}
      };
      timing_options.dict["io_load"] = resolve_io_load(opts, liberty);
      merge_sets(opts, "pass.opentimer", timing_options.dict);
      if (const auto extra = extra_libs(); !extra.empty()) {
        timing_options.dict["extra_libs"] = extra;
      }
      timing_options.dict["cache_dir"] = "";
      timing_options.dict["qor"]       = "";
      timing_options.set_stage_labels(timing_options.dict);
      net.physical_timing_session = std::make_shared<livehd::opentimer::Physical_session>(timing_options, place_options.threads);
      auto& timing_session        = *net.physical_timing_session;
      place_options.whatif        = &timing_session.whatif();
      std::string phase_step;
      std::string phase_log;
      // The session runs in-process (no run_step), so keep Liberty/timer prints off the protocol stdout here.
      // Nested redirects (calls from inside place()/repair, already logged) restore correctly.
      const auto  timing_log     = next_log_path(opts, "pass.opentimer.incremental");
      const auto& timing_tech    = place_options.technology().lef;
      const bool  timing_profile = truthy(synth_set(opts, "place.timing_profile", "false"));
      const livehd::placement::Prects_networks no_prects_exclusions;
      const auto                               timing_controls
          = [&](const livehd::placement::Prects_networks& controls) -> const livehd::placement::Prects_networks& {
        return physical_clock_ready ? no_prects_exclusions : controls;
      };
      const auto  estimate
          = [&](const livehd::placement::Ranking_view& state, livehd::opentimer::Physical_session::Purpose purpose) {
              Stdout_to_log redirect(timing_log);
              const auto&   controls = timing_controls(state.controls);
              const auto    before   = timing_session.statistics();
              auto          feedback = timing_session.evaluate(state.graph, state.parasitics, controls.timing_cuts, purpose);
              if (timing_profile) {
                const auto& after = timing_session.statistics();
                std::print(
                    "physical STA {}: {:.6f}s validation {:.6f}s reconcile {:.6f}s exclusions {:.6f}s propagation {:.6f}s feedback "
                    "{:.6f}s updated_nets {}\n",
                    after.evaluations,
                    after.seconds - before.seconds,
                    after.validation_seconds - before.validation_seconds,
                    after.reconcile_seconds - before.reconcile_seconds,
                    after.exclusions_seconds - before.exclusions_seconds,
                    after.propagation_seconds - before.propagation_seconds,
                    after.feedback_seconds - before.feedback_seconds,
                    after.updated_nets - before.updated_nets);
              }
              set_crash_context(phase_step, phase_log);
              return livehd::placement::prects_data_timing(std::move(feedback), controls);
            };
      // The ranking engine (2q-fasttimer E): OpenTimer's Elmore ranking, the native engine, or both with a comparison.
      const auto timing_engine = synth_set(opts, "timing.engine", "fast");
      if (timing_engine != "opentimer" && timing_engine != "fast" && timing_engine != "compare") {
        throw Lhd_error{"usage", "synth.timing.engine expects opentimer, fast or compare, got '" + timing_engine + "'", ""};
      }
      std::unique_ptr<livehd::timing::fast::Physical_ranker> fast_ranker;
      const auto                                             make_fast_ranker = [&]() {
        const auto read_text = [](std::string_view path) {
          auto text = livehd::liberty::read_liberty_file(std::string(path));
          if (!text) {
            throw Lhd_error{"io", "synth.timing.engine=fast cannot read " + std::string(path), ""};
          }
          return std::move(*text);
        };
        livehd::timing::fast::Physical_ranker::Options ranker_options;
        std::vector<std::string>                       loaded;  // the files of the setup corner, in order
        for (const auto path : absl::StrSplit(liberty, absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
          auto text = read_text(path);
          loaded.emplace_back(path);
          // Macro libraries (SRAM, hard macros) join the setup corner. A path listed twice (or equal to
          // synth.liberty) is read once; a macro library that synth.liberty already contains is merged by
          // the parser, which keeps an identical cell once and rejects a conflicting one.
          for (const auto extra : absl::StrSplit(extra_libs(), absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
            if (std::ranges::find(loaded, extra) != loaded.end()) {
              continue;
            }
            text += "\n" + read_text(extra);
            loaded.emplace_back(extra);
          }
          ranker_options.liberty_texts.push_back(std::move(text));
          ranker_options.corner_names.emplace_back(path);
          break;  // one corner for ranking; the min corner joins with hold (step H)
        }
        if (!sdc.empty()) {
          ranker_options.sdc_text = read_text(sdc);
        }
        // The same no-SDC defaults as the synthesis report: ideal clocks on the clock ports, every output loaded.
        ranker_options.default_constraints = true;
        ranker_options.propagate_clocks    = physical_clock_ready;
        ranker_options.output_load_ff
            = static_cast<float>(std::max(0.0, std::strtod(resolve_io_load(opts, liberty).c_str(), nullptr)));
        try {
          return std::make_unique<livehd::timing::fast::Physical_ranker>(std::move(ranker_options));
        } catch (const std::invalid_argument& error) {
          throw Lhd_error{"config",
                          std::string("synth.timing.engine=fast cannot load the Liberty corner: ") + error.what(),
                          "files read (synth.liberty, then generated SRAM and synth.macro_liberty): " + absl::StrJoin(loaded, ", ")
                              + ". A macro library already appended to synth.liberty need not be listed again in "
                                "synth.macro_liberty; two different models of one cell must not both be loaded."};
        }
      };
      const auto ensure_fast_ranker = [&] {
        if (!fast_ranker) {
          fast_ranker = make_fast_ranker();
        }
      };
      if (timing_engine == "fast") {
        // Ranking, detailed evaluation and the what-if edits of repair all run on the native engine; OpenTimer is
        // only used for the final report.
        ensure_fast_ranker();
        place_options.whatif = &fast_ranker->whatif();
      }
      const auto fast_rank = [&](const livehd::placement::Ranking_view& state) {
        Stdout_to_log redirect(timing_log);
        ensure_fast_ranker();

        auto feedback = fast_ranker->rank(state.graph, state.parasitics, timing_controls(state.controls).timing_cuts);
        if (timing_profile) {
          const auto& r = fast_ranker->engine()->report();
          std::print("fast engine: wns {:.1f} tns {:.1f} endpoints {} unclocked_endpoints {} unclocked_flops {} loops {}\n",
                     r.wns_ps, r.tns_ps, r.endpoints, r.unclocked_endpoints, r.unclocked_flops,
                     fast_ranker->bound()->netlist->loop_pins().size());
          for (const auto& u : fast_ranker->unsupported()) {
            std::print("fast unsupported: {}\n", u);
          }
          const auto& s = fast_ranker->statistics();
          std::print("fast rank {}: binds {} ({:.3f}s) remaps {} ({:.3f}s) wire {:.6f}s engine {:.6f}s feedback {:.6f}s bad_trees {} unresolved {}\n",
                     s.ranks,
                     s.binds,
                     s.bind_seconds,
                     s.remaps,
                     s.map_seconds,
                     s.wire_seconds,
                     s.engine_seconds,
                     s.feedback_seconds,
                     s.bad_trees,
                     s.unresolved_labels);
        }
        return livehd::placement::prects_data_timing(std::move(feedback), timing_controls(state.controls));
      };
      const auto compare_rankings = [&](const livehd::timing::Feedback& reference, const livehd::timing::Feedback& fast) {
        Stdout_to_log redirect(timing_log);
        if (!reference.ranking || !fast.ranking) {
          return;
        }
        const auto&         a = *reference.ranking;
        const auto&         b = *fast.ranking;
        std::vector<double> diffs;
        std::vector<std::tuple<double, std::string, double, double>> worst_labels;
        size_t              shown_only = 0;
        std::vector<std::pair<double, double>> pairs;  // (reference, fast) slack of the labels both time
        size_t              only_reference = 0, only_fast = 0, clock_mismatch = 0;
        for (size_t i = 0; i < a.layout->labels.size(); ++i) {
          const auto  j  = b.layout->find(a.layout->labels[i]);
          const bool  ra = std::isfinite(a.pins[i].slack);
          if (j >= b.pins.size()) {
            continue;
          }
          const bool fb = std::isfinite(b.pins[j].slack);
          clock_mismatch += a.pins[i].clock != b.pins[j].clock;
          if (ra && fb) {
            const double sa = a.pins[i].slack * reference.time_unit_ps, sb = b.pins[j].slack * fast.time_unit_ps;
            pairs.emplace_back(sa, sb);  // both in ps
            diffs.push_back(std::abs(sa - sb));
            worst_labels.emplace_back(std::abs(sa - sb), a.layout->labels[i], sa, sb);
          } else {
            only_reference += ra;
            only_fast += fb;
            if (ra && !fb && shown_only++ < 4) {
              std::print("compare only_reference: {} {:.1f} ps\n", a.layout->labels[i], a.pins[i].slack * reference.time_unit_ps);
            }
          }
        }
        std::ranges::sort(diffs);
        std::ranges::sort(worst_labels, std::greater<>());
        for (size_t i = 0; i < std::min<size_t>(4, worst_labels.size()); ++i) {
          const auto& [d, label, x, y] = worst_labels[i];
          std::print("compare outlier: {} reference {:.1f} fast {:.1f}\n", label, x, y);
        }
        const auto at = [&](double q) { return diffs.empty() ? 0. : diffs[std::min(diffs.size() - 1, size_t(q * double(diffs.size())))]; };
        double     worst_a = 0, worst_b = 0;
        for (const auto& [x, y] : pairs) {
          worst_a = std::min(worst_a, x);
          worst_b = std::min(worst_b, y);
        }
        // The most critical 1% of the reference: how many of them the engine puts in its own most critical 2%.
        std::ranges::sort(pairs);
        std::vector<double> fast_sorted;
        for (const auto& pair : pairs) {
          fast_sorted.push_back(pair.second);
        }
        std::ranges::sort(fast_sorted);
        const size_t top_count = std::max<size_t>(1, pairs.size() / 100);
        size_t       kept = 0;
        if (!fast_sorted.empty()) {
          const double cut = fast_sorted[std::min(fast_sorted.size() - 1, 2 * top_count)];
          for (size_t i = 0; i < std::min(top_count, pairs.size()); ++i) {
            kept += pairs[i].second <= cut;
          }
        }
        std::print("compare rank: pins {} only_reference {} only_fast {} clock_mismatch {} |dslack| p50 {:.2f} p90 {:.2f} p99 {:.2f} max "
                   "{:.2f} ps; worst reference {:.1f} fast {:.1f}; top1% kept {}/{}\n",
                   pairs.size(),
                   only_reference,
                   only_fast,
                   clock_mismatch,
                   at(.5),
                   at(.9),
                   at(.99),
                   diffs.empty() ? 0. : diffs.back(),
                   worst_a,
                   worst_b,
                   kept,
                   std::min(top_count, pairs.size()));
      };
      // 2i-interact: the panel shows the numbers every STA evaluation of the flow already computes (read-only).
      const auto show_timing = [&](const livehd::timing::Feedback& fb) {
        if (gui_session && fb.wns) {
          gui_session->set_timing(*fb.wns * fb.time_unit_ps, fb.tns ? *fb.tns * fb.time_unit_ps : std::nan(""), -1);
        }
      };
      const auto compare_detailed = [&](const livehd::timing::Feedback& reference, const livehd::timing::Feedback& fast) {
        Stdout_to_log redirect(timing_log);
        const auto    ps = [](const std::optional<double>& v, double unit) { return v ? *v * unit : std::nan(""); };
        std::print("compare detailed: wns {:.1f}/{:.1f} tns {:.0f}/{:.0f} hold_wns {:.1f}/{:.1f} delay {:.1f}/{:.1f} area {:.1f}/{:.1f} "
                   "violations {}/{} excess {:.2f}/{:.2f} (reference/fast)\n",
                   ps(reference.wns, reference.time_unit_ps), ps(fast.wns, fast.time_unit_ps),
                   ps(reference.tns, reference.time_unit_ps), ps(fast.tns, fast.time_unit_ps),
                   ps(reference.hold_wns, reference.time_unit_ps), ps(fast.hold_wns, fast.time_unit_ps),
                   reference.delay * reference.time_unit_ps, fast.delay * fast.time_unit_ps, reference.area, fast.area,
                   reference.violations, fast.violations, reference.electrical_excess, fast.electrical_excess);
        if (!reference.dense || !fast.dense) {
          return;
        }
        std::vector<double> setup, hold, arrival, slew;
        size_t              missing = 0;
        reference.for_each_pin([&](const std::string& label, const livehd::timing::Feedback::Pin& a) {
          const auto* b = fast.find_label(label);
          if (!b) {
            ++missing;
            return;
          }
          const auto add = [](std::vector<double>& out, const std::optional<double>& x, double ux, const std::optional<double>& y,
                              double uy) {
            if (x && y) {
              out.push_back(std::abs(*x * ux - *y * uy));
            }
          };
          add(setup, a.slack, reference.time_unit_ps, b->slack, fast.time_unit_ps);
          add(hold, a.hold_slack, reference.time_unit_ps, b->hold_slack, fast.time_unit_ps);
          add(arrival, a.arrival, reference.time_unit_ps, b->arrival, fast.time_unit_ps);
          add(slew, a.slew, reference.time_unit_ps, b->slew, fast.time_unit_ps);
        });
        const auto quant = [](std::vector<double>& v, double q) {
          if (v.empty()) {
            return 0.;
          }
          std::ranges::sort(v);
          return v[std::min(v.size() - 1, size_t(q * double(v.size())))];
        };
        const auto line = [&](const char* name, std::vector<double>& v) {
          std::ranges::sort(v);
          std::print("compare detailed {}: pins {} |diff| p50 {:.2f} p90 {:.2f} p99 {:.2f} max {:.2f} ps\n", name, v.size(),
                     quant(v, .5), quant(v, .9), quant(v, .99), v.empty() ? 0. : v.back());
        };
        line("slack", setup);
        line("hold_slack", hold);
        line("arrival", arrival);
        line("slew", slew);
        std::print("compare detailed: labels only in reference {}\n", missing);
      };
      const auto evaluate = [&](const livehd::placement::Result& state) {
        if (gui_session) {
          gui_session->solver_timing_call(true);
        }
        Phase_timer phase(res, "pass.opentimer.incremental");
        const auto  controls = physical_clock_ready ? livehd::placement::Prects_networks{}
                                                    : livehd::placement::prects_networks(timing_tech, state.floorplan, state.prects);
        if (timing_engine == "fast") {
          ensure_fast_ranker();
          Stdout_to_log redirect(timing_log);
          auto          fb = livehd::placement::prects_data_timing(
              fast_ranker->evaluate(state.graph, state.parasitics, controls.timing_cuts), controls);
          if (timing_profile) {
            const auto& s = fast_ranker->statistics();
            std::print("fast evaluate {}: binds {} ({:.3f}s) remaps {} ({:.3f}s) wire {:.3f}s engine {:.3f}s feedback {:.3f}s\n",
                       s.evaluations, s.binds, s.bind_seconds, s.remaps, s.map_seconds, s.wire_seconds, s.engine_seconds,
                       s.feedback_seconds);
          }
          show_timing(fb);
          return fb;
        }
        auto        fb       = estimate({state.graph, state.parasitics, controls}, livehd::opentimer::Physical_session::Purpose::detailed);
        if (timing_engine == "compare") {
          ensure_fast_ranker();
          Stdout_to_log redirect(timing_log);
          auto          fast = livehd::placement::prects_data_timing(
              fast_ranker->evaluate(state.graph, state.parasitics, controls.timing_cuts), controls);
          compare_detailed(fb, fast);
        }
        show_timing(fb);
        return fb;
      };
      const auto rank = [&](const livehd::placement::Ranking_view& state) {
        if (gui_session) {
          gui_session->solver_timing_call(false);
        }
        if (timing_engine == "fast") {
          Phase_timer phase(res, "pass.timing.fast_ranking");
          return fast_rank(state);
        }
        Phase_timer phase(res, "pass.opentimer.ranking");
        auto        reference = estimate(state, livehd::opentimer::Physical_session::Purpose::ranking);
        if (timing_engine == "compare") {
          compare_rankings(reference, fast_rank(state));
        }
        return reference;
      };
      // One invocation-wide budget for optional detailed trials, rather than a
      // fresh budget at each repair phase. Reserve two of eight evaluations for
      // final legalization and the standalone timing report. Ranking is free.
      const size_t eval_budget = place_options.eval_budget;
      // The detailed evaluations so far, by whichever engine runs them.
      const auto detailed_count = [&]() -> size_t {
        if (timing_engine == "fast") {
          return fast_ranker ? fast_ranker->statistics().evaluations : 0;
        }
        const auto& stats = timing_session.statistics();
        return stats.evaluations - stats.rankings;
      };
      const livehd::placement::Trial_admission admit_trial = [&] { return detailed_count() < eval_budget; };
      // Sizing and buffering are what fix electrical violations (a 271-load net with 44 ns of wire delay), so they are
      // never starved by the optional work that runs first: IO resynthesis and the region refinement evaluate
      // unconditionally and can spend the whole shared allowance (eyeriss: the Steiner buffering ran 0 attempts).
      // Each may always use a few evaluations of its own, counted from the first one it asks for. Sizing and
      // buffering do not share that allowance either: sizing runs first and keeps trying while timing fails, so on
      // a shared count it left buffering none (liteeth with several colors: 4 sizing attempts, 0 buffering attempts,
      // and a 159 fF segment of a synchronous reset at -1.2 ns that only a buffer fixes).
      constexpr size_t repair_allowance = 4;
      struct Own_allowance {
        size_t base    = 0;
        bool   started = false;
      };
      Own_allowance sizing_allowance, buffering_allowance;
      const auto    own_allowance = [&](Own_allowance& state) {
        const size_t used = detailed_count();
        if (!state.started) {
          state.started = true;
          state.base    = used;
        }
        return used < eval_budget || used - state.base < repair_allowance;
      };
      const livehd::placement::Trial_admission admit_sizing
          = [&] { return !place_options.mutation_policy().no_sizing && own_allowance(sizing_allowance); };
      const livehd::placement::Trial_admission admit_buffering
          = [&] { return !place_options.mutation_policy().no_buffer_edits && own_allowance(buffering_allowance); };
      // Whole-color resynthesis (synth.place.color_resynth): its own few evaluations, like sizing and buffering, so that
      // the trials before it cannot leave it none. Every flow of every color is one placement and one evaluation.
      Own_allowance                            color_allowance;
      const livehd::placement::Trial_admission admit_color
          = [&] { return !place_options.mutation_policy().no_resynthesis && own_allowance(color_allowance); };
      const std::vector<std::pair<std::string, livehd::synth::Cone_provider>> color_flows{
          {      "abc",
           [](const auto& logic, const auto& boundary, const auto& library) {
 return livehd::synth::map_cone("abc.color", logic, boundary, library);
 }},
          {"abc.delay",
           [](const auto& logic, const auto& boundary, const auto& library) {
 return livehd::synth::map_cone("abc.color.delay", logic, boundary, library);
 }},
      };
      unsigned                     color_serial = 0;
      std::set<std::string>        color_area_done;  // occurrences that already gave area back in this run
      // Set once the IO timing flow exists: whether a region's body was mapped with timing, and met it.
      std::function<int(uint32_t)> color_history;
      const auto                   color_request = [&](livehd::placement::Color_request::Goal goal) {
        livehd::placement::Color_request request;
        request.goal      = goal;
        request.trigger   = place_options.color_resynth_trigger;
        request.max_cells = place_options.color_resynth_max_cells;
        request.serial    = color_serial;
        if (goal != livehd::placement::Color_request::Goal::timing) {
          request.done = color_area_done;
        } else {
          request.history = color_history;
        }
        return request;
      };
      const livehd::placement::Trial_admission admit_refinement = [&] {
        // Leave room for sizing and buffer repair. Rejected placement trials
        // must not consume the entire shared allowance on overloaded designs.
        return admit_trial() && (!run_resize || detailed_count() < eval_budget - 2);
      };
      std::unique_ptr<livehd::placement::Io_timing_flow> io_flow;
      if (io_store) {
        const auto    io_log = next_log_path(opts, "pass.place.io_resynth");
        Phase_timer   phase(res, "pass.place.io_resynth.before");
        Stdout_to_log redirect(io_log);
        io_flow = std::make_unique<livehd::placement::Io_timing_flow>(*found,
                                                                      place_options,
                                                                      io_store,
                                                                      io_mapper_options,
                                                                      evaluate,
                                                                      io_resynth_percent);
        if (!place_options.mutation_policy().no_resynthesis) {
          (void)io_flow->before_placement();
        }
        color_history             = [&io_flow](uint32_t region) { return io_flow->target_history(region); };
        place_options.after_stage = [&, io_log](auto stage, const auto& state) {
          Phase_timer   io_phase(res, "pass.place.io_resynth");
          Stdout_to_log io_redirect(io_log);
          return !place_options.mutation_policy().no_resynthesis && io_flow->after_stage(stage, state);
        };
      }
      // `synth.place.unknown_const=zero` is a refinement of a don't-care, so say how many bits it touched.
      const auto note_unknown_tied = [](const livehd::placement::Result& r) {
        if (r.unknown_const_tied > 0) {
          livehd::diag::warn("synth", "unknown-const-tied-low", "unsupported")
              .msg("{} physical net bit(s) driven by an unknown (X) constant were tied low (synth.place.unknown_const=zero)",
                   r.unknown_const_tied)
              .hint("the RTL assigns 'x on a path that reaches mapped logic; any value is a legal refinement")
              .emit();
        }
      };
      place_options.optimization_pending = !macro_plan_only && (run_resize || run_timing_place || run_resynth || build_pcrs_clock);
      place_options.persist_parasitics   = !place_options.optimization_pending;
      // auto (the default) bypasses the synthesis buffers when synth.place.resize rebuilds the buffering in this run:
      // a mapping-time fanout tree groups loads before any position exists, so its buffers' loads end up scattered
      // and global placement cannot untangle them (HighTide minimax/litedram/sha3/liteeth HPWL 2.5/1.9/1.4/1.5x
      // OpenROAD's with them, 1.06/1.31/1.13/1.24x without). Timing placement and resynthesis alone do not rebuild
      // buffering, so without resize the synthesis buffers stay.
      const auto buffer_cleanup          = synth_set(opts, "place.buffer_cleanup", "auto");
      if (buffer_cleanup != "auto" && buffer_cleanup != "true" && buffer_cleanup != "false") {
        throw Lhd_error{"usage", "invalid synth.place.buffer_cleanup: " + buffer_cleanup, "expected auto, true or false"};
      }
      const bool run_buffer_cleanup = buffer_cleanup == "auto" ? run_resize && !macro_plan_only : buffer_cleanup == "true";
      std::unique_ptr<hhds::GraphLibrary>              seed_library;
      std::vector<std::unique_ptr<hhds::GraphLibrary>> prepared_libraries;
      bool                                             prepared_before = false;
      const auto                                       prepare_input   = [&]() {
        if (!place_options.full || !run_buffer_cleanup || place_options.mutation_policy().no_buffer_edits) {
          return *found;
        }
        Phase_timer phase(res, "pass.place.buffer_cleanup");
        auto        library = std::make_unique<hhds::GraphLibrary>();
        const auto  cleaned = livehd::placement::remove_synthesis_buffers(**found, *library, place_options);
        fs::create_directories(place_options.output_dir);
        const auto mode = prepared_before ? std::ios::app : std::ios::trunc;
        std::ofstream(place_options.output_dir + "/buffer_cleanup.jsonl", mode) << std::format(
            "{{\"removed\":{},\"boundary\":{},\"protected\":{},\"unsupported\":{},\"inverter_pairs\":{},\"virtual_trees\":{},"
            "\"clock_gates\":{}}}\n",
            cleaned.removed,
            cleaned.boundary,
            cleaned.protected_cells,
            cleaned.unsupported,
            cleaned.inverter_pairs,
            cleaned.virtual_trees.size(),
            cleaned.clock_gates);
        if (place_options.virtual_buffers) {
          place_options.virtual_buffer_trees
              = std::make_shared<const std::map<std::string, livehd::placement::Options::Virtual_buffer>>(
                  std::move(cleaned.virtual_trees));
          // Until the expansion realizes them, the fast timer times each overloaded virtual root as the balanced
          // tree it will become instead of a direct drive of every load (which made post-synthesis timing and the
          // placement weights seeded from it far too pessimistic).
          if (fast_ranker && !place_options.virtual_buffer_trees->empty()
              && livehd::debug::env<"LHD_NO_VIRTUAL_TREE_TIMING">() == nullptr) {
            auto roots = std::make_shared<std::map<std::string, livehd::timing::fast::Physical_ranker::Virtual_root>>();
            for (const auto& [label, tree] : *place_options.virtual_buffer_trees) {
              roots->emplace(label, livehd::timing::fast::Physical_ranker::Virtual_root{tree.master, place_options.virtual_buffer_fanout});
            }
            fast_ranker->set_virtual_roots(std::move(roots));
          }
        }
        prepared_libraries.push_back(std::move(library));
        prepared_before = true;
        return cleaned.graph;
      };
      if (place_options.fp_chunks || gui_session || (place_options.metadata && !place_options.metadata->select("livehd.placement.hints", top).empty())) {
        // Both buffer cleanup and the timing seed flatten this hierarchy.
        place_options.metadata_scopes = std::make_shared<const std::vector<livehd::placement::Hint_scope>>(
            livehd::placement::placement_hint_scopes(**found, place_options.technology().lef));
      }
      auto placement_input = prepare_input();
      if (run_timing_place && (place_options.fp_timing_interval > 0 || place_options.macro_timing_interval > 0)) {
        place_options.fp_evaluate = evaluate;
        place_options.gp_rank     = rank;
        if (timing_engine == "fast") {
          // GP checkpoints rank from numeric wire trees: no RC strings are built for them.
          place_options.gp_rank_trees = [&](const livehd::placement::Trees_view& state) {
            if (gui_session) {
              gui_session->solver_timing_call(false);
            }
            Phase_timer   phase(res, "pass.timing.fast_ranking");
            Stdout_to_log redirect(timing_log);
            ensure_fast_ranker();
            return livehd::placement::prects_data_timing(
                fast_ranker->rank_trees(state.graph, state.trees, state.skeleton, timing_controls(state.controls).timing_cuts), timing_controls(state.controls));
          };
        }
        // GP consumes criticality only. Physical resizing runs after legal GP.
        place_options.fp_resize   = false;
      }
      if (isolated && !sdc.empty() && truthy(synth_set(opts, "timing", "true")) && !place_options.unresolved_def_nets) {
        place_options.gp_rank      = rank;
        place_options.chunk_timing = [&](const livehd::placement::Ranking_view& state) {
          if (timing_engine == "fast") {
            ensure_fast_ranker();
            Stdout_to_log redirect(timing_log);
            return fast_ranker->evaluate(state.graph, state.parasitics, timing_controls(state.controls).timing_cuts);
          }
          return estimate(state, livehd::opentimer::Physical_session::Purpose::detailed);
        };
      }
      if (gui_session && !place_options.unresolved_def_nets) {
        // Each GUI timer owns its incremental state and its evaluation counters.
        // A drag or a full timing request must never perturb a flow checkpoint.
        place_options.gui_journal = std::make_shared<livehd::timing::Whatif*>(nullptr);
        auto measure              = [&,
                        journal = place_options.gui_journal,
                        timer   = std::shared_ptr<livehd::opentimer::Physical_session>{},
                        fast    = std::shared_ptr<livehd::timing::fast::Physical_ranker>{}](
                           const livehd::placement::Ranking_view& state,
                           bool                                   full) mutable {
          Stdout_to_log redirect(timing_log);
          const auto&   cuts = timing_controls(state.controls).timing_cuts;
          if (timing_engine == "fast") {
            if (!fast) {
              fast = make_fast_ranker();
            }
            if (physical_clock_ready) {
              fast->propagate_clocks();
            }
            if (full) {
              *journal = &fast->whatif();
            }
            return full ? fast->evaluate(state.graph, state.parasitics, cuts) : fast->rank(state.graph, state.parasitics, cuts);
          }
          if (!timer) {
            timer = std::make_shared<livehd::opentimer::Physical_session>(timing_options, place_options.threads);
          }
          if (physical_clock_ready && !sdc.empty()) {
            timer->set_timing_files(timing_options.dict.at("files"));
          }
          using Purpose = livehd::opentimer::Physical_session::Purpose;
          if (full) {
            *journal = &timer->whatif();
          }
          return timer->evaluate(state.graph, state.parasitics, cuts, full ? Purpose::detailed : Purpose::ranking);
        };
        place_options.gui_evaluate = [measure](const auto& state) mutable { return measure(state, true); };
        place_options.gui_rank     = [measure](const auto& state) mutable { return measure(state, false); };
      }
      if (io_flow && !place_options.macro_legalize_cells && !place_options.fp_evaluate) {
        // Resynthesis still needs one selected GP measurement when periodic
        // placement timing is disabled. It replaces the post-macro STA call.
        place_options.fp_evaluate           = evaluate;
        place_options.gp_rank               = rank;
        place_options.macro_timing_interval = 0;
      }
      if (run_timing_place && !macro_plan_only) {
        seed_library                      = std::make_unique<hhds::GraphLibrary>();
        auto seed_options                 = place_options;
        seed_options.timing_seed          = true;
        seed_options.macro_magnet.enabled = false;
        seed_options.cache_dir.clear();
        seed_options.output_dir += "/post_synth";
        Phase_timer phase(res, "pass.place.post_synth_timing");
        // Like pass.place below: DREAMPlace prints to stdout, which is reserved
        // for the result protocol, and a refusal is a placement failure.
        const auto  seed_log = next_log_path(opts, "pass.place.post_synth_timing");
        phase_step           = "pass.place.post_synth_timing";
        phase_log            = seed_log;
        set_crash_context(phase_step, phase_log);
        livehd::placement::Result seed;
        for (unsigned too_dense = 0;; ++too_dense) {
          try {
            Stdout_to_log redirect(seed_log);
            seed = livehd::placement::place(*placement_input, *seed_library, seed_options);
            break;
          } catch (const std::exception& e) {
            if (!density_failure(e, seed_options) || too_dense >= seed_options.area_restarts) {
              throw Lhd_error{"unsupported", std::string("timing seed placement failed: ") + e.what(), "see " + seed_log};
            }
            if (seed_options.area_search) {  // the driver's search takes the failed point
              throw livehd::placement::Placement_area_restart(seed_options.utilization * seed_options.area_step,
                                                              seed_options.utilization * seed_options.area_step + .05);
            }
            // too dense for the core: the seed and the placement after it run at a lower utilization
            seed_options.utilization  *= seed_options.area_step;
            seed_options.density       = std::min(seed_options.density, seed_options.utilization + .05);
            place_options.utilization  = seed_options.utilization;
            place_options.density      = seed_options.density;
            seed_library               = std::make_unique<hhds::GraphLibrary>();
            std::fprintf(stderr,
                         "lhd synth: the timing seed placement cannot legalize; utilization %.3f density %.3f\n",
                         seed_options.utilization,
                         seed_options.density);
            res.recipe_steps.emplace_back(std::format("pass.place.area_restart.utilization={:.3f}", seed_options.utilization));
          }
        }
        phase_step.clear();
        phase_log.clear();
        set_crash_context({}, {});
        note_unknown_tied(seed);
        // The seed owns a flattened copy, including its cell declarations and
        // source locations. Retire the cleanup generation before constructing
        // the full-design timer; no later stage reads that scratch graph.
        placement_input = seed.graph;
        prepared_libraries.clear();
        auto timing = [&] {
          const auto controls = livehd::placement::prects_networks(timing_tech, seed.floorplan, seed.prects);
          return rank({seed.graph, seed.parasitics, controls});
        }();
        const auto controls
            = livehd::placement::prects_networks(place_options.technology().lef, seed.floorplan, seed.prects, timing);
        const auto data_timing    = livehd::placement::prects_data_timing(std::move(timing), controls);
        place_options.net_weights = livehd::placement::timing_weights(*seed.parasitics,
                                                                      data_timing,
                                                                      place_options.timing_min_weight,
                                                                      place_options.timing_max_weight,
                                                                      place_options.timing_margin,
                                                                      place_options.timing_exponent);
        if (place_options.net_weights.empty()) {
          throw Lhd_error{"unsupported",
                          "post-synthesis timing has no constrained data nets for placement weighting",
                          "check synth.sdc"};
        }
        res.recipe_steps.emplace_back("pass.place.post_synth_timing");
      }
      const auto log = next_log_path(opts, "pass.place");
      phase_step     = "pass.place";
      phase_log      = log;
      set_crash_context(phase_step, phase_log);
      livehd::placement::Result placed;
      std::vector<Wire_ledger_row> wire_ledger;  // A3: HPWL after each placement stage (statistics only)
      const auto                   note_wire = [&](std::string stage) {
        wire_ledger.push_back(wire_ledger_row(std::move(stage), place_options.technology().lef, placed.floorplan));
      };
      try {
        Phase_timer   phase(res, "pass.place");
        Stdout_to_log redirect(log);
        auto*         generation    = &placed_library;
        unsigned      area_restarts = 0, resynthesis_restarts = 0;
        const auto    mesh_max_cells = place_options.region.max_cells;  // the mesh as asked; the variants scale it
        for (;;) {
          try {
            placed = livehd::placement::place(*placement_input, *generation, place_options, [&] {
              // The last stage has copied all declarations and provenance. Do
              // not carry the seed/cleanup graph through GP and its RC peaks.
              placement_input.reset();
              seed_library.reset();
              prepared_libraries.clear();
            });
            break;
          } catch (const livehd::placement::Placement_area_restart& restart) {
            // routability needs a larger core (legroute on a generated core): place again
            // at the lower utilization; in the driver's search the failed point goes back to it
            if (place_options.area_search) {
              throw;
            }
            if (++area_restarts > place_options.area_restarts) {
              throw std::runtime_error(
                  std::format("legroute asked for a larger core more than {} times", place_options.area_restarts));
            }
            placement_input                     = prepare_input();
            retry_library                       = std::make_unique<hhds::GraphLibrary>();
            generation                          = retry_library.get();
            place_options.utilization           = restart.utilization;
            place_options.density               = std::min(place_options.density, restart.density);
            place_options.placement_area_resume = true;
            if (restart.routing) {
              ++place_options.legroute_area_restarts_used;
            }
            // the region mesh variant: regions a quarter larger (1) or a fifth smaller (2) than asked, the given mesh (0)
            place_options.mesh_variant          = restart.mesh_variant;
            place_options.region.max_cells      = unsigned(std::lround(double(mesh_max_cells)
                                                                       * (restart.mesh_variant == 1   ? 1.25
                                                                          : restart.mesh_variant == 2 ? .8
                                                                                                      : 1.0)));
            place_options.cache_dir.clear();
            res.recipe_steps.emplace_back(
                std::format("pass.place.area_restart.utilization={:.3f}.mesh={}", restart.utilization, restart.mesh_variant));
          } catch (const livehd::placement::Placement_restart& restart) {
            // Enlarging the core does not consume the separate IO-resynthesis
            // retry. Macro legalization can fail before any color is rebuilt.
            if (resynthesis_restarts++ != 0) {
              throw std::runtime_error("whole-color resynthesis exceeded one automatic restart");
            }
            placement_input            = prepare_input();
            retry_library              = std::make_unique<hhds::GraphLibrary>();
            generation                 = retry_library.get();
            place_options.restart_seed = std::make_shared<livehd::physical::Floorplan>(restart.seed);
            place_options.cache_dir.clear();
            res.recipe_steps.emplace_back("pass.place.io_resynth.restart");
          } catch (const std::runtime_error& e) {  // the legalizer cannot close it: too dense for the core
            if (!density_failure(e, place_options) || ++area_restarts > place_options.area_restarts) {
              throw;
            }
            const double utilization = place_options.utilization * place_options.area_step;
            if (place_options.area_search) {
              throw livehd::placement::Placement_area_restart(utilization, utilization + .05);
            }
            std::fprintf(stderr,
                         "lhd synth: %s%s; placement runs again at utilization %.3f\n",
                         e.what(),
                         density_cause(e).c_str(),
                         utilization);
            placement_input                     = prepare_input();
            retry_library                       = std::make_unique<hhds::GraphLibrary>();
            generation                          = retry_library.get();
            place_options.utilization           = utilization;
            place_options.density               = std::min(place_options.density, utilization + .05);
            place_options.placement_area_resume = true;
            place_options.cache_dir.clear();
            res.recipe_steps.emplace_back(std::format("pass.place.area_restart.utilization={:.3f}", utilization));
          }
        }
      } catch (const livehd::placement::Placement_area_restart&) {
        throw;  // the whole command runs again at another utilization (synth_command)
      } catch (const std::exception& e) {
        throw Lhd_error{"unsupported", std::string("placement failed: ") + e.what(), "see " + log};
      }
      phase_step.clear();
      phase_log.clear();
      set_crash_context({}, {});
      // Placement has copied its input into the accepted generation. Keep only
      // that generation and the original synthesis netlist needed by resynthesis.
      placement_input.reset();
      seed_library.reset();
      prepared_libraries.clear();
      if (!run_timing_place) {
        note_unknown_tied(placed);  // the seed (above) already reported it when it ran
      }
      res.recipe_steps.emplace_back("pass.place");
      note_wire("place");
      // Optimization trials can be rejected; only their accepted final state
      // should replace the completed-stage feedback.
      place_options.after_stage = {};
      place_options.restart_seed.reset();
      // Authored macro hints have already been consumed by macro placement.
      // Cell-only timing/repair trials must retain that decision, rather than
      // replaying the hints against now-fixed macros and reporting them invalid.
      place_options.metadata_finalized = true;
      measured_plan = placed.accepted_chunk_plan;
      place_options.accepted_chunk_plan=placed.accepted_chunk_plan;
      if (place_options.fp_chunks && fs::is_regular_file(root + "/place/metadata.json")) {
        place_options.metadata = std::make_shared<const livehd::metadata::Bundle>(livehd::metadata::Bundle::read(root + "/place/metadata.json"));
      }
      if (io_flow) {
        timed_placement.timing = io_flow->take_final_timing();
      }
      // LHD_VIRTUAL_TREE_DEBUG: per virtual root, the worst root-to-sink delay the balanced-tree model estimated
      // (timed now, before the expansion) against what the realized netlist gives (timed after it), in
      // <output_dir>/virtual_tree_correlation.jsonl.
      std::map<std::string, std::pair<double, std::vector<std::string>>> virtual_estimate;
      const bool virtual_debug = livehd::debug::env<"LHD_VIRTUAL_TREE_DEBUG">() != nullptr && fast_ranker
                                 && place_options.virtual_buffer_trees && !place_options.virtual_buffer_trees->empty()
                                 && placed.parasitics;
      const auto root_delays = [&](const livehd::timing::Feedback& fb, const std::string& driver,
                                   const std::vector<std::string>& sinks) -> double {
        const auto* d = fb.find_label(driver);
        if (!d || !d->arrival) {
          return -1;
        }
        double worst = -1;
        for (const auto& sink : sinks) {
          if (const auto* p = fb.find_label(sink); p && p->arrival) {
            worst = std::max(worst, (*p->arrival - *d->arrival) * fb.time_unit_ps);
          }
        }
        return worst;
      };
      if (virtual_debug) {
        const auto est = evaluate(placed);
        {
          for (const auto& rc_net : placed.parasitics->nets) {
            if (!place_options.virtual_buffer_trees->contains(std::string(rc_net.driver))) {
              continue;
            }
            std::vector<std::string> sinks;
            for (const auto& node : rc_net.nodes) {
              if (!node.pin.empty() && node.pin != rc_net.driver) {
                sinks.emplace_back(node.pin);
              }
            }
            if (sinks.size() > place_options.virtual_buffer_fanout) {
              const auto driver = std::string(rc_net.driver);
              virtual_estimate.emplace(driver, std::pair{root_delays(est, driver, sinks), std::move(sinks)});
            }
          }
        }
      }
      // From here the netlist holds whatever the expansion builds (or the direct nets it leaves): time it as it is.
      if (fast_ranker) {
        fast_ranker->set_virtual_roots(nullptr);
      }
      if (!macro_plan_only
          && (place_options.wl_resynth
              || (place_options.virtual_buffers && place_options.virtual_buffer_trees
                  && !place_options.virtual_buffer_trees->empty()))) {
        // Realize the virtual buffer trees now that global placement has converged: each wide net the mapper had
        // buffered gets a position-aware tree, legalized in place, before timing-driven placement and repair.
        Phase_timer                          phase(res, "pass.place.virtual_buffers");
        livehd::placement::Virtual_expansion stats;
        Stdout_to_log                        redirect(next_log_path(opts, "pass.place.virtual_buffers"));
        if (place_options.wl_resynth) {
          // Speculation must not consume later repair's timing budget or
          // leave its incremental solver bound to a rejected netlist.
          std::unique_ptr<livehd::timing::fast::Physical_ranker> trial_fast;
          std::unique_ptr<livehd::opentimer::Physical_session>   trial_timer;
          const auto                                             trial_evaluate = [&](const livehd::placement::Result& state) {
            const auto controls = livehd::placement::prects_networks(timing_tech, state.floorplan, state.prects);
            if (timing_engine == "fast") {
              if (!trial_fast) {
                trial_fast = make_fast_ranker();
              }
              return livehd::placement::prects_data_timing(
                  trial_fast->evaluate(state.graph, state.parasitics, controls.timing_cuts),
                  controls);
            }
            if (!trial_timer) {
              trial_timer = std::make_unique<livehd::opentimer::Physical_session>(timing_options, place_options.threads);
            }
            return livehd::placement::prects_data_timing(
                trial_timer->evaluate(state.graph,
                                      state.parasitics,
                                      controls.timing_cuts,
                                      livehd::opentimer::Physical_session::Purpose::detailed),
                controls);
          };
          virtual_expanded
              = livehd::placement::wirelength_resynthesize(std::move(placed), place_options, evaluate, trial_evaluate, stats);
          res.recipe_steps.emplace_back("pass.place.wl_resynth." + virtual_expanded.report);
        } else {
          virtual_expanded = livehd::placement::expand_virtual_buffers(std::move(placed), place_options, evaluate, &stats);
        }
        placed           = std::move(virtual_expanded.placed);
        if (virtual_expanded.timing) {
          timed_placement.timing = std::move(virtual_expanded.timing);
        }
        res.recipe_steps.emplace_back(
            std::format("pass.place.virtual_buffers.expanded={}.buffers={}", stats.expanded, stats.buffers));
        note_wire(place_options.wl_resynth ? "wl_resynth" : "virtual_buffers");
        if (virtual_debug && !virtual_estimate.empty()) {
          const auto real = evaluate(placed);
          {
            std::map<std::string, size_t> direct_sinks;  // after the expansion: sinks still on each root's net
            if (placed.parasitics) {
              for (const auto& rc_net : placed.parasitics->nets) {
                direct_sinks[std::string(rc_net.driver)]
                    = std::count_if(rc_net.nodes.begin(), rc_net.nodes.end(), [](const auto& n) { return !n.pin.empty(); }) - 1;
              }
            }
            std::ofstream out(place_options.output_dir + "/virtual_tree_correlation.jsonl");
            for (const auto& [driver, entry] : virtual_estimate) {
              const auto still = direct_sinks.contains(driver) ? direct_sinks.at(driver) : 0;
              out << std::format(
                  "{{\"driver\":\"{}\",\"loads\":{},\"expanded\":{},\"estimated_ps\":{:.1f},\"realized_ps\":{:.1f}}}\n",
                  driver, entry.second.size(), still < entry.second.size(), entry.first, root_delays(real, driver, entry.second));
            }
          }
        }
      }
      // A T3 request can ask for a bounded terminal repair on a no-resize run.
      // It starts after replay and legalization; all changes use the ordinary timing acceptance checks.
      const bool experimental_repair = bool(place_options.repair_trials);
      const bool terminal_resize     = experimental_repair
                                           ? opts.gui_repair_mode.contains("sizing") || opts.gui_repair_mode.contains("buffering")
                                           : run_resize;
      const bool terminal_resynth    = experimental_repair ? opts.gui_repair_mode.contains("resynthesis") : run_resynth;
      const auto build_clock         = [&](bool final) {
        const std::string              stage = final ? "pass.pcrs.clock" : "pass.pcrs.clock.initial";
        Phase_timer                    phase(res, stage);
        const std::vector<std::string> libraries = absl::StrSplit(extra_libs(), absl::ByAnyChar(", \t\n"), absl::SkipEmpty());
        std::string                    clock_constraints;
        if (!sdc.empty()) {
          auto contents = livehd::file_utils::read_file(sdc);
          if (!contents) {
            throw Lhd_error{"io", "cannot read the physical clock constraints", sdc};
          }
          clock_constraints = std::move(*contents);
        }
        auto clock_options = place_options;
        if (!final) {
          clock_options.clock_split_scheduled_leaves = clock_options.clock_balance;
          clock_options.clock_balance                = false;
          clock_options.clock_skew_rounds            = 0;
          clock_options.clock_hold_area_um2          = 0;
          clock_options.clock_gate_merge_trials      = 0;
          clock_options.clock_gate_leaf_trials       = 0;
          clock_options.clock_gate_raise_trials      = 0;
          clock_options.clock_gate_clone_trials = 0;
        }
        const bool clock_search = clock_options.clock_balance || clock_options.clock_skew_rounds
                                  || clock_options.clock_hold_area_um2 > 0 || clock_options.clock_gate_merge_trials
                                  || clock_options.clock_gate_leaf_trials || clock_options.clock_gate_clone_trials
                                  || clock_options.clock_gate_raise_trials;
        auto tree                       = livehd::placement::build_clock_handoff(placed,
                                                           clock_options,
                                                           libraries,
                                                           clock_constraints,
                                                           clock_search ? make_fast_ranker() : nullptr,
                                                           previous_clock_report.string());
        place_options.clock_net_drivers = std::make_shared<const livehd::placement::Clock_driver_pins>(std::move(tree.drivers));
        physical_clock_ready            = place_options.has_physical_clock_tree();
        if (physical_clock_ready) {
          std::ofstream handoff(clock_sdc_path);
          handoff.exceptions(std::ios::badbit | std::ios::failbit);
          if (!clock_constraints.empty()) {
            handoff << clock_constraints << '\n';
          }
          handoff << "set_propagated_clock [all_clocks]\n";
          handoff.close();
          if (!sdc.empty()) {
            timing_options.dict["files"] = liberty + "," + clock_sdc_path;
            timing_options.set_stage_labels(timing_options.dict);
            timing_session.set_timing_files(timing_options.dict.at("files"));
          }
          if (fast_ranker) {
            fast_ranker->propagate_clocks();
          }
        }
        res.recipe_steps.emplace_back(std::format("{}.buffers={}", stage, tree.buffers.size()));
      };
      if (!macro_plan_only && (terminal_resize || run_timing_place || terminal_resynth || experimental_repair)) {
        // Every round/trial below re-runs placement (and resynth a fresh ABC frame
        // per cone): keep their output off the protocol stdout, as for pass.place.
        phase_step = "pass.place.optimize";
        phase_log  = next_log_path(opts, phase_step);
        set_crash_context(phase_step, phase_log);
        try {
          Stdout_to_log redirect(phase_log);
          if (initial_pcrs_clock) {
            build_clock(false);
            if (physical_clock_ready) {
              // Size and repair against the legalized physical clock and its routed-net estimates.
              auto clock_options        = place_options;
              // This legalized clock feeds further mapped-netlist placement rounds.
              // The final legalization owns the physical-only grid, tap cells and supply pins.
              clock_options.handoff_taps = false;
              clock_options.pg = "off";
              clock_options.pg_channels.clear();
              clock_options.output_dir += "/clock_initial";
              initial_clock_placement   = livehd::placement::finalize_placement(placed, clock_options, evaluate, {});
              placed                    = std::move(initial_clock_placement.placed);
              timed_placement.timing    = std::move(initial_clock_placement.timing);
              note_wire("clock_initial");
            }
          }
          if (run_timing_place) {
            Phase_timer phase(res, "pass.place.timing_driven");
            timed_placement = livehd::placement::timing_place(std::move(placed),
                                                              place_options,
                                                              evaluate,
                                                              timing_rounds,
                                                              std::move(timed_placement.timing),
                                                              admit_refinement);
            placed          = std::move(timed_placement.placed);
            res.recipe_steps.emplace_back("pass.place.timing_driven");
            note_wire("timing_driven");
          }
          if (place_options.boundarypins.enabled) {
            // The region refinements (bus order, boundary pins, pin alignment) are pre-legalization steps: once the
            // timing-driven placement has converged, run them exactly once, and let timing react if they moved cells.
            {
              Phase_timer phase(res, "pass.place.regions");
              region_refined = livehd::placement::refine_regions(std::move(placed), place_options, evaluate);
              placed         = std::move(region_refined.placed);
              res.recipe_steps.emplace_back("pass.place.regions");
              note_wire("regions");
            }
            timed_placement.timing = std::move(region_refined.timing);
            // A timing-driven placement that ran out of GP budget before converging was refused; the one after the
            // refinement starts from nearly the same placement and weights, with the same budget (159 s on minion).
            if (run_timing_place && region_refined.moved_cells > 0 && !timed_placement.gp_unconverged) {
              Phase_timer phase(res, "pass.place.timing_driven.regions");
              auto        kick_options  = place_options;
              kick_options.output_dir  += "/regions";  // its rounds next to the refinement, not over the first rounds
              timing_kick               = livehd::placement::timing_place(std::move(placed),
                                                                          kick_options,
                                                                          evaluate,
                                                                          timing_rounds,
                                                                          std::move(timed_placement.timing),
                                                                          admit_refinement);
              placed                    = std::move(timing_kick.placed);
              timed_placement.timing    = std::move(timing_kick.timing);
              res.recipe_steps.emplace_back("pass.place.timing_driven.regions");
              note_wire("timing_driven.regions");
            }
          }
          if (experimental_repair) {
            const auto& mode = opts.gui_repair_mode;
            if (!terminal_resize && !terminal_resynth && mode != "control") {
              throw std::runtime_error("invalid terminal repair policy");
            }
            place_options.repair_trials->started = true;
            gui_session->begin_terminal_repair({!terminal_resynth, !mode.contains("sizing"), !mode.contains("buffering")});
          }
          if (terminal_resize && place_options.resize_engine == "new") {
            Phase_timer phase(res, "pass.place.resize");
            repaired = livehd::placement::resize_placed(std::move(placed), place_options, evaluate);
            placed   = std::move(repaired.placed);
            res.recipe_steps.emplace_back("pass.place.resize");
            note_wire("resize");
          } else if (terminal_resize) {
            Phase_timer phase(res, "pass.place.resize");
            repaired = livehd::placement::repair_buffers(std::move(placed),
                                                         place_options,
                                                         evaluate,
                                                         livehd::placement::Repair_scope::sizing,
                                                         std::move(timed_placement.timing),
                                                         admit_sizing);
            placed   = std::move(repaired.placed);
            res.recipe_steps.emplace_back("pass.place.resize");
            note_wire("resize");
          }
          if (terminal_resize && place_options.resize_engine != "new") {
            Phase_timer phase(res, "pass.place.repair");
            design_repaired = livehd::placement::repair_buffers(std::move(placed),
                                                                place_options,
                                                                evaluate,
                                                                livehd::placement::Repair_scope::design_after_sizing,
                                                                std::move(repaired.timing),
                                                                admit_buffering);
            placed          = std::move(design_repaired.placed);
            res.recipe_steps.emplace_back("pass.place.repair");
            note_wire("repair");
          }
          // Whole-color resynthesis, timing call. The first sizing and buffering pass has run, so each color's boundary
          // times are real. A color on a failing path gets a new body mapped against them and is placed again alone;
          // the repair loop below then re-places warm, sizes and buffers it like everything else.
          if (place_options.color_resynth && terminal_resynth && !experimental_repair
              && !place_options.mutation_policy().no_resynthesis) {
            Phase_timer phase(res, "pass.place.color_resynth");
            auto& carried  = terminal_resize ? (place_options.resize_engine == "new" ? repaired.timing : design_repaired.timing)
                                             : timed_placement.timing;
            auto  request  = color_request(livehd::placement::Color_request::Goal::timing);
            auto  colored  = livehd::placement::resynthesize_colors(std::move(placed),
                                                                  place_options,
                                                                  evaluate,
                                                                  color_flows,
                                                                  request,
                                                                  std::move(carried),
                                                                  admit_color);
            placed         = std::move(colored.placed);
            carried        = std::move(colored.timing);
            color_serial  += static_cast<unsigned>(colored.colors_tried.size()) * static_cast<unsigned>(color_flows.size());
            repair_loop_keep.push_back(std::move(colored));
            res.recipe_steps.emplace_back("pass.place.color_resynth");
            note_wire("color_resynth");
          }
          // Repair loop: buffers and sizes change the timing picture and, once they exist, the placement they were
          // computed for is stale. Re-place with the weights of the repaired result (a new buffer is a timed net, so
          // its slack rank pulls it to its loads), repair again, and keep the iteration only while it improves timing.
          // Each iteration may use a larger multiple of the growth allowance: the loop stops when more does not help.
          if (!experimental_repair && run_resize && place_options.resize_engine != "new" && place_options.repair_iterations > 0
              && design_repaired.timing && !design_repaired.timing->ranking_only) {
            Phase_timer phase(res, "pass.place.repair_loop");
            auto        best_timing = *design_repaired.timing;
            repair_loop_report      = "[";
            // Detailed evaluations one iteration may use: half for the placement kick and sizing, half for
            // buffering, which would otherwise find the count spent when its turn comes.
            constexpr size_t loop_allowance = 10;
            for (unsigned it = 0; it < place_options.repair_iterations; ++it) {
              if (best_timing.wns && *best_timing.wns >= 0) {
                break;
              }
              auto iter_options        = place_options;
              iter_options.output_dir += "/repair_loop_" + std::to_string(it);
              if (place_options.growth_budget) {
                iter_options.growth_budget           = std::make_shared<livehd::placement::Growth_budget>(*place_options.growth_budget);
                iter_options.growth_budget->fraction = place_options.growth_budget->fraction * (it + 2);
              }
              const auto base = detailed_count();
              const livehd::placement::Trial_admission admit_iteration
                  = [&] { return !place_options.mutation_policy().no_sizing && detailed_count() - base < loop_allowance / 2; };
              Own_allowance                            loop_buffering;
              const livehd::placement::Trial_admission admit_loop_buffering = [&] {
                const size_t used = detailed_count();
                if (!loop_buffering.started) {
                  loop_buffering.started = true;
                  loop_buffering.base    = used;
                }
                return !place_options.mutation_policy().no_buffer_edits && used - loop_buffering.base < loop_allowance / 2;
              };
              const auto  before_wns = best_timing.wns.value_or(0), before_tns = best_timing.tns.value_or(0);
              // a rejected iteration takes its reset-tree depth decisions back with its placement
              const auto  pcrs_before = place_options.pcrs_depth ? std::optional{*place_options.pcrs_depth} : std::nullopt;
              auto        kick  = livehd::placement::timing_place(placed, iter_options, evaluate, 1, best_timing, admit_iteration);
              auto        sized = livehd::placement::repair_buffers(std::move(kick.placed),
                                                                    iter_options,
                                                                    evaluate,
                                                                    livehd::placement::Repair_scope::sizing,
                                                                    std::move(kick.timing),
                                                                    admit_iteration);
              auto        again = livehd::placement::repair_buffers(std::move(sized.placed),
                                                                    iter_options,
                                                                    evaluate,
                                                                    livehd::placement::Repair_scope::design_after_sizing,
                                                                    std::move(sized.timing),
                                                                    admit_loop_buffering);
              repair_loop_keep.push_back(std::move(kick));
              repair_loop_keep.push_back(std::move(sized));
              const bool better = again.timing && livehd::placement::timing_improves(best_timing, *again.timing);
              repair_loop_report += std::format("{}{{\"iteration\":{},\"growth_fraction\":{},\"wns_before\":{},\"tns_before\":{},"
                                                "\"wns_after\":{},\"tns_after\":{},\"accepted\":{}}}",
                                                it ? "," : "",
                                                it,
                                                iter_options.growth_budget ? iter_options.growth_budget->fraction : 0.0,
                                                before_wns,
                                                before_tns,
                                                again.timing ? again.timing->wns.value_or(0) : 0.0,
                                                again.timing ? again.timing->tns.value_or(0) : 0.0,
                                                better);
              if (!better) {
                if (pcrs_before) {
                  *place_options.pcrs_depth = *pcrs_before;
                }
                repair_loop_keep.push_back(std::move(again));
                break;
              }
              placed      = std::move(again.placed);
              best_timing = *again.timing;
              repair_loop_keep.push_back(std::move(again));
            }
            repair_loop_report += "]";
            design_repaired.timing = std::move(best_timing);  // the prior of the final legalization
            res.recipe_steps.emplace_back("pass.place.repair_loop");
            note_wire("repair_loop");
          }
          // Electrical cleanup: once setup is met, the slew/capacitance violations left (wide nets the timing repair had
          // no reason or no room to split) get one tree sweep with the electrical allowance (synth.place.growth.electrical)
          // open. Transactional like every sweep: fresh STA must keep setup met and lower the electrical excess.
          if (!experimental_repair && run_resize && place_options.resize_engine != "new" && place_options.growth_electrical > 0
              && design_repaired.timing && !design_repaired.timing->ranking_only && design_repaired.timing->wns
              && (*design_repaired.timing->wns >= 0 || place_options.repair_electrical_any_wns)
              && (design_repaired.timing->violations > 0 || design_repaired.timing->electrical_excess > 1e-6
                  || place_options.repair_fanout_limit > 0)
              && !place_options.mutation_policy().no_buffer_edits) {
            Phase_timer phase(res, "pass.place.repair_electrical");
            auto        cleanup = livehd::placement::repair_buffers(std::move(placed),
                                                                    place_options,
                                                                    evaluate,
                                                                    livehd::placement::Repair_scope::forest,
                                                                    design_repaired.timing,
                                                                    {});
            placed              = std::move(cleanup.placed);
            if (cleanup.timing) {
              design_repaired.timing = std::move(cleanup.timing);
            }
            repair_loop_keep.push_back(std::move(cleanup));
            res.recipe_steps.emplace_back("pass.place.repair_electrical");
            note_wire("repair_electrical");
          }
          if (terminal_resynth && !place_options.mutation_policy().no_resynthesis) {
            Phase_timer phase(res, "pass.place.resynth");
            auto        prior = terminal_resize ? (place_options.resize_engine == "new" ? std::move(repaired.timing)
                                                                                        : std::move(design_repaired.timing))
                                                : std::move(timed_placement.timing);
            resynthesized     = livehd::placement::resynthesize_cones(
                std::move(placed),
                place_options,
                evaluate,
                [](const auto& logic, const auto& boundary, const auto& library) {
                  return livehd::synth::map_cone("abc", logic, boundary, library);
                },
                std::move(prior),
                admit_trial);
            placed = std::move(resynthesized.placed);
            res.recipe_steps.emplace_back("pass.place.resynth");
            note_wire("resynth");
          }
          if (place_options.satlegalize) {
            // The last pre-legalization step: nothing resizes after it, and it does not re-run timing-driven placement.
            Phase_timer phase(res, "pass.place.satlegalize");
            sat_aligned  = livehd::placement::sat_align_placed(std::move(placed), place_options, evaluate);
            placed       = std::move(sat_aligned.placed);
            sat_step_ran = true;
            res.recipe_steps.emplace_back("pass.place.satlegalize");
            note_wire("satlegalize");
          }
        } catch (const livehd::placement::Placement_area_restart&) {
          throw;  // the whole command runs again with a larger core (synth_command)
        } catch (const std::exception& e) {
          if (density_failure(e, place_options)) {
            // Timing and boundary refinements can exhaust row space after the
            // initial placement. Give them the same automatic growth policy.
            const double utilization = place_options.utilization * place_options.area_step;
            std::fprintf(stderr,
                         "lhd synth: %s%s; placement optimization requests utilization %.3f\n",
                         e.what(),
                         density_cause(e).c_str(),
                         utilization);
            throw livehd::placement::Placement_area_restart(utilization, std::min(place_options.density, utilization + .05));
          }
          throw Lhd_error{"unsupported", std::string("placement optimization failed: ") + e.what(), "see " + phase_log};
        }
        phase_step.clear();
        phase_log.clear();
        set_crash_context({}, {});
      }
      if (build_pcrs_clock) {
        // The final tree gets the same containment as the first one: its output stays off the protocol stdout, a crash names
        // the phase and its log, and a failure of the build is an error of this step, not an internal one.
        phase_step = "pass.pcrs.clock.final";
        phase_log  = next_log_path(opts, phase_step);
        set_crash_context(phase_step, phase_log);
        try {
          Stdout_to_log redirect(phase_log);
          build_clock(true);
          note_wire("clock");
        } catch (const livehd::placement::Placement_area_restart&) {
          throw;  // the whole command runs again with a larger core (synth_command)
        } catch (const Lhd_error&) {
          throw;
        } catch (const std::exception& e) {
          throw Lhd_error{"unsupported", std::string("final clock tree build failed: ") + e.what(), "see " + phase_log};
        }
        phase_step.clear();
        phase_log.clear();
        set_crash_context({}, {});
      }
      if (place_options.optimization_pending || experimental_repair) {
        Phase_timer   phase(res, "pass.place.final_legalize");
        const auto    final_log = next_log_path(opts, "pass.place.final_legalize");
        Stdout_to_log redirect(final_log);
        // Intermediate timing and repair borrowed Result::parasitics. Persist
        // the accepted final geometry before saving or invoking standalone STA.
        place_options.persist_parasitics = true;
        auto prior                       = sat_step_ran       ? std::move(sat_aligned.timing)
                                           : terminal_resynth ? std::move(resynthesized.timing)
                                           : terminal_resize
                                               ? (place_options.resize_engine == "new" ? std::move(repaired.timing) : std::move(design_repaired.timing))
                                               : std::move(timed_placement.timing);
        if (physical_clock_ready) {
          prior.reset();  // The pre-CTS timing excluded control paths.
        }
        // Whole-color resynthesis, area call: on a fixed core, cells that do not fit first get area back from the colors
        // (smaller bodies, no timing loss), then the legalizer gives up its padding, and only then may a smaller body
        // cost timing. Fitting comes before timing; a generated core grows instead (Placement_area_restart).
        const bool color_area = place_options.color_resynth && !experimental_repair
                                && !place_options.mutation_policy().no_resynthesis
                                && !(place_options.allow_increase_area && place_options.generated_core);
        std::string unfit;
        const auto  finalize = [&](std::optional<livehd::placement::Timing_feedback> with) {
          try {
            finalized = livehd::placement::finalize_placement(placed, place_options, evaluate, std::move(with));
            return true;
          } catch (const livehd::placement::Placement_area_restart&) {
            throw;  // a generated core grows (synth_command)
          } catch (const livehd::placement::Terminal_legalize_unfit& e) {
            if (!color_area) {
              throw Lhd_error{"unsupported",
                              std::string("final legalization failed: ") + e.what(),
                              "see the final placement diagnostic in " + final_log};
            }
            unfit = e.what();
            return false;
          } catch (const std::exception& e) {
            if (density_failure(e, place_options)) {  // a node the inflation made larger than the core: a generated core grows
              const double utilization = place_options.utilization * place_options.area_step;
              std::fprintf(stderr,
                           "lhd synth: final legalization: %s%s; placement restarts at utilization %.3f\n",
                           e.what(),
                           density_cause(e).c_str(),
                           utilization);
              throw livehd::placement::Placement_area_restart(utilization, std::min(place_options.density, utilization + .05));
            }
            throw Lhd_error{"unsupported",
                            std::string("final legalization failed: ") + e.what(),
                            "see the final placement diagnostic in " + final_log};
          }
        };
        const auto shrink = [&](livehd::placement::Color_request::Goal goal) {
          auto request = color_request(goal);
          auto smaller
              = livehd::placement::resynthesize_colors(std::move(placed), place_options, evaluate, color_flows, request, {}, {});
          placed        = std::move(smaller.placed);
          color_serial += static_cast<unsigned>(smaller.colors_tried.size()) * static_cast<unsigned>(color_flows.size());
          color_area_done.insert(smaller.colors_tried.begin(), smaller.colors_tried.end());
          const bool any    = !smaller.colors.empty();
          auto       timing = std::move(smaller.timing);
          repair_loop_keep.push_back(std::move(smaller));
          res.recipe_steps.emplace_back("pass.place.color_resynth.area");
          return std::pair{any, std::move(timing)};
        };
        place_options.terminal_unfit_keeps_padding = color_area;
        bool fits                                  = finalize(std::move(prior));
        for (int round = 0; !fits && round < 3; ++round) {
          auto [any, timing] = shrink(livehd::placement::Color_request::Goal::area);
          if (!any) {
            break;
          }
          fits = finalize(std::move(timing));
        }
        if (!fits) {
          place_options.terminal_unfit_keeps_padding = false;
          fits                                       = finalize({});
        }
        if (!fits) {
          color_area_done.clear();  // a color that kept its timing may now give it up
          auto [any, timing] = shrink(livehd::placement::Color_request::Goal::area_any);
          fits               = any && finalize(std::move(timing));
        }
        place_options.terminal_unfit_keeps_padding = false;
        if (!fits) {
          throw Lhd_error{"unsupported",
                          "final legalization failed: " + unfit,
                          "see the final placement diagnostic in " + final_log};
        }
        // The clock stage (todo/livehd/3p-pnrflow.html, B3): on the frame the final solve made (rows, taps, power grid)
        // the router sites only the clocked cells and routes only the clock nets. Those cells go back into the frame
        // from before the final solve as FIXED, and the final solve (with its global-route rounds) runs again around
        // them: from here on only combinational cells move. The clock wires are attached to the frame the router gets.
        if (run_route && truthy(synth_set(opts, "route.clock_stage", "false"))) {
          Phase_timer clock_phase(res, "pass.route.clock");
          fs::create_directories(route_dir);
          livehd::routing::Frame creq;
          creq.input_def  = root + "/place/out.def";
          creq.output_def = (route_dir / "clock.def").string();
          creq.floorplan  = std::make_shared<const livehd::physical::Floorplan>(finalized.placed.floorplan);
          for (const auto& lef : place_options.lefs) {
            creq.lefs.push_back(lef);
          }
          if (const auto proxy = fs::path(root) / "place/memory_proxies.lef"; fs::is_regular_file(proxy)) {
            creq.lefs.push_back(proxy.string());
          }
          std::vector<std::string> cargs{"--hweight", "1.05", "--via-cost", "120", "--pd-alpha", "0.3", "--budget", "300000",
                                         "--ripup", "3", "--rip-width", "6", "--final-passes", "6", "--reserve", "--prelegal",
                                         "--flop-reach", "0", "--clock-stage"};
          // The clocked cells come back into the placement as FIXED, where the placer's legality holds: they keep out
          // of the macro halos (ASAP7 liteeth: a clock buffer at a memory's edge failed the final legalization).
          if (const auto& rows = creq.floorplan->rows; !rows.empty()) {
            const auto& lef  = place_options.technology().lef;
            const auto  site = lef.sites.find(rows.front().site);
            if (site != lef.sites.end()) {
              const auto [hx, hy] = livehd::placement::placement_cell_halo(place_options, site->second, creq.floorplan->dbu);
              if (hx > 0 || hy > 0) {
                cargs.insert(cargs.end(), {"--macro-halo", std::format("{},{}", hx, hy)});
              }
            }
          }
          // the landings of the data pins of the clocked cells are guarded as in the signal route
          if (const auto guard = synth_set(opts, "route.pin_guard", "10"); guard != "0") {
            cargs.insert(cargs.end(), {"--pin-guard", guard});
          }
          livehd::routing::Outcome cres;
          try {
            cres = livehd::routing::route_frame(creq, livehd::routing::parse_settings(cargs));
          } catch (const std::exception& e) {
            throw Lhd_error{"unsupported", std::string("clock stage routing failed: ") + e.what(), "see " + route_dir.string()};
          }
          std::ofstream(route_dir / "clock_stats.json") << cres.stats << '\n';
          auto clock_fp = livehd::physical::read_def(creq.output_def);
          std::unordered_map<std::string, const livehd::physical::Component*> sited;
          for (const auto& c : clock_fp.components) {
            sited.emplace(c.name.str(), &c);
          }
          std::set<std::string> clocked;
          size_t                clock_nets = 0, clock_nets_routed = 0;
          for (const auto& n : clock_fp.nets) {
            if (n.use.str() != "CLOCK" || n.connections.size() < 2) {
              continue;
            }
            ++clock_nets;
            clock_nets_routed += !n.wires.empty();
            for (const auto& c : n.connections) {
              if (c.instance.str() != "PIN") {
                clocked.insert(c.instance.str());
              }
            }
          }
          if (clock_nets_routed != clock_nets) {
            // Their cells are fixed with the others; the signal route tries these nets again, as it does without the
            // stage (Sky130HD liteeth: two root buffers millimetres from their clock ports, out of the search budget).
            std::fprintf(stderr, "lhd synth: clock stage left %zu of %zu clock nets unrouted; the signal route takes them\n",
                         clock_nets - clock_nets_routed, clock_nets);
          }
          size_t fixed = 0, absent = 0;
          for (auto& c : placed.floorplan.components) {
            if (!clocked.contains(c.name.str())) {
              continue;
            }
            const auto at = sited.find(c.name.str());
            if (at == sited.end()) {
              ++absent;
              continue;
            }
            c.place.x           = at->second->place.x;
            c.place.y           = at->second->place.y;
            c.place.orientation = at->second->place.orientation;
            c.place.status      = livehd::physical::Status::FIXED;
            ++fixed;
          }
          if (fixed != clocked.size()) {
            throw Lhd_error{"unsupported",
                            std::format("clock stage: {} of {} clocked cells are not in the placement frame ({} without a site)",
                                        clocked.size() - fixed, clocked.size(), absent),
                            "see " + creq.output_def};
          }
          // The rows as the first solve cut them around the macros. From the uncut rows the second solve would keep
          // whole every row with a fixed cell in it (cut_macro_rows keeps an imported frame's rows), run rows through
          // the macros, and build another power grid under the clock wires (ASAP7 liteeth: 2,618 rows instead of
          // 3,253, clock wires shorted to VDD, macro pins walled by the new grid's patches).
          placed.floorplan.rows = finalized.placed.floorplan.rows;
          // The second solve starts from the first one's result: the frame before the first solve has the cells where
          // they were before its global-route rounds spread them, and a cold placement session (below) does not spread
          // them again as far (Sky130HD sha3: 1,571 unrouted nets instead of 306; from the first result, 226).
          {
            std::unordered_map<std::string, const livehd::physical::Component*> first;
            for (const auto& c : finalized.placed.floorplan.components) {
              first.emplace(c.name.str(), &c);
            }
            for (auto& c : placed.floorplan.components) {
              if (c.place.status != livehd::physical::Status::PLACED || clocked.contains(c.name.str())) {
                continue;
              }
              if (const auto it = first.find(c.name.str()); it != first.end()) {
                c.place.x = it->second->place.x;
                c.place.y = it->second->place.y;
              }
            }
          }
          // the retained GP session is bound to the old set of movable cells: this solve starts its own
          if (place_options.placement_session) {
            place_options.placement_session = std::make_shared<livehd::placement::Placement_session>();
          }
          if (!finalize({})) {
            throw Lhd_error{"unsupported", "final legalization around the fixed clock failed: " + unfit,
                            "see the final placement diagnostic in " + final_log};
          }
          // The clock wires were routed against the power grid of the first solve; the second must build the same one.
          {
            const auto& before = creq.floorplan->special_nets;
            const auto& after  = finalized.placed.floorplan.special_nets;
            bool        same   = before.size() == after.size() && creq.floorplan->rows.size() == finalized.placed.floorplan.rows.size();
            for (size_t i = 0; same && i < before.size(); ++i) {
              same = before[i].name == after[i].name && before[i].wires.size() == after[i].wires.size();
            }
            if (!same) {
              throw Lhd_error{"unsupported", "clock stage: the final solve around the fixed clock changed the rows or the power grid",
                              "see " + creq.output_def};
            }
          }
          // The final solve drops wires: give the clock nets theirs back, matched by their endpoints.
          const auto key_of = [](const livehd::physical::Net& n) {
            std::vector<std::string> k;
            for (const auto& c : n.connections) {
              k.push_back(c.instance.str() + '/' + c.pin.str());
            }
            std::sort(k.begin(), k.end());
            std::string out;
            for (const auto& e : k) {
              out += e;
              out += ' ';
            }
            return out;
          };
          std::unordered_map<std::string, const livehd::physical::Net*> routed_clock;
          for (const auto& n : clock_fp.nets) {
            if (n.use.str() == "CLOCK" && !n.wires.empty()) {
              routed_clock.emplace(key_of(n), &n);
            }
          }
          size_t                                       attached = 0, moved = 0;
          std::unordered_map<std::string, std::string> renamed;  // clock-stage net name -> its name in the final frame
          for (auto& n : finalized.placed.floorplan.nets) {
            if (const auto it = routed_clock.find(key_of(n)); it != routed_clock.end()) {
              n.wires = it->second->wires;
              n.use   = it->second->use;
              renamed.emplace(it->second->name.str(), n.name.str());
              ++attached;
            }
          }
          // the signal route sees these nets as fixed and reports no landings for them: keep the clock stage's, so the
          // post-route timing extracts the clock RC from its wires
          for (auto& na : cres.access) {
            if (const auto it = renamed.find(na.net); it != renamed.end()) {
              na.net = it->second;
              clock_access.push_back(std::move(na));
            }
          }
          for (const auto& v : clock_fp.vias) {
            auto& vias = finalized.placed.floorplan.vias;
            if (std::none_of(vias.begin(), vias.end(), [&](const auto& o) { return o.name == v.name; })) {
              vias.push_back(v);
            }
          }
          for (const auto& c : finalized.placed.floorplan.components) {
            if (const auto at = sited.find(c.name.str()); at != sited.end() && clocked.contains(c.name.str())) {
              moved += c.place.x != at->second->place.x || c.place.y != at->second->place.y;
            }
          }
          if (attached != clock_nets_routed || moved != 0) {
            throw Lhd_error{"unsupported",
                            std::format("clock stage: {} of {} routed clock nets kept their wires, {} fixed clocked cells moved in the final solve",
                                        attached, clock_nets_routed, moved),
                            "see " + creq.output_def};
          }
          res.recipe_steps.emplace_back(
              std::format("pass.route.clock.cells={}.nets={}.routed={}", fixed, clock_nets, clock_nets_routed));
          res.outputs.push_back(creq.output_def);
        }
        placed = std::move(finalized.placed);
        {
          // Tie cells sit beside their one load. A tie left far away costs a long wire for a constant, and on
          // Sky130HD NVDLA partition_a 544 of them made routing take 3,000 s instead of 136 s. Count, report, warn.
          const auto& fp  = placed.floorplan;
          const auto& lib = place_options.technology();
          std::set<std::string> tie_masters;
          for (const auto& model : lib.cells.constants) {
            tie_masters.insert(model.name);
          }
          std::unordered_map<std::string, const livehd::physical::Component*> by_name;
          for (const auto& c : fp.components) {
            by_name.emplace(c.name.str(), &c);
          }
          double row_h = 0;
          if (!fp.rows.empty()) {
            if (const auto site = lib.lef.sites.find(fp.rows.front().site); site != lib.lef.sites.end()) {
              row_h = site->second.height * fp.dbu;
            }
          }
          int64_t     ties = 0, far = 0;
          double      worst = 0;
          std::string worst_name;
          for (const auto& tie_net : fp.nets) {
            if (tie_net.connections.size() < 2 || tie_net.connections.front().instance == "PIN") {
              continue;
            }
            const auto drv = by_name.find(tie_net.connections.front().instance.str());
            if (drv == by_name.end() || !tie_masters.contains(drv->second->macro.str())) {
              continue;
            }
            ++ties;
            for (size_t k = 1; k < tie_net.connections.size(); ++k) {
              const auto& to = tie_net.connections[k];
              // The distance to the load's box: a tie beside a memory macro's pin is near, however far its middle is.
              double lx = 0, ly = 0, lw = 0, lh = 0;
              if (to.instance == "PIN") {
                const auto t = std::ranges::find_if(fp.terminals, [&](const auto& term) { return term.name == to.pin.str(); });
                if (t == fp.terminals.end()) {
                  continue;
                }
                lx = double(t->x);
                ly = double(t->y);
              } else {
                const auto load = by_name.find(to.instance.str());
                if (load == by_name.end()) {
                  continue;
                }
                lx = double(load->second->place.x);
                ly = double(load->second->place.y);
                if (const auto m = lib.lef.macros.find(load->second->macro.str()); m != lib.lef.macros.end()) {
                  const bool turned = load->second->place.orientation == livehd::physical::Orientation::E
                                      || load->second->place.orientation == livehd::physical::Orientation::W
                                      || load->second->place.orientation == livehd::physical::Orientation::FE
                                      || load->second->place.orientation == livehd::physical::Orientation::FW;
                  lw = (turned ? m->second.height : m->second.width) * fp.dbu;
                  lh = (turned ? m->second.width : m->second.height) * fp.dbu;
                }
              }
              const double tx = double(drv->second->place.x), ty = double(drv->second->place.y);
              const double d  = std::max({0.0, lx - tx, tx - (lx + lw)}) + std::max({0.0, ly - ty, ty - (ly + lh)});
              if (row_h > 0 && d > 10 * row_h) {
                ++far;
              }
              if (d > worst) {
                worst      = d;
                worst_name = drv->second->name.str();
              }
            }
          }
          tie_far_count = far;
          tie_count     = ties;
          if (far > 0) {
            livehd::diag::warn("pass.place", "tie-far-from-load", "time")
                .msg("{} of {} tie cells are more than 10 rows from their load (worst {} at {:.1f} um); each costs a long wire for a "
                     "constant",
                     far,
                     ties,
                     worst_name,
                     worst / fp.dbu)
                .emit();
          }
        }
        if (run_route && finalized.timing) {
          // Pin slacks of the final placement: nets route by slack, and the worst tenth keep the cells they were
          // routed with. The router takes them in memory; the file is the saved copy of the same values, in the
          // format `lhd route timing:` reads.
          std::ofstream tsv(root + "/place/route_timing.tsv");
          tsv << "# physical_pin slack_ps clock_bit; routing priorities, not sign-off timing\n" << std::setprecision(17);
          // The same timer's setup and hold slack of every pin with a hold check (the endpoints), before the route: the
          // estimate a sign-off comparison sets beside the routed report (todo/livehd/3p-pnrflow.html, A4).
          std::ofstream ends(root + "/place/preroute_slack.tsv");
          ends << "pin\tsetup_ps\thold_ps\n" << std::setprecision(17);
          const auto& fb = *finalized.timing;
          route_pin_slack.clear();
          fb.for_each_pin([&](const auto& pin_name, const auto& pin) {
            const bool finite = pin.slack && std::isfinite(*pin.slack);
            if (finite || pin.clock) {
              const double slack_ps = finite ? *pin.slack * fb.time_unit_ps : 0.0;
              route_pin_slack.push_back({std::string(pin_name), slack_ps});
              tsv << std::quoted(std::string(pin_name)) << '\t' << slack_ps << '\t' << (pin.clock ? 1 : 0) << '\n';
            }
            if (pin.hold_slack && std::isfinite(*pin.hold_slack)) {
              ends << std::string(pin_name) << '\t';
              if (finite) {
                ends << *pin.slack * fb.time_unit_ps;
              } else {
                ends << '-';
              }
              ends << '\t' << *pin.hold_slack * fb.time_unit_ps << '\n';
            }
          });
        }
        res.recipe_steps.emplace_back("pass.place.final_legalize");
        note_wire("final_legalize");
        write_wire_ledger(wire_ledger, root + "/place/wire_ledger.json");
      }
      const auto terminal_policy = place_options.mutation_policy();
      if (!experimental_repair && run_domino_sizing
          && (!terminal_policy.no_sizing || (domino_sizing.buffers && !terminal_policy.no_buffer_edits))) {
        // Post-legal domino sizing on native stage timing: every trial is
        // re-placed through the two-row ECO and re-timed with this timer.
        if (!stage_timer) {
          stage_timer = make_stage_timer(usyn_liberty,
                                         sdc,
                                         top,
                                         bundle_path,
                                         place_options.lefs,
                                         root + "/place",
                                         *stage_clock,
                                         stage_timing_uncertainty,
                                         std::max(0.0, std::strtod(resolve_io_load(opts, usyn_liberty).c_str(), nullptr)));
        }
        const livehd::placement::Evaluate stage_evaluate = [&](const livehd::placement::Result& state) {
          const auto timing = stage_timer->evaluate(*state.graph, state.parasitics.get(), &state.floorplan, {.classes = false});
          if (!timing.period_ps) {
            std::string why = "stage timing is " + timing.status;
            for (const auto& reason : timing.reasons) {
              why += "; " + reason;
            }
            throw std::runtime_error("domino sizing needs a measured stage period: " + why);
          }
          return timing.feedback;
        };
        phase_step = "pass.place.domino_sizing";
        phase_log  = next_log_path(opts, phase_step);
        set_crash_context(phase_step, phase_log);
        try {
          Phase_timer   phase(res, "pass.place.domino_sizing");
          Stdout_to_log redirect(phase_log);
          domino_sized = livehd::placement::size_custom_placed(std::move(placed), place_options, stage_evaluate, domino_sizing);
          placed       = std::move(domino_sized.placed);
        } catch (const std::exception& e) {
          throw Lhd_error{"unsupported", std::string("domino sizing failed: ") + e.what(), "see " + phase_log};
        }
        phase_step.clear();
        phase_log.clear();
        set_crash_context({}, {});
        res.recipe_steps.emplace_back("pass.place.domino_sizing");
        domino_sizing_ran = true;
        if (user_workdir) {  // a scratch workdir's file does not survive the run
          res.outputs.push_back(root + "/place/domino_sizing.json");
        }
      }
      if (experimental_repair || place_options.capture_exploration_end) {
        if (!placed.publish_exploration) {
          throw Lhd_error{"unsupported", "no current final placement document for exploration", ""};
        }
        if (experimental_repair) {
          gui_session->set_repair_trials(place_options.repair_trials->used, {}, resynthesized.report);
        }
        placed.publish_exploration(placed, place_options);
      } else if (place_options.gui_post_cts && place_options.has_physical_clock_tree() && placed.publish_exploration) {
        placed.publish_exploration(placed, place_options);
      }
      net.graphs = {placed.graph};
      if (!repair_loop_report.empty()) {
        rapidjson::Document q, loop;
        q.Parse(placed.qor.c_str());
        loop.Parse(repair_loop_report.c_str());
        if (!q.HasParseError() && q.IsObject() && !loop.HasParseError()) {
          q.AddMember("repair_loop", rapidjson::Value(loop, q.GetAllocator()), q.GetAllocator());
          rapidjson::StringBuffer                    buffer;
          rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
          q.Accept(writer);
          placed.qor = buffer.GetString();
        }
      }
      if (io_flow) {
        const auto    io_log = next_log_path(opts, "pass.place.io_resynth.final");
        Stdout_to_log redirect(io_log);
        if (!place_options.mutation_policy().no_resynthesis) {
          (void)io_flow->after_stage(livehd::placement::Placement_stage::final, placed, std::move(finalized.timing));
        }
        rapidjson::Document q, feedback;
        q.Parse(placed.qor.c_str());
        feedback.Parse(io_flow->report().c_str());
        if (!q.HasParseError() && q.IsObject() && !feedback.HasParseError()) {
          q.AddMember("io_resynth", rapidjson::Value(feedback, q.GetAllocator()), q.GetAllocator());
          rapidjson::StringBuffer                    buffer;
          rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
          q.Accept(writer);
          placed.qor = buffer.GetString();
        }
        res.outputs.push_back(root + "/place/io_resynth.json");
      }
      if (place_options.preroute.enabled) {
        const auto  previous_owner = placed.fp_library;
        Phase_timer phase(res, "pass.place.preroute");
        const auto  preroute_log = next_log_path(opts, "pass.place.preroute");
        try {
          Stdout_to_log redirect(preroute_log);
          livehd::placement::preroute_placed(placed, place_options, evaluate);
          preroute_library = placed.fp_library;
          net.graphs       = {placed.graph};
        } catch (const std::exception& error) {
          throw Lhd_error{"unsupported", std::string("pre-routing failed: ") + error.what(), "see " + preroute_log};
        }
        res.recipe_steps.emplace_back("pass.place.preroute");
        res.outputs.push_back(root + "/place/preroute.json");
      }
      // The global router failed (3p-pnrflow B5, legroute_failure: after the gate's rounds and core growths the plan
      // still has overflow, unconnected nets or a gcell over a real capacity): the flow stops before the detailed route
      // (no pass, no retry, no recovery), with qor route.stopped = "unroutable", route/unroutable.json, and the lhd
      // error class unroutable once the placement's outputs are written. synth.place.legroute.continue_on_failure=true
      // routes it anyway (debugging, not the default).
      bool route_stopped_short = false;
      if (run_route) {
        rapidjson::Document q;
        q.Parse(placed.qor.c_str());
        if (!q.HasParseError() && q.IsObject() && q.HasMember("legroute") && q["legroute"].IsObject()
            && q["legroute"].HasMember("failure") && q["legroute"]["failure"].IsObject()
            && q["legroute"]["failure"].HasMember("failed") && q["legroute"]["failure"]["failed"].IsBool()
            && q["legroute"]["failure"]["failed"].GetBool()) {
          const auto& failure = q["legroute"]["failure"];
          std::string reasons, worst;
          if (failure.HasMember("reasons") && failure["reasons"].IsArray()) {
            for (const auto& reason : failure["reasons"].GetArray()) {
              reasons += (reasons.empty() ? "" : ", ") + std::string(reason.IsString() ? reason.GetString() : "?");
            }
          }
          if (failure.HasMember("worst_gcells") && failure["worst_gcells"].IsArray()) {
            unsigned shown = 0;
            for (const auto& g : failure["worst_gcells"].GetArray()) {
              if (shown++ == 3 || !g.IsObject() || !g.HasMember("term") || !g["term"].IsString()) {
                break;
              }
              worst += std::format("{}{} {:.2f} of capacity at gcell ({},{}) ({:.1f}, {:.1f} um)",
                                   worst.empty() ? "" : "; ",
                                   g["term"].GetString(),
                                   g["value"].GetDouble(),
                                   g["col"].GetInt(),
                                   g["row"].GetInt(),
                                   g["x_um"].GetDouble(),
                                   g["y_um"].GetDouble());
            }
          }
          const auto count = [&](const char* key) {
            return failure.HasMember(key) && failure[key].IsUint64() ? failure[key].GetUint64() : uint64_t{0};
          };
          auto gate_report = fs::path(place_options.output_dir) / "final" / "legroute_plan_selection.json";
          if (!fs::is_regular_file(gate_report)) {
            gate_report = fs::path(place_options.output_dir) / "legroute_plan_selection.json";
          }
          const auto why = std::format(
              "the global router failed ({}): {} overflow tracks, {} nets not connected, gcells over a real capacity: "
              "density {}, pins {}, hard pins {}{}{}; gate report {}",
              reasons,
              count("overflow_tracks"),
              count("unrouted"),
              count("density_full_gcells"),
              count("pin_full_gcells"),
              count("hard_pin_full_gcells"),
              worst.empty() ? "" : "; worst gcells: ",
              worst,
              gate_report.string());
          if (place_options.legroute_continue_on_failure) {
            std::fprintf(stderr,
                         "lhd synth: %s; synth.place.legroute.continue_on_failure: routing it anyway (debugging)\n",
                         why.c_str());
          } else {
            route_stopped_short                          = true;
            auto&                                      a = q.GetAllocator();
            rapidjson::Value                           r(rapidjson::kObjectType);
            rapidjson::Value                           copy(failure, a);
            rapidjson::StringBuffer                    failure_text;
            rapidjson::Writer<rapidjson::StringBuffer> failure_writer(failure_text);
            copy.Accept(failure_writer);
            fs::create_directories(route_dir);
            std::ofstream(route_dir / "unroutable.json") << failure_text.GetString() << '\n';
            r.AddMember("stopped", "unroutable", a);
            r.AddMember("complete", false, a);
            r.AddMember("failure", copy, a);
            q.AddMember("route", r, a);
            rapidjson::StringBuffer                    buffer;
            rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
            q.Accept(writer);
            placed.qor = buffer.GetString();
            std::fprintf(stderr, "lhd synth: %s: stopped before the detailed route\n", why.c_str());
            res.outputs.push_back((route_dir / "unroutable.json").string());
            unroutable_stop
                = Lhd_error{"unroutable",
                            why + "; stopped before the detailed route (the placement DEF and the gate report are written)",
                            "synth.place.legroute.continue_on_failure=true routes it anyway (try to see what happens: "
                            "debugging, not the default)"};
          }
        }
      }
      if (run_route && !route_stopped_short) {
        Phase_timer phase(res, "pass.route");
        fs::create_directories(route_dir);
        fs::remove(route_dir / "worst_path.txt");
        // The handoff is in memory: the frame the placer holds and the slacks it measured. place/out.def and
        // place/route_timing.tsv are saved copies, not what the router reads.
        livehd::routing::Frame request;
        request.input_def  = root + "/place/out.def";
        request.output_def = (route_dir / "routed.def").string();
        request.floorplan  = std::make_shared<const livehd::physical::Floorplan>(placed.floorplan);
        request.pin_slack  = route_pin_slack;
        for (const auto& lef : place_options.lefs) {
          request.lefs.push_back(lef);
        }
        if (const auto proxy = fs::path(root) / "place/memory_proxies.lef"; fs::is_regular_file(proxy)) {
          request.lefs.push_back(proxy.string());
        }
        // The setting `lhd route` measured on ASAP7, with route-first on: cells float at their wished position and
        // take a site when a net first needs it.
        std::vector<std::string> args{"--hweight", "1.05", "--via-cost", "120", "--pd-alpha", "0.3", "--budget", "300000",
                                      "--shift", "3", "--shift-reach", "6", "--chain", "4", "--flop-reach", "0",  // clocked cells stay where the clock step put them
                                     
                                      "--ripup", "3", "--rip-width", "6", "--final-passes", "6", "--tile-move",
                                      "--reserve", "--prelegal", "--report", (route_dir / "feedback.tsv").string(),
                                      "--verify-report", (route_dir / "findings.tsv").string()};
        if (!request.pin_slack.empty()) {
          args.insert(args.end(), {"--crit-frac", "1", "--anchor-frac", "0.1"});
        }
        if (const auto limit = synth_set(opts, "route.time_limit", "0"); limit != "0") {
          args.insert(args.end(), {"--time-limit", limit});
        }
        if (const auto frac = synth_set(opts, "route.retry_frac", "2"); frac != "0") {
          args.insert(args.end(), {"--retry-frac", frac});
        }
        if (const auto repair = synth_set(opts, "route.repair_retries", "2"); repair != "0") {
          args.insert(args.end(), {"--repair-retries", repair, "--repair-floor", synth_set(opts, "route.repair_floor", "0.2")});
        }
        if (const auto sat = synth_set(opts, "route.sat_repair", "12"); sat != "0") {
          args.insert(args.end(), {"--sat-repair", sat});
        }
        args.insert(args.end(), {"--atomic", synth_set(opts, "route.atomic", "1")});
        args.insert(args.end(), {"--joint-rows", synth_set(opts, "route.joint_rows", "2")});
        if (const auto ladder = synth_set(opts, "route.ladder", "2"); ladder != "0") {
          args.insert(args.end(), {"--ladder", ladder});
        }
        if (const auto guard = synth_set(opts, "route.pin_guard", "10"); guard != "0") {
          args.insert(args.end(), {"--pin-guard", guard});
          if (const auto span = synth_set(opts, "route.pin_guard_span", "0"); span != "0") {
            args.insert(args.end(), {"--pin-guard-span", span});
          }
        }
        if (truthy(synth_set(opts, "route.gcell_bind", "true"))) {
          // The guide: the global route of the frame the router gets, as gcell hints. Route-first is bound to them.
          livehd::placement::Legroute_plan_report global;
          auto                                    hints = std::make_shared<livehd::gcell::Hints>(
              livehd::placement::global_route_hints(placed.floorplan, place_options, &global));
          {
            std::ofstream out(route_dir / "gcell.hints");
            livehd::gcell::write_hints(*hints, out);
          }
          std::fprintf(stderr,
                       "lhd synth: route guide: %zu nets in %dx%d gcells, global route overflow %zu tracks on %zu edges, %zu unrouted, "
                       "%zu of %zu crossing nets needed the maze\n",
                       hints->nets.size(), hints->cols, hints->rows, global.overflow_tracks, global.overflow_edges, global.unrouted,
                       global.maze_nets, global.crossing_nets);
          {  // both residuals (B4): the guide's and the gate's selected round's, same terms (Legroute_plan_report::residual)
            rapidjson::Document q;
            q.Parse(placed.qor.c_str());
            int64_t gate_residual = -1, gate_overflow = -1;
            if (!q.HasParseError() && q.IsObject() && q.HasMember("legroute") && q["legroute"].IsObject()) {
              const auto& lr = q["legroute"];
              if (lr.HasMember("residual") && lr["residual"].IsNumber()) {
                gate_residual = lr["residual"].GetInt64();
              }
              if (lr.HasMember("overflow_tracks") && lr["overflow_tracks"].IsNumber()) {
                gate_overflow = lr["overflow_tracks"].GetInt64();
              }
            }
            std::fprintf(stderr,
                         "lhd synth: route guide residual %zu (overflow tracks %zu), gate's selected round %lld (%lld)\n",
                         global.residual(),
                         global.overflow_tracks,
                         static_cast<long long>(gate_residual),
                         static_cast<long long>(gate_overflow));
            std::ofstream gj(route_dir / "guide.json");
            gj << std::format(
                R"({{"timed_signals":{},"guide_residual":{},"guide_overflow_tracks":{},"guide_overflow_edges":{},"guide_unrouted":{},"gate_residual":{},"gate_overflow_tracks":{}}})",
                global.timed_signals,
                global.residual(),
                global.overflow_tracks,
                global.overflow_edges,
                global.unrouted,
                gate_residual,
                gate_overflow)
               << '\n';
          }
          request.gcell_hints = std::move(hints);
          // every net is bound, also one whose global route crosses an edge over its limit: on Sky130 sha3 binding
          // only the nets that fit left 623 unrouted, binding all of them 242 (not bound: 561)
          args.insert(args.end(), {"--gcell-bind", "--gcell-bind-overflow", "--gcell-margin", synth_set(opts, "route.gcell_margin", "1"), "--gcell-cell-margin",
                                   synth_set(opts, "route.gcell_cell_margin", "1"), "--gcell-report", (route_dir / "gcell_fail.tsv").string()});
        }
        // router options of the stage 0 roadmap (todo/livehd/3p-pnrflow.html): the router's own flags. On by default where a
        // same-binary matrix said so (upper_wide_pads, the search without reopening and its guide, the recovery cap after
        // the retry pass and the stop of the plain pass after the transactions); the others are off.
        const auto route_number_default = [](std::string_view name) -> const char* {
          if (name == "recover_expansion_ratio") {
            return "2";
          }
          if (name == "recover_expansion_after_retry") {
            return "1";
          }
          if (name == "budget_retry_mult") {
            return "10";
          }
          if (name == "leftover_tube") {
            return "2";
          }
          if (name == "elastic_moves") {
            return "4";
          }
          return name == "post_atomic_stop" ? "40" : "0";
        };
        for (const char* flag : {"upper_wide_pads", "guide_heur", "search_closed"}) {
          if (truthy(synth_set(opts, std::string("route.") + flag, "true"))) {  // all three on by default
            std::string a = std::string("--") + flag;
            std::replace(a.begin(), a.end(), '_', '-');
            args.push_back(a);
          }
        }
        for (const char* number : {"recover_expansion_ratio",
                                   "recover_expansion_after_retry",
                                   "post_atomic_stop",
                                   "budget_retry_mult",
                                   "leftover_tube",
                                   "seed",
                                   "elastic",
                                   "elastic_moves",
                                   // the recovery 2 budgets (3p-pnrflow router gap): unset keeps the router's own
                                   // defaults (recover_total 0.5, recover_expand 8, recover_calls 512, victims 8)
                                   "recover_total",
                                   "recover_expand",
                                   "recover_calls",
                                   "recover_victims",
                                   "txn_calls"}) {
          if (const auto v = synth_set(opts, std::string("route.") + number, route_number_default(number)); v != "0") {
            std::string a = std::string("--") + number;
            std::replace(a.begin(), a.end(), '_', '-');
            args.insert(args.end(), {a, v});
          }
        }
        // the bound on detours (3p-pnrflow B3): on by default since 2026-12-02 (owner): 3, and 1 ps for the critical nets
        for (const char* number : {"detour_max", "detour_slack_ps"}) {
          if (const auto v = synth_set(opts, std::string("route.") + number, std::string_view(number) == "detour_max" ? "3" : "1"); v != "0") {
            std::string a = std::string("--") + number;
            std::replace(a.begin(), a.end(), '_', '-');
            args.insert(args.end(), {a, v});
          }
        }
        livehd::routing::Outcome result;
        try {
          result = livehd::routing::route_frame(request, livehd::routing::parse_settings(args));
        } catch (const std::invalid_argument& e) {
          throw Lhd_error{"usage", e.what(), "see lhd describe route"};
        } catch (const std::runtime_error& e) {
          throw Lhd_error{"unsupported", std::string("routing failed: ") + e.what(), "see " + route_dir.string()};
        }
        std::ofstream(route_dir / "stats.json") << result.stats << '\n';
        result.access.insert(result.access.end(), clock_access.begin(), clock_access.end());
        // Post-route timing: the RC of every routed net whose landings the router reported, extracted from its wires
        // (pass/place/routed_rc.hpp, layer RC of the platform file), in place of the placement's Steiner estimate.
        // The result keeps the routed RC, so the timing reported after this stage is post-route.
        std::optional<double> route_wns, route_tns;
        int64_t               rc_routed = 0, rc_kept = placed.parasitics ? int64_t(placed.parasitics->nets.size()) : 0;
        // Why a net kept the placement estimate after routing (reason -> nets); written to qor route.rc_fallback and
        // route/rc_fallback.tsv. Nets without wires (unrouted) are timed on the estimate and counted apart.
        std::map<std::string, int64_t> rc_fallback;
        int64_t                        rc_unrouted = 0;
        int64_t                        rc_loop_nets = 0;  // extracted nets whose metal loop was cut to a spanning tree
        if (synth_set(opts, "route.timing", "true") != "false" && !result.access.empty() && placed.parasitics) {
          try {
            Phase_timer route_timing_phase(res, "pass.route.timing");
            const auto  routed_fp = livehd::physical::read_def(request.output_def);
            const auto& rtech     = place_options.technology().lef;
            const auto  model     = livehd::placement::technology_route_rc(rtech, place_options.liberty, place_options.tech_rc_file);
            const livehd::physical::Route_components components(routed_fp);  // built once, not per net
            std::unordered_map<std::string, const livehd::physical::Net*> by_net;
            for (const auto& n : routed_fp.nets) {
              by_net.emplace(n.name.str(), &n);
            }
            auto                                    rc = *placed.parasitics;
            std::unordered_map<std::string, size_t> net_of_pin;
            for (size_t i = 0; i < rc.nets.size(); ++i) {
              for (const auto& node : rc.nets[i].nodes) {
                if (!node.pin.empty()) {
                  net_of_pin.emplace(node.pin.str(), i);
                }
              }
            }
            std::vector<std::pair<std::string, std::string>> fallback_nets;  // net, reason
            const auto fall_back = [&](const std::string& net_name, const std::string& reason) {
              // Counted by the message up to its first ": " (the rest names the net or the via); the TSV keeps it all.
              ++rc_fallback[reason.substr(0, reason.find(": "))];
              fallback_nets.emplace_back(net_name, reason);
            };
            // The router's pin landings where it reported them; otherwise (a jog or stub between pin and via) they are
            // read back from the routed wires.
            std::unordered_map<std::string, const livehd::routing::Net_access*> access_of;
            for (const auto& na : result.access) {
              access_of.emplace(na.net, &na);
            }
            for (const auto& na : clock_access) {
              access_of.emplace(na.net, &na);
            }
            std::vector<char> done(rc.nets.size(), 0);
            for (const auto& n : routed_fp.nets) {
              size_t idx = SIZE_MAX;
              for (const auto& c : n.connections) {
                if (const auto f = net_of_pin.find(livehd::physical::connection_label(c)); f != net_of_pin.end()) {
                  idx = f->second;
                  break;
                }
              }
              if (idx == SIZE_MAX || done[idx] || n.connections.size() < 2) {
                continue;  // no timed pin (power, ties already counted in the estimate), or a second DEF net of the same timing net
              }
              done[idx] = 1;
              if (n.wires.empty()) {
                ++rc_unrouted;  // unrouted: timed on the placement estimate, counted apart
                continue;
              }
              try {
                std::vector<livehd::placement::Route_rc_pin> pins;
                if (const auto a = access_of.find(n.name.str()); a != access_of.end()) {
                  for (const auto& pa : a->second->pins) {
                    pins.push_back({pa.pin, pa.layer, pa.x, pa.y});
                  }
                } else {
                  pins = livehd::placement::derive_route_pins(rtech, routed_fp, n, &components);
                }
                size_t loops = 0;
                auto   rc_net
                    = livehd::placement::routed_rc(rtech, routed_fp, n, rc.nets[idx].driver.str(), pins, model, &components, &loops);
                rc_loop_nets += loops > 0;
                livehd::physical::validate_rc_tree(rc_net);
                rc.nets[idx] = std::move(rc_net);
                ++rc_routed;
                --rc_kept;
              } catch (const std::exception& e) {
                // The net keeps the placement estimate: counted by reason and reported below, never silently.
                fall_back(n.name.str(), e.what());
              }
            }
            if (!opts.workdir.empty() || user_workdir) {
              std::ofstream tsv(route_dir / "rc_fallback.tsv");
              tsv << "net\treason\n";
              for (const auto& [net_name, reason] : fallback_nets) {
                tsv << net_name << '\t' << reason << '\n';
              }
            }
            if (!fallback_nets.empty()) {
              std::string summary;
              for (const auto& [reason, count] : rc_fallback) {
                summary += std::format("{}{} x{}", summary.empty() ? "" : "; ", reason, count);
              }
              livehd::diag::warn("pass.route", "route-rc-fallback", "time")
                  .msg("post-route timing: {} routed nets kept the placement RC estimate ({}); see route/rc_fallback.tsv",
                       fallback_nets.size(),
                       summary)
                  .emit();
            }
            rc.identity += ":routed";
            placed.parasitics = std::make_shared<livehd::physical::Parasitics>(std::move(rc));
            placed.graph->get_input_node().attr(livehd::attrs::placement_rc).set(livehd::physical::serialize_parasitics(*placed.parasitics));
            const auto fb     = evaluate(placed);
            if (fb.wns) {
              route_wns = *fb.wns * fb.time_unit_ps;
            }
            if (fb.tns) {
              route_tns = *fb.tns * fb.time_unit_ps;
            }
            std::string worst;  // the worst path's pins, start to end
            for (const auto& pin : fb.path) {
              worst += (worst.empty() ? "" : " -> ") + pin;
            }
            if (!opts.workdir.empty() || user_workdir) {
              std::ofstream(route_dir / "worst_path.txt") << worst << '\n';
              // The same path with the timer's numbers, to set beside a sign-off timer's report of the routed DEF.
              std::ofstream tsv(route_dir / "worst_path_timing.tsv");
              tsv << "pin\tarrival_ps\tslew_ps\tload_ff\tslack_ps\n";
              const auto ps = [&](const std::optional<double>& v) { return v ? std::format("{:.1f}", *v * fb.time_unit_ps) : std::string("-"); };
              for (const auto& pin : fb.path) {
                const auto* t = fb.find_label(pin);
                tsv << pin << '\t' << (t ? ps(t->arrival) : "-") << '\t' << (t ? ps(t->slew) : "-") << '\t'
                    << (t && t->load_ff ? std::format("{:.2f}", *t->load_ff) : std::string("-")) << '\t' << (t ? ps(t->slack) : "-") << '\n';
              }
            }
            // Post-route in-place sizing on the routed RC (synth.route.post_size; B9 first version, pass/place/post_route_size).
            if (truthy(synth_set(opts, "route.post_size", "false"))) {
              Phase_timer                                   post_phase(res, "pass.route.post_size");
              livehd::placement::Post_route_size_io         io;
              io.model  = model;
              io.dir    = route_dir.string();
              io.rounds = static_cast<unsigned>(std::max<int64_t>(0, std::strtoll(synth_set(opts, "route.post_size_rounds", "2").c_str(), nullptr, 10)));
              io.route  = [&](const livehd::physical::Floorplan& fp, const std::string& only, const std::string& out_def) {
                livehd::routing::Frame frame;
                frame.output_def = out_def;
                frame.lefs       = request.lefs;
                frame.floorplan  = std::make_shared<const livehd::physical::Floorplan>(fp);
                // the recovery router alone on the listed nets: cells keep their sites, every other net its metal
                // A deterministic budget: two repair passes, one rip-up, 100k expansions a search; the whole written design is
                // verified (--verify), so new metal is checked against every fixed net and every cell, changed ones included.
                std::vector<std::string> rargs{"--hweight", "1.05", "--via-cost", "120", "--pd-alpha", "0.3", "--budget", "100000",
                                               "--shift", "0", "--chain", "0", "--flop-reach", "0", "--ripup", "1", "--rip-width", "6",
                                               "--final-passes", "2", "--reserve", "--recovery-only", "--only", only,
                                               "--retry-frac", "2", "--repair-retries", "2", "--repair-floor", "0.2",
                                               "--ladder", "2", "--pin-guard", "10", "--verify"};
                livehd::placement::Route_check check;
                for (auto& f : livehd::routing::route_frame(frame, livehd::routing::parse_settings(rargs)).verify_findings) {
                  check.findings.push_back({std::move(f.kind), std::move(f.nets), f.xl, f.yl, f.xh, f.yh});
                }
                return check;
              };
              io.max_cells = static_cast<size_t>(std::max<int64_t>(1, std::strtoll(synth_set(opts, "route.post_size_cells", "100").c_str(), nullptr, 10)));
              std::vector<livehd::placement::Verify_record> baseline;
              for (const auto& f : result.verify_findings) {
                baseline.push_back({f.kind, f.nets, f.xl, f.yl, f.xh, f.yh});
              }
              auto post = livehd::placement::post_route_size(placed, place_options, evaluate, routed_fp, baseline, fb, io);
              std::ofstream(route_dir / "post_size.json") << post.report << '\n';
              if (post.changed) {
                fs::copy_file(post.routed_def, request.output_def, fs::copy_options::overwrite_existing);
                fs::remove(post.routed_def);
                if (post.timing.wns) {
                  route_wns = *post.timing.wns * post.timing.time_unit_ps;
                }
                if (post.timing.tns) {
                  route_tns = *post.timing.tns * post.timing.time_unit_ps;
                }
                placed.graph->get_input_node().attr(livehd::attrs::placement_rc).set(livehd::physical::serialize_parasitics(*placed.parasitics));
              }
              livehd::diag::outcome("pass.route", "post-size", "time").msg("post-route sizing: {}", post.report).emit();
            }
            livehd::diag::outcome("pass.route", "route-timing", "time")
                .msg("post-route timing on {} extracted nets ({} kept the estimate): WNS {} ps, TNS {} ps; worst path {} pins, "
                     "see route/worst_path.txt",
                     rc_routed,
                     rc_kept,
                     route_wns ? std::format("{:.1f}", *route_wns) : std::string("n/a"),
                     route_tns ? std::format("{:.1f}", *route_tns) : std::string("n/a"),
                     fb.path.size())
                .emit();
          } catch (const std::exception& e) {
            livehd::diag::warn("pass.route", "route-timing-skipped", "time").msg("post-route timing skipped: {}", e.what()).emit();
          }
        }
        int64_t open = 0, findings = 0;
        for (const auto& [name, count] : result.findings) {
          findings += count;
          if (name == "verify_nets_without_wires") {
            open = count;
          }
        }
        rapidjson::Document q;
        q.Parse(placed.qor.c_str());
        if (!q.HasParseError() && q.IsObject()) {
          rapidjson::Value r(rapidjson::kObjectType);
          auto&            a = q.GetAllocator();
          r.AddMember("unrouted", open, a);
          r.AddMember("findings", findings, a);
          r.AddMember("complete", open == 0 && findings == 0, a);
          r.AddMember("routed_def", rapidjson::Value(request.output_def.c_str(), a), a);
          r.AddMember("ties", tie_count, a);
          r.AddMember("ties_far", tie_far_count, a);
          r.AddMember("rc_extracted_nets", rc_routed, a);
          r.AddMember("rc_estimated_nets", rc_kept, a);
          r.AddMember("rc_unrouted_estimated_nets", rc_unrouted, a);
          r.AddMember("rc_loop_nets", rc_loop_nets, a);
          {
            rapidjson::Value why(rapidjson::kObjectType);
            for (const auto& [reason, count] : rc_fallback) {
              why.AddMember(rapidjson::Value(reason.c_str(), a), rapidjson::Value(static_cast<int64_t>(count)), a);
            }
            r.AddMember("rc_fallback", why, a);
          }
          if (route_wns) {
            r.AddMember("wns_ps", *route_wns, a);
          }
          if (route_tns) {
            r.AddMember("tns_ps", *route_tns, a);
          }
          q.AddMember("route", r, a);
          rapidjson::StringBuffer                    buffer;
          rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
          q.Accept(writer);
          placed.qor = buffer.GetString();
        }
        routed_def = request.output_def;
        res.recipe_steps.emplace_back("pass.route");
        res.outputs.push_back(routed_def);
        res.outputs.push_back((route_dir / "findings.tsv").string());
      }
      if (build_pcrs_clock && physical_clock_ready) {
        livehd::placement::record_final_clock_leaf_geometry(placed, place_options.output_dir);
      }
      net.physical_rc          = placed.parasitics;
      net.physical_timing_cuts = placed.parasitics->timing_cuts;
      {
        rapidjson::Document report, statistics;
        report.Parse(placed.qor.c_str());
        if (timing_engine == "fast") {
          // The native ranker's counters, in the OpenTimer session's field names.
          const auto  st = fast_ranker ? fast_ranker->statistics() : livehd::timing::fast::Physical_ranker::Statistics{};
          const auto  js = std::format(
              R"({{"engine":"fast","evaluations":{},"builds":{},"ranking_evaluations":{},"detailed_evaluations":{},)"
              R"("ranking_seconds":{:.6f},"seconds":{:.6f},"bind_seconds":{:.6f},"wire_seconds":{:.6f},"engine_seconds":{:.6f},)"
              R"("feedback_seconds":{:.6f}}})",
              st.ranks + st.evaluations, st.binds, st.ranks, st.evaluations, st.engine_seconds,
              st.bind_seconds + st.map_seconds + st.wire_seconds + st.engine_seconds + st.feedback_seconds, st.bind_seconds,
              st.wire_seconds, st.engine_seconds, st.feedback_seconds);
          statistics.Parse(js.c_str());
        } else {
          statistics.Parse(timing_session.statistics_json().c_str());
        }
        report.AddMember("physical_timing", rapidjson::Value(statistics, report.GetAllocator()), report.GetAllocator());
        rapidjson::StringBuffer                    buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        report.Accept(writer);
        placed.qor = buffer.GetString();
      }
      place_qor = placed.qor;
      placed.graph->get_io()->get_library()->save(net_dir);
    }
    for (const auto& path : place_options.lefs) {
      res.inputs.push_back(path);
    }
    if (!place_options.tech_rc_file.empty()) {
      res.inputs.push_back(place_options.tech_rc_file);
    }
    if (!place_options.tracks_file.empty()) {
      res.inputs.push_back(place_options.tracks_file);
    }
    if (!place_options.seed_file.empty()) {
      res.inputs.push_back(place_options.seed_file);
    }
    if (!place_options.floorplan.empty()) {
      res.inputs.push_back(place_options.floorplan);
    }
    if (user_workdir) {
      res.outputs.push_back(place_qor_path);
      if (place_options.full) {
        res.outputs.push_back(root + "/place/out.def");
        if (build_pcrs_clock) {
          res.outputs.push_back(root + "/place/pcrs_clock.json");
          if (physical_clock_ready) {
            res.outputs.push_back(clock_sdc_path);
          }
        }
      }
    }
    if (const auto* def_out = find_slot(opts.emit_dirs, "def")) {
      ensure_dir(def_out->path);
      const auto destination = fs::path(def_out->path) / "out.def";
      // One DEF is delivered, and it is legal: the routed one when routing ran, else the placed one.
      const auto delivered = routed_def.empty() ? root + "/place/out.def" : routed_def;
      if (canon(destination.string()) != canon(delivered)) {
        copy_export_file(delivered, destination);
      }
      res.outputs.push_back(destination.string());
      for (const auto* file : {"pcrs_clock.json", "pcrs_clock.sdc", "power_grid.json"}) {
        const auto source = fs::path(root) / "place" / file;
        const auto target = fs::path(def_out->path) / file;
        const bool expected = std::string_view(file) == "power_grid.json" ? place_options.pg != "none" && place_options.pg != "off" : build_pcrs_clock;
        if (expected && fs::is_regular_file(source)) {
          if (canon(source.string()) != canon(target.string())) {
            copy_export_file(source, target);
          }
          res.outputs.push_back(target.string());
        } else if (canon(source.string()) != canon(target.string())) {
          fs::remove(target);
        }
      }
      // A DEF alone is not a portable physical handoff. Preserve the exact
      // ordered technology/cell views in the requested export, including their
      // copy cost in this invocation rather than in a downstream STA script.
      std::vector<Lef_view> views;
      for (const auto& lef : place_options.lefs) {
        views.push_back({lef, fs::path("lef") / (std::to_string(views.size()) + "_" + fs::path(lef).filename().string())});
      }
      const auto proxy_lef = fs::path(root) / "place/memory_proxies.lef";
      if (fs::is_regular_file(proxy_lef)) {
        views.push_back({proxy_lef, "memory_proxies.lef"});
      }
      export_lef_views(def_out->path, views, res.outputs);
    }
  }

  // ---- 4. STA -----------------------------------------------------------------
  const std::string timing_path   = root + "/timing.json";
  std::string       sta_qor;
  const auto        report_engine = synth_set(opts, "timing.engine", "fast");
  if (run_sta && !macro_plan_only && report_engine == "fast") {
    // The native engine (pass/timing): the placed RC after placement, else the synthesis wire estimate.
    {
      Eprp_var::Eprp_dict ot;
      merge_sets(opts, "pass.opentimer", ot);
      for (const auto* key : {"critical", "critical_percent", "targets"}) {
        if (ot.contains(key)) {
          throw Lhd_error{"usage",
                          std::format("pass.opentimer.{} (critical-path annotations) is an OpenTimer report feature", key),
                          "add --set synth.timing.engine=opentimer; the fast engine does not write critical annotations yet"};
        }
      }
      if (!spef.empty()) {
        throw Lhd_error{"usage", "synth.spef is read by the OpenTimer report only",
                        "add --set synth.timing.engine=opentimer, or drop synth.spef (placement provides RC)"};
      }
    }
    Phase_timer                              phase(res, "pass.timing");
    livehd::timing::fast::Report_inputs      in;
    in.physical_clock_tree = physical_clock_ready;
    for (const auto path : absl::StrSplit(liberty + "," + extra_libs(), absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
      auto text = livehd::liberty::read_liberty_file(std::string(path));
      if (!text) {
        throw Lhd_error{"io", "the timing report cannot read " + std::string(path), ""};
      }
      in.liberty_text += *text + "\n";
      if (in.corner_name.empty()) {
        in.corner_name = std::string(path);
      }
    }
    if (!sdc.empty()) {
      auto text = livehd::file_utils::read_file(sdc);
      if (!text) {
        throw Lhd_error{"io", "the timing report cannot read " + sdc, ""};
      }
      in.sdc_text = std::move(*text);
    }
    in.io_load_ff   = static_cast<float>(std::max(0.0, std::strtod(resolve_io_load(opts, liberty).c_str(), nullptr)));
    in.time_unit_ps = liberty_sdc_units(liberty).time_ps;
    if (!run_place) {
      const auto wire     = synth_wire_estimate(opts, liberty);
      in.wire_cap_ff_um   = wire.cap_ff_um;
      in.wire_res_ohm_um  = wire.res_ohm_um;
      in.wire_slope_um    = wire.slope_um;
      in.wire_length_um   = wire.length_um;
    }
    const auto graph  = net.graphs.front();
    auto*      lib    = graph->get_io()->get_library();
    // The placed RC: this run's placement, else the one persisted on the placed graph (a placement-cache hit);
    // none: the synthesis wire estimate.
    auto placed_rc = net.physical_rc;
    if (!placed_rc) {
      if (auto stored = graph->get_input_node().attr(livehd::attrs::placement_rc); stored.has()) {
        placed_rc = std::make_shared<livehd::physical::Parasitics>(livehd::physical::deserialize_parasitics(stored.get()));
      }
    }
    // Incremental reuse (<workdir>/sta_cache, the compile/abc tiers' gate): keyed on the netlist's canonical digest
    // (Merkle-folded through every region body) plus every report input, so a hit is exactly what re-timing writes.
    const bool  cache_on = user_workdir && opts.incremental;
    std::string cache_file;
    bool        digestable = false, hit = false;
    const auto  lookup_t0  = std::chrono::steady_clock::now();
    if (cache_on) {
      std::shared_ptr<hhds::Graph> digest_top = graph;
      if (const auto io = lib->find_io(top); io && io->get_graph()) {
        digest_top = io->get_graph();
      }
      const auto d = livehd::semdiff::canonical_digest(
          digest_top.get(),
          [lib](hhds::Gid gid) -> hhds::Graph* { return lib->has_graph(gid) ? lib->get_graph(gid).get() : nullptr; },
          livehd::semdiff::Sub_fold::merkle,
          /*matching_io_names=*/true);
      digestable = d.valid;
      if (d.valid) {
        uint64_t h = livehd::hash_util::fnv1a64(in.liberty_text);
        h          = livehd::hash_util::fnv1a64(in.sdc_text, h);
        if (in.physical_clock_tree) {
          h = livehd::hash_util::fnv1a64("pcrs-propagated-v2", h);
        }
        h = livehd::hash_util::fnv1a64(std::format("{}|{}|{}|{}|{}|{}|{}|{}", top, in.io_load_ff, in.time_unit_ps,
                                                   in.wire_cap_ff_um, in.wire_res_ohm_um, in.wire_slope_um,
                                                   placed_rc ? placed_rc->identity : std::string{}, kFastReportSalt),
                                       h);
        for (const auto& [fanout, um] : in.wire_length_um) {
          h = livehd::hash_util::fnv1a64(std::format("{}:{}", fanout, um), h);
        }
        cache_file = (fs::path(opts.workdir) / "sta_cache" / std::format("fast_{:016x}{:016x}{:016x}.json", d.h0, d.h1, h)).string();
        if (auto text = livehd::file_utils::read_file(cache_file)) {
          // Replay; `resynth` is THIS run's (the cached run's would be stale).
          rapidjson::Document doc;
          doc.Parse<rapidjson::kParseFullPrecisionFlag>(text->c_str());  // the replay rewrites doubles bit-exactly
          if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("designs") && doc["designs"].IsArray()) {
            for (auto& design : doc["designs"].GetArray()) {
              if (!design.HasMember("colors") || !design["colors"].IsArray()) {
                continue;
              }
              for (auto& row : design["colors"].GetArray()) {
                const auto io  = lib->find_io(row["module"].GetString());
                const auto def = io ? io->get_graph() : nullptr;
                row["resynth"] = def && def->get_input_node().attr(livehd::attrs::resynth).has() ? 1 : 0;
              }
            }
            rapidjson::StringBuffer                    buffer;
            rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
            doc.Accept(writer);
            sta_qor = buffer.GetString();
            hit     = true;
          }
        }
      }
    }
    const double lookup_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lookup_t0).count();
    if (!hit) {
      try {
        sta_qor = livehd::timing::fast::report_json(*lib, top, in, placed_rc);
      } catch (const std::exception& error) {
        throw Lhd_error{"unsupported", std::string("timing report: ") + error.what(), ""};
      }
      if (!cache_file.empty()) {
        std::error_code ec;
        fs::create_directories(fs::path(cache_file).parent_path(), ec);
        if (!ec) {
          (void)livehd::file_utils::write_file_atomic(cache_file, sta_qor);
        }
      }
    }
    // The tier's counters, where pass.opentimer put them (harvest_sta_incremental reads them).
    if (!sta_qor.empty() && sta_qor.back() == '}') {
      sta_qor.pop_back();
      sta_qor += std::format(R"(,"incremental":{{"enabled":{},"hits":{},"misses":{},"digestable":{},"lookup_ms":{:.3f}}}}})",
                             cache_on ? "true" : "false", hit ? 1 : 0, cache_on && !hit ? 1 : 0, digestable ? "true" : "false",
                             lookup_ms);
    }
    std::ofstream(timing_path) << sta_qor << '\n';
    res.recipe_steps.emplace_back("pass.timing engine:fast");
    if (user_workdir) {
      res.outputs.push_back(timing_path);
    }
  } else if (run_sta && !macro_plan_only) {
    std::string files = liberty;
    if (!sdc.empty()) {
      files += "," + (physical_clock_ready ? clock_sdc_path : sdc);
    }
    if (!spef.empty()) {
      files += "," + spef;
    }
    Eprp_var::Eprp_dict labels{
        {"files", files}
    };
    labels["top"] = top;
    labels["qor"] = timing_path;
    labels["io_load"] = resolve_io_load(opts, liberty);
    merge_sets(opts, "pass.opentimer", labels);
    if (const auto extra = extra_libs(); !extra.empty()) {
      labels["extra_libs"] = extra;
    }
    if (opts.stats) {
      labels["stats"] = "true";
    }
    // Incremental STA reuse: <workdir>/sta_cache, under the same gate as the
    // compile and abc tiers. Set after merge_sets, so it is kernel-owned.
    if (user_workdir && opts.incremental) {
      labels["cache_dir"] = (fs::path(opts.workdir) / "sta_cache").string();
    }
    run_step("pass.opentimer", net, labels, opts, res);
    if (labels["critical"] == "true" || labels["critical"] == "1") {
      if (run_place) {
        net.graphs.front()->get_io()->get_library()->save(net_dir);
      } else {
        livehd::Hhds_graph_library::save(net_dir);
      }
    }
    sta_qor = slurp_json(timing_path);
    if (user_workdir && !sta_qor.empty()) {
      res.outputs.push_back(timing_path);
    }
  }

  // Stage timing reruns on fresh and restored placement alike; a restored
  // QoR or report from an earlier run never stands in for it.
  const std::string                  stage_timing_path = root + "/place/stage_timing.json";
  std::optional<stage::Stage_timing> stage_timing;
  if (run_place) {
    if (run_stage_timing) {
      Phase_timer phase(res, "pass.place.stage_timing");
      if (!stage_timer) {
        stage_timer = make_stage_timer(usyn_liberty,
                                       sdc,
                                       top,
                                       bundle_path,
                                       place_options.lefs,
                                       root + "/place",
                                       *stage_clock,
                                       stage_timing_uncertainty,
                                       std::max(0.0, std::strtod(resolve_io_load(opts, usyn_liberty).c_str(), nullptr)));
      }
      const auto                                          graph = net.graphs.front();
      std::shared_ptr<const livehd::physical::Parasitics> rc    = net.physical_rc;
      if (!rc) {
        if (auto stored = graph->get_input_node().attr(livehd::attrs::placement_rc); stored.has()) {
          rc = std::make_shared<const livehd::physical::Parasitics>(livehd::physical::deserialize_parasitics_exact(stored.get()));
        }
      }
      stage_timing = stage_timing_report(*stage_timer, *graph, rc.get(), root + "/place/out.def", stage_timing_path);
      res.recipe_steps.emplace_back("pass.place.stage_timing");
      if (user_workdir) {
        res.outputs.push_back(stage_timing_path);
      }
    } else {
      std::error_code ec;
      fs::remove(stage_timing_path, ec);
    }
  }
  if (run_place) {
    rapidjson::Document placement, timing;
    placement.Parse(place_qor.c_str());
    timing.Parse(sta_qor.c_str());
    auto& allocator = placement.GetAllocator();
    if (placement.IsObject()) {
      placement.RemoveMember("stage_timing");
    }
    if (stage_timing && placement.IsObject()) {
      rapidjson::Value summary(rapidjson::kObjectType);
      const auto       optional_number = [&](std::optional<double> value) {
        rapidjson::Value v;
        if (value) {
          v.SetDouble(*value);
        }
        return v;
      };
      summary.AddMember("status", rapidjson::Value(stage_timing->status.c_str(), allocator), allocator);
      summary.AddMember("period_ps", optional_number(stage_timing->period_ps), allocator);
      summary.AddMember("limiting", rapidjson::Value(stage_timing->limiting.c_str(), allocator), allocator);
      summary.AddMember("excluded", static_cast<uint64_t>(stage_timing->excluded), allocator);
      rapidjson::Value unmeasured(rapidjson::kArrayType);
      for (const auto& name : stage_timing->unmeasured) {
        unmeasured.PushBack(rapidjson::Value(name.c_str(), allocator), allocator);
      }
      summary.AddMember("unmeasured", unmeasured, allocator);
      summary.AddMember("c_clk_ff", optional_number(stage_timing->c_clk_ff), allocator);
      summary.AddMember("report", "place/stage_timing.json", allocator);
      placement.AddMember("stage_timing", summary, allocator);
    }
    if (!timing.HasParseError() && timing.IsObject() && timing.HasMember("designs") && timing["designs"].IsArray()
        && !timing["designs"].Empty()) {
      const auto& design = timing["designs"][0];
      for (const auto* metric : {"wns", "tns"}) {
        rapidjson::Value value;
        if (design.HasMember(metric) && design[metric].IsNumber()) {
          value.SetDouble(design[metric].GetDouble());
        }
        placement.AddMember(rapidjson::Value(metric, allocator), value, allocator);
      }
      if (timing.HasMember("time_unit")) {
        placement.AddMember("time_unit", rapidjson::Value(timing["time_unit"], allocator), allocator);
      }
    }
    rapidjson::StringBuffer                    buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    placement.Accept(writer);
    place_qor = buffer.GetString();
    std::ofstream output(place_qor_path);
    output << place_qor << '\n';
    output.close();
    if (!output) {
      throw Lhd_error{"io", "cannot write placement QoR", place_qor_path};
    }
    if (report_emit != nullptr) {
      ensure_dir(report_emit->path);
      const auto destination = fs::path(report_emit->path) / "placement.json";
      if (canon(destination.string()) != canon(place_qor_path)) {
        copy_export_file(place_qor_path, destination);
      }
      res.outputs.push_back(destination.string());
      if (stage_timing) {
        const auto report = fs::path(report_emit->path) / "stage_timing.json";
        if (canon(report.string()) != canon(stage_timing_path)) {
          copy_export_file(stage_timing_path, report);
        }
        res.outputs.push_back(report.string());
      }
      if (domino_sizing_ran) {
        const auto sized  = root + "/place/domino_sizing.json";
        const auto report = fs::path(report_emit->path) / "domino_sizing.json";
        if (canon(report.string()) != canon(sized)) {
          copy_export_file(sized, report);
        }
        res.outputs.push_back(report.string());
      }
    }
  }

  // ---- reports ----------------------------------------------------------------
  // The envelope's "qor" member: {kind:"synth", abc:<technology-map>, sta:<sta>} (plus
  // the mapper's own report under its name, e.g. usyn:<decision report>) —
  // each sub-report byte-identical to what its pass alone embeds, so a
  // consumer checks each report kind before reading its fields. USYN mapping
  // uses technology-map; logical-only output has abc:null and no STA report.
  const auto timing_target = timing_target_json(abc_qor, sta_qor, sdc);
  res.qor_json = std::format(R"({{"schema_version":1,"kind":"synth","top":"{}","abc":{}{}{}{}}})",
                             json_escape_min(top),
                             abc_qor.empty() ? std::string{"null"} : abc_qor,
                             sta_qor.empty() ? std::string{} : std::format(R"(,"sta":{})", sta_qor),
                             timing_target.empty() ? std::string{} : std::format(R"(,"timing_target":{})", timing_target),
                             mapper_qor.empty() ? std::string{} : std::format(R"(,"{}":{})", mapper->report, mapper_qor));
  if (!place_qor.empty()) {
    res.qor_json.pop_back();
    res.qor_json += ",\"place\":" + place_qor + "}";
  }
  if (placement_peak) {
    const auto peak = placement_peak->finish();
    const auto path = root + "/place/metadata.json";
    // An incremental placement that reused blocks skipped GP work: its peak is not evidence for a fresh run.
    bool reused = false;
    {
      rapidjson::Document q;
      q.Parse(place_qor.c_str());
      if (!q.HasParseError() && q.IsObject() && q.HasMember("incremental") && q["incremental"].IsObject()) {
        const auto& inc = q["incremental"];
        reused          = inc.HasMember("reused_blocks") && inc["reused_blocks"].IsUint64() && inc["reused_blocks"].GetUint64() > 0;
      }
    }
    if (measured_plan && !reused && fs::is_regular_file(path)) {
      auto       bundle = livehd::metadata::Bundle::read(path);
      const auto plans  = bundle.select("livehd.placement.chunk_plan", top);
      // Until timed workers are isolated, a multi-chunk run measures the whole
      // pipeline. Do not mislabel that number as training evidence for each worker.
      if (plans.size() == 1 && (*plans[0])["chunks"].Size() == 1 && plans[0]->HasMember("memory_prediction")) {
        const auto& pred = (*plans[0])["memory_prediction"];
        if (memory_context == pred["context"].GetString()) {
          livehd::placement::Memory_counts n{};
          for (unsigned j = 0; j < 4; ++j) {
            n[j] = pred["counts"][j].GetUint64();
          }
          livehd::placement::save_chunk_sample(memory_context, n, placement_peak->start, peak, memory_profile_path, path);
        }
      }
    }
  }
  harvest_abc_incremental(res);           // the envelope's `incremental.abc` (one place for every reuse tier)
  harvest_sta_incremental(res, sta_qor);  // ... and `incremental.sta`
  if (report_emit != nullptr) {
    // --emit-dir report:DIR — the sidecars as files, for a run with no
    // --workdir to keep them in (or a build system that declares outputs).
    ensure_dir(report_emit->path);
    std::error_code ec;
    // A logical-only run does not produce timing: never export a timing.json
    // left by an earlier mapped run in the same workdir.
    for (const auto& src :
         {qor_path, run_sta && !macro_plan_only ? timing_path : std::string{}, report_path, clock_structure_path}) {
      if (src.empty()) {
        continue;
      }
      if (!fs::exists(src)) {
        continue;
      }
      const auto dst = (fs::path(report_emit->path) / fs::path(src).filename()).string();
      try {
        copy_export_file(src, dst);
      } catch (const fs::filesystem_error& error) {
        throw Lhd_error{"config", std::format("could not write {}: {}", dst, error.what()), "check --emit-dir report: permissions"};
      }
      res.outputs.push_back(dst);
    }
    for (const auto& archive : {provenance_path, artifact_path, bundle_path}) {
      if (!has_report || archive.empty() || !fs::exists(archive)) {
        continue;
      }
      const auto dst = fs::path(report_emit->path) / fs::path(archive).filename();
      // Replace the whole archive: leaving older blobs would misrepresent its
      // bounded content and could conceal missing files in the new capture.
      if (canon(dst.string()) != canon(archive)) {
        fs::remove_all(dst, ec);
        if (!ec) {
          fs::copy(archive, dst, fs::copy_options::recursive, ec);
        }
      }
      if (ec) {
        throw Lhd_error{"config", std::format("could not write {}: {}", dst.string(), ec.message()), "check report permissions"};
      }
      res.outputs.push_back(dst.string());
    }
  }

  // The mapped netlist as Verilog: --emit verilog:FILE / --emit-dir verilog:DIR
  // (cgen over the cell-instantiating netlist, as `lhd compile lg:net` would).
  emit_verilog_outputs(opts, res, net);
  if (unroutable_stop) {
    // after every output of the placement is written, and before the physical cache keeps it (3p-pnrflow B5)
    throw *unroutable_stop;
  }
  if (physical_cache && !restored_library) {
    Phase_timer phase(res, "pass.place.save");
    try {
      physical_cache->publish(net_dir, root + "/place", route_dir);
    } catch (const std::exception& error) {
      livehd::diag::warn("synth", "physical-cache-save", "io").msg("cannot retain completed placement: {}", error.what()).emit();
    }
  }
  // Coverage is checked last: the placement and its reports are kept, so a
  // rerun restores them instead of placing again.
  if (stage_timing && stage_timing_complete) {
    try {
      stage::require_complete(*stage_timing);
    } catch (const std::exception& error) {
      throw Lhd_error{"unsupported", error.what(), "see " + stage_timing_path};
    }
  }
}
}  // namespace

void gui_report_failure(const Result& res) {
  const auto session = livehd::placement::gui::active_session();
  if (!session) {
    return;
  }
  std::string detail = res.error_message;
  if (!res.error_hint.empty()) {
    detail += "\nhint: " + res.error_hint;
  }
  size_t shown = 0;
  for (const auto& rec : livehd::diag::sink().records()) {
    if (rec.severity == livehd::diag::Severity::error && rec.message != res.error_message && shown++ < 10) {
      detail += "\n" + rec.message;
    }
  }
  std::fprintf(stderr, "lhd synth --gui: the run failed. If the page is open, use it to exit or restart.\n");
  try {
    session->fail("The run failed (" + res.error_class + ")", detail);
  } catch (const std::exception& e) {
    // The CLI has already emitted the original failure and its exit code. Its
    // controller may itself have died, including while displaying that failure.
    std::fprintf(stderr, "lhd synth --gui: could not display the failure: %s\n", e.what());
  }
}
}  // namespace lhd
