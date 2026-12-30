// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// `lhd synth`: the one-shot synthesis flow.
//
//   compile -> pass.color synth -> pass.abc -> pass.opentimer
//
// over ONE in-memory design. The steps run by hand as
//
//   lhd compile cpu.prp --top Cpu --emit-dir lg:L --workdir W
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
#include <array>
#include <atomic>
#include <bit>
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
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <numeric>
#include <optional>
#include <ranges>
#include <regex>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "attrs.hpp"
#include "coloring_info.hpp"
#include "compile_salt.hpp"
#include "core/bus_name.hpp"
#include "core/hash_util.hpp"
#include "core/job_manager.hpp"
#include "core/worker_pool.hpp"
#include "debug_env.hpp"
#include "diag.hpp"
#include "export_file.hpp"
#include "file_utils.hpp"
#include "flow_steps.hpp"
#include "graph_library_singleton.hpp"
#include "host_mem.hpp"
#include "inou/lefdef/mapped_graph.hpp"
#include "inou/lefdef/route_store.hpp"
#include "inou/lefdef/routing_rules.hpp"
#include "job_manager.hpp"
#include "lhd_kernel_internal.hpp"
#include "lhd_synth_lint.hpp"
#include "liberty_dff.hpp"
#include "liberty_text.hpp"
#include "mask_tracer.hpp"
#include "node_util.hpp"
#include "option_text.hpp"
#include "pass.hpp"
#include "release_pair.hpp"
#include "route_checkpoint.hpp"
#if LIVEHD_WITH_ABC
#include "pass/abc/abc_salt.hpp"
#endif
#include "pass/opentimer/pass_opentimer.hpp"
#include "pass/opentimer/sta_salt.hpp"
#include "pass/place/buffer_rounds.hpp"
#include "pass/place/chunk_jobs.hpp"
#include "pass/place/chunk_memory.hpp"
#include "pass/place/chunk_refine.hpp"
#include "pass/place/flow_trace.hpp"
#include "pass/place/growth_budget.hpp"
#include "pass/place/gui/gui_session.hpp"
#include "pass/place/io_timing.hpp"
#include "pass/place/macro_tracks.hpp"
#include "pass/place/pcrs/clock_census.hpp"
#include "pass/place/place.hpp"
#include "pass/place/placed_checkpoint.hpp"
#include "pass/place/placement_hints.hpp"
#include "pass/place/placement_technology.hpp"
#include "pass/place/post_route_hold.hpp"
#include "pass/place/post_route_size.hpp"
#include "pass/place/preroute_host.hpp"
#include "pass/place/rcx.hpp"
#include "pass/place/repair.hpp"
#include "pass/place/resize_engine.hpp"
#include "pass/place/routed_rc.hpp"
#include "pass/place/sdc_subset.hpp"
#include "pass/place/steiner_topology.hpp"
#include "pass/place/technology_rc.hpp"
#include "pass/place/terminal_legalize.hpp"
#include "pass/place/work_budget.hpp"
#include "pass/route/pin_windows.hpp"
#include "pass/route/route.hpp"
#include "pass/semdiff/semdiff.hpp"
#include "pass/synth/clock_trial.hpp"
#include "pass/synth/design_prepare.hpp"
#include "pass/synth/region_qor.hpp"
#include "pass/synth/sram_macro.hpp"
#include "pass/synth/tmap.hpp"
#include "pass/synth/unknown_choice.hpp"
#include "pass/timing/physical_rank.hpp"
#include "pass/timing/window.hpp"
#include "pass/timing/wire_check.hpp"
#include "pass/tmap/dead_gates.hpp"
#include "pass/tmap/design_fanout.hpp"
#include "pass/tmap/design_pairs.hpp"
#include "pass/tmap/design_repeaters.hpp"
#include "pass/tmap/design_sizer.hpp"
#include "pass/tmap/mapper.hpp"
#include "physical_cache.hpp"
#include "physical_record.hpp"
#include "physical_salt.hpp"
#include "placed_sizing.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "report.hpp"
#include "satopt_stages.hpp"
#include "sram_clock_gate.hpp"
#include "synth/bsyn/backsynth.hpp"
#include "synth/bsyn/backtiming.hpp"
#include "synth/bsyn/clock_aim.hpp"
#include "synth/bsyn/cone_record.hpp"
#include "synth/bsyn/cover_cache.hpp"
#include "synth/bsyn/finished.hpp"
#include "synth/bsyn/wire_profile.hpp"
#include "synth/ware/generator.hpp"
#include "synth_policy.hpp"
#include "synth_rcx.hpp"
#include "woothash.hpp"

extern char** environ;

namespace lhd {

namespace {

// The ABC mapper's part of a run identity. A build without ABC (--define=livehd_abc=false) has none.
#if LIVEHD_WITH_ABC
constexpr uint64_t kAbcMapperSalt = livehd::abc::kAbcSrcSalt;
#else
constexpr uint64_t kAbcMapperSalt = 0;
#endif

constexpr std::string_view placement_timing_weights_class = "livehd.placement.timing_weights";

bool truthy(std::string_view v) { return !v.empty() && v != "false" && v != "0" && v != "off"; }

// Wire ledger: the half-perimeter wire after each placement stage, measured one way
// for every stage: LEF pin shape 0 centres in each instance's orientation, ports at their DEF position. Nets with a pin
// of LEF USE CLOCK are reported apart. Statistics only, written to place/wire_ledger.json: nothing reads them back.
struct Wire_ledger_row {
  std::string stage;
  double hpwl_um = 0, clock_hpwl_um = 0, cell_area_um2 = 0, macro_area_um2 = 0;
  double flute_um = 0, clock_flute_um = 0;  // FLUTE's shortest tree on the same pins (HPWL where it throws)
  size_t nets = 0, clock_nets = 0, pins = 0, cells = 0, macros = 0, flute_failures = 0;
};

Wire_ledger_row wire_ledger_row(std::string stage, const livehd::physical::Technology& tech, const livehd::physical::Floorplan& fp) {
  Wire_ledger_row row;
  row.stage = std::move(stage);
  const double dbu = fp.dbu > 0 ? double(fp.dbu) : 1000.0;
  std::unordered_map<std::string_view, const livehd::physical::Component*> components;
  std::unordered_map<std::string_view, const livehd::physical::Terminal*> terminals;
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
  std::vector<std::pair<double, double>> points;
  std::vector<livehd::placement::Steiner_location> locations;
  for (const auto& net : fp.nets) {
    if (net.connections.size() < 2 || (!net.use.empty() && net.use != "SIGNAL" && net.use != "CLOCK")) {
      continue;
    }
    bool clock = net.use == "CLOCK";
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
        x = double(comp.place.x);
        y = double(comp.place.y);
        const auto m = tech.macros.find(comp.macro);
        if (m != tech.macros.end()) {
          const auto p = m->second.pins.find(conn.pin);
          if (p != m->second.pins.end() && !p->second.shapes.empty()) {
            const auto [ox, oy] = livehd::physical::oriented_center(m->second, p->second.shapes.front().rect, comp.place.orientation);
            x += ox * dbu;
            y += oy * dbu;
            clock = clock || p->second.use == "CLOCK";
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
    const double hp = (xh - xl + yh - yl) / dbu;
    (clock ? row.clock_hpwl_um : row.hpwl_um) += hp;
    ++(clock ? row.clock_nets : row.nets);
    row.pins += pins;
    double tree = hp;
    locations.clear();
    for (const auto& [x, y] : points) {  // relative to the box, as the routers do with the grid origin
      locations.emplace_back(std::llround(x - xl), std::llround(y - yl));
    }
    try {
      const auto st = livehd::placement::steiner_topology(locations);
      int64_t sum = 0;
      for (const auto& [a, b] : st.edges) {
        sum += std::llabs(st.locations[a].first - st.locations[b].first) + std::llabs(st.locations[a].second - st.locations[b].second);
      }
      tree = double(sum) / dbu;
    } catch (const std::exception&) {
      ++row.flute_failures;
    }
    (clock ? row.clock_flute_um : row.flute_um) += tree;
  }
  return row;
}

void write_wire_ledger(const std::vector<Wire_ledger_row>& rows, const livehd::timing::fast::Wire_check& estimate, const std::string& path) {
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
        i ? "," : "", r.stage, r.hpwl_um, r.clock_hpwl_um, r.nets, r.clock_nets, r.pins, r.cells, r.cell_area_um2, r.macros, r.macro_area_um2, r.flute_um,
        r.clock_flute_um, r.flute_failures);
  }
  out << "\n]";
  if (estimate.total().nets) {
    out << ",\n\"synthesis_estimate\":" << estimate.json();
  }
  out << "}\n";
}

// Signoff needs the actual aggressor/victim pairs. The graph carries ground RC,
// while the detailed router computes these separately from the final tracks.
using Route_si = std::vector<livehd::timing::fast::Si_coupling>;
std::shared_ptr<Route_si> rcx_pairs(const livehd::rcx::Snapshot& snapshot) {
  auto pairs = std::make_shared<Route_si>();
  for (size_t i = 0; i < snapshot.nets.size(); ++i) {
    const auto& n = snapshot.nets[i];
    std::map<size_t, double> totals;
    for (const auto& c : n.coupling) {
      if (i < c.other_net) {
        totals[c.other_net] += c.ff;
      }
    }
    for (const auto& [j, cap] : totals) {
      pairs->push_back({n.tree.driver, snapshot.nets[j].tree.driver, float(cap)});
    }
  }
  return pairs;
}
void save_route_si(const fs::path& path, const Route_si& pairs) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  w.StartArray();
  for (const auto& c : pairs) {
    const auto a = c.a.str(), b = c.b.str();
    w.StartArray();
    w.String(a.c_str(), static_cast<rapidjson::SizeType>(a.size()));
    w.String(b.c_str(), static_cast<rapidjson::SizeType>(b.size()));
    w.Double(c.cap_ff);
    w.EndArray();
  }
  w.EndArray();
  if (const auto ec = livehd::file_utils::write_file_atomic(path.string(), std::string_view{buffer.GetString(), buffer.GetSize()})) {
    throw std::system_error(ec, "cannot save routed crosstalk pairs in " + path.string());
  }
}

std::shared_ptr<const Route_si> load_route_si(const fs::path& path) {
  rapidjson::Document si;
  si.Parse<rapidjson::kParseFullPrecisionFlag>(livehd::file_utils::read_file(path.string()).value_or("").c_str());
  const Lhd_error invalid{"checkpoint", "unreadable routed crosstalk pairs", path.string()};
  if (si.HasParseError() || !si.IsArray()) {
    throw invalid;
  }
  auto pairs = std::make_shared<Route_si>();
  pairs->reserve(si.Size());
  for (const auto& c : si.GetArray()) {
    if (!c.IsArray() || c.Size() != 3 || !c[0].IsString() || !c[1].IsString() || !c[2].IsNumber() || c[2].GetDouble() < 0
        || c[2].GetDouble() > std::numeric_limits<float>::max()) {
      throw invalid;
    }
    pairs->push_back({livehd::Pin_label(std::string_view(c[0].GetString(), c[0].GetStringLength())),
                      livehd::Pin_label(std::string_view(c[1].GetString(), c[1].GetStringLength())), static_cast<float>(c[2].GetDouble())});
  }
  return pairs;
}

std::string physical_descriptor(const Options& opts, const livehd::placement::Options& place_options, const std::string& top, const hhds::GraphIO& io,
                                const std::string& plan_key) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  w.StartArray();
  w.Uint64(kPhysicalSrcSalt);
  w.String(top.c_str());
  if (!plan_key.empty()) {
    w.String(plan_key.c_str());
  }
  // The physical cache also supplies coordinates and clock groups after
  // a compiled-design miss. Keep that reuse across logic edits, but do
  // not seed a differently sized gated bank from the previous interface.
  if (place_options.clock_gated_leaves) {
    const auto ports = [&](const auto& decls) {
      w.StartArray();
      for (const auto& port : decls) {
        w.String(std::string(port.name).c_str());
        w.Uint64(port.bits);
      }
      w.EndArray();
    };
    ports(io.get_input_pin_decls());
    ports(io.get_output_pin_decls());
  }
  const std::array<std::string_view, 7> metadata_classes{"livehd.physical.power_grid",   "livehd.placement.hints",          "livehd.placement.state",
                                                         "livehd.placement.constraints", "livehd.placement.chunk_guidance", "livehd.placement.chunk_plan",
                                                         placement_timing_weights_class};
  w.String(place_options.metadata ? place_options.metadata->identity(metadata_classes, top).c_str() : "[]");
  w.String(opts.seed.c_str());
  w.Uint(opts.jobs);
  for (const auto& [key, value] : opts.sets) {
    if (key == "synth.clock.report") {
      continue;  // Synthesis-only reporting is independent of placement reuse.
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
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  out.Accept(writer);
  return buffer.GetString();
}

// An alternative recipe of the mapper for the same design (synth.covers): the labels it changes.
// Freeze timing from the actual published control, across every occurrence
// of each region. An unrelated change must not move the acceptance window.
void collect_depth_feedback(hhds::GraphLibrary& lib, livehd::timing::fast::Synth_timing& timed, livehd::synth::Depth_feedback& feedback, uint32_t limit,
                            bool constrained, const livehd::physical::Unplaced_wire& wire) {
  namespace fast = livehd::timing::fast;
  const auto& bound = timed.bound();
  const auto& net = *bound.netlist;
  const auto& engine = timed.engine();
  const auto depth = fast::logic_depth(net);
  const bool use_time = constrained && engine.groups() == 1 && engine.constraints().clocks.size() == 1;
  std::vector<bool> critical(net.cells());
  for (const auto& arc : engine.contributing_arcs()) {
    critical[net.cell_of(arc.to)] = true;
  }
  if (limit) {
    for (const auto& path : depth.endpoints) {
      if (path.gates <= limit) {
        continue;
      }
      for (const auto pin : depth.trace(net, path)) {
        critical[net.cell_of(pin)] = true;
      }
    }
  }
  using Region = livehd::synth::Depth_feedback::Region;
  struct Definition {
    Region* data;
    std::map<unsigned, unsigned> samples;
    std::multimap<std::string, livehd::synth::Physical_sample::Port, std::less<>> pins;
  };
  std::map<hhds::Gid, Definition> defs;
  for (const auto gid : lib.all_gids()) {
    const auto graph = lib.get_graph(gid);
    if (!graph || !graph->get_input_node().attr(livehd::attrs::synth_region).has()) {
      continue;
    }
    auto& def = defs[gid];
    def.data = &feedback.regions[std::string(graph->get_name())];
    for (const auto& port : livehd::synth::region_ports(*graph)) {
      def.pins.emplace(port.cell, port);
    }
  }
  for (uint32_t c = 0; c < net.cells(); ++c) {
    const auto& node = bound.cell_node[c];
    if (node.is_invalid()) {
      continue;
    }
    auto found = defs.find(node.get_definition_index().gid);
    if (found == defs.end()) {
      continue;
    }
    auto& def = found->second;
    auto& region = *def.data;
    region.critical |= critical[c] || (!constrained && !limit) || (constrained && engine.contributing_arcs().empty());
    const auto& type = net.types().type(net.type_of(c));
    const auto [first, last] = def.pins.equal_range(node.get_name());
    // Learn a local star model from the footprint-based control. Exclude
    // port drivers (their load is already a measured boundary condition).
    if (first == last && !type.sequential && wire.cap_ff_um > 0 && !engine.wire().net_cap_ff.empty()) {
      for (uint32_t p = 0; p < type.pin_count; ++p) {
        const auto pin = net.pin(c, p);
        const auto id = net.net_of(pin);
        if (id == fast::no_index || net.driver_of(id) != pin) {
          continue;
        }
        const auto count = net.sinks_of(id).size();
        if (count) {
          const auto capacitance = engine.wire().net_cap_ff.at(id * net.types().corners());
          auto& [cap, res] = region.wire_by_fanout[count];
          cap += (capacitance - cap) / ++def.samples[count];
          res = cap * wire.res_ohm_um / wire.cap_ff_um;
        }
      }
    }
    if (first == last && !type.sequential) {
      continue;
    }
    for (uint32_t local = 0; local < type.pin_count; ++local) {
      const auto pin = net.pin(c, local);
      const auto& desc = net.pin_type(pin);
      const bool output = desc.direction == fast::Direction::output;
      const auto id = net.net_of(pin);
      if (id == fast::no_index) {
        continue;
      }
      const auto driver = net.driver_of(id);
      if (driver == fast::no_index) {
        continue;
      }
      const auto arrival = std::max(engine.arrival(pin, 0, 0), engine.arrival(pin, 0, 1));
      if (use_time && type.sequential && output && std::isfinite(arrival)) {
        region.launch = std::max(region.launch, arrival);
      }
      for (auto it = first; it != last; ++it) {
        const auto& port = it->second;
        if (port.output != output || (!output && port.pin != desc.name)) {
          continue;
        }
        // A multi-output driver's port has no unambiguous local output pin
        // in region_ports. Keep whole-design checks but skip that estimate.
        if (output && net.types().type(net.type_of(c)).pin_count && [&] {
              unsigned n = 0;
              for (uint32_t p = 0; p < type.pin_count; ++p) {
                n += net.pin_type(net.pin(c, p)).direction == fast::Direction::output;
              }
              return n > 1;
            }()) {
          continue;
        }
        auto& value = region.ports[port.name];
        if (output) {
          value.after = std::max(value.after, depth.downstream[driver]);
          if (!use_time) {
            continue;
          }
          const float slack = engine.slack(pin);
          if (std::isfinite(slack) && std::isfinite(arrival)) {
            // Freeze a miss. Divide spare time instead of letting every
            // region spend the same slack independently.
            value.required = std::min(value.required, arrival + std::max(slack, 0.f) / std::max<size_t>(1, defs.size()));
          }
          value.load = std::max(value.load, engine.net_load_ff(id, 0));
        } else {
          for (const auto& step : depth.paths[driver]) {
            value.before = std::max(value.before, step.gates);
          }
          if (!use_time || !std::isfinite(arrival)) {
            continue;
          }
          value.arrival = std::max(value.arrival, arrival);
          value.slew = std::max({value.slew, engine.slew(pin, 0, 0), engine.slew(pin, 0, 1)});
        }
      }
    }
  }
}

// A tree built in one shared definition can expose overloaded branches in its parent. Rebind the actual loads after each
// repair, and stop on lack of progress. `repaired(stats, excess before, audit after)` sees every step.
livehd::tmap::Fanout_audit settle_design_fanout(hhds::GraphLibrary& library, std::string_view top, const livehd::timing::fast::Report_inputs& inputs,
                                                const livehd::tmap::Match_library& cells, uint32_t cap, const livehd::tmap::Design_fanout_options& policy,
                                                const auto& repaired) {
  const auto graph = library.find_io(top)->get_graph();
  auto audit = livehd::tmap::check_design_fanout(*graph, inputs, cells, cap, policy);
  while (audit.over && (!policy.virtual_all || policy.clock_max || policy.icg_fanout)) {
    const auto prior = audit.excess;
    const auto stats = livehd::tmap::bound_design_fanout(library, top, inputs, cells, cap, policy);
    if (!stats.buffers && !stats.splits) {
      break;
    }
    audit = livehd::tmap::check_design_fanout(*graph, inputs, cells, cap, policy);
    repaired(stats, prior, audit);
    if (audit.excess >= prior) {
      break;
    }
  }
  return audit;
}

struct Cover_recipe {
  std::string name;
  std::vector<std::pair<std::string, std::string>> labels;
  bool ware = false;  // generated blocks: each trial can propose the next one (Ware_search)
  std::shared_ptr<const livehd::synth::Cone_plan> cones{};
  unsigned round = 0;   // cones: which selection of failing regions this is
  std::string seed_cache{};  // the region cache of the round this one extends: its own starts as a copy

  [[nodiscard]] bool memoizable() const { return !ware || seed_cache.empty(); }
  // The same forms for the same regions. The arrivals the regions are told may differ.
  [[nodiscard]] bool same_forms(const livehd::synth::Cone_plan& plan) const {
    return cones && !ware && std::ranges::equal(cones->regions, plan.regions, [](const auto& a, const auto& b) {
             const auto &x = a.second, &y = b.second;
             return a.first == b.first && std::tie(x.prefix, x.reverse, x.clean, x.split_late) == std::tie(y.prefix, y.reverse, y.clean, y.split_late);
           });
  }
};
// Which covers lost the last search of this design, and what each of them reached. A small edit rarely changes the winner, so
// the next run maps and times the winner alone. When that one no longer reaches the result the search recorded, the covers
// that would beat it now are tried again.
class Cover_memo {
public:
  struct Score {
    double delay = 0, area = 0;  // not the slack: the clock that the design works towards can move from cover to cover
  };
  // One score for each round of a cover. None: it gave no design, or one with other timing checks.
  using Losers = std::map<std::string, std::vector<Score>>;
  using Edits = livehd::bsyn::Region_edits;
  static constexpr double kNoise = 0.01;  // of the delay, between two covers

private:
  std::string path, identity;
  Losers lost;
  double reached = 0;    // the delay of the winner
  Edits::Names edited;  // regions with new logic since the search
  bool active = false, searched = false;

  void store() const {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    writer.StartObject();
    writer.Key("key");
    writer.String(identity.c_str());
    writer.Key("delay_ps");
    writer.Double(reached);
    writer.Key("edited");
    writer.StartArray();
    for (const auto& region : edited) {
      writer.String(region.c_str());
    }
    writer.EndArray();
    writer.Key("lost");
    writer.StartObject();
    for (const auto& [name, scores] : lost) {
      writer.Key(name.c_str());
      writer.StartArray();
      for (const auto& score : scores) {
        writer.StartArray();
        writer.Double(score.delay);
        writer.Double(score.area);
        writer.EndArray();
      }
      writer.EndArray();
    }
    writer.EndObject();
    writer.EndObject();
    if (auto error = livehd::file_utils::write_file_atomic(path, buffer.GetString())) {
      livehd::diag::warn("synth", "cover-replay", "io").msg("could not store {}", path).emit();
    }
  }

public:
  // The regions of a mapping report. Direct generators bypass the cache but still rebuild theirs.
  static std::optional<Edits> remapped(const std::string& qor) {
    const auto report = livehd::file_utils::read_file(qor);
    rapidjson::Document map;
    map.Parse(report ? report->c_str() : "");
    if (map.HasParseError() || !map.IsObject() || !map.HasMember("incremental") || !map.HasMember("regions") || !map["regions"].IsArray()) {
      return {};
    }
    Edits result;
    for (const auto& row : map["regions"].GetArray()) {
      const auto text = [&](const char* name) { return row.HasMember(name) && row[name].IsString() ? std::string_view(row[name].GetString()) : ""; };
      if (!row.IsObject() || text("module").empty()) {
        return {};
      }
      result.add(text("module"), row.HasMember("gates") && row["gates"].IsUint64() ? row["gates"].GetUint64() : 0, text("cache") != "hit");
    }
    return result;
  }

  // An empty file name keeps no record. now: what changed since the last run, none when that is unknown.
  Cover_memo(std::string file, std::string key, const std::optional<Edits>& now) : path(std::move(file)), identity(std::move(key)) {
    if (path.empty() || !now) {
      return;
    }
    const auto text = livehd::file_utils::read_file(path);
    if (!text) {
      return;
    }
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseFullPrecisionFlag>(text->c_str());
    const auto is = [&](const char* name, auto test) { return doc.HasMember(name) && test(doc[name]); };
    const auto number = [](const rapidjson::Value& v) { return v.IsNumber(); };
    const auto string = [](const rapidjson::Value& v) { return v.IsString(); };
    if (doc.HasParseError() || !doc.IsObject() || !is("key", string) || identity != doc["key"].GetString() || !is("delay_ps", number)
        || !is("edited", [](const auto& v) { return v.IsArray(); }) || !is("lost", [](const auto& v) { return v.IsObject(); })) {
      return;
    }
    for (const auto& region : doc["edited"].GetArray()) {
      if (!string(region)) {
        return;
      }
      edited.emplace(region.GetString());
    }
    auto since = now->since(edited);
    if (!since.few()) {
      return;
    }
    edited = std::move(since.regions);
    for (const auto& [name, scores] : doc["lost"].GetObject()) {
      auto& known = lost[name.GetString()];
      if (!scores.IsArray()) {
        continue;
      }
      for (const auto& row : scores.GetArray()) {
        if (row.IsArray() && row.Size() == 2 && std::ranges::all_of(row.GetArray(), number)) {
          known.push_back({row[0].GetDouble(), row[1].GetDouble()});
        }
      }
    }
    reached = doc["delay_ps"].GetDouble();
    active = true;
  }
  // Ware retries depend on the preceding block slacks and cached port loads. The
  // same round number can describe a different plan after an edit. Memoize the
  // search as a whole under its first recipe.
  bool skips(const Cover_recipe& recipe) const { return active && recipe.memoizable() && lost.contains(recipe.name); }
  // The best cover so far still reaches about what the search recorded. The record stays, so small losses do not add up.
  bool holds(double delay) const { return active && delay <= reached + std::abs(reached) * kNoise / 2; }
  // This run took the finished netlist of the last one, without a look at any cover.
  void carried() const {
    if (active) {
      store();
    }
  }
  // Forgets a cover that lost if one of its recorded scores `wins` now, so that it is tried again.
  bool reopen(const std::string& name, const auto& wins) {
    const auto at = lost.find(name);
    if (at == lost.end() || std::ranges::none_of(at->second, wins)) {
      return false;
    }
    lost.erase(at);
    return searched = true;
  }
  void finish(double delay, Losers losers) {
    if (path.empty()) {
      return;
    }
    if (!active || searched) {  // a replay keeps the scores of its search: small losses must not add up unseen
      losers.merge(lost);       // the ones that stayed out of the search
      lost = std::move(losers);
      reached = delay;
    }
    if (!active) {
      edited.clear();
    }
    store();
  }
};
// Time complete plans. Each block starts small, or at its last winning
// recipe. A failing or near-critical path requests a faster circuit.
// The generic incumbent remains available if the estimate was optimistic.
class Ware_search {
public:
  using Blocks = std::map<std::string, livehd::bsyn::Cover_search::Block>;

private:
  std::map<std::string, std::string> chosen;
  std::map<std::string, double> budgets;
  std::string path, identity;
  double target;
  bool has_memory, memory_only = false, warm = false, bank_refused = false, banks_only = false;
  static constexpr std::array<std::string_view, 6> ladder{"smallest", "auto", "fastest", "fastest2", "fastest3", "logic"};
  // Only a register file has runners-up. Any other block that is late as its fastest form goes back to the mapper.
  static std::string_view step(std::string_view recipe, bool storage) {
    return recipe == "fastest" && !storage ? ladder.back() : *std::next(std::ranges::find(ladder, recipe));
  }

  std::string plan() const {
    // An operation returned to logic can now be its color's only node.
    // Do not let the fallback for an unnamed region extract it a second time.
    const bool selective = std::ranges::any_of(chosen, [](const auto& entry) { return entry.first.starts_with("_g_") && entry.second == "logic"; });
    std::string result = banks_only ? "*=logic" : memory_only ? "*=logic,memory=smallest" : selective ? "*=logic" : "*=smallest";
    for (const auto& [key, recipe] : chosen) {
      if (selective || recipe != ladder.front()) {
        result += std::format(",{}={}", key, recipe);
        if (recipe == "auto" && budgets.contains(key)) {
          result += std::format("@{}", budgets.at(key));
        }
      }
    }
    return result + ",large_memory=auto";
  }

  static bool late_bank(const Blocks::value_type& entry) { return entry.second.storage && entry.second.critical && entry.second.slack < 0; }

public:
  Ware_search(bool registers, std::string file, std::string key, double budget)
      : path(std::move(file)), identity(std::move(key)), target(budget), has_memory(registers) {
    if (path.empty()) {
      return;
    }
    auto text = livehd::file_utils::read_file(path);
    if (!text) {
      return;
    }
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseFullPrecisionFlag>(text->c_str());  // a budget is part of a block's cache key
    if (!doc.IsObject() || !doc.HasMember("key") || !doc["key"].IsString() || identity != doc["key"].GetString() || !doc.HasMember("blocks")
        || !doc["blocks"].IsArray()) {
      return;
    }
    for (const auto& block : doc["blocks"].GetArray()) {
      if (!block.IsObject() || !block.HasMember("name") || !block["name"].IsString() || !block.HasMember("recipe") || !block["recipe"].IsString()) {
        continue;
      }
      std::string name = block["name"].GetString(), recipe = block["recipe"].GetString();
      if ((name.starts_with("_g_") || name.starts_with("@") || (name == "memory" && recipe == "logic")) && name.find_first_of(",=") == std::string::npos
          && std::ranges::contains(ladder, recipe)) {
        chosen[name] = recipe;
        if (block.HasMember("target_ps") && block["target_ps"].IsNumber()) {
          const auto budget_ps = block["target_ps"].GetDouble();
          if (std::isfinite(budget_ps) && budget_ps > 0) {
            budgets[name] = budget_ps;
          }
        }
      }
    }
    warm = !chosen.empty();
    memory_only = warm && doc.HasMember("memory_only") && doc["memory_only"].IsBool() && doc["memory_only"].GetBool();
  }
  std::string first(bool has_operators) {
    memory_only |= !has_operators;
    if (memory_only || !has_memory) {
      chosen.erase("memory");
    }
    if (warm) {
      livehd::diag::stat("synth", "ware-replay", "progress").msg("starting {} blocks from the previous plan", chosen.size()).emit();
    }
    return plan();
  }
  // The register files every cover holds limit this one, and little else does. Leave the other operations to the mapper and
  // try other forms of the late files. Nothing without such a file.
  std::optional<std::string> banks(const Blocks& blocks) {
    if (std::ranges::none_of(blocks, late_bank)) {
      return {};
    }
    memory_only = banks_only = true;
    warm = false;
    chosen.clear();
    budgets.clear();
    for (const auto& entry : blocks) {
      if (late_bank(entry)) {
        chosen[entry.first] = "fastest2";  // a late file already has its fastest form
      }
    }
    return plan();
  }
  void save(const Blocks& blocks) const {
    if (path.empty() || blocks.empty() || banks_only) {
      return;
    }
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    writer.StartObject();
    writer.Key("key");
    writer.String(identity.c_str());
    writer.Key("target_ps");
    writer.Double(target);
    writer.Key("memory_only");
    writer.Bool(memory_only);
    writer.Key("blocks");
    writer.StartArray();
    for (const auto& [key, block] : blocks) {
      writer.StartObject();
      writer.Key("name");
      writer.String(key.c_str());
      writer.Key("recipe");
      writer.String(chosen.contains(key) ? chosen.at(key).c_str() : "smallest");
      writer.Key("target_ps");
      writer.Double(budgets.contains(key) ? budgets.at(key) : target);
      if (std::isfinite(block.window_ps)) {
        writer.Key("arrival_ps");
        writer.Double(block.arrival_ps);
        writer.Key("required_ps");
        writer.Double(block.required_ps);
        writer.Key("window_ps");
        writer.Double(block.window_ps);
      }
      writer.Key("slack_ps");
      if (std::isfinite(block.slack)) {
        writer.Double(block.slack);
      } else {
        writer.Null();
      }
      writer.EndObject();
    }
    // Logic blocks no longer appear in the generated-cell timing walk.
    for (const auto& [key, value] : chosen) {
      if (value == "logic" && !blocks.contains(key)) {
        writer.StartObject();
        writer.Key("name");
        writer.String(key.c_str());
        writer.Key("recipe");
        writer.String("logic");
        writer.EndObject();
      }
    }
    writer.EndArray();
    writer.EndObject();
    if (auto error = livehd::file_utils::write_file_atomic(path, buffer.GetString())) {
      livehd::diag::warn("synth", "ware-replay", "io").msg("could not store {}", path).emit();
    }
  }
  // The cover lost endpoints of the design. The generator moves no register. Only its register file changes the
  // endpoint set: the rows carry no clock gate. Return the memory to the mapper and keep the generated arithmetic.
  std::optional<std::string> without_bank() {
    if (!has_memory || memory_only || bank_refused) {
      return {};
    }
    bank_refused = true;
    chosen["memory"] = "logic";
    return plan();
  }
  std::optional<std::string> next(const Blocks& blocks, bool area_priority, bool already_fastest) {
    bool moved = false, generated = false;
    // Steps from "auto" to "fastest" on a cover whose "auto" blocks already are their fastest form, and any other step.
    std::vector<std::pair<std::string*, const livehd::bsyn::Cover_search::Block*>> relabeled;
    bool changed = false;
    for (const auto& [key, block] : blocks) {
      auto& recipe = chosen.try_emplace(key, ladder.front()).first->second;
      auto at = std::ranges::find(ladder, recipe);
      if (block.critical && recipe != ladder.back() && (block.slack < 0 || !recipe.starts_with("fastest"))) {
        if (already_fastest && recipe == "auto" && blocks.size() == 1 && !has_memory) {
          return {};
        }
        recipe = step(recipe, block.storage);
        // The mapper delay is often a fraction of the clock. Subtracting
        // whole-path lateness from it double-charges the surrounding logic.
        if (recipe == "auto") {
          if (std::isfinite(block.window_ps)) {
            budgets[key] = std::max(1.f, block.window_ps);
          } else if (target > 0) {
            budgets[key] = std::max(std::min(1., target), target + block.slack);
          }
        }
        if (already_fastest && recipe == "fastest") {
          relabeled.emplace_back(&recipe, &block);
        } else {
          changed = true;
        }
        moved = true;
      } else if (warm && !block.critical && block.slack > 0 && std::isfinite(block.slack) && at != ladder.begin()) {
        recipe = *std::prev(at);
        if (recipe == "smallest") {
          budgets.erase(key);
        } else if (budgets.contains(key)) {
          budgets[key] = std::isfinite(block.window_ps) ? std::max(1.f, block.window_ps) : std::min(target, budgets.at(key) + block.slack);
        }
        moved = changed = true;
      }
      generated |= recipe != ladder.back();
    }
    warm = false;
    if (moved && !changed) {
      // The plan only renames blocks. Its cover and its report would repeat this one. Take the step that report
      // leads to without mapping it again: a register file that is still late tries another structure, any other block leaves
      // the generator.
      moved = false;
      for (const auto& [recipe, block] : relabeled) {
        if (block->slack < 0) {
          *recipe = step(*recipe, block->storage);
          moved = true;
        }
      }
      generated = std::ranges::any_of(blocks, [&](const auto& b) { return chosen.at(b.first) != ladder.back(); });
    }
    if (moved && generated) {
      return plan();
    }
    if (has_memory && !memory_only && !bank_refused) {
      // A good generated carry chain can hide an expensive generated
      // register file. Test the two directions independently on easy clocks.
      if (area_priority && !chosen.contains("memory")) {
        chosen.clear();
        budgets.clear();
        chosen["memory"] = "logic";
        return plan();
      }
      memory_only = true;
      chosen.clear();
      budgets.clear();
      return plan();
    }
    return {};
  }
};
// Does any operation or memory of the compiled design pin ::[synth.ware.direct=smallest|fastest|false]?
bool source_ware_pins(const std::string& lg_dir) {
  auto& source = livehd::Hhds_graph_library::instance(lg_dir);
  for (const auto gid : source.all_gids()) {
    const auto graph = source.get_graph(gid);
    if (!graph) {
      continue;
    }
    for (const auto& node : graph->body().nodes()) {
      const auto op = livehd::graph_util::type_op_of(node);
      if (op != Ntype_op::Sum && op != Ntype_op::Mult && op != Ntype_op::Memory) {
        continue;
      }
      if (const auto a = node.attr(livehd::attrs::synth_policy); a.has()) {
        const auto pin = livehd::synth_attr::get(livehd::synth_attr::read(a.get()), "ware.direct");
        if (!pin.empty()) {
          return true;
        }
      }
    }
  }
  return false;
}
// Does the compiled design hold a memory large enough for the generator to take without a native competitor?
// Its ports and shape are checked when the generator claims it.
bool large_memories(const std::string& lg_dir) {
  namespace gu = livehd::graph_util;
  auto& source = livehd::Hhds_graph_library::instance(lg_dir);
  for (const auto gid : source.all_gids()) {
    const auto graph = source.get_graph(gid);
    if (!graph) {
      continue;
    }
    for (const auto& node : graph->body().nodes()) {
      if (gu::type_op_of(node) != Ntype_op::Memory) {
        continue;
      }
      const auto literal = [&](const char* name) -> int64_t {
        const auto pin = gu::get_driver_of_sink_name(node, name);
        return !pin.is_invalid() && pin.is_const() && gu::const_of(pin).is_just_i64() ? gu::const_of(pin).to_just_i64() : 0;
      };
      const auto bits = literal("bits"), rows = literal("size");
      if (bits > 0 && rows > 0 && rows >= (livehd::ware::Plan::kLargeBits + bits - 1) / bits) {
        return true;
      }
    }
  }
  return false;
}
// Try alternative mapper recipes when the design misses its constraints. Skip recipes that would override a user setting.
// See pass/synth/README.md for the timing model and measurements used to select the recipes.
std::vector<Cover_recipe> cover_recipes(std::string_view mapper, const Eprp_var::Eprp_dict& labels) {
  std::vector<Cover_recipe> recipes;
  if (mapper == "pass.bsyn") {
    // `clean` adds the SAT sweep, the per-chain mux balance and resubstitution. No recipe copies logic: the window search
    // does, one timed copy at a time.
    if (labels.at("seed") == "balanced") {
      recipes.push_back({"clean", {{"seed", "clean"}}});
    }
    return recipes;
  }
  recipes = {
      { "resyn2_prefix",   {{"pre", "resyn2"}, {"adder", "prefix"}}},
      {"balance_prefix",  {{"pre", "balance"}, {"adder", "prefix"}}},
      {    "dc2_prefix", {{"pre", "dc2;&dch"}, {"adder", "prefix"}}},
  };
  std::erase_if(recipes, [&](const Cover_recipe& recipe) {
    return std::any_of(recipe.labels.begin(), recipe.labels.end(),
                       [&](const auto& label) { return labels.contains(label.first) && !(label.first == "adder" && labels.at(label.first) == "auto"); });
  });
  if (!labels.contains("cells")) {
    for (auto& recipe : recipes) {
      recipe.labels.emplace_back("cells", "timed");
    }
  }
  return recipes;
}

// Bumped whenever the fast report's content changes for the same inputs: stale sta_cache records then miss.
constexpr std::string_view kFastReportSalt = "fast-report-14";

// synth.wire_rc: auto (derive from the tech LEF), `R,C` in ohm/um and fF/um (`0` = no wire), or a technology RC file
// (literal set_wire_rc / set_layer_rc data, as OpenROAD's setRC.tcl).
struct Wire_rc_setting {
  bool automatic = true;
  double res_ohm_um = -1, cap_ff_um = -1;  // explicit R,C (>= 0) when set
  std::string file;
};
Wire_rc_setting wire_rc_setting(const Options& opts) {
  Wire_rc_setting out;
  const auto text = synth_set(opts, "wire_rc", "auto");
  if (text == "auto" || text.empty()) {
    return out;
  }
  out.automatic = false;
  if (text == "0") {
    out.res_ohm_um = out.cap_ff_um = 0;
    return out;
  }
  char* end = nullptr;
  const double r = std::strtod(text.c_str(), &end);
  if (end != text.c_str() && *end == ',') {
    const char* cap = end + 1;
    const double c = std::strtod(cap, &end);
    if (end == cap || *end != '\0' || !std::isfinite(r) || !std::isfinite(c) || r < 0 || c < 0) {
      throw Lhd_error{"usage", "invalid synth.wire_rc: " + text, "expected auto, nonnegative ohm/um,fF/um, 0, or an RC file"};
    }
    out.res_ohm_um = r;
    out.cap_ff_um = c;
    return out;
  }
  check_inputs_exist({text});
  out.file = text;
  return out;
}

// BSYN wire model (synth/bsyn/rcpred.md). synth.wire_fit overrides the fit
// derived from the routing LEF and the RC file of synth.wire_rc; a file with
// every per-technology input needs no derivation. Without a derivable signal
// pair, distances stay in microns with the synthesis wire R and C. The fit is
// written to <workdir>/synth/wire_fit.json for reuse as an external fit.
struct Synth_wire_profile {
  livehd::bsyn::Wire_profile profile;
  bool calibrated = false;  // by an extraction deck or the metal of synth.wire_fit, which are better than synth.wire_rc
  std::string missing;      // why the technology files give no signal pair
};

Synth_wire_profile synth_wire_profile(const Options& opts, const livehd::physical::Technology& tech, const std::string& liberty,
                                      const livehd::physical::Unplaced_wire& wire, const livehd::rcx::Rules* rules) {
  const auto file = synth_set(opts, "wire_fit", "");
  Synth_wire_profile out;
  auto& profile = out.profile;
  profile.fit.r = std::max(0., wire.res_ohm_um);
  profile.fit.c = std::max(0., wire.cap_ff_um);
  profile.source = "synthesis wire RC in microns";
  bool complete = false;
  // Over what the profile has so far. A file with other members only does not touch the metal.
  const auto read = [&] {
    try {
      const auto fit = livehd::bsyn::read_wire_fit(file, profile.fit, &complete, &profile.ware_stretch);
      out.calibrated |= fit.r != profile.fit.r || fit.c != profile.fit.c;
      profile.fit = fit;
    } catch (const std::runtime_error& error) {
      throw Lhd_error{"config", error.what(), "see synth/bsyn/rcpred.md for the members of synth.wire_fit"};
    }
  };
  if (!file.empty()) {
    check_inputs_exist({file});
    read();
  }
  if (complete) {
    profile.source = file;
    return out;
  }
  try {
    const auto rc = livehd::placement::technology_route_rc(tech, liberty, wire_rc_setting(opts).file);
    const auto uniform = wire.res_ohm_um >= 0 && wire.cap_ff_um >= 0 ? std::optional{livehd::placement::Layer_rc{wire.res_ohm_um, wire.cap_ff_um}}
                                                                     : std::nullopt;
    if (rules && rules->signal) {
      profile = *rules->signal;
      out.calibrated = true;
    } else if (auto derived = livehd::bsyn::derive_wire_profile(tech, rc, &out.missing, uniform)) {
      profile = std::move(*derived);
    }
  } catch (const std::runtime_error& error) {
    out.missing = error.what();
  }
  if (!file.empty()) {
    read();
    profile.source += " + " + file;
  }
  return out;
}

livehd::bsyn::Wire_profile backsynth_wire_fit(const Options& opts, const livehd::physical::Technology& tech, const std::string& liberty,
                                              const livehd::physical::Unplaced_wire& wire, const livehd::rcx::Rules* rules) {
  auto [profile, calibrated, missing] = synth_wire_profile(opts, tech, liberty, wire, rules);
  if (!missing.empty()) {
    livehd::diag::warn("synth", "backsynth-wire-fit", "time")
        .msg("BSYN wire model not derived: {}. Distances in microns with the synthesis wire RC", missing)
        .emit();
  }
  const auto& f = profile.fit;
  livehd::diag::outcome("synth", "backsynth-wire-fit", "time")
      .msg("BSYN wire model from {}: pair {} {}, {:.4g} um/track, {:.4g} ohm and {:.4g} fF per track, via {:.4g} ohm", profile.source, profile.lower,
           profile.upper, f.pitch_x, f.r, f.c, f.via)
      .emit();
  if (!opts.workdir.empty() && !opts.workdir_scratch) {
    std::error_code ec;
    const auto dir = fs::path(opts.workdir) / "synth";
    fs::create_directories(dir, ec);
    std::ofstream(dir / "wire_fit.json") << livehd::bsyn::wire_fit_json(profile);
  }
  return std::move(profile);
}

double placement_number(const Options& opts, std::string_view key, std::string_view fallback) {
  const auto text = synth_set(opts, key, fallback);
  char* end = nullptr;
  const double value = std::strtod(text.c_str(), &end);
  if (end != text.c_str() + text.size() || end == text.c_str() || !std::isfinite(value)) {
    throw Lhd_error{"usage", "invalid synth." + std::string(key) + ": " + text, "expected a finite number"};
  }
  return value;
}

// Only a generated, growable core can participate in an automatic placement search.
// A fixed frame or a synthesis-only run still needs a nominal utilization for wire estimates.
double placement_utilization(const Options& opts) {
  // Interactive sessions and their replay workers share one immutable frame.
  const bool interactive = opts.gui || !synth_set(opts, "place.gui.replay", "").empty();
  const bool searchable = !interactive && truthy(synth_set(opts, "place", "false")) && truthy(synth_set(opts, "place.legroute", "true"))
                          && truthy(synth_set(opts, "place.allow_increase_area", "true")) && synth_set(opts, "place.floorplan", "").empty()
                          && synth_set(opts, "place.die", "").empty() && synth_set(opts, "place.core", "").empty();
  const double utilization = placement_number(opts, "place.utilization", "0");
  return !searchable && utilization == 0 ? 0.30 : utilization;
}

bool dense_feedback(const Options& opts) {
  const bool compatible = synth_set(opts, "place.legroute.plan.inflate", "tile") == "tile" && synth_set(opts, "place.legroute.verdict", "real") == "real";
  return truthy(synth_set(opts, "place.legroute.plan.dense", compatible ? "true" : "false"));
}

livehd::physical::Unplaced_wire synth_wire_estimate(const Options& opts, const std::string& liberty, const livehd::rcx::Rules* rules) {
  livehd::physical::Unplaced_wire wire;
  std::vector<std::string> files;
  const auto lefs = synth_set(opts, "lef", "");
  for (const auto f : absl::StrSplit(lefs, ',', absl::SkipEmpty())) {
    files.emplace_back(f);
  }
  livehd::physical::Technology tech;
  if (!files.empty()) {
    try {
      tech = livehd::physical::read_lef(files);
    } catch (const Lhd_error&) {
      throw;
    } catch (const std::exception& error) {
      throw Lhd_error{"config", std::string("unplaced wire estimation cannot read synth.lef: ") + error.what(), lefs};
    }
  }
  for (const auto& [name, master] : tech.macros) {
    if (master.clock_buffer_candidate()) {
      wire.clock_buffers.insert(name);
    }
  }
  const auto setting = wire_rc_setting(opts);
  if (setting.res_ohm_um == 0 && setting.cap_ff_um == 0) {
    wire.length_source = wire.rc_source = "disabled";
    return wire;
  }
  // Without a placement, the density is the one a placement would start from.
  wire.utilization = truthy(synth_set(opts, "place", "false")) ? placement_utilization(opts) : placement_number(opts, "place.utilization", "0");
  if (wire.utilization == 0) {
    wire.utilization = placement_number(opts, "place.area_search.start", "0.8");
  }
  wire.color = synth_set(opts, "wire_spread", "color") == "color";
  if (wire.utilization <= 0 || wire.utilization > 1) {
    throw Lhd_error{"usage", "unplaced wire estimation requires a cell utilization in (0,1]", "check synth.place.utilization"};
  }
  const auto characterization = livehd::liberty::wire_load_library(liberty);
  auto node_nm = characterization.node_nm;
  if (synth_set(opts, "tech_node_nm", "auto") != "auto") {
    node_nm = placement_number(opts, "tech_node_nm", "");
    if (*node_nm <= 0) {
      throw Lhd_error{"usage", "synth.tech_node_nm must be positive", "supply the process node in nm or auto"};
    }
  }
  std::vector<double> areas;
  for (const auto& [name, master] : tech.macros) {
    const double area = master.width * master.height;
    if (area > 0) {
      wire.master_area_um2.emplace(name, area);
      if (master.klass.starts_with("CORE")) {
        areas.push_back(area);
      } else {
        wire.macros.insert(name);
      }
    }
  }
  if (!wire.master_area_um2.empty()) {
    if (areas.empty()) {
      for (const auto& [name, area] : wire.master_area_um2) {
        areas.push_back(area);
      }
    }
    const auto mid = areas.begin() + areas.size() / 2;
    std::nth_element(areas.begin(), mid, areas.end());
    wire.reference_area_um2 = *mid;  // terminal or missing master
    wire.length_source = "lef_footprints";
  } else if (characterization.model && !characterization.model->length_um.empty()) {
    wire.fanout_um = characterization.model->length_um;
    wire.slope_um = characterization.model->slope_um;
    wire.length_source = "liberty_wire_load";
  } else if (node_nm) {
    // Nominal inverter footprint with a characteristic side of 16 feature sizes. Liberty areas give size ratios.
    const double side_um = 16 * *node_nm / 1000;
    wire.reference_area_um2 = side_um * side_um;
    if (const auto proxy = livehd::liberty::tech_proxy(liberty)) {
      wire.reference_liberty_area = proxy->not_area;
    }
    wire.length_source = "node_scaled_footprints";
  } else {
    wire.length_source = "unavailable";
  }
  // Liberty areas are the footprints of a color without cell LEF: a node name says little about the size of its cells.
  if (wire.color && wire.master_area_um2.empty()) {
    if (const auto proxy = livehd::liberty::tech_proxy(liberty); proxy && proxy->not_area > 0) {
      wire.reference_area_um2 = wire.reference_liberty_area = proxy->not_area;
      if (wire.fanout_um.empty()) {
        wire.length_source = "liberty_footprints";
      }
    }
  }

  if (!setting.automatic && setting.file.empty()) {
    wire.cap_ff_um = setting.cap_ff_um;
    wire.res_ohm_um = setting.res_ohm_um;
    wire.rc_source = "explicit";
  } else if (!setting.file.empty() || !tech.routing_layers.empty()) {
    try {
      const auto rc = tech.routing_layers.empty() ? livehd::placement::unplaced_file_rc(liberty, setting.file)
                                                  : livehd::placement::technology_wire_rc(tech, liberty, setting.file);
      wire.cap_ff_um = (rc.horizontal_c + rc.vertical_c) * .5;
      wire.res_ohm_um = (rc.horizontal_r + rc.vertical_r) * .5;
      wire.rc_source = rc.source;
    } catch (const std::runtime_error& error) {
      if (!setting.file.empty() || !std::string_view(error.what()).starts_with("technology has no characterized signal")) {
        throw;
      }
    }
  }
  if (wire.rc_source.empty() && characterization.model && (characterization.model->cap_ff_um > 0 || characterization.model->res_ohm_um > 0)) {
    wire.cap_ff_um = characterization.model->cap_ff_um;
    wire.res_ohm_um = characterization.model->res_ohm_um;
    wire.rc_source = "liberty_wire_load";
  }
  if (wire.rc_source.empty() && node_nm) {
    // Coarse local metal: rectangular copper, width and spacing 2F, thickness 2 widths, ground planes one width away.
    // R = resistivity / cross-section; C = permittivity times top, bottom and both sidewall aspect ratios.
    const double width_um = 2 * *node_nm / 1000;
    wire.res_ohm_um = .017 / (2 * width_um * width_um);
    wire.cap_ff_um = .008854 * 3.9 * (2 + 2 * 2);
    wire.rc_source = "nominal_local_metal";
  }
  if (wire.active() && (!files.empty() || !synth_set(opts, "wire_fit", "").empty())) {
    // The nets of the estimate have the vias, the sharing and, when it is calibrated, the metal of the extraction.
    const auto known = synth_wire_profile(opts, tech, liberty, wire, rules);
    known.profile.fit.apply(wire, known.calibrated);
    if (known.calibrated) {
      wire.rc_source = known.profile.source;
    }
  }
  if (!std::isfinite(wire.reference_area_um2) || !std::isfinite(wire.res_ohm_um) || !std::isfinite(wire.cap_ff_um)
      || (wire.length_source == "node_scaled_footprints" && wire.reference_area_um2 <= 0)) {
    throw Lhd_error{"config", "unrepresentable unplaced wire geometry or RC", "check the process node and the wire characterization units"};
  }
  if (wire.rc_source.empty()) {
    wire.rc_source = "unavailable";
  }
  if (wire.master_area_um2.empty() || wire.rc_source == "unavailable" || wire.rc_source == "nominal_local_metal") {
    livehd::diag::warn("lhd.synth", "unplaced-wire-estimate", "time")
        .msg("{}Wire length model {}, RC source {}, process node {}. {}", wire.master_area_um2.empty() ? "No cell LEF footprints. " : "", wire.length_source,
             wire.rc_source, node_nm ? std::format("{} nm", *node_nm) : "unspecified",
             wire.active() ? "Unplaced wire loads are estimated." : "Using pin loads only. Supply cell and technology LEFs, or synth.tech_node_nm.")
        .emit();
  }
  return wire;
}

livehd::routing::Settings synth_route_settings(const Options& opts, std::vector<std::string> args, const livehd::placement::Options& placement) {
  args.insert(args.end(), {"--trunk-min-rows", synth_set(opts, "dr.trunk_min_rows", "32")});
  auto settings = livehd::routing::parse_settings(args);
  if (settings.clock_stage) {
    settings.macro_halos = placement.legroute_options.macro_halos;
  }
  settings.abacus = truthy(synth_set(opts, "dr.abacus", "false"));
  settings.clock_trunk_spacing = truthy(synth_set(opts, "clock.route_trunk_spacing", "false"));
  settings.clock_trunk_discount = placement_number(opts, "clock.route_trunk_discount", "0");
  settings.hi_cost = placement_number(opts, "dr.hi_cost", "1");
  settings.layers = synth_set(opts, "route.layers", "");
  settings.wire_rc_file = placement.tech_rc_file;
  settings.rc_liberty = placement.liberty;
  settings.via_cap_ff = placement.clock_coupling ? placement.clock_coupling->via_ff : 0.;
  return settings;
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
  out.timing_exponent = weight("exponent", "1");
  out.timing_pull = weight("pull", "4");
  // Refused rather than ignored: an old record would otherwise silently place under different weights.
  if (record != nullptr && record->HasMember("margin")) {
    throw Lhd_error{"config", "placement timing weight 'margin' is no longer supported",
                    "remove it; enable synth.timing.targets and use synth.timing.window_percent and/or "
                    "synth.timing.max_cell_percent"};
  }
  if (out.timing_max_weight < 1 || out.timing_max_weight > livehd::placement::max_net_weight || out.timing_min_weight <= 0 || out.timing_min_weight > 1
      || out.timing_exponent <= 0 || out.timing_exponent > 8 || out.timing_pull < 0 || out.timing_pull > livehd::placement::max_net_weight) {
    throw Lhd_error{"usage", "invalid synth.place timing/density tuning controls", "check lhd describe synth for allowed values"};
  }
}

bool virtual_buffers_held(const Options& opts);  // defined at the end of this namespace

uint32_t reset_fanout_override(const Options& opts) {
  const auto text = synth_set(opts, "fanout.reset_max", kDefaultFanoutResetMax);
  uint32_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value == 1) {
    throw Lhd_error{"usage", "invalid synth.fanout.reset_max", "expected 0 (inherit synth.fanout.max) or at least 2"};
  }
  return value;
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
  const auto lefs = synth_set(opts, "lef", "");
  if (lefs.empty()) {
    throw Lhd_error{"missing_file", "placement needs synth.lef", "set synth.lef=tech.lef,cells.lef"};
  }
  size_t begin = 0;
  for (;;) {
    const auto comma = lefs.find(',', begin);
    auto path = lefs.substr(begin, comma == std::string::npos ? comma : comma - begin);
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
  out.macro_seed = synth_set(opts, "place.macro.seed_method", "auto");
  if (out.macro_seed == "auto") {
    out.macro_seed = "free";  // A compatible learned pose, if present, is supplied through seed_state.
  }
  out.macro_seed_state = synth_set(opts, "place.macro.seed_state", "");
  if (out.macro_seed != "free" && out.macro_seed != "color-quadratic" && out.macro_seed != "hierarchy-spread") {
    throw Lhd_error{"usage", "unknown macro seed " + out.macro_seed, "expected auto, free, color-quadratic or hierarchy-spread"};
  }
  out.arrangement_search = synth_set(opts, "place.macro.arrangement_search", "auto");
  if (out.arrangement_search != "auto" && out.arrangement_search != "true" && out.arrangement_search != "false") {
    throw Lhd_error{"usage", "invalid synth.place.macro.arrangement_search: " + out.arrangement_search, "expected auto, true or false"};
  }
  out.arrangement_search_candidates.clear();
  for (std::stringstream list(synth_set(opts, "place.macro.arrangement_search.candidates", "color-quadratic,hierarchy-spread")); list.good();) {
    std::string name;
    std::getline(list, name, ',');
    if (name.empty()) {
      continue;
    }
    if (name != "color-quadratic" && name != "hierarchy-spread") {
      throw Lhd_error{"usage", "unknown synth.place.macro.arrangement_search.candidates entry " + name, "expected color-quadratic or hierarchy-spread"};
    }
    out.arrangement_search_candidates.push_back(name);
  }
  out.arrangement_search_cell_iterations = static_cast<unsigned>(integer("place.macro.arrangement_search.cell_iterations", "0"));
  out.macro_untangle_rounds = static_cast<unsigned>(integer("place.macro.untangle", "0"));
  out.macro_start_def = truthy(synth_set(opts, "place.macro.start_def", "false"));
  if (const auto swap = synth_set(opts, "place.macro.start_swap", ""); !swap.empty()) {
    const auto comma = swap.find(',');
    if (comma == std::string::npos) {
      throw Lhd_error{"usage", "invalid synth.place.macro.start_swap: " + swap, "expected two macro instance names: A,B"};
    }
    out.macro_start_swap = {swap.substr(0, comma), swap.substr(comma + 1)};
  }
  out.macro_untangle_tile_rows = static_cast<unsigned>(std::max<int64_t>(1, integer("place.macro.untangle.tile_rows", "256")));
  out.macro_untangle_iterations = static_cast<unsigned>(integer("place.macro.untangle.iterations", "50"));
  out.arrangement_search_metric = synth_set(opts, "place.macro.arrangement_search.metric", "hpwl");
  if (out.arrangement_search_metric != "hpwl" && out.arrangement_search_metric != "wns") {
    throw Lhd_error{"usage", "invalid synth.place.macro.arrangement_search.metric: " + out.arrangement_search_metric, "expected hpwl or wns"};
  }
  out.arrangement_search_margin_pct = placement_number(opts, "place.macro.arrangement_search.margin_pct", "2");
  if (out.arrangement_search_margin_pct < 0 || out.arrangement_search_margin_pct >= 100) {
    throw Lhd_error{"usage", "invalid synth.place.macro.arrangement_search.margin_pct", "expected a percentage in [0,100)"};
  }
  out.arrangement_search_eval_iterations.clear();
  const auto counts = synth_set(opts, "place.macro.arrangement_search.eval_iterations", "");
  if (!counts.empty()) {
    for (const std::string_view count : absl::StrSplit(counts, ',')) {
      unsigned value = 0;
      const auto [end, error] = std::from_chars(count.data(), count.data() + count.size(), value);
      if (error != std::errc{} || end != count.data() + count.size() || value > 1000000) {
        throw Lhd_error{"usage", "invalid synth.place.macro.arrangement_search.eval_iterations: " + counts,
                        "expected comma-separated nonnegative integers <= 1000000"};
      }
      out.arrangement_search_eval_iterations.push_back(value);
    }
  }
  out.arrangement_search_margin_ps = number("place.macro.arrangement_search.margin_ps", "0");
  if (!out.macro_seed_state.empty()) {
    check_inputs_exist({out.macro_seed_state});
    if (out.macro_seed != "free") {
      throw Lhd_error{"usage", "select a macro seed generator or a saved macro seed state", ""};
    }
  }
  out.ware_seed = synth_set(opts, "ware.direct", kDefaultWareDirect) != "false" && truthy(synth_set(opts, "ware.seed", "true"));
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
  out.full = mode == "full";
  out.fp_timing_interval = static_cast<int>(integer("place.fp.timing_interval", "50"));
  out.fp_timing_movement = number("place.fp.timing_movement", "0");
  out.fp_timing_after_density = truthy(synth_set(opts, "place.fp.timing_after_density", "false"));
  out.eco_connectivity_weight = number("place.legalize.eco_connectivity_weight", "0");
  if (out.eco_connectivity_weight < 0 || out.eco_connectivity_weight > 100) {
    throw Lhd_error{"usage", "invalid ECO connectivity weight", "expected 0..100"};
  }
  out.legalize_timing_corrections = integer("place.legalize.timing_corrections", "0");
  {
    auto& anchor = out.macro_anchor;
    anchor.enabled = truthy(synth_set(opts, "place.macro.anchor", "false"));
    anchor.weight = number("place.macro.anchor.weight", "0.5");
    anchor.gate = number("place.macro.anchor.gate", "1");
    anchor.start_overflow = number("place.macro.anchor.start_overflow", "0.3");
    anchor.refresh_interval = static_cast<int>(integer("place.macro.anchor.refresh_interval", "30"));
    anchor.ramp = static_cast<int>(integer("place.macro.anchor.ramp", "3"));
    anchor.max_refreshes = static_cast<int>(integer("place.macro.anchor.max_refreshes", "40"));
    anchor.final_weight = number("place.macro.anchor.final_weight", "2");
    anchor.settle = static_cast<int>(integer("place.macro.anchor.settle", "20"));
    anchor.swaps = truthy(synth_set(opts, "place.macro.anchor.swaps", "false"));
    anchor.swap_tolerance = number("place.macro.anchor.swap_tolerance", "0.05");
    anchor.swap_lock = static_cast<int>(integer("place.macro.anchor.swap_lock", "2"));
    anchor.inflate = number("place.macro.anchor.inflate", "0");
    anchor.swap_jump = truthy(synth_set(opts, "place.macro.anchor.swap_jump", "true"));
    anchor.dead_space_refreshes = parse_macro_anchor_dead_space_refreshes(synth_set(opts, "place.macro.anchor.dead_space_refreshes", "2"));
    anchor.select = synth_set(opts, "place.macro.anchor.select", "edge+random");
    anchor.edge_weight = number("place.macro.anchor.edge_weight", "4");
    anchor.random_weight = number("place.macro.anchor.random_weight", "1");
    anchor.random_fraction = number("place.macro.anchor.random_fraction", "0.25");
    anchor.edge_gate = truthy(synth_set(opts, "place.macro.anchor.edge_gate", "false"));
    anchor.edge_chain = truthy(synth_set(opts, "place.macro.anchor.edge_chain", "true"));
    anchor.final_targets = truthy(synth_set(opts, "place.macro.anchor.final_targets", "true"));
    anchor.spring_length = number("place.macro.anchor.spring_length", "0.1");
    anchor.target_hysteresis = number("place.macro.anchor.target_hysteresis", "0.5");
    anchor.milestones = parse_macro_anchor_milestones(synth_set(opts, "place.macro.anchor.milestones", "0.15,0.1"));
    try {
      livehd::placement::validate_macro_anchor_options(anchor);
    } catch (const std::invalid_argument& error) {
      throw Lhd_error{"usage", error.what(), ""};
    }
  }
  {
    auto& affinity = out.macro_affinity;
    affinity.enabled = truthy(synth_set(opts, "place.macro.affinity", "true"));  // on by default since 2026-12-10 (owner rule: WNS better or neutral)
    affinity.weight = number("place.macro.affinity.weight", "1");
    affinity.max_share = number("place.macro.affinity.max_share", "1");
    affinity.max_stages = static_cast<int>(integer("place.macro.affinity.max_stages", "2"));
    affinity.max_hops = static_cast<int>(integer("place.macro.affinity.max_hops", "32"));
    affinity.stage_decay = number("place.macro.affinity.stage_decay", "0.5");
    affinity.max_fanout = static_cast<int>(integer("place.macro.affinity.max_fanout", "32"));
    try {
      livehd::placement::validate_macro_affinity_options(affinity);
    } catch (const std::invalid_argument& error) {
      throw Lhd_error{"usage", error.what(), ""};
    }
  }
  out.region.max_cells = integer("place.region.max_cells", "10000");
  out.mesh_variant = integer("place.mesh_variant", "0");                    // no effect (the legroute regional retry was removed)
  out.area_search = truthy(synth_set(opts, "place.area_search", "false"));  // set by the driver's search
  out.region.merge_um = auto_number("place.region.merge_um");
  out.region.cut = synth_set(opts, "place.region.cut", "macro");
  livehd::placement::validate_region_options(out.region);
  out.boundarypins.enabled = truthy(synth_set(opts, "place.region.boundarypins", "false"));
  out.boundarypins.split = truthy(synth_set(opts, "place.region.boundarypins.split", "true"));
  out.boundarypins.order = truthy(synth_set(opts, "place.region.boundarypins.order", "false"));
  out.boundarypins.iterations = integer("place.region.boundarypins.iterations", "50");
  out.boundarypins.max_displacement_um = auto_number("place.region.boundarypins.max_displacement_um");
  out.boundarypins.settle_iterations = integer("place.region.boundarypins.settle_iterations", "20");
  out.boundarypins.pitch_um = auto_value("place.region.boundarypins.pitch_um", 0);
  out.boundarypins.align = truthy(synth_set(opts, "place.region.pinalign", "false"));
  out.boundarypins.align_near = number("place.region.pinalign.near", "0");
  out.boundarypins.clean_cuts = truthy(synth_set(opts, "place.region.cleancuts", "false"));
  // with legroute the region refinement makes clean cuts (no net dipping into a region through one side with 0 or 1
  // cell there) unless set: kept from the regional flow so the placement the plan rounds start from is unchanged
  if (truthy(synth_set(opts, "place.legroute", "true")) && synth_set(opts, "place.region.cleancuts", "").empty()) {
    out.boundarypins.clean_cuts = true;
    out.boundarypins.clean_cuts_auto = true;  // kept only when the legroute probe measures overflow
  }
  // bus order across region edges is the boundary-pin flow with ordered, spaced, fixed virtual pins
  if (truthy(synth_set(opts, "place.region.busorder", "true"))) {
    out.boundarypins.enabled = out.boundarypins.split = out.boundarypins.order = true;
  }
  livehd::placement::validate_boundary_pin_options(out.boundarypins);
  out.legroute = truthy(synth_set(opts, "place.legroute", "true"));
  out.legroute_options.capacity_share = auto_number("place.legroute.capacity_share");  // -1: the placer derives it
  out.io_layers = synth_set(opts, "route.io_layers", "");
  out.legroute_options.route_layers = synth_set(opts, "route.layers", "");
  out.legroute_options.route_escape = truthy(synth_set(opts, "place.legroute.route_escape", "true"));
  out.legroute_options.global_margin = integer("place.legroute.global_margin", "8");
  out.legroute_options.pin_charge = std::max(0.0, number("place.legroute.pin_charge", "1"));
  out.legroute_options.cell_density_limit = std::max(0.0, number("place.legroute.cell_density_limit", "0.9"));
  if (const auto soft = synth_set(opts, "place.legroute.local_soft", "keep_hard_pins"); soft == "keep_hard_pins") {
    out.legroute_options.local_soft = out.legroute_options.local_soft_keep_hard = true;
  } else if (soft == "true" || soft == "false") {
    out.legroute_options.local_soft = soft == "true";
  } else {
    throw Lhd_error{"usage", "place.legroute.local_soft must be false, true or keep_hard_pins", ""};
  }
  for (const auto& [key, field] : {
           std::pair{"place.legroute.internal_pin_limit", &out.legroute_options.internal_pin_limit},
           std::pair{"place.legroute.external_pin_limit", &out.legroute_options.external_pin_limit}
  }) {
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
  out.legroute_options.tile_rows = std::max(1u, static_cast<unsigned>(integer("place.legroute.tile_rows", "4")));
  out.legroute_options.tile_flops = std::max(1u, static_cast<unsigned>(integer("place.legroute.tile_flops", "2")));
  out.legroute_options.global_rounds = static_cast<unsigned>(integer("place.legroute.global_rounds", "16"));
  out.legroute_options.global_pattern = truthy(synth_set(opts, "place.legroute.global_pattern", "true"));
  out.legroute_options.global_astar_weight = number("place.legroute.global_astar_weight", "1");
  out.legroute_options.global_rip_window = static_cast<unsigned>(std::min(2, integer("place.legroute.global_rip_window", "0")));
  if (const auto pg = synth_set(opts, "place.legroute.pg_partial_tracks", "auto"); pg == "auto") {
    out.legroute_options.pg_partial_from_profile = true;
  } else {
    out.legroute_options.pg_partial_tracks = truthy(pg);
  }
  out.legroute_options.share_from_profile
      = truthy(synth_set(opts, "place.legroute.share_from_profile", "false")) && out.legroute_options.capacity_share <= 0;  // an explicit share wins
  if (const auto model = synth_set(opts, "place.legroute.capacity_model", "legacy"); model == "real") {
    out.legroute_options.pg_partial_tracks = true;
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
  out.legroute_plan.local_tiles = integer("place.legroute.plan.local_tiles", "0");
  out.legroute_plan.route_model = synth_set(opts, "place.legroute.plan.route_model", "legacy");
  out.legroute_plan.route_interval = integer("place.legroute.plan.route_interval", "50");
  out.legroute_plan.route_net_pops = integer("place.legroute.plan.route_net_pops", "2000");
  if ((out.legroute_plan.route_model != "legacy" && out.legroute_plan.route_model != "coarse") || !out.legroute_plan.route_interval
      || !out.legroute_plan.route_net_pops) {
    throw Lhd_error{"usage", "legroute.plan route_model must be legacy or coarse with positive route budgets", ""};
  }
  out.legroute_plan.rounds = integer("place.legroute.plan.rounds", "2");
  out.legroute_plan.iterations = integer("place.legroute.plan.iterations", "400");
  out.legroute_plan.min_iterations = integer("place.legroute.plan.min_iterations", "0");
  out.legroute_plan.timing_interval = integer("place.legroute.plan.timing_interval", "0");
  out.legroute_plan.net_pops = integer("place.legroute.plan.net_pops", "100000");
  out.legroute_plan.max_inflate = number("place.legroute.plan.max_inflate", "1.5");
  out.legroute_plan.dense = dense_feedback(opts);
  out.legroute_plan.inflate = synth_set(opts, "place.legroute.plan.inflate", "tile");
  if (out.legroute_plan.inflate != "pressure" && out.legroute_plan.inflate != "tile") {
    throw Lhd_error{"usage", "place.legroute.plan.inflate must be pressure or tile", ""};
  }
  out.legroute_plan.tile_min_congestion = number("place.legroute.plan.tile_min_congestion", "0.95");
  out.legroute_plan.tile_exponent = number("place.legroute.plan.tile_exponent", "2");
  out.legroute_plan.tile_max_ratio = number("place.legroute.plan.tile_max_ratio", "3");
  out.legroute_plan.tile_budget = number("place.legroute.plan.tile_budget", "0.90");
  out.legroute_plan.tile_patience = static_cast<unsigned>(integer("place.legroute.plan.tile_patience", "5"));
  out.legroute_plan.tile_budget_parts = std::max(1u, static_cast<unsigned>(integer("place.legroute.plan.tile_budget_parts", "18")));
  out.legroute_plan.tile_rounds = static_cast<unsigned>(integer("place.legroute.plan.tile_rounds", "30"));
  out.legroute_plan.accept_hpwl = number("place.legroute.plan.accept_hpwl", "1.03");
  out.legroute_plan.tile_cell_max = number("place.legroute.plan.tile_cell_max", "16");
  out.legroute_plan.local_rounds = static_cast<unsigned>(integer("place.legroute.plan.local_rounds", "4"));
  out.legroute_plan.accept_hpwl_fits = truthy(synth_set(opts, "place.legroute.plan.accept_hpwl_fits", "true"));
  out.legroute_options.spread_full_pins = truthy(synth_set(opts, "place.legroute.plan.spread_full_pins", "false"));
  out.legroute_plan.local_select = truthy(synth_set(opts, "place.legroute.plan.local_select", "true"));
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
  if (!std::isfinite(out.legroute_plan.max_degradation_ps) || (out.legroute_plan.max_degradation_ps < 0 && out.legroute_plan.max_degradation_ps != -1)) {
    throw Lhd_error{"usage", "legroute.plan.max_degradation_ps must be -1 (disabled) or finite and nonnegative", ""};
  }
  if (out.legroute
      && (!out.legroute_plan.rounds || !out.legroute_plan.iterations || out.legroute_plan.min_iterations > out.legroute_plan.iterations
          || !out.legroute_plan.net_pops || !std::isfinite(out.legroute_plan.max_inflate) || out.legroute_plan.max_inflate <= 1)) {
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
  auto& terminal = out.terminal_legalize_options;
  terminal.max_density = number("place.legalize.bin.max_density", "0.8");
  if (const auto grid = synth_set(opts, "place.legalize.bin.grid", "route"); grid != "route") {
    out.legalize_bins = integer("place.legalize.bin.grid", grid);
    if (out.legalize_bins < 1 || out.legalize_bins > 1024) {
      throw Lhd_error{"usage", "invalid synth.place.legalize.bin.grid", "expected route or 1..1024 bins per axis"};
    }
  }
  terminal.local_pair_fraction = number("place.legalize.local_pair_fraction", "0.5");
  terminal.padding_sites = integer("place.legalize.padding_sites", "1");
  terminal.remainder_wire_weight = number("place.legalize.remainder_wire_weight", "4");
  terminal.padding_max_extra_rows = integer("place.legalize.padding_max_extra_rows", "0");
  terminal.critical_padding_sites = integer("place.legalize.critical_padding_sites", "0");
  terminal.pin_density = number("place.legalize.pin_density", "0");
  terminal.pin_padding_max = integer("place.legalize.pin_padding_max", "3");
  terminal.pin_padding_rows = integer("place.legalize.pin_padding_rows", "4");
  terminal.pin_footprint = number("place.legalize.pin_footprint", "0");
  terminal.pin_padding_critical = truthy(synth_set(opts, "place.legalize.pin_padding_critical", "false"));
  if (!(terminal.pin_density >= 0) || !(terminal.pin_footprint >= 0) || terminal.pin_padding_max > 16) {
    throw Lhd_error{"usage", "invalid synth.place.legalize.pin_density, pin_footprint or pin_padding_max", "expected pins per um2 >= 0 and at most 16 sites"};
  }
  terminal.critical_fanin_depth = integer("place.legalize.critical_fanin_depth", "0");
  terminal.joint_minimize_total = truthy(synth_set(opts, "place.legalize.joint_minimize_total", "true"));
  terminal.candidates = integer("place.legalize.candidates", "12");
  terminal.pair_move_sites = integer("place.legalize.pair_move_sites", "4");
  terminal.pair_move_rows = integer("place.legalize.pair_move_rows", "1");
  terminal.critical_pair_limit = integer("place.legalize.critical_pair_limit", "256");
  terminal.local_pair_limit = integer("place.legalize.local_pair_limit", "0");
  if (out.legalize_timing_corrections > 2) {
    throw Lhd_error{"usage", "timing corrections expect 0..2", ""};
  }
  out.legalize_timing_strength = number("place.legalize.timing_strength", "0");
  if (out.legalize_timing_strength < 0 || out.legalize_timing_strength > 99) {
    throw Lhd_error{"usage", "invalid synth.place.legalize.timing_strength", "expected a number in [0,99]"};
  }
  out.timing_spread_weight = number("place.timing_spread_weight", "0");
  out.macro_timing_interval = static_cast<int>(integer("place.macro.timing_interval", "50"));
  out.timing_smoothing = number("place.timing_smoothing", "0.5");
  out.fp_timing_max_updates = integer("place.fp.timing_max_updates", "10");
  out.stop_overflow = number("place.stop_overflow", "0.1");
  out.initial_density_weight = number("place.initial_density_weight", "0.01");
  out.quadratic_seed_rounds = integer("place.quadratic_seed_rounds", "5");
  out.quadratic_seed_macro = synth_set(opts, "place.quadratic_seed_macro", "cells");
  out.quadratic_seed_clock = number("clock.quadratic_seed", "0");
  if (!std::isfinite(out.quadratic_seed_clock) || out.quadratic_seed_clock < 0 || out.quadratic_seed_clock > 100) {
    throw Lhd_error{"usage", "invalid synth.clock.quadratic_seed", "a weight in [0,100]; 0 disables"};
  }
  if (out.quadratic_seed_macro != "cells" && out.quadratic_seed_macro != "macros" && out.quadratic_seed_macro != "final"
      && out.quadratic_seed_macro != "both") {
    throw Lhd_error{"usage", std::format("invalid synth.place.quadratic_seed_macro '{}'", out.quadratic_seed_macro), "use cells, macros, final or both"};
  }
  out.seed = static_cast<uint32_t>(integer("place.gp_seed", "1000"));
  out.vanished_memory = truthy(synth_set(opts, "place.vanished_memory", "false"));
  if (out.vanished_memory) {
    out.vanished_memory_initial_scale = number("place.vanished_memory.scale", "0.6");
    out.vanished_memory_start = static_cast<int>(integer("place.vanished_memory.start", "70"));
    out.vanished_memory_growth_iterations = static_cast<int>(integer("place.vanished_memory.growth", "25"));
    if (!std::isfinite(out.vanished_memory_initial_scale) || out.vanished_memory_initial_scale < 0 || out.vanished_memory_initial_scale > 1
        || out.vanished_memory_start < 0 || out.vanished_memory_start > 1000000 || out.vanished_memory_growth_iterations < 1
        || out.vanished_memory_growth_iterations > 1000000) {
      throw Lhd_error{"usage", "invalid synth.place.vanished_memory controls", "scale in [0,1], start >= 0, growth >= 1"};
    }
  }
  if (out.timing_smoothing < 0 || out.timing_smoothing > 1 || out.fp_timing_max_updates < 2 || out.stop_overflow < 0 || out.stop_overflow > 1
      || out.initial_density_weight <= 0 || out.macro_timing_interval < 0 || out.timing_spread_weight < 0 || out.timing_spread_weight > 1) {
    throw Lhd_error{"usage", "invalid synth.place timing/density tuning controls", "check lhd describe synth for allowed values"};
  }
  out.snapshots = truthy(synth_set(opts, "place.snapshots", "false"));
  out.cohesion = number("place.cohesion", "0");
  if (out.cohesion < 0) {
    throw Lhd_error{"usage", "synth.place.cohesion must be nonnegative", ""};
  }
  out.centroid_strength = number("place.centroid_strength", "0.1");
  if (!std::isfinite(out.centroid_strength) || out.centroid_strength < 0) {
    throw Lhd_error{"usage", "synth.place.centroid_strength must be nonnegative", ""};
  }
  out.utilization = placement_utilization(opts);
  out.requested_utilization = out.utilization;
  out.allow_increase_area = truthy(synth_set(opts, "place.allow_increase_area", "true"));
  out.area_restarts = integer("place.area_restarts", "12");
  out.legroute_area_restarts = integer("place.legroute.area_restarts", "1");
  out.legroute_pre_growth = truthy(synth_set(opts, "place.legroute.pre_growth", "false"));
  out.legroute_continue_on_failure = truthy(synth_set(opts, "place.legroute.continue_on_failure", "false"));
  out.legroute_repair_passes = static_cast<unsigned>(std::max(0, integer("place.legroute.repair", "3")));
  {
    const int moves = integer("place.legroute.repair_moves", "20000"), reach = integer("place.legroute.repair_reach", "8");
    if (moves < 0 || reach < 1) {
      throw Lhd_error{"usage", "invalid synth.place.legroute.repair_moves or repair_reach", "repair_moves >= 0 (0: no repair) and repair_reach >= 1"};
    }
    out.legroute_repair_moves = static_cast<unsigned>(moves);
    out.legroute_repair_reach = static_cast<unsigned>(reach);
  }
  if (const double pops = number("place.legroute.rescue_pops", "1600000"); pops >= 0 && pops <= 1e12 && std::floor(pops) == pops) {
    out.legroute_rescue_pops = static_cast<size_t>(pops);
  } else {
    throw Lhd_error{"usage", "invalid synth.place.legroute.rescue_pops", "expected a nonnegative integer"};
  }
  if (const auto verdict = synth_set(opts, "place.legroute.verdict", "real"); verdict == "real" || verdict == "comfort") {
    out.legroute_verdict_real = verdict == "real";
  } else {
    throw Lhd_error{"usage", "place.legroute.verdict must be real or comfort", ""};
  }
  if (out.legroute_plan.dense && (!out.legroute_verdict_real || out.legroute_plan.inflate != "tile")) {
    throw Lhd_error{"usage", "dense routing feedback needs tile inflation and the real-capacity verdict", "set synth.place.legroute.plan.dense=false"};
  }
  out.legroute_short_demand = number("place.legroute.short_demand", "0.85");
  out.legroute_short_edges = number("place.legroute.short_edges", "0.05");
  if (!(out.legroute_short_demand > 0) || !(out.legroute_short_edges > 0) || !std::isfinite(out.legroute_short_demand)
      || !std::isfinite(out.legroute_short_edges)) {
    throw Lhd_error{"usage", "synth.place.legroute.short_demand and short_edges must be positive", ""};
  }
  out.area_step = number("place.area_step", "0.92");
  if (!(out.area_step > 0 && out.area_step < 1)) {
    throw Lhd_error{"usage", "synth.place.area_step must be in (0, 1)", ""};
  }
  {
    const auto area = synth_set(opts, "place.area", "fixed");
    if (area != "fixed" && area != "auto") {
      throw Lhd_error{"usage", "synth.place.area must be fixed or auto", ""};
    }
    auto& fit = out.area_fit;
    fit.enabled = area == "auto";
    fit.min_fraction = number("place.area.min_fraction", "0.5");
    fit.max_utilization = number("place.area.max_utilization", "0.9");
    fit.tolerance = number("place.area.tolerance", "0.03");
    fit.probes = static_cast<unsigned>(integer("place.area.probes", "4"));
    fit.overflow_slack = number("place.area.overflow_slack", "0.05");
    fit.overflow_floor = number("place.area.overflow_floor", "0.001");
    fit.anchor = synth_set(opts, "place.area.anchor", "io");
    fit.oracle = synth_set(opts, "place.area.oracle", "legroute");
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
      char* end = nullptr;
      const double value = std::strtod(word.c_str(), &end);
      if (end != word.c_str() + word.size() || !std::isfinite(value)) {
        throw Lhd_error{"usage", "invalid synth." + std::string(key) + ": " + text, "expected xl,yl,xh,yh in microns"};
      }
      frame->push_back(value);
    }
    if (frame->size() != 4 || (*frame)[2] <= (*frame)[0] || (*frame)[3] <= (*frame)[1] || (*frame)[0] < 0 || (*frame)[1] < 0) {
      throw Lhd_error{"usage", "invalid synth." + std::string(key) + ": " + text, "expected xl,yl,xh,yh in microns with xh>xl, yh>yl"};
    }
  }
  if (!out.floorplan.empty() && (!out.die.empty() || !out.core.empty())) {
    throw Lhd_error{"usage", "synth.place.die/core cannot be combined with synth.place.floorplan", "supply one frame source"};
  }
  // nested placement calls (repair, timing trials) start from a previous frame: the user's frame decides core growth
  out.generated_core = out.floorplan.empty() && out.die.empty() && out.core.empty();
  if (out.area_fit.enabled && out.floorplan.empty()) {
    std::fprintf(stderr, "lhd synth: synth.place.area=auto applies to an imported synth.place.floorplan; %s\n",
                 out.generated_core ? "a generated core is sized by synth.place.utilization (0: the routability search)"
                                    : "synth.place.die/core frames place in the whole core");
  }
  out.density = number("place.density", out.utilization == 0 ? "0" : "0.5");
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
  } else if (out.area_search) {
    out.requested_utilization = number("place.area_search.start", "0.8");
  }
  if (out.density <= 0) {
    out.density = out.legroute ? placement_search_density(out.utilization, terminal.max_density) : std::min(1.0, out.utilization + .05);
  }
  out.iterations = integer("place.iterations", "1500");
  out.min_iterations = integer("place.min_iterations", "40");
  out.post_density_factor = number("place.post_density_factor", "4");
  out.convergence_tolerance = number("place.convergence_tolerance", "0.01");
  out.detailed_iterations = integer("place.detailed_iterations", "2");
  out.macro_detailed_place = truthy(synth_set(opts, "place.macro.detailed", "true"));
  if (const auto kinds = synth_set(opts, "place.macro.ware_as_macro", "all"); kinds != "all") {
    out.ware_as_macro.clear();
    for (const auto kind : absl::StrSplit(kinds, ',', absl::SkipEmpty())) {
      if (kind != "memory" && kind != "add") {
        throw Lhd_error{"usage", "invalid synth.place.macro.ware_as_macro", "use all, memory, add, memory,add or an empty value"};
      }
      out.ware_as_macro.emplace(kind);
    }
  }
  out.macro_legalize_cells = truthy(synth_set(opts, "place.macro.legalize_cells", "false"));
  for (const auto item : absl::StrSplit(synth_set(opts, "place.row_patterns", ""), ',', absl::SkipEmpty())) {
    const auto eq = item.find('=');
    if (eq == std::string_view::npos || eq == 0 || eq + 2 >= item.size() || item.find_first_not_of("HV", eq + 1) != std::string_view::npos) {
      throw Lhd_error{"usage", "invalid synth.place.row_patterns", "expected MASTER=HV,... with one H or V per row, bottom first"};
    }
    out.row_access.emplace();
    auto [entry, added] = out.multirow_templates.try_emplace(std::string(item.substr(0, eq)));
    if (!added) {
      throw Lhd_error{"usage", "duplicate row pattern for " + entry->first, ""};
    }
    for (const char access : item.substr(eq + 1)) {
      entry->second.half.push_back(access == 'H' ? livehd::physical::Row_access::horizontal : livehd::physical::Row_access::vertical);
    }
  }
  out.route_handoff = !truthy(synth_set(opts, "place.legalize", "false"));
  out.legroute_options.margin_repeaters = out.route_handoff;
  out.handoff_taps = truthy(synth_set(opts, "place.handoff.taps", "false"));
  out.pg = synth_set(opts, "place.pg", "none");
  if (!synth_set(opts, "place.pg.channel.max_ir_drop", "").empty()) {
    out.pg_channel_max_ir_drop_v = number("place.pg.channel.max_ir_drop", "");
    if (*out.pg_channel_max_ir_drop_v < 0) {
      throw Lhd_error{"usage", "synth.place.pg.channel.max_ir_drop must be nonnegative", "units are volts"};
    }
  }
  try {
    out.pg_channels = livehd::placement::parse_pg_channels(synth_set(opts, "place.pg.channel.patches", ""));
    // Routing needs a result: a macro whose own supply pins overlap in its LEF is an input defect to warn about.
    out.pg_tolerate_macro_pin_overlap = truthy(synth_set(opts, "place.pg.macro_pin_overlap", truthy(synth_set(opts, "route", "false")) ? "true" : "false"));
  } catch (const std::invalid_argument& e) {
    throw Lhd_error{"usage", std::string("invalid synth.place.pg.channel.patches: ") + e.what(), ""};
  }
  out.preroute.enabled = truthy(synth_set(opts, "place.preroute", "false"));
  out.retain_preroute_design = out.preroute.enabled;
  out.preroute.setup_margin_ps = auto_number("place.preroute.setup_margin");
  out.preroute.hold_margin_ps = auto_number("place.preroute.hold_margin");
  out.preroute.nominal_slew_ps = auto_number("place.preroute.nominal_slew");
  out.preroute.hold_buffer = synth_set(opts, "place.preroute.hold_buffer", "auto");
  // Deterministic work allowances (work steps, pass/place/work_budget.hpp): the retired budget_ms/stage_budget_ms made the
  // pre-route result depend on the machine and its load.
  const auto work_steps = [&](std::string_view key, uint64_t fallback) {
    const double value = number(key, std::to_string(fallback));
    if (!(value >= 1) || value > 1e12 || std::floor(value) != value) {
      throw Lhd_error{"usage", "invalid synth." + std::string(key), "expected a positive integer count of work steps"};
    }
    return static_cast<uint64_t>(value);
  };
  out.preroute.net_work = work_steps("place.preroute.net_work", livehd::placement::kPrerouteNetWork);
  out.preroute.stage_work = work_steps("place.preroute.stage_work", livehd::placement::kPrerouteStageWork);
  {
    // The one wall-clock check of placement: a livelock guard that FAILS the run (exit 124), never a result.
    const double watchdog = number("place.watchdog_s", "86400");
    if (!std::isfinite(watchdog) || watchdog < 0) {
      throw Lhd_error{"usage", "invalid synth.place.watchdog_s", "expected wall seconds >= 0 (0: off)"};
    }
    livehd::placement::set_place_watchdog_s(watchdog);
  }
  out.preroute.bins = integer("place.preroute.bins", "64");
  out.preroute.max_rows = integer("place.preroute.max_rows", "0");
  out.preroute.max_sites = integer("place.preroute.max_sites", "0");
  if (out.preroute.max_rows < 0 || out.preroute.max_sites < 0) {
    throw Lhd_error{"usage", "invalid pre-route span cap", "max_rows and max_sites must be nonnegative; 0 is unlimited"};
  }
  out.preroute.capacity_fraction = number("place.preroute.capacity", "0.30");
  if (out.preroute.capacity_fraction < 0 || out.preroute.capacity_fraction > 1) {
    throw Lhd_error{"usage", "invalid synth.place.preroute.capacity", "expected a fraction in 0..1"};
  }
  out.final_independent_timing = truthy(synth_set(opts, "place.final.independent_timing", "false"));
  out.final_timing_start = integer("place.final.timing_start", "200");
  out.final_timing_schedule = synth_set(opts, "place.final.timing_schedule", "fixed");
  {
    out.timing_milestones.clear();
    const auto text = synth_set(opts, "place.timing_milestones", "0.5,0.3,0.2,0.1");
    for (size_t at = 0; at < text.size();) {
      const auto end = std::min(text.find(',', at), text.size());
      const auto one = text.substr(at, end - at);
      double m = 0;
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
  out.satlegalize = truthy(synth_set(opts, "place.satlegalize", "false"));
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
  out.preroute.enabled |= out.satlegalize_route;
  out.retain_preroute_design |= out.satlegalize_route;
  auto& sat = out.satlegalize_options;
  sat.backend = synth_set(opts, "place.satlegalize.backend", "cadical");
  sat.encoding = synth_set(opts, "place.satlegalize.encoding", "candidate");
  if ((sat.backend != "cadical" && sat.backend != "cms-cnf" && sat.backend != "cms-xor") || (sat.encoding != "candidate" && sat.encoding != "binary")) {
    throw Lhd_error{"usage", "invalid synth.place.satlegalize backend or encoding", "expected cadical|cms-cnf|cms-xor and candidate|binary"};
  }
  const auto sat_limit = [&](const char* key, const char* fallback, int maximum, bool zero = false) {
    // Not integer(): its 1e6 cap would hide the larger conflicts budget.
    const double value = number(key, fallback);
    if (value < (zero ? 0 : 1) || value > maximum || std::floor(value) != value) {
      throw Lhd_error{"usage", std::string("invalid synth.") + key, "SAT budget out of range"};
    }
    return static_cast<unsigned>(value);
  };
  sat.max_cells = sat_limit("place.satlegalize.max_cells", "24", 65536);
  sat.max_candidates = sat_limit("place.satlegalize.max_candidates", "12", 128);
  sat.max_windows = sat_limit("place.satlegalize.max_windows", "8", 1024);
  sat.max_pairs = sat_limit("place.satlegalize.max_pairs", "32", 1024);
  sat.max_pairs_per_window = sat_limit("place.satlegalize.max_pairs_per_window", "0", 1024, true);
  sat.check_packing = truthy(synth_set(opts, "place.satlegalize.check_packing", "false"));
  sat.max_moved_cells = sat_limit("place.satlegalize.max_moved_cells", "0", 128, true);
  sat.move_sites = sat_limit("place.satlegalize.move_sites", "4", 128, true);
  sat.move_rows = sat_limit("place.satlegalize.move_rows", "1", 16, true);
  const auto sat_grid = synth_set(opts, "place.satlegalize.bin.grid", "none");
  if (sat_grid != "none" && sat_grid != "route") {
    throw Lhd_error{"usage", "invalid synth.place.satlegalize.bin.grid: " + sat_grid, "expected none or route"};
  }
  sat.route_grid = sat_grid == "route";
  sat.route_guidance = truthy(synth_set(opts, "place.satlegalize.route_guidance", "true"));
  sat.route_peak_floor = number("place.satlegalize.route_peak_floor", "0");
  if (!std::isfinite(sat.route_peak_floor) || sat.route_peak_floor < 0 || sat.route_peak_floor > 1) {
    throw Lhd_error{"usage", "invalid synth.place.satlegalize.route_peak_floor", "expected 0..1"};
  }
  sat.spill_neighbors = truthy(synth_set(opts, "place.satlegalize.spill_neighbors", "false"));
  sat.conflicts = sat_limit("place.satlegalize.conflicts", std::to_string(livehd::placement::kSatlegalizeConflicts).c_str(), 1000000000);
  sat.skip_conflicts = truthy(synth_set(opts, "place.satlegalize.skip_conflicts", "true"));
  sat.boundary_growth = number("place.satlegalize.boundary_growth", "0.05");
  if (sat.boundary_growth < 0 || sat.boundary_growth > 1) {
    throw Lhd_error{"usage", "invalid synth.place.satlegalize.boundary_growth", "expected 0..1"};
  }

  out.density_upper_bound = truthy(synth_set(opts, "place.density_upper_bound", "false"));
  out.fixed_macro_overlap_weight = number("place.fixed_macro_overlap", "0");
  if (out.min_iterations < 0 || out.post_density_factor < 0 || out.post_density_factor > 100 || out.convergence_tolerance < 0 || out.convergence_tolerance > 1
      || out.detailed_iterations < 1 || out.detailed_iterations > 100 || out.fixed_macro_overlap_weight < 0) {
    throw Lhd_error{"usage", "invalid synth.place cell-placement controls", ""};
  }
  // place.macro=h2d is the native hierarchical macro algorithm: the movable-macro GP controls (pin adjustment, alignment,
  // snapping) and the native repulsion experiment controls (macro/density scaling, routability, IO and schedule
  // iterations, overlap, jitter) belong to the plain flow, so under h2d they default off. Turning one on explicitly is
  // still an error (the placement says which one conflicts).
  const bool h2d_macro = synth_set(opts, "place.macro", "none") == "h2d";
  const auto plain = [&](const char* on) { return h2d_macro ? "false" : on; };
  out.bins = integer("place.grid.density", "64");
  const auto density_mode = synth_set(opts, "place.grid.density_mode", "auto");
  if (density_mode != "fixed" && density_mode != "dynamic" && density_mode != "macro" && density_mode != "auto") {
    throw Lhd_error{"usage", "invalid synth.place.grid.density_mode: " + density_mode, "expected auto, fixed, dynamic or macro"};
  }
  out.dynamic_bins = density_mode == "dynamic";
  out.auto_bins = density_mode == "auto";
  out.automatic_bins = density_mode == "macro";
  if (const auto route = synth_set(opts, "place.grid.route", "inherit"); route != "inherit") {
    out.route_bins = integer("place.grid.route", route);
    if (out.route_bins < 2 || out.route_bins > 1024) {
      throw Lhd_error{"usage", "invalid synth.place.grid.route", "expected inherit or 2..1024 bins per axis"};
    }
  }
  out.macro_fill_cell_space = truthy(synth_set(opts, "place.macro.fill_cell_space", "false"));
  out.macro_filler_fraction = auto_value("place.macro.filler_fraction", 0);
  out.virtual_fillers = truthy(synth_set(opts, "place.virtual_fillers", "true"));
  out.virtual_filler_max_count = integer("place.virtual_filler_max_count", "0");
  out.virtual_filler_fraction = number("place.virtual_filler_fraction", "1");
  out.virtual_filler_cell_scale = number("place.virtual_filler_cell_scale", "2");
  out.virtual_filler_bin_fraction = number("place.virtual_filler_bin_fraction", "0.25");
  out.bin_max = integer("place.grid.density_max", "512");
  out.local_density_weight = number("place.local_density_weight", "0");
  out.local_density_target = auto_number("place.local_density_target");
  out.local_density_bins = integer("place.grid.local", "512");
  out.local_density_range = number("place.local_density_range", "4");
  out.local_density_reach = number("place.local_density_reach", "1.5");
  out.cell_repulsion_weight = number("place.cell_repulsion.weight", "0.1");
  out.cell_repulsion_reach = number("place.cell_repulsion.reach", "1.5");
  out.cell_repulsion_start = number("place.cell_repulsion.start", "0.5");
  if (!(out.cell_repulsion_start > 0 && out.cell_repulsion_start <= 1)) {
    throw Lhd_error{"usage", "synth.place.cell_repulsion.start is a density overflow in (0, 1], not a step", ""};
  }
  out.local_density_jitter = number("place.local_density_jitter", "0.01");
  out.macro_cell_density_weight = number("place.macro.cell_density.weight", "0");
  out.macro_cell_density_reach = number("place.macro.cell_density.reach", "2");
  out.macro_density_pull_weight = number("place.macro.density_pull.weight", "0");
  out.macro_density_pull_range = number("place.macro.density_pull.range", "4");
  out.scale_macro_density = truthy(synth_set(opts, "place.scale_macro_density", plain("true")));
  out.exact_macro_density = truthy(synth_set(opts, "place.exact_macro_density", plain("true")));
  out.adaptive_density = truthy(synth_set(opts, "place.adaptive_density", plain("true")));
  const auto unknown_const = synth_set(opts, "place.unknown_const", "error");
  if (unknown_const != "error" && unknown_const != "zero") {
    throw Lhd_error{"usage", "synth.place.unknown_const must be error or zero", ""};
  }
  out.unknown_const_zero = unknown_const == "zero";
  out.preserve_imported_ties = truthy(synth_set(opts, "place.preserve_imported_ties", "false"));
  out.ignore_tie = truthy(synth_set(opts, "place.debug_allow_no_tie_cell", "false"));
  out.routability = truthy(synth_set(opts, "place.routability", plain("true")));
  out.route_model = synth_set(opts, "place.route.model", "rsmt");
  out.route_degree = integer("place.route.degree", "40");
  out.route_accuracy = integer("place.route.accuracy", "3");
  out.route_pin_capacity = auto_number("place.route.pin_capacity");
  out.tile_spread = truthy(synth_set(opts, "place.tile_spread", "true"));
  {
    // Use the largest routing layer adjustment when the file specifies several.
    const auto adjustment_text = synth_set(opts, "gr.layer_adjustment", "auto");
    const auto fastroute = synth_set(opts, "gr.fastroute", "");
    if (adjustment_text != "auto") {
      out.route_layer_adjustment = number("gr.layer_adjustment", "auto");
    } else if (!fastroute.empty()) {
      std::ifstream in(fastroute);
      if (!in) {
        throw Lhd_error{"usage", "cannot read synth.gr.fastroute: " + fastroute, ""};
      }
      const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      const std::regex rule(R"(set_global_routing_layer_adjustment\s+\S+\s+([0-9]*\.?[0-9]+))");
      double found = -1;
      for (auto it = std::sregex_iterator(text.begin(), text.end(), rule); it != std::sregex_iterator(); ++it) {
        found = std::max(found, std::stod((*it)[1].str()));
      }
      if (found >= 0) {
        out.route_layer_adjustment = found;
      }
    }
    if (!(out.route_layer_adjustment >= 0 && out.route_layer_adjustment < 1)) {
      throw Lhd_error{"usage", "synth.gr.layer_adjustment must be in [0, 1)", ""};
    }
  }
  const auto valid_route_model = [](std::string_view model) { return model == "off" || model == "rudy" || model == "rsmt" || model == "auto"; };
  const auto read_route = [&](livehd::placement::Stage_route& stage, const std::string& name) {
    const auto prefix = "place." + name + ".route.";
    stage.model = synth_set(opts, prefix + "model", "inherit");
    stage.policy.switch_overflow = number(prefix + "switch", "0.05");
    stage.policy.target_overflow = number(prefix + "target", "0.000000001");
    stage.policy.hold = integer(prefix + "hold", "1");
    const auto probe = synth_set(opts, prefix + "probe", "false");
    if (probe != "false" && probe != "true" && probe != "0" && probe != "1" && probe != "rsmt") {
      throw Lhd_error{"usage", "invalid synth." + prefix + "probe", "use false, true or rsmt"};
    }
    stage.policy.probe = probe == "true" || probe == "1" || probe == "rsmt";
    stage.policy.probe_iterations = integer(prefix + "probe_iterations", "100");
    const auto model = stage.model == "inherit" ? out.route_model : stage.model;
    if (!valid_route_model(model) || stage.policy.switch_overflow < stage.policy.target_overflow || stage.policy.target_overflow < 0 || stage.policy.hold < 1
        || stage.policy.hold > 1000 || stage.policy.probe_iterations < 1 || stage.policy.probe_iterations > 10000) {
      throw Lhd_error{"usage", "invalid synth." + prefix + " controls", "target must be <= switch; model off/rudy/rsmt/auto"};
    }
  };
  if (!valid_route_model(out.route_model)) {
    throw Lhd_error{"usage", "invalid synth.place.route.model", "use off, rudy, rsmt or auto"};
  }
  read_route(out.fp_route, "fp");
  read_route(out.macro_route, "macro");
  read_route(out.final_route, "final");
  bool uses_flute = false;
  for (const auto* stage : {&out.fp_route, &out.macro_route, &out.final_route}) {
    const auto model = stage->model == "inherit" ? out.route_model : stage->model;
    uses_flute |= model == "rsmt" || model == "auto" || (model != "off" && stage->policy.probe);
  }
  if (out.route_degree < 2 || out.route_degree > 1000 || out.route_accuracy < 1 || out.route_accuracy > 10
      || (!uses_flute && std::any_of(opts.sets.begin(), opts.sets.end(), [](const auto& kv) {
           return kv.first == "synth.place.route.degree" || kv.first == "synth.place.route.accuracy";
         }))) {
    throw Lhd_error{"usage", "invalid FLUTE route options", "degree 2..1000, accuracy 1..10, and an rsmt/auto/probe stage required"};
  }
  out.routability_charge_compensation = truthy(synth_set(opts, "place.routability_charge_compensation", "true"));
  out.routability_fixed_charge_level = truthy(synth_set(opts, "place.routability_fixed_charge_level", "true"));
  out.runaway_plateau_samples = std::stoi(synth_set(opts, "place.runaway_plateau_samples", "0"));
  out.routability_macro_weight = number("place.routability_macro_weight", "1");
  out.routability_macro_range = number("place.routability_macro_range", "2");
  if (out.routability_macro_weight < 0 || out.routability_macro_range <= 0 || out.routability_macro_range > 16) {
    throw Lhd_error{"usage", "invalid synth.place macro routing pressure controls", "weight >= 0; range in (0,16]"};
  }
  out.macro_overlap_weight = number("place.macro_overlap", h2d_macro ? "0" : "50");
  out.macro_jitter = number("place.macro_jitter", h2d_macro ? "0" : "0.01");
  out.io_iterations = integer("place.io_iterations", h2d_macro ? "0" : "500");
  out.schedule_iterations = integer("place.schedule_iterations", h2d_macro ? "0" : "500");
  if (out.macro_overlap_weight < 0 || out.macro_jitter < 0 || out.macro_jitter > .1 || out.schedule_iterations < 0 || out.io_iterations < 0) {
    throw Lhd_error{"usage", "invalid synth.place repulsion controls", ""};
  }
  // lhd.jobs is the one concurrency knob; DREAMPlace threads only when built with OpenMP
  // (--define=dreamplace_openmp=true). Serial placement also keeps the GUI's native-GP snapshots available.
  out.threads = LHD_DREAMPLACE_OPENMP ? static_cast<int>(std::max(1u, livehd::Job_manager::global().ceiling())) : 1;
  const auto parse_halo = [](const std::string& value, const char* name) {
    const auto invalid = [&]() { return Lhd_error{"usage", std::string("invalid synth.") + name, "expected nonnegative microns: H or X,Y"}; };
    char* end = nullptr;
    const auto x = std::strtod(value.c_str(), &end);
    if (end == value.c_str()) {
      throw invalid();
    }
    auto y = x;
    if (*end == ',') {
      const auto* y_begin = end + 1;
      y = std::strtod(y_begin, &end);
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
    out.halo_x = halo.first;
    out.halo_y = halo.second;
  }
  const auto channel_text = synth_set(opts, "place.macro.channel", "auto");
  if (channel_text != "auto") {
    out.macro_channel = parse_halo(channel_text, "place.macro.channel");
  }
  const auto fixed_access = synth_set(opts, "place.macro.fixed_access", "tracks");
  if (fixed_access != "tracks" && fixed_access != "any") {
    throw Lhd_error{"usage", "invalid synth.place.macro.fixed_access", "expected tracks or any"};
  }
  out.fixed_macro_off_track = fixed_access == "any";
  out.macro_pdn = synth_set(opts, "place.macro.pdn", "auto");
  if (out.macro_pdn != "auto" && out.macro_pdn != "align" && out.macro_pdn != "gap" && out.macro_pdn != "off") {
    throw Lhd_error{"usage", "invalid synth.place.macro.pdn", "expected auto, align, gap or off"};
  }
  if (const auto origin_text = synth_set(opts, "place.macro.pdn_origin", "core"); origin_text != "core") {
    char* end = nullptr;
    const auto x = std::strtod(origin_text.c_str(), &end);
    const bool comma = end != origin_text.c_str() && *end == ',';
    const auto y = comma ? std::strtod(end + 1, &end) : 0.0;
    if (!comma || *end != '\0' || !std::isfinite(x) || !std::isfinite(y)) {
      throw Lhd_error{"usage", "invalid synth.place.macro.pdn_origin", "expected core or X,Y microns"};
    }
    out.macro_pdn_origin = std::pair{x, y};
  }
  const auto edge_snap_text = synth_set(opts, "place.macro.edge_snap", "auto");
  if (edge_snap_text == "auto") {
    out.macro_edge_snap = std::pair{-1.0, -1.0};
  } else if (edge_snap_text == "off") {
    out.macro_edge_snap.reset();
  } else {
    out.macro_edge_snap = parse_halo(edge_snap_text, "place.macro.edge_snap");
  }
  out.macro_slivers = truthy(synth_set(opts, "place.macro.slivers", "true"));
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
           std::tuple{    "place.macro.refine.rounds",  "0",     &out.macro_refine_rounds},
           std::tuple{"place.macro.refine.iterations", "30", &out.macro_refine_iterations}
  }) {
    const auto text = synth_set(opts, key, fallback);
    unsigned value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
      throw Lhd_error{"usage", std::string("synth.") + key + " expects a nonnegative integer", ""};
    }
    *target = value;
  }
  out.channel_refine = truthy(synth_set(opts, "place.channel_refine", "true"));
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
    sat.region_width_um = dimensions.first;
    sat.region_height_um = dimensions.second;
    if (sat.region_width_um <= 0 || sat.region_height_um <= 0) {
      throw Lhd_error{"usage", "invalid synth.place.satlegalize.bin.size_um", "expected positive width,height in microns"};
    }
  }
  if (sat.route_grid
      && (!sat_region.empty() || !out.routability || out.automatic_bins
          || livehd::placement::resolve_route_policy(out, out.final_route).model != DreamPlace::native::RouteModel::rsmt)) {
    throw Lhd_error{"usage", "invalid synth.place.satlegalize.bin.grid=route",
                    "requires explicit final rsmt, routability, a non-macro density grid and no bin.size_um"};
  }
  if (sat.spill_neighbors && sat_region.empty() && !sat.route_grid) {
    throw Lhd_error{"usage", "synth.place.satlegalize.spill_neighbors requires fixed SAT bins",
                    "set synth.place.satlegalize.bin.size_um or synth.place.satlegalize.bin.grid=route"};
  }
  out.final_cells = truthy(synth_set(opts, "place.final", "true"));
  if (!out.final_cells) {
    out.completed_stage = livehd::placement::Placement_stage::macro;
  }
  out.final_iterations = integer("place.final.iterations", "0");
  const auto fp_mode = synth_set(opts, "place.fp", "auto");
  if (fp_mode != "true" && fp_mode != "false" && fp_mode != "1" && fp_mode != "0" && fp_mode != "on" && fp_mode != "off" && fp_mode != "auto"
      && fp_mode != "centroid" && fp_mode != "chunks") {
    throw Lhd_error{"usage", "invalid synth.place.fp: " + fp_mode, "expected true, false, on, off, auto, chunks or centroid"};
  }
  // lhd.ram_budget_gb (validated by check_known_set_passes) is the soft target a chunk is sized to.
  const auto chunk_run = synth_set(opts, "place.chunk.run", "flow");
  out.chunk_require_fit = truthy(synth_set(opts, "place.chunk.require_fit", chunk_run != "flow" && opts.ram_budget_bytes > 0 ? "true" : "false"));
  out.chunk_seed_detail = truthy(synth_set(opts, "place.chunk.seed_detail", "true"));
  out.chunk_seed_cache = synth_set(opts, "place.chunk.seed_cache", "off");
  try {
    (void)livehd::placement::Chunk_seed_store::parse_mode(out.chunk_seed_cache);
  } catch (const std::invalid_argument& e) {
    throw Lhd_error{"usage", e.what(), "use off, exact or translate"};
  }
  if (out.chunk_seed_cache != "off" && !opts.workdir.empty()) {
    out.chunk_seed_dir = opts.workdir + "/chunk_seed_cache";  // beside place_cache, which a GUI restart removes: this survives it
  }
  out.chunk_memory_bytes = opts.ram_budget_bytes;
  // Explicit centroid experiment settings still select the experimental solver.
  const bool centroid_options = std::any_of(opts.sets.begin(), opts.sets.end(), [](const auto& kv) { return kv.first.starts_with("synth.place.fp."); });
  const bool chunk_budget_set = std::any_of(opts.sets.begin(), opts.sets.end(), [](const auto& kv) { return kv.first == "lhd.ram_budget_gb"; });
  out.fp_chunks = truthy(fp_mode) && fp_mode != "centroid" && (!centroid_options || fp_mode == "chunks" || chunk_budget_set);
  if (out.chunk_require_fit && (!out.fp_chunks || out.chunk_memory_bytes == 0)) {
    throw Lhd_error{"usage", "chunk.require_fit requires a chunk floorplan and a positive memory budget", ""};
  }
  out.chunk_repeated_scopes = truthy(synth_set(opts, "place.chunk.repeated_scopes", "false"));
  out.chunk_pack_scopes = truthy(synth_set(opts, "place.chunk.pack_scopes", "false"));
  out.chunk_route_layers = synth_set(opts, "place.chunk.route_layers", "");
  int rank = std::stoi(synth_set(opts, "place.chunk.shape_rank", "0"));
  if (rank < 0) {
    throw Lhd_error{"usage", "place.chunk.shape_rank must be nonnegative", ""};
  }
  out.io_spread = truthy(synth_set(opts, "place.io.spread", "false"));
  out.io_macro_detour = truthy(synth_set(opts, "place.io.macro_detour", "true"));
  out.chunk_area_weight = std::stod(synth_set(opts, "place.chunk.area_weight", "0"));
  if (!(out.chunk_area_weight >= 0 && out.chunk_area_weight <= 1)) {
    throw Lhd_error{"usage", "place.chunk.area_weight must be between 0 and 1", ""};
  }
  out.chunk_shape_rank = rank;
  out.chunk_target = std::stoi(synth_set(opts, "place.chunk.target", "0"));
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
      throw Lhd_error{"usage", "chunk.run requires feedback or export, a full chunk floorplan, and a named workdir",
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
  out.fp_partition_optional = out.fp_chunks && !out.explicit_chunk_gate;
  out.fp_auto = !out.fp_chunks && fp_mode == "auto";
  out.fp_place = !out.fp_chunks && !out.fp_auto && truthy(fp_mode);
  out.fp_auto_options = {.share = number("place.fp.auto.share", "0.2"),
                         .min_copies = static_cast<int>(integer("place.fp.auto.min_copies", "2")),
                         .min_copy_share = number("place.fp.auto.min_copy_share", "0.02"),
                         .tolerance = number("place.fp.auto.tolerance", "0.05"),
                         .candidates = truthy(synth_set(opts, "place.fp.auto.candidates", "true"))};
  try {
    out.fp_auto_options.validate();
  } catch (const std::invalid_argument& e) {
    throw Lhd_error{"usage", "invalid synth.place.fp.auto.* controls", e.what()};
  }
  out.fp_snap_enabled = truthy(synth_set(opts, "place.fp.snap", "true"));
  out.fp_colors = truthy(synth_set(opts, "place.fp.colors", "false"));
  out.fp_color_source = synth_set(opts, "place.fp.color_source", "synthesis");
  out.fp_color_minimum = auto_number("place.fp.color_minimum");
  out.fp_color_maximum = number("place.fp.color_maximum", "30000");
  out.preserve_imported_io = truthy(synth_set(opts, "place.preserve_imported_io", "false"));
  out.fp_pin_adjust = truthy(synth_set(opts, "place.fp.pin_adjust", "true"));
  out.fp_pin_interval = integer("place.fp.pin_adjust.interval", "50");
  out.fp_pin_step = number("place.fp.pin_adjust.step", "0.01");
  out.fp_pin_improvement = number("place.fp.pin_adjust.improvement", "0.001");
  out.macro_pin_adjust = truthy(synth_set(opts, "place.macro.pin_adjust", h2d_macro ? "false" : "true"));
  out.macro_pin_interval = integer("place.macro.pin_adjust.interval", "50");
  out.macro_pin_step = number("place.macro.pin_adjust.step", "0.01");
  out.macro_pin_improvement = number("place.macro.pin_adjust.improvement", "0.001");
  if (out.macro_pin_interval < 1 || out.macro_pin_step <= 0 || out.macro_pin_step > .5 || out.macro_pin_improvement < 0 || out.macro_pin_improvement >= 1) {
    throw Lhd_error{"usage", "invalid macro pin adjustment settings", "positive interval, step in (0, 0.5], gain in [0, 1) required"};
  }
  if ((out.fp_color_source != "synthesis" && out.fp_color_source != "placement" && out.fp_color_source != "memory_first")
      || (out.fp_color_minimum < 0 && out.fp_color_minimum != -1) || out.fp_color_maximum <= 0 || out.fp_pin_interval < 1 || out.fp_pin_step <= 0
      || out.fp_pin_step > .5 || out.fp_pin_improvement < 0 || out.fp_pin_improvement >= 1) {
    throw Lhd_error{"usage", "invalid FP color/pin adjustment settings", ""};
  }
  out.resize_engine = synth_set(opts, "place.resize.engine", "legacy");
  out.resize_pick = synth_set(opts, "place.resize.pick", "cover");
  out.resize_design_rules = truthy(synth_set(opts, "place.resize.design_rules", "false"));
  out.repair_electrical_any_wns = truthy(synth_set(opts, "place.repair_electrical.any_wns", "true"));
  out.repair_electrical_sizing = truthy(synth_set(opts, "place.repair_electrical.sizing", "true"));
  {
    const auto limit = integer("place.repair_electrical.fanout_limit", "200");
    const auto cluster = integer("place.repair_electrical.fanout_limit.cluster", "32");
    if (limit < 0 || cluster < 2) {
      throw Lhd_error{"usage", "synth.place.repair_electrical.fanout_limit expects 0 (off) or a sink count, and .cluster at least 2", ""};
    }
    out.repair_split_wire_um = number("place.repair_electrical.split_wire_um", "0");
    if (!std::isfinite(out.repair_split_wire_um) || out.repair_split_wire_um < 0) {
      throw Lhd_error{"usage", "synth.place.repair_electrical.split_wire_um expects a nonnegative distance in microns", ""};
    }
    out.repair_fanout_limit = static_cast<unsigned>(limit);
    out.repair_fanout_cluster = static_cast<unsigned>(cluster);
  }
  if (out.resize_pick != "fastest" && out.resize_pick != "cover") {
    throw Lhd_error{"usage", "invalid synth.place.resize.pick: " + out.resize_pick, "expected fastest or cover"};
  }
  if (out.resize_engine != "new" && out.resize_engine != "legacy") {
    throw Lhd_error{"usage", "invalid synth.place.resize.engine: " + out.resize_engine, "expected new or legacy"};
  }
  out.eval_budget = static_cast<unsigned>(std::max<int64_t>(4, integer("place.eval_budget", "6")));
  out.growth_fraction = number("place.growth", "0.05");
  out.growth_sizing_share = number("place.growth.sizing_share", "0.3");
  out.growth_electrical = number("place.growth.electrical", "0.3");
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
  out.tie_masters = {synth_set(opts, "place.tie_low", ""), synth_set(opts, "place.tie_high", "")};
  out.resize_vt_swap = truthy(synth_set(opts, "place.resize.vt_swap", "false"));
  // global_router.resize_polish moves: on by default since 2026-12-10 (owner)
  out.resize_pin_swap = truthy(synth_set(opts, "place.resize.pin_swap", "true"));
  out.resize_clone = truthy(synth_set(opts, "place.resize.clone", "true"));
  out.resize_area_recovery = truthy(synth_set(opts, "place.resize.area_recovery", "true"));
  for (const auto& pattern : absl::StrSplit(synth_set(opts, "place.resize.dont_use", ""), ',', absl::SkipWhitespace())) {
    out.resize_dont_use.emplace_back(pattern);
  }
  {
    const auto fanout = integer("fanout.max", kDefaultFanoutMax);
    out.pair_virtual_buffers = truthy(synth_set(opts, "tmap_pairs", "false"));
    if (fanout == 0 || fanout >= 2) {
      out.virtual_buffer_fanout = static_cast<unsigned>(fanout);
    }
    const auto reset = reset_fanout_override(opts);
    out.reset_fanout = reset ? reset : out.virtual_buffer_fanout;
    out.reset_after_gr = truthy(synth_set(opts, "place.pcrs.reset_after_gr", "false"));
    out.clock_after_gr = truthy(synth_set(opts, "clock.tree.after_gr", "false"));
    out.alternate_buffer_trees = truthy(synth_set(opts, "place.virtual_buffers.alternate_trees", "true"));
    out.critical_buffer_sinks = truthy(synth_set(opts, "place.virtual_buffers.critical_sinks", "true"));
    out.timed_buffer_trees = truthy(synth_set(opts, "place.virtual_buffers.timed_trees", "true"));
    out.buffer_replans = static_cast<unsigned>(std::clamp<int64_t>(integer("place.virtual_buffers.replan", "4"), 0, 16));
    const auto path_trials = integer("place.path_size", "0");
    if (path_trials < 0 || path_trials > 1000000) {
      throw Lhd_error{"usage", "synth.place.path_size expects a number of trials from 0 to 1000000", ""};
    }
    out.path_size_trials = static_cast<unsigned>(path_trials);
    out.virtual_planned_strengths = truthy(synth_set(opts, "place.virtual_buffers.planned_strengths", "true"));
    // Keep the after-GR stage for clocks and resets even when data nets stay flat.
    out.plan_global_buffers = out.virtual_buffer_fanout && truthy(synth_set(opts, "place.virtual_buffers.gcell_plan", "auto"));
    out.virtual_repeater_model = out.virtual_buffer_fanout && truthy(synth_set(opts, "place.virtual_buffers.repeaters", "auto"));
    out.buffers_after_gr = truthy(synth_set(opts, "place.virtual_buffers.after_gr", "auto"));
    out.virtual_buffers = truthy(synth_set(opts, "place.virtual_buffers", "true"));
    out.hold_buffers = out.virtual_buffer_fanout && virtual_buffers_held(opts);
    out.virtual_buffer_route_fanout = static_cast<unsigned>(std::max<int64_t>(0, std::stoll(synth_set(opts, "place.virtual_buffers.route_fanout", "0"))));
    out.pcrs = truthy(synth_set(opts, "place.pcrs", "true"));
    // Routing needs the clock tree before it: on unless the frame brings its own.
    out.clock_retained_reach_um = std::stod(synth_set(opts, "clock.tree.retained_reach", "250"));
    const bool needs_tree = truthy(synth_set(opts, "route", "false")) && synth_set(opts, "place.floorplan", "").empty();
    out.clock_tree
        = truthy(synth_set(opts, "place.virtual_clock_buffers.realize", "auto")) && truthy(synth_set(opts, "clock.tree", needs_tree ? "true" : "false"));
    out.clock_source_fork = truthy(synth_set(opts, "clock.tree.source_fork", "false"));
    if (out.clock_source_fork && !out.clock_tree) {
      throw Lhd_error{"usage", "synth.clock.tree.source_fork requires synth.clock.tree=true", ""};
    }
    const auto raise_trials = integer("clock.tree.gate_raise_trials", "0");
    if (raise_trials < 0 || (raise_trials && !out.clock_tree)) {
      throw Lhd_error{"usage", "invalid PCRS gate raise budget", "use a nonnegative budget and enable clock synthesis"};
    }
    out.clock_gate_raise_trials = static_cast<unsigned>(raise_trials);
    out.clock_gate_merge_trials = static_cast<unsigned>(integer("clock.tree.gate_merge_trials", "0"));
    out.clock_gate_clone_trials = static_cast<unsigned>(integer("clock.tree.gate_clone_trials", "0"));
    if (out.clock_gate_clone_trials && !out.clock_tree) {
      throw Lhd_error{"usage", "positive synth.clock.tree.gate_clone_trials requires synth.clock.tree=true", ""};
    }
    const auto gated_leaves = integer("clock.tree.gated_leaves", "0");
    if (gated_leaves < 0 || (gated_leaves && !out.clock_tree)) {
      throw Lhd_error{"usage", "invalid synth.clock.tree.gated_leaves", "use a nonnegative budget and enable clock synthesis"};
    }
    out.clock_gated_leaves = static_cast<unsigned>(gated_leaves);
    const auto copies = integer("clock.tree.gate_copies", "1");
    if (copies < 1 || (copies > 1 && !gated_leaves)) {
      throw Lhd_error{"usage", "invalid synth.clock.tree.gate_copies", "use a positive count and enable synth.clock.tree.gated_leaves to try multiple copies"};
    }
    out.clock_gate_copies = static_cast<unsigned>(copies);
    out.clock_gate_leaf_trials = static_cast<unsigned>(integer("clock.tree.gate_leaf_trials", "0"));
    if (out.clock_gate_leaf_trials && !out.clock_tree) {
      throw Lhd_error{"usage", "positive synth.clock.tree.gate_leaf_trials requires synth.clock.tree=true", ""};
    }
    if (out.clock_gate_merge_trials && !out.clock_tree) {
      throw Lhd_error{"usage", "positive synth.clock.tree.gate_merge_trials requires synth.clock.tree=true", ""};
    }
    const auto skew_rounds = integer("clock.tree.skew_rounds", "0");
    if (skew_rounds && !out.clock_tree) {
      throw Lhd_error{"usage", "positive synth.clock.tree.skew_rounds requires synth.clock.tree=true", ""};
    }
    out.clock_leaf_pull = number("clock.tree.leaf_pull", out.clock_after_gr ? "1" : "0");
    if (!std::isfinite(out.clock_leaf_pull) || out.clock_leaf_pull < 0 || (out.clock_leaf_pull > 0 && !out.clock_tree)) {
      throw Lhd_error{"usage", "invalid PCRS clock leaf pull", "use a nonnegative number and enable PCRS clock synthesis for leaf centroids"};
    }
    out.clock_leaf_pull_reach_um = number("clock.tree.leaf_pull_reach_um", "0");
    out.clock_leaf_pull_min = static_cast<size_t>(integer("clock.tree.leaf_pull_min", "0"));
    out.clock_leaf_pull_max = static_cast<size_t>(integer("clock.tree.leaf_pull_max", "0"));
    if (!std::isfinite(out.clock_leaf_pull_reach_um) || out.clock_leaf_pull_reach_um < 0
        || (out.clock_leaf_pull_max > 0 && out.clock_leaf_pull_min > out.clock_leaf_pull_max)) {
      throw Lhd_error{"usage", "invalid PCRS leaf pull rules", "reach is nonnegative microns; leaf_pull_min <= leaf_pull_max"};
    }
    // 2 by default (owner, 2026-12-04) wherever PCRS builds the clock; without it only an explicit value is refused
    out.clock_gate_pull = number("clock.tree.gate_pull", out.clock_tree ? "2" : "0");
    out.clock_gate_pull_max = static_cast<size_t>(integer("clock.tree.gate_pull_max", "0"));
    if (!std::isfinite(out.clock_gate_pull) || out.clock_gate_pull < 0 || (out.clock_gate_pull > 0 && !out.clock_tree)) {
      throw Lhd_error{"usage", "invalid PCRS gate pull", "use a nonnegative number and enable PCRS clock synthesis for gate centroids"};
    }
    out.clock_hold_area_um2 = number("clock.tree.hold_area_um2", "0");
    out.clock_hold_batch = truthy(synth_set(opts, "clock.tree.hold_batch", "false"));
    out.clock_hold_target_ps = number("clock.tree.hold_target_ps", "0");
    if (!std::isfinite(out.clock_hold_target_ps) || out.clock_hold_target_ps < 0) {
      throw Lhd_error{"usage", "invalid PCRS hold target", "use a nonnegative synth.clock.tree.hold_target_ps"};
    }
    if (out.clock_hold_area_um2 < 0 || (out.clock_hold_area_um2 > 0 && !out.clock_tree)) {
      throw Lhd_error{"usage", "invalid PCRS hold area budget", "use a nonnegative area and enable PCRS clock synthesis for hold repair"};
    }
    out.clock_hold_area_frac = number("clock.tree.hold_area_frac", "0");
    {
      const auto cells = integer("clock.tree.hold_max_cells", "0");
      if (!std::isfinite(out.clock_hold_area_frac) || out.clock_hold_area_frac < 0 || out.clock_hold_area_frac > 1 || cells < 0) {
        throw Lhd_error{"usage", "invalid PCRS hold caps", "synth.clock.tree.hold_area_frac is a fraction in [0,1] and hold_max_cells a nonnegative count"};
      }
      out.clock_hold_max_cells = static_cast<unsigned>(cells);
    }
    out.clock_reset_follow_sinks = truthy(synth_set(opts, "place.pcrs.reset_follow_sinks", "false"));
    out.clock_skew_rounds = static_cast<unsigned>(skew_rounds);
    out.clock_skew_period_fraction = number("clock.tree.skew_period_fraction", "0.05");
    if (synth_set(opts, "clock.tree.skew_hold_margin_ps", "auto") != "auto") {
      out.clock_skew_hold_margin_ps = number("clock.tree.skew_hold_margin_ps", "0");
    }
    if (out.clock_skew_period_fraction < 0 || out.clock_skew_period_fraction > 1 || out.clock_skew_hold_margin_ps.value_or(0.) < 0) {
      throw Lhd_error{"usage", "invalid PCRS skew bounds", "period fraction must be in [0,1] and hold margin must be nonnegative"};
    }
    out.clock_incremental_trials = truthy(synth_set(opts, "clock.tree.incremental_trials", "true"));
    out.clock_rcx = truthy(synth_set(opts, "clock.tree.rcx", "false"));
    {
      // true: balance, accepted by timing where it can be checked and kept where it cannot; verified: only by timing; auto: only
      // where timing cannot check the tree or arrival targets ask for it.
      const auto balance = synth_set(opts, "clock.tree.balance", "auto");
      const bool automatic = balance == "auto";
      out.clock_balance = balance == "verified" || (!automatic && truthy(balance));
      out.clock_balance_unverified = automatic || (balance != "verified" && truthy(balance));
      const auto bounds = synth_set(opts, "clock.tree.balance_bounds", "all");
      if (bounds == "all") {
        out.clock_balance_bounds = 0;
      } else if (bounds == "hold") {
        out.clock_balance_bounds = 1;
      } else if (bounds == "setup") {
        out.clock_balance_bounds = 2;
      } else {
        throw Lhd_error{"usage", "invalid synth.clock.tree.balance_bounds: " + bounds, "expected all, hold or setup"};
      }
    }
    if (const auto path = synth_set(opts, "clock.tree.gate_activity", ""); !path.empty()) {
      const auto contents = livehd::file_utils::read_file(path);
      rapidjson::Document doc;
      if (!contents || doc.Parse(contents->data(), contents->size()).HasParseError() || !doc.IsObject()) {
        throw Lhd_error{"usage", "invalid PCRS gate activity " + path, "expected a JSON object keyed by clock net"};
      }
      for (const auto& entry : doc.GetObject()) {
        if (!entry.name.GetStringLength() || !entry.value.IsNumber() || !(entry.value.GetDouble() >= 0 && entry.value.GetDouble() <= 1)
            || !out.clock_activity.emplace(entry.name.GetString(), entry.value.GetDouble()).second) {
          throw Lhd_error{"usage", "invalid PCRS gate activity " + path, "expected unique clock net names with fractions from zero to one"};
        }
      }
    }
    if (const auto path = synth_set(opts, "clock.tree.arrival_targets", ""); !path.empty()) {
      const auto contents = livehd::file_utils::read_file(path);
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
    out.clock_balance = out.balances_clock();
    out.clock_source_fanout = integer("fanout.clock_max", kDefaultFanoutClockMax);
    out.clock_leaf_fanout = integer("clock.tree.leaf_fanout", "auto");
    out.clock_leaf_radius_um = number("clock.tree.leaf_radius_um", "0");
    if (out.clock_leaf_fanout < 2 || out.clock_leaf_fanout > 30 || out.clock_leaf_radius_um < 0) {
      throw Lhd_error{"usage", "invalid PCRS leaf grouping limits", "fanout must be 2 to 30 and radius nonnegative"};
    }
    out.clock_layers = synth_set(opts, "clock.tree.layers", "auto");
    {
      const auto steps = synth_set(opts, "clock.tree.trunk_drive_steps", "all");
      if (steps == "all") {
        out.clock_trunk_drive_steps = std::numeric_limits<unsigned>::max();
      } else {
        unsigned value = 0;
        const auto [end, ec] = std::from_chars(steps.data(), steps.data() + steps.size(), value);
        if (ec != std::errc{} || end != steps.data() + steps.size() || value > 64) {
          throw Lhd_error{"usage", "invalid synth.clock.tree.trunk_drive_steps: " + steps, "expected all or an integer from 0 to 64"};
        }
        out.clock_trunk_drive_steps = value;
      }
    }
    out.clock_max_slew_ps = number("clock.tree.max_slew_ps", "400");
    if (out.clock_max_slew_ps < 0) {
      throw Lhd_error{"usage", "invalid PCRS clock transition target", "synth.clock.tree.max_slew_ps must be nonnegative (0 keeps the library limit)"};
    }
    if (const auto path = synth_set(opts, "clock.tree.rc_fit", ""); !path.empty()) {
      const auto contents = livehd::file_utils::read_file(path);
      rapidjson::Document fit;
      if (!contents || fit.Parse(contents->data(), contents->size()).HasParseError() || !fit.IsObject()) {
        throw Lhd_error{"usage", "invalid PCRS clock RC fit " + path, "expected a clock_rc_fit profile"};
      }
      const auto scales = [&](const char* group) {
        std::array<double, 2> factors{};
        for (size_t i = 0; i < factors.size(); ++i) {
          const char* key = i == 0 ? "ohm_scale" : "ff_scale";
          if (!fit.HasMember(group) || !fit[group].IsObject() || !fit[group].HasMember(key) || !fit[group][key].IsNumber() || !(fit[group][key].GetDouble() > 0)
              || !std::isfinite(fit[group][key].GetDouble())) {
            throw Lhd_error{"usage", "invalid PCRS clock RC fit " + path, std::format("expected a positive {}.{}", group, key)};
          }
          factors[i] = fit[group][key].GetDouble();
        }
        return factors;
      };
      out.clock_leaf_rc_scale = scales("leaf");
      out.clock_trunk_rc_scale = scales("trunk");
    }
    if (const auto cells = synth_set(opts, "clock.tree.cells", ""); cells == "all") {
      out.clock_unmarked_cells = true;
    } else {
      for (const auto name : absl::StrSplit(cells, ',', absl::SkipWhitespace())) {
        out.clock_tree_cells.emplace(absl::StripAsciiWhitespace(name));
      }
    }
    // The searches that make a clock gate drive its leaf choose the drivers themselves.
    const bool gates_drive_leaves = out.clock_gated_leaves || out.clock_gate_leaf_trials || out.clock_gate_raise_trials;
    out.clock_leaf_drive_steps = static_cast<unsigned>(integer("clock.tree.leaf_drive_steps", gates_drive_leaves ? "0" : "4"));
    out.clock_source_upsize = synth_set(opts, "clock.tree.source_upsize", "true") != "false";
    out.clock_source_buffer = truthy(synth_set(opts, "clock.tree.source_buffer", "true"));
    out.clock_bypass_buffers = truthy(synth_set(opts, "clock.tree.bypass_buffers", "false"));
    out.clock_source_root_um = number("clock.tree.source_root_um", "500");
    if (!std::isfinite(out.clock_source_root_um) || out.clock_source_root_um < 0) {
      throw Lhd_error{"usage", "invalid PCRS source root distance", "synth.clock.tree.source_root_um must be a nonnegative micron distance (0: off)"};
    }
    out.clock_tree_nets = truthy(synth_set(opts, "clock.tree.nets", "true"));
    out.clock_trunk_replant = truthy(synth_set(opts, "clock.tree.trunk_replant", "false"));
    out.clock_trunk_fanout = static_cast<size_t>(integer("clock.tree.trunk_fanout", "0"));
    if (out.clock_trunk_fanout == 1 || out.clock_trunk_fanout > 30) {
      throw Lhd_error{"usage", "invalid synth.clock.tree.trunk_fanout", "0 (the leaf fanout) or 2 to 30"};
    }
    out.clock_fast_trunk = truthy(synth_set(opts, "clock.tree.fast_trunk", "false"));
    out.clock_enable_with_gate = truthy(synth_set(opts, "clock.tree.enable_with_gate", "true"));
    out.clock_compact_gate_forks = truthy(synth_set(opts, "clock.tree.compact_gate_forks", "true"));
    out.clock_score_half_cycle = truthy(synth_set(opts, "clock.tree.score_half_cycle", "false"));
    out.clock_time_inverted_capture = truthy(synth_set(opts, "clock.tree.time_inverted_capture", "false"));
    out.clock_windows = truthy(synth_set(opts, "clock.tree.windows", "true"));
    out.clock_window_split = truthy(synth_set(opts, "clock.tree.window_split", "false"));
    out.clock_window_hold_auto = synth_set(opts, "clock.tree.window_hold_loss", "0") == "auto";
    out.clock_window_hold_loss = out.clock_window_hold_auto ? .2 : number("clock.tree.window_hold_loss", "0");
    if (!(out.clock_window_hold_loss >= 0 && out.clock_window_hold_loss <= 1)) {
      throw Lhd_error{"usage", "invalid synth.clock.tree.window_hold_loss", "expected auto or a share of the clock period from 0 to 1"};
    }
    if (const auto pad = synth_set(opts, "clock.tree.pad_limit_ps", "off"); pad == "off") {
      out.clock_pad_limit_ps = -1;
    } else if (pad == "auto") {
      out.clock_pad_limit_ps = -2;  // Resolved against the shortest SDC period when building the tree.
    } else {
      out.clock_pad_limit_ps = number("clock.tree.pad_limit_ps", "0");
      if (!(out.clock_pad_limit_ps >= 0) || !std::isfinite(out.clock_pad_limit_ps)) {
        throw Lhd_error{"usage", "invalid synth.clock.tree.pad_limit_ps", "expected auto, off or a nonnegative delay in ps"};
      }
    }
    if (const auto path = synth_set(opts, "clock.tree.leaf_schedule", ""); !path.empty()) {
      if (!out.clock_tree) {
        throw Lhd_error{"usage", "a clock leaf schedule requires synth.clock.tree=true", ""};
      }
      const auto contents = livehd::file_utils::read_file(path);
      rapidjson::Document schedule;
      if (!contents || schedule.Parse(contents->data(), contents->size()).HasParseError() || !schedule.IsObject()) {
        throw Lhd_error{"usage", "invalid clock leaf schedule " + path, "expected a JSON object of physical clock pins and unsigned drive steps"};
      }
      for (const auto& member : schedule.GetObject()) {
        const std::string pin(member.name.GetString(), member.name.GetStringLength());
        unsigned steps = 0;  // a pin that is only delayed: every leaf has a smallest buffer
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
            } else if (key == "delay_ps" && field.value.IsNumber() && std::isfinite(field.value.GetDouble()) && field.value.GetDouble() >= 0) {
              out.clock_leaf_delays_ps.emplace(pin, field.value.GetDouble());
            } else {
              throw Lhd_error{"usage", "invalid clock leaf schedule field on " + pin, "expected unsigned steps or nonnegative delay_ps"};
            }
          }
        } else {
          throw Lhd_error{"usage", "invalid clock leaf schedule for " + pin, "expected unsigned steps or an object with steps or delay_ps"};
        }
        if (pin.empty() || !out.clock_leaf_schedule.emplace(pin, steps).second) {
          throw Lhd_error{"usage", "empty or duplicate pin in clock leaf schedule " + path, pin};
        }
      }
    }
    out.pcrs_depth = std::make_shared<livehd::pcrs::Depth_state>();
    if (!truthy(synth_set(opts, "place.pcrs.reset_pipeline", "true"))) {
      out.pcrs_depth->max_depth = 0;
    }
  }
  out.control_ports = synth_set(opts, "place.control_ports", "");
  {
    const auto cap = integer("place.buffer_cleanup.max_fanout", "256");
    if (cap < 0) {
      throw Lhd_error{"usage", "invalid synth.place.buffer_cleanup.max_fanout", "expected 0 (no cap) or a positive load count"};
    }
    out.buffer_cleanup_max_fanout = static_cast<unsigned>(cap);
  }
  out.flatten_clock_gates = truthy(synth_set(opts, "clock.gate_flatten", "true"));
  out.fp_iterations = integer("place.fp.iterations", "1500");
  out.fp_minimum = number("place.fp.minimum", "3000");
  out.fp_min_copies = integer("place.fp.min_copies", "4");
  out.fp_min_macros = integer("place.fp.min_macros", "2");
  out.fp_attraction = number("place.fp.attraction", "0.25");
  out.fp_repulsion = number("place.fp.repulsion", "5");
  out.fp_align_weight = number("place.fp.align.weight", "0");
  out.fp_align_sigma = number("place.fp.align.sigma", "0.25");
  out.fp_align_start = integer("place.fp.align.start", "100");
  out.fp_align_full = integer("place.fp.align.full", "500");
  if (out.fp_align_weight < 0 || out.fp_align_sigma < 0 || (out.fp_align_weight > 0 && (out.fp_align_start < 0 || out.fp_align_start >= out.fp_align_full))) {
    throw Lhd_error{"usage", "invalid synth.place.fp alignment controls", "nonnegative weight/sigma and start < full required"};
  }
  out.fp_parent_weight = number("place.fp.parent_weight", "0");
  out.fp_parent_outside = number("place.fp.parent_outside", "4");
  out.fp_anchor_macros_only = truthy(synth_set(opts, "place.fp.anchor.macros_only", "false"));
  out.fp_anchor = number("place.fp.anchor.weight", "0.25");
  out.fp_distance_attraction = truthy(synth_set(opts, "place.fp.distance_attraction", "true"));
  out.fp_attraction_outside = number("place.fp.attraction_outside", "4");
  out.fp_snap.alignment_tolerance = number("place.fp.snap.alignment", "1");
  out.fp_snap.spacing_tolerance = number("place.fp.snap.spacing_tolerance", "0.25");
  out.fp_snap.spacing_penalty = number("place.fp.snap.spacing_penalty", "0.02");
  out.fp_snap.symmetry_tolerance = number("place.fp.snap.symmetry", "1");
  out.fp_snap.max_displacement = number("place.fp.snap.displacement", "1");
  if (out.fp_min_macros < 0) {
    throw Lhd_error{"usage", "synth.place.fp.min_macros must be at least 0", "a candidate needs more than this many movable macros"};
  }
  if (out.fp_min_copies < 2) {
    throw Lhd_error{"usage", "synth.place.fp.min_copies must be at least 2", "copies are counted separately per hierarchy parent"};
  }
  if (out.fp_minimum < 0 || out.fp_attraction <= 0 || out.fp_repulsion <= 0 || out.fp_anchor < 0 || out.fp_attraction_outside < 0 || out.fp_parent_weight < 0
      || out.fp_parent_outside < 0 || out.fp_snap.alignment_tolerance < 0 || out.fp_snap.spacing_tolerance < 0 || out.fp_snap.spacing_penalty < 0
      || out.fp_snap.symmetry_tolerance < 0 || out.fp_snap.max_displacement < 0) {
    throw Lhd_error{"usage", "invalid synth.place.fp controls", "expected nonnegative values; attraction/repulsion must be positive"};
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
  out.macro_align_weight = number("place.macro.align.weight", out.macro_mode == "h2d" ? "0" : "25");
  out.macro_align_sigma = number("place.macro.align.sigma", "0.25");
  out.macro_align_overlap_boost = number("place.macro.align.overlap_boost", "0");
  out.macro_align_start = integer("place.macro.align.start", "100");
  out.macro_align_full = integer("place.macro.align.full", "500");
  out.macro_align_nearest = truthy(synth_set(opts, "place.macro.align.nearest", "false"));
  out.macro_align_global = truthy(synth_set(opts, "place.macro.align.global", "true"));
  out.macro_magnet.enabled = truthy(synth_set(opts, "place.macro.magnet", "false"));
  out.macro_magnet.before_snap = truthy(synth_set(opts, "place.macro.magnet.before_snap", "false"));
  out.macro_magnet.start_displacement = number("place.macro.magnet.start_displacement", "0.10");
  out.macro_magnet.settle_window = integer("place.macro.magnet.settle_window", "10");
  out.macro_magnet.settle_displacement = number("place.macro.magnet.settle_displacement", "0.05");
  out.macro_magnet.max_gap = number("place.macro.magnet.max_gap", "1");
  out.macro_magnet.density_fraction = number("place.macro.magnet.density_fraction", "0.25");
  out.macro_magnet.max_per_round = integer("place.macro.magnet.max_per_round", "0");
  out.macro_magnet.max_rounds = integer("place.macro.magnet.max_rounds", "0");
  try {
    out.macro_magnet.validate();
  } catch (const std::invalid_argument& error) {
    throw Lhd_error{"usage", error.what(), "check synth.place.macro.magnet.* controls"};
  }
  if (out.macro_magnet.enabled && (out.macro_mode != "none" || !out.full)) {
    throw Lhd_error{"usage", "macro magnet requires native full placement", "use synth.place.macro=none; final=false stops after macro_plan"};
  }
  out.macro_snap = truthy(synth_set(opts, "place.macro.snap", out.full && out.macro_mode != "h2d" ? "true" : "false"));
  out.macro_snap_mode = synth_set(opts, "place.macro.snap.mode", "alignment");
  out.macro_snap_options.alignment_tolerance = number("place.macro.snap.alignment", "1");
  out.macro_snap_options.spacing_tolerance = number("place.macro.snap.spacing_tolerance", "0.25");
  out.macro_snap_options.spacing_penalty = number("place.macro.snap.spacing_penalty", "0.02");
  out.macro_snap_options.symmetry_tolerance = number("place.macro.snap.symmetry", "1");
  out.macro_snap_options.max_displacement = number("place.macro.snap.displacement", "1");
  if ((out.macro_snap_mode != "alignment" && out.macro_snap_mode != "symmetry") || out.macro_snap_options.alignment_tolerance < 0
      || out.macro_snap_options.spacing_tolerance < 0 || out.macro_snap_options.spacing_penalty < 0 || out.macro_snap_options.symmetry_tolerance < 0
      || out.macro_snap_options.max_displacement < 0) {
    throw Lhd_error{"usage", "invalid macro snap mode or regularity controls", "expected alignment or symmetry and nonnegative controls"};
  }
  out.macro_snap_tolerance = number("place.macro.snap.tolerance", "0.25");
  out.macro_snap_weight = integer("place.macro.snap.weight", "100");
  if (out.macro_align_weight < 0 || out.macro_align_sigma < 0 || out.macro_align_overlap_boost < 0
      || (out.macro_align_weight > 0 && out.macro_align_start >= out.macro_align_full) || out.macro_snap_tolerance < 0 || out.macro_snap_weight == 0) {
    throw Lhd_error{"usage", "invalid synth.place.macro alignment/snap controls", "alignment requires start < full"};
  }
  if ((out.macro_align_weight > 0 || out.macro_snap || out.macro_pin_adjust) && out.macro_mode == "h2d") {
    throw Lhd_error{"usage", "macro alignment/snap/pin adjustment requires synth.place.macro=none",
                    "they are off by default under place.macro=h2d; do not set place.macro.align.weight>0, place.macro.snap=true or "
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
      const std::string key = "place.macro." + std::string(spec.name);
      auto value = synth_set(opts, key, spec.default_value);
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
  out.refine_critical_trees = truthy(synth_set(opts, "place.refine_critical_trees", "false"));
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

  if (const auto path = synth_set(opts, "route.timing_coupling", "");
      !path.empty()
      && (out.clock_rcx || !out.clock_rc_layers().empty() || truthy(synth_set(opts, "route", "false")) || !synth_set(opts, "place.spef", "").empty()
          || !synth_set(opts, "gr.spef", "").empty() || !synth_set(opts, "map.spef", "").empty())) {
    try {
      out.clock_coupling = std::make_shared<livehd::placement::Wire_coupling>(livehd::placement::read_wire_coupling(path));
    } catch (const std::exception& e) {
      throw Lhd_error{"usage", "invalid synth.route.timing_coupling profile " + path, e.what()};
    }
  }
  return out;
}

// Use the final STA record on both a fresh run and a manifest replay. The clocks
// used during sizing can differ from the ones requested for this report.
void report_synth_timing(const Options& opts, Result& res, const rapidjson::Value* sta) {
  write_synth_hints(opts, res, sta);
  if (!opts.stats || !sta || !sta->IsObject() || !sta->HasMember("designs") || !(*sta)["designs"].IsArray()) {
    return;
  }
  const auto reference = synth_set(opts, "sdc", "").empty() ? "default" : "target";
  for (const auto& design : (*sta)["designs"].GetArray()) {
    if (!design.IsObject() || !design.HasMember("setup_summary") || !design["setup_summary"].IsObject()) {
      continue;
    }
    const auto& setup = design["setup_summary"];
    if (!setup.HasMember("clock_frequencies") || !setup["clock_frequencies"].IsObject()) {
      continue;
    }
    const auto frequency = [](const rapidjson::Value& row) {
      if (row["frequency_mhz"].IsNumber()) {
        return std::format("fmax={:.2f} MHz min_period={:.3f} ps", row["frequency_mhz"].GetDouble(), row["min_period_ps"].GetDouble());
      }
      auto text = std::format("fmax=n/a ({})", row["frequency_status"].GetString());
      if (row.HasMember("timed_subset_period_ps")) {
        text += std::format(" timed_subset_period={:.3f} ps", row["timed_subset_period_ps"].GetDouble());
      }
      return text;
    };
    for (const auto& clock : setup["clock_frequencies"].GetObject()) {
      const auto& row = clock.value;
      auto line = std::format("synth[stats]: clock='{}' setup {}", clock.name.GetString(), frequency(row));
      if (row["period_ps"].GetDouble() > 0) {
        line += std::format(" {}={:.2f} MHz", reference, 1e6 / row["period_ps"].GetDouble());
      }
      if (row.HasMember("wns_ps")) {
        line += std::format(" WNS={:.3f} ps TNS={:.3f} ps", row["wns_ps"].GetDouble(), row["tns_ps"].GetDouble());
      }
      std::print("{}\n", line);
      if (row.HasMember("path_groups")) {
        for (const auto& group : row["path_groups"].GetObject()) {
          std::print("synth[stats]: group={} clock='{}' setup {}\n", group.name.GetString(), clock.name.GetString(), frequency(group.value));
        }
      }
    }
  }
}

// The timing target the run was asked to meet against what STA measured, so a
// reader (and the delay-driven decisions that feed on it) can tell "target met",
// "slightly missed" and "out of reach at this partition" apart. The target is the
// mapper's explicit `synth.delay` budget (ps) when set, else the first
// `create_clock -period` of the SDC (Liberty time units). Achieved is STA's
// worst endpoint delay of the top design. Empty when there is nothing to compare.
std::string timing_target_json(const std::string& abc_qor, const rapidjson::Value& sta, const std::string& sdc_path) {
  if (!sta.IsObject() || !sta.HasMember("designs") || !sta["designs"].IsArray() || sta["designs"].Empty() || !sta.HasMember("time_unit")
      || !sta["time_unit"].IsString()) {
    return {};
  }
  const std::string unit = sta["time_unit"].GetString();
  const double to_ps = unit == "ns" ? 1e3 : unit == "us" ? 1e6 : unit == "ps" ? 1.0 : unit == "fs" ? 1e-3 : 0.0;
  const auto& top = sta["designs"][0];
  if (to_ps == 0.0 || !top.IsObject() || !top.HasMember("max_delay") || !top["max_delay"].IsNumber()) {
    return {};
  }
  // An incomplete STA still reports the measured delay, but cannot certify the design's target.
  if (top.HasMember("timing_cells_complete") && top["timing_cells_complete"].IsFalse()) {
    return {};
  }
  const double achieved = top["max_delay"].GetDouble() * to_ps;
  double target = 0.0;
  std::string source = "none";
  if (!abc_qor.empty()) {
    rapidjson::Document abc;
    abc.Parse(abc_qor.c_str());
    // The technology-map report carries `delay_target_ps` (number or null); a
    // Liberty without a delay model says delay_unit=logic-levels.
    if (!abc.HasParseError() && abc.IsObject() && abc.HasMember("delay_target_ps") && abc["delay_target_ps"].IsNumber()
        && (!abc.HasMember("delay_unit") || !abc["delay_unit"].IsString() || std::string_view(abc["delay_unit"].GetString()) == "ps")) {
      const double v = abc["delay_target_ps"].GetDouble();
      if (v > 0) {
        target = v;
        source = "synth.delay";
      }
    }
  }
  if (source == "none" && !sdc_path.empty()) {
    std::ifstream in(sdc_path);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    if (const auto at = text.find("-period"); at != std::string::npos) {
      char* end = nullptr;
      const char* b = text.c_str() + at + 7;
      const double v = std::strtod(b, &end);
      if (end != b && v > 0) {
        target = v * to_ps;
        source = "sdc";
      }
    }
  }
  if (source == "none") {
    return std::format(R"({{"source":"none","achieved_ps":{:.1f}}})", achieved);
  }
  const double slack = target - achieved;
  const bool met = slack >= 0;
  // Beyond 25 % over, the timing objective is degenerate: every adder/shifter
  // choice lands on the same path, so trials rank on noise.
  const bool unreachable = achieved > target * 1.25;
  if (unreachable) {
    livehd::diag::outcome("synth", "synth-target-unreachable", "unsupported")
        .msg(
            "timing target {:.0f} ps ({}) is out of reach: achieved {:.0f} ps (+{:.0f} %); delay-driven choices "
            "are degenerate here -- relax the target or compare designs by delay instead",
            target, source, achieved, (achieved / target - 1.0) * 100.0)
        .emit();
  }
  return std::format(R"({{"source":"{}","target_ps":{:.1f},"achieved_ps":{:.1f},"slack_ps":{:.1f},"met":{},"unreachable":{}}})", source, target, achieved,
                     slack, met ? "true" : "false", unreachable ? "true" : "false");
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

// The report of a run that goes on from the last netlist without a search: the search that netlist comes from, how many modules are
// as they were, and the cell rounds of this run, if it had any.
std::string carried_report(const std::string& last, size_t carried, size_t modules, const std::string& rounds) {
  rapidjson::Document report, own;
  report.Parse<rapidjson::kParseFullPrecisionFlag>(last.c_str());
  auto& a = report.GetAllocator();
  if (report.HasParseError() || !report.IsObject()) {
    report.SetObject().AddMember("schema_version", 1, a);
  }
  const auto set = [&](const char* name, rapidjson::Value value) {
    report.RemoveMember(name);
    report.AddMember(rapidjson::Value(name, a), value, a);
  };
  set("carried", rapidjson::Value(static_cast<uint64_t>(carried)));
  set("modules", rapidjson::Value(static_cast<uint64_t>(modules)));
  if (own.Parse<rapidjson::kParseFullPrecisionFlag>(rounds.c_str()); !own.HasParseError()) {
    rapidjson::Value list(rapidjson::kArrayType);
    list.PushBack(rapidjson::Value(own, a), a);
    set("cell_choices", std::move(list));
  }
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  report.Accept(writer);
  return buffer.GetString();
}

std::string canon(const std::string& p) {
  std::error_code ec;
  const auto c = fs::weakly_canonical(p, ec);
  return ec ? p : c.lexically_normal().string();
}

// True when `a` and `b` are the same directory or one lies inside the other.
bool paths_nest(const std::string& a, const std::string& b) {
  const auto ca = fs::path(canon(a));
  const auto cb = fs::path(canon(b));
  const auto inside
      = [](const fs::path& outer, const fs::path& inner) { return std::mismatch(outer.begin(), outer.end(), inner.begin(), inner.end()).first == outer.end(); };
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
  const std::string qor = root + "/qor.json";
  std::vector<std::string> stale{qor, root + "/timing.json"};
  const std::string net = root + "/net";
  if (std::none_of(lg_inputs.begin(), lg_inputs.end(), [&](const std::string& in) { return paths_nest(in, net); })) {
    stale.push_back(net);
  }
  for (const auto& p : stale) {
    fs::remove_all(p, ec);
    if (ec) {
      throw Lhd_error{"config", std::format("could not clear {}: {}", p, ec.message()), "check --workdir permissions"};
    }
  }
}

// Buffers stay virtual to the end of a full placement that has no global-route realization step (synth.route off,
// or virtual_buffers.after_gr off): realization is late (at the stable global route) or on request
// (synth.place.virtual_data_buffers.realize=true), and an earlier timing estimate must not force it.
bool virtual_buffers_held(const Options& opts) {
  const auto realize = synth_set(opts, "place.virtual_data_buffers.realize", "auto");
  return (realize == "auto" || !truthy(realize)) && truthy(synth_set(opts, "place.virtual_buffers", "true")) && synth_set(opts, "place.mode", "full") == "full"
         && !truthy(synth_set(opts, "place.virtual_buffers.after_gr", "auto")) && !truthy(synth_set(opts, "place.policy.fast", "false"))
         && !truthy(synth_set(opts, "place.policy.no_buffer_edits", "false"));
}

}  // namespace

int parse_macro_anchor_dead_space_refreshes(std::string_view text) {
  int value = 0;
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
    const auto end = std::min(text.find(',', start), text.size());
    const std::string item(text.substr(start, end - start));
    char* parsed_end = nullptr;
    const double value = std::strtod(item.c_str(), &parsed_end);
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
namespace {
// A memory or disk limit in bytes from a synth.* option in GiB; "auto" (where the default is auto) is 0.
uint64_t size_limit(const Options& opts, std::string_view flag, std::string_view def) {
  const auto text = synth_set(opts, flag, def);
  if (def == "auto" && text == "auto") {
    return 0;
  }
  const auto bytes = livehd::cost::gib_to_bytes(text);
  if (bytes.value_or(0) == 0) {
    throw Lhd_error{"usage", std::format("synth.{} expects {}a positive number of GiB, got '{}'", flag, def == "auto" ? "auto or " : "", text),
                    "fractions are allowed: 0.5 is 512 MiB"};
  }
  return *bytes;
}
}  // namespace

// A balanced seed can be mapped without a timing constraint. Only start the
// backward search (and its replay journal) when timing can score the edits.
// An already mapped input is only placed and timed: no mapper runs.
static bool mapped_input(const Options& opts) { return truthy(synth_set(opts, "input_mapped", "false")) || !synth_set(opts, "input_mapped_def", "").empty(); }

static std::string_view default_backsearch(const Options& opts) {
  return !mapped_input(opts) && !synth_set(opts, "sdc", "").empty() && truthy(synth_set(opts, "timing", "true"))
                 && synth_set(opts, "timing.engine", "fast") == "fast" && synth_set(opts, "place.chunk.run", "flow") == "flow"
             ? "upstream"
             : "off";
}

std::string synth_set(const Options& opts, std::string_view flag, std::string_view def) {
  std::string v{def};
  const auto key = std::format("synth.{}", flag);
  for (const auto& [k, val] : opts.sets) {
    if (k == key) {
      v = val;
    }
  }
  if (flag == "fanout.clock_max") {
    uint32_t cap = 0;
    const auto [end, error] = std::from_chars(v.data(), v.data() + v.size(), cap);
    if (error != std::errc{} || end != v.data() + v.size() || cap < 2 || cap > 30) {
      throw Lhd_error{"usage", "invalid synth.fanout.clock_max", "expected 2 to 30"};
    }
  }
  // Resolve the registered automatic defaults for the driver, mapper and option inspector alike.
  if (v == "auto") {
    if (flag == "backsynth.replay") {
      // A matching journal determines whether there is anything to replay.
      // Directory contents must not change the policy in the restart key.
      if (!opts.incremental || opts.workdir.empty() || opts.workdir_scratch || synth_set(opts, "mapper", kDefaultSynthMapper) != "bsyn" || mapped_input(opts)) {
        return "off";
      }
      const auto search = synth_set(opts, "backsynth.search", default_backsearch(opts));
      return search == "off" || search == "check" || synth_set(opts, "backsynth.rounds", "4") == "0" ? "off" : "adaptive";
    }
    if (flag == "clock.tree.leaf_fanout") {
      return synth_set(opts, "fanout.clock_max", kDefaultFanoutClockMax);
    }
    if (flag == "place.virtual_clock_buffers.realize") {
      return truthy(synth_set(opts, "place", "false")) ? "true" : "false";
    }
    if (flag == "clock.icg_fanout") {
      // The ICG output is a new clock source. Only a late placement handoff defers its automatic tree.
      if (truthy(synth_set(opts, "place", "false"))) {
        const auto realize = synth_set(opts, "place.virtual_data_buffers.realize", "auto");
        // The physical clock tree takes the gated clocks only when it is built (Options::clock_tree).
        const bool clock_tree
            = truthy(synth_set(opts, "place.virtual_clock_buffers.realize", "auto"))
              && (truthy(synth_set(opts, "clock.tree", synth_set(opts, "route", "false"))) || truthy(synth_set(opts, "clock.tree.after_gr", "false")));
        if (realize == "auto" || !truthy(realize) || clock_tree || truthy(synth_set(opts, "place.virtual_buffers.after_gr", "auto"))) {
          return "0";
        }
      }
      return synth_set(opts, "fanout.clock_max", kDefaultFanoutClockMax);
    }
    if (flag == "place.virtual_buffers.after_gr") {
      const bool eligible = truthy(synth_set(opts, "route", "false")) && synth_set(opts, "place.mode", "full") == "full"
                            && truthy(synth_set(opts, "place.virtual_buffers", "true")) && truthy(synth_set(opts, "place.legroute", "true"))
                            && synth_set(opts, "place.legroute.verdict", "real") == "real" && synth_set(opts, "place.legroute.verdict_frame", "gate") == "gate"
                            && !truthy(synth_set(opts, "place.policy.fast", "false")) && !truthy(synth_set(opts, "place.policy.no_buffer_edits", "false"));
      return eligible ? "true" : "false";
    }
    if (flag == "place.virtual_buffers.gcell_plan" || flag == "place.virtual_buffers.repeaters" || flag == "dr.gcell_repair") {
      // The repeater model also times the buffers a placement holds virtual (virtual_buffers_held): its estimate is
      // the realization the global route would build.
      const bool active
          = (truthy(synth_set(opts, "place.virtual_buffers.after_gr", "auto")) || (flag == "place.virtual_buffers.repeaters" && virtual_buffers_held(opts)))
            && (flag != "dr.gcell_repair" || truthy(synth_set(opts, "dr.gcell_bind", "true")));
      return active ? "true" : "false";
    }
  }
  return v;
}

namespace {
livehd::placement::gui::Adder_view physical_gui_view(const livehd::physical::Floorplan& routed, const livehd::physical::Technology& tech,
                                                     const livehd::placement::gui::Scene* previous, std::string phase) {
  namespace gui = livehd::placement::gui;
  gui::Adder_view view;
  auto* scene = &view.scene;
  scene->phase = std::move(phase);
  const bool adder = previous && scene->phase.starts_with("adder ");
  scene->design = routed.design;
  scene->dbu_per_um = routed.dbu;
  scene->frame_die = {routed.die.xl, routed.die.yl, routed.die.xh, routed.die.yh};
  scene->die = previous ? previous->die : scene->frame_die;
  if (previous) {
    scene->row_height = previous->row_height;
    scene->site_width = previous->site_width;
    scene->exclusions = previous->exclusions;
  }
  scene->nodes.reserve(routed.components.size() + routed.terminals.size());
  auto& x = view.x;
  auto& y = view.y;
  x.reserve(scene->nodes.capacity());
  y.reserve(scene->nodes.capacity());
  for (const auto& component : routed.components) {
    const auto& master = tech.macros.at(component.macro);
    auto& node = scene->nodes.emplace_back();
    node.name = component.name;
    node.master = component.macro;
    node.klass = master.klass;
    node.kind = livehd::physical::hard_macro(master) ? gui::Kind::macro : gui::Kind::cell;
    node.movable = false;
    node.orient = livehd::physical::orientation_name(component.place.orientation);
    node.w = master.width * routed.dbu;
    node.h = master.height * routed.dbu;
    if (adder) {
      if (const auto index = previous->node_index(node.name); index >= 0) {
        const auto& original = previous->nodes[index];
        node.seq = original.seq;
        node.group = original.group;
        node.signal_pins = original.signal_pins;
      }
    }
    if (livehd::physical::swaps_axes(component.place.orientation)) {
      std::swap(node.w, node.h);
    }
    scene->cell_area += node.w * node.h;
    x.push_back(component.place.x);
    y.push_back(component.place.y);
  }
  for (const auto& terminal : routed.terminals) {
    auto& node = scene->nodes.emplace_back();
    node.name = terminal.name;
    node.kind = gui::Kind::io;
    node.movable = false;
    x.push_back(terminal.x);
    y.push_back(terminal.y);
  }
  scene->build_index();
  if (adder) {
    scene->clock_nets = previous->clock_nets;
    scene->clock_schedule = previous->clock_schedule;
    scene->clock_arrival_targets = previous->clock_arrival_targets;
    scene->clock_report = previous->clock_report;
    const auto index = [&](int prior) { return prior < 0 ? -1 : scene->node_index(previous->nodes[prior].name); };
    for (auto& clock : scene->clock_nets) {
      clock.driver = index(clock.driver);
      std::ranges::transform(clock.sinks, clock.sinks.begin(), index);
    }
  }
  return view;
}

void publish_routed_gui(const livehd::placement::Options& options, const livehd::physical::Floorplan& routed, const std::vector<std::string>& route_lefs) {
  auto view = physical_gui_view(routed, livehd::physical::read_lef(route_lefs), options.gui->scene().get(), "routed");
  options.gui->begin_phase(std::make_shared<const livehd::placement::gui::Scene>(std::move(view.scene)), view.x.data(), view.y.data(), view.x.size(), false);
  options.gui->set_result({});
}

using Adder_sources = std::set<std::pair<std::string, uint32_t>>;
using Adder_scopes = std::map<std::pair<std::string, uint64_t>, std::string>;

Adder_scopes find_adder_scopes(hhds::Graph& placed, const Adder_sources& sources) {
  Adder_scopes scopes;
  std::map<uint64_t, std::string> labels;
  for (auto node : placed.body().nodes()) {
    const auto source = node.attr(hhds::attrs::srcid);
    if (!source.has() || !source.get()) {
      continue;
    }
    auto [label, added] = labels.try_emplace(source.get());
    if (added) {
      const auto span = placed.source_locator().resolve_spans(static_cast<hhds::SourceId>(source.get())).primary;
      if (span.start_line && sources.contains({span.file, *span.start_line})) {
        label->second = std::format("{}:{}", fs::path(span.file).filename().string(), *span.start_line);
      }
    }
    if (!label->second.empty()) {
      const auto block = livehd::graph_util::Placement_block::text(node);
      if (!block.empty()) {
        scopes.try_emplace({std::string(block), source.get()}, label->second);
      }
    }
  }
  return scopes;
}

using Native_ranker = livehd::timing::fast::Physical_ranker;
livehd::placement::gui::Adder_view make_adder_view(const livehd::placement::Result& placed, const livehd::placement::Timing_feedback& timing,
                                                   const livehd::placement::Options& options, Native_ranker& ranker, const livehd::placement::gui::Scene* scene,
                                                   const char* phase) {
  auto view = physical_gui_view(placed.floorplan, options.technology().lef, scene, phase);
  view.model = "placement_rc";
  if (timing.wns) {
    view.stats.has_timing = true;
    view.stats.wns_ps = *timing.wns * timing.time_unit_ps;
    view.stats.tns_ps = timing.tns ? *timing.tns * timing.time_unit_ps : std::nan("");
    view.endpoints = livehd::timing::fast::setup_summary_json(*ranker.engine(), *ranker.bound());
  }
  rapidjson::Document report;
  report.Parse(placed.qor.c_str());
  if (report.IsObject() && report.HasMember("hpwl_um") && report["hpwl_um"].IsNumber()) {
    view.stats.hpwl_um = report["hpwl_um"].GetDouble();
  }
  return view;
}

struct Adder_trials {
  std::string provider;
  using Trial = livehd::placement::gui::Adder_trial;
  livehd::placement::Options options;
  std::unique_ptr<Native_ranker> ranker;
  std::shared_ptr<const livehd::placement::gui::Scene> initial_scene;
  std::vector<std::pair<std::string, uint64_t>> scopes;
  std::unique_ptr<hhds::GraphLibrary> baseline_owner;
  livehd::placement::Result baseline;
  std::optional<livehd::placement::Repair_result> candidate;
  std::optional<livehd::placement::Timing_feedback> baseline_timing;
  std::optional<livehd::placement::gui::Adder_view> baseline_view;
  std::string net_directory, net_top, candidate_path;
  bool propagated_clock = false;

  livehd::placement::Timing_feedback evaluate(const livehd::placement::Result& placed) {
    const auto controls = propagated_clock ? livehd::placement::Prects_networks{}
                                           : livehd::placement::prects_networks(options.technology().lef, placed.floorplan, placed.prects);
    return livehd::placement::prects_data_timing(ranker->evaluate(placed.graph, placed.parasitics, controls.timing_cuts), controls);
  }

  Trial run(std::string_view action, const std::string& scope, const std::string& adder) {
    if (action == "adder_discard") {
      candidate.reset();
      return {};
    }
    if (action == "adder_apply") {
      auto& accepted = candidate->placed;
      accepted.graph->get_io()->get_library()->save(candidate_path + "/net");
      auto committed = std::format(R"({{"def":{},"net":{},"stage":"placement"}})", livehd::synth_attr::quote(candidate_path + "/out.def"),
                                   livehd::synth_attr::quote(candidate_path + "/net"));
      if (const auto error = livehd::file_utils::write_file_atomic(options.output_dir + "/accepted_adder.json", committed)) {
        throw std::runtime_error("could not record accepted adder: " + error.message());
      }
      baseline = std::move(accepted);
      baseline_owner = std::move(candidate->libraries.back());
      baseline_timing.reset();
      baseline_view.reset();
      candidate.reset();
      Trial reply;
      reply.artifact = candidate_path;
      return reply;
    }
    size_t index = 0;
    const auto [end, parse_error] = std::from_chars(scope.data(), scope.data() + scope.size(), index);
    if (parse_error != std::errc{} || end != scope.data() + scope.size() || index >= scopes.size()) {
      throw std::runtime_error("Unknown adder occurrence");
    }
    if (!baseline.graph) {
      baseline_owner = std::make_unique<hhds::GraphLibrary>();
      baseline_owner->load(net_directory);
      const auto io = baseline_owner->find_io(net_top);
      baseline.graph = io ? io->get_graph() : nullptr;
      if (!baseline.graph) {
        throw std::runtime_error("The accepted mapped netlist is unavailable");
      }
    }
    const auto start = std::chrono::steady_clock::now();
    if (!baseline_timing) {
      baseline_timing = evaluate(baseline);
      baseline_view = make_adder_view(baseline, *baseline_timing, options, *ranker, initial_scene.get(), "adder A");
    }
    auto settings = options;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    settings.output_dir += "/adder_trials/" + std::to_string(stamp);
    fs::create_directories(settings.output_dir);
    livehd::placement::Color_request request;
    request.goal = livehd::placement::Color_request::Goal::preview;
    request.occurrence = scopes[index].first;
    request.source_id = scopes[index].second;
    request.adder = adder;
    request.max_colors = 1;
    request.serial = static_cast<unsigned>(stamp);
    const std::vector<std::pair<std::string, livehd::synth::Cone_provider>> providers{
        {provider, [this](const auto& logic, const auto& boundary, const auto& library) { return livehd::synth::map_cone(provider, logic, boundary, library); }}
    };
    auto result = livehd::placement::resynthesize_colors(
        baseline, settings, [this](const auto& state) { return evaluate(state); }, providers, request, baseline_timing);
    rapidjson::Document report;
    report.Parse(result.report.c_str());
    const auto* trial = report.IsObject() && report.HasMember("trials") && !report["trials"].Empty() ? &report["trials"][0] : nullptr;
    if (result.colors.empty() || !result.timing) {
      throw std::runtime_error(trial && trial->HasMember("reason") && (*trial)["reason"].IsString()
                                   ? (*trial)["reason"].GetString()
                                   : "No replaceable color cells were found for this operation");
    }
    Trial reply;
    reply.a = *baseline_view;
    reply.b = make_adder_view(result.placed, *result.timing, options, *ranker, initial_scene.get(), "adder B");
    const auto metric = [](const auto& view) {
      rapidjson::Document evidence;
      evidence.Parse(view.endpoints.c_str());
      const auto number = [](double v) { return std::isfinite(v) ? std::to_string(v) : std::string("null"); };
      const auto frequency = evidence.IsObject() && evidence.HasMember("frequency_mhz") && evidence["frequency_mhz"].IsNumber()
                                 ? number(evidence["frequency_mhz"].GetDouble())
                                 : "null";
      return std::format(R"({{"wns_ps":{},"tns_ps":{},"hpwl_um":{},"frequency_mhz":{}}})", number(view.stats.has_timing ? view.stats.wns_ps : std::nan("")),
                         number(view.stats.has_timing ? view.stats.tns_ps : std::nan("")), number(view.stats.hpwl_um < 0 ? std::nan("") : view.stats.hpwl_um),
                         frequency);
    };
    const auto seconds = [&](const char* field) { return trial && trial->HasMember(field) && (*trial)[field].IsNumber() ? (*trial)[field].GetDouble() : 0.0; };
    reply.comparison = std::format(R"({{"a":{},"b":{},"wall_s":{},"stages":{{"Cut":{},"Mapping":{},"Proof":{},"Placement":{},"STA":{}}}}})", metric(reply.a),
                                   metric(reply.b), std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), seconds("cut_seconds"),
                                   seconds("map_seconds"), seconds("proof_seconds"), seconds("place_seconds"), seconds("sta_seconds"));
    candidate_path = settings.output_dir;
    candidate = std::move(result);
    return reply;
  }
};

std::string synth_fingerprint(const Options& opts, const Result& res, bool physical_history);

void synth_command_once(Options& opts, Result& res, const std::shared_ptr<livehd::placement::Placement_session>& placement_session, bool placement_area_resume,
                        unsigned legroute_area_restarts_used, livehd::timing::fast::Clock_plan* forecast = nullptr,
                        std::shared_ptr<const livehd::timing::fast::Clock_plan> clock_plan = {},
                        const std::shared_ptr<livehd::placement::Calibration>& area_feedback = {},
                        const std::shared_ptr<livehd::placement::Learn_phase>& learn_phase = {});
}  // namespace

// A cached checkpoint carries the same verdict as the original run.
// The delivered detailed route takes precedence over the GR estimate.
static bool routing_failed(const rapidjson::Value& place, bool require_dr = false) {
  if (!place.IsObject()) {
    return require_dr;
  }
  if (place.HasMember("route") && place["route"].IsObject()) {
    const auto& route = place["route"];
    for (const auto* key : {"open_nets", "unrouted", "findings"}) {
      if (route.HasMember(key) && route[key].IsNumber() && route[key].GetDouble() != 0) {
        return true;
      }
    }
    if (route.HasMember("complete") && route["complete"].IsBool()) {
      return !route["complete"].GetBool();
    }
  }
  if (require_dr) {
    return true;  // A GR-only result cannot certify detailed routing.
  }
  if (place.HasMember("global_route") && place["global_route"].IsObject() && place["global_route"].HasMember("verdict")) {
    return place["global_route"]["verdict"] == "failed";
  }
  // With timing disabled there is no global_route summary. The placement
  // gate still records the real-capacity verdict, even on a zero exit.
  if (place.HasMember("legroute") && place["legroute"].IsObject() && place["legroute"].HasMember("failure")) {
    const auto& verdict = place["legroute"]["failure"];
    return verdict.IsObject() && verdict.HasMember("failed") && verdict["failed"].IsTrue();
  }
  return false;
}

// Rank completed trials at the latest available routing stage. Once setup
// is met, prefer smaller measured area. Without timing use area alone.
struct Placement_trial {
  double point;
  bool complete = true;
  double area = std::numeric_limits<double>::infinity();
  std::optional<double> slack;

  auto rank() const {
    const double score = slack ? std::min(0., *slack) : -std::numeric_limits<double>::infinity();
    return std::tuple{score, -area, point};
  }

  Placement_trial(double p, const Result& result, bool require_dr = false) : point(p), complete(!require_dr) {
    rapidjson::Document qor;
    qor.Parse(result.qor_json.c_str());
    if (!qor.IsObject() || !qor.HasMember("place") || !qor["place"].IsObject()) {
      return;
    }
    const auto& place = qor["place"];
    complete = !routing_failed(place, require_dr);
    if (place.HasMember("die_area_um2") && place["die_area_um2"].IsNumber()) {
      area = place["die_area_um2"].GetDouble();
    }
    for (const auto* stage : {"route", "global_route"}) {
      if (place.HasMember(stage) && place[stage].IsObject() && place[stage].HasMember("wns_ps") && place[stage]["wns_ps"].IsNumber()) {
        slack = place[stage]["wns_ps"].GetDouble();
        return;
      }
    }
  }
};

// Only diagnose a terminal failure. A failed search point can be followed
// by a clean route, and a GR verdict can be superseded by a legal-frame DR.
static void suggest_calibration(const Options& opts) {
  if (synth_set(opts, "place.learn", "auto") != "on") {
    livehd::diag::warn("lhd.synth", "placement-calibration", "unsupported")
        .msg("Placement or routing failed. A learning run may help choose density and pin spacing.")
        .hint(
            "Rerun lhd synth with the same inputs and --workdir W --set synth.place=true "
            "--set synth.place.learn=on --until global_router, then repeat in the same workdir without --until global_router.")
        .emit();
  }
}

[[noreturn]] static void fail_physical(const Options& opts, Lhd_error error) {
  suggest_calibration(opts);
  throw error;
}

// legroute can ask for a larger core (its plan rounds leave routing overflow, or the cells do not legalize, on a
// generated core): the whole command runs again at another utilization (synthesis reuses its ABC cache).
// With a utilization given, each restart lowers it as legroute asks, at most area_restarts times.
// With automatic utilization, bisect the cell density if seeded, otherwise the utilization.
// Routability sets the bounds. Setup slack and measured die area choose the winner among
// passing points. Restore it if it was not the last trial.
static void synth_command_flow(Options& opts, Result& res) {
  const Result start = res;
  const double base_cells = std::stod(synth_set(opts, "place.region.max_cells", "10000"));  // the mesh as asked
  const unsigned limit = unsigned(std::max(0.0, std::stod(synth_set(opts, "place.area_restarts", "12"))));
  // A step restart restores the selected frame and must never run a new bisection.
  auto* active_steps = lhd::steps::current();
  const bool search = truthy(synth_set(opts, "place", "false")) && placement_utilization(opts) <= 0 && !(active_steps && active_steps->restarting());
  // Monotonic area/mesh retries continue the same physical optimizer. The
  // bisection search may shrink the core and intentionally keeps independent solves.
  const auto placement_session
      = !search && truthy(synth_set(opts, "place.legroute", "true")) ? std::make_shared<livehd::placement::Placement_session>() : nullptr;
  bool placement_area_resume = false;
  double lo = search ? std::stod(synth_set(opts, "place.area_search.min", "0.25")) : 0;
  double hi = search ? std::clamp(std::stod(synth_set(opts, "place.area_search.max", "0.99")), lo, .99) : 1;
  double cur = search ? std::clamp(std::stod(synth_set(opts, "place.area_search.start", "0.8")), lo, hi) : 0;
  const bool dense = search && dense_feedback(opts);
  if (dense && std::ranges::none_of(opts.sets, [](const auto& kv) { return kv.first == "synth.place.area_search.max"; })) {
    hi = std::clamp(.8, lo, hi);
    cur = std::min(cur, hi);
  }
  const double given = placement_number(opts, "place.density", search ? "0" : "0.5");
  const double density_cap = placement_number(opts, "place.legalize.bin.max_density", "0.8");
  // A supplied density searches cell space directly. Keep utilization as a ceiling on the entire
  // frame, so the hard macros and halos do not dilute the requested density of the remaining rows.
  const bool seeded = search && given > 0;
  const double utilization_cap = cur;
  if (seeded) {
    if (given > 1 || density_cap <= 0 || density_cap > 1) {
      throw Lhd_error{"usage", "invalid placement density or bin cap", "use a fraction in (0,1]"};
    }
    hi = std::nextafter(density_cap, 0.0);
    lo = std::min({lo, hi, given});
    cur = std::min(given, hi);
  }
  const double initial_density = cur;
  // A failed seed may mean that even the hard macros cannot fit side by side. Grow
  // their share too, as for a fixed-utilization retry, until a legal handoff exists.
  const auto utilization_at = [&](double point) { return seeded ? utilization_cap * std::min(1., point / initial_density) : point; };
  const auto density_at = [&](double point) {
    if (seeded) {
      return point;
    }
    return given > 0 && !search ? std::min(given, point + .05) : placement_search_density(point, density_cap);
  };
  const char* variable = seeded ? "density" : "utilization";
  // the search remembers where it landed (workdir/place_search.txt): the next search starts there, bracketed by
  // a tenth, unless a start is given. An incremental run on the same workdir keeps that core while the design still
  // routes in it: each further point costs a synthesis and a placement, and a core that moves with every edit helps no one
  const auto memo = fs::path(opts.workdir) / "place_search.txt";
  const auto tune = synth_set(opts, "place.tune", "auto");
  const auto learn = synth_set(opts, "place.learn", "auto");
  const bool measure = learn == "on";
  using Calibration = livehd::placement::Calibration;
  std::shared_ptr<Calibration> calibration;
  const auto profile = fs::path(opts.workdir) / "place_calibration.json";
  std::string identity;
  const bool gr_probe = active_steps && active_steps->plan().until == "global_router";
  const bool detailed = truthy(synth_set(opts, "route", "false")) && !gr_probe;
  const double lower = lo, upper = hi;
  unsigned extra = 0;
  const bool can_measure = !opts.workdir.empty() && !opts.workdir_scratch && truthy(synth_set(opts, "place", "false"));
  const bool can_reuse = opts.incremental && can_measure;
  std::shared_ptr<livehd::placement::Learn_phase> learn_phase;
  const bool step_restart = active_steps && active_steps->restarting();
  if (truthy(synth_set(opts, "place", "false"))) {
    const auto color_density = synth_set(opts, "place.learn.color_density", "auto");
    if (color_density != "auto" && color_density != "off" && color_density != "local" && color_density != "replan") {
      throw Lhd_error{"usage", "synth.place.learn.color_density must be auto, off, local or replan", ""};
    }
    const auto trials = placement_number(opts, "place.learn.trials", "4");
    const auto iterations = placement_number(opts, "place.learn.iterations", "200");
    if (trials < 0 || trials == 1 || trials > 4 || trials != std::trunc(trials)) {
      throw Lhd_error{"usage", "synth.place.learn.trials must be 0 or an integer from 2 to 4", ""};
    }
    if (iterations < 1 || iterations > 10000 || iterations != std::trunc(iterations)) {
      throw Lhd_error{"usage", "synth.place.learn.iterations must be an integer from 1 to 10000", ""};
    }
    const auto automatic = [&](std::string_view key) { return std::ranges::none_of(opts.sets, [&](const auto& item) { return item.first == key; }); };
    if (learn != "off" && trials && !opts.gui && synth_set(opts, "place.gui.replay", "").empty() && synth_set(opts, "place.chunk.run", "flow") == "flow"
        && synth_set(opts, "place.macro.seed_method", "auto") == "auto" && synth_set(opts, "place.macro.arrangement_search", "auto") == "auto"
        && !truthy(synth_set(opts, "clock.preview", "false"))) {
      learn_phase = std::make_shared<livehd::placement::Learn_phase>();
      learn_phase->trials = static_cast<unsigned>(trials);
      learn_phase->color_density = color_density;
      learn_phase->iterations = static_cast<int>(iterations);
      learn_phase->automatic_iterations = automatic("synth.place.learn.iterations");
      learn_phase->force = !automatic("synth.place.learn.trials");
      // A restart must repeat the recorded placement, so it takes that run's lesson whatever the reuse mode.
      learn_phase->refresh = measure && !step_restart;
      learn_phase->incremental = can_reuse || step_restart;
      learn_phase->quadratic = automatic("synth.place.quadratic_seed_rounds") && automatic("synth.place.quadratic_seed_macro");
      learn_phase->density_weight = automatic("synth.place.initial_density_weight");
      learn_phase->repeat_seed = automatic("synth.place.gp_seed");
      learn_phase->generators_only = !automatic("synth.place.macro.arrangement_search.candidates");
      if (can_measure) {
        learn_phase->file = (fs::path(opts.workdir) / "place_lessons.json").string();
      }
    }
  }
  // Calibration remains opt-in. The cold budget does not start an area sweep.
  if (!(active_steps && active_steps->restarting()) && (measure || (learn == "auto" && tune != "on" && can_reuse && fs::is_regular_file(profile)))) {
    if (!can_measure) {
      throw Lhd_error{"usage", "synth.place.learn=on needs synth.place=true and a named --workdir", ""};
    }
    const double budget = placement_number(opts, "place.learn.extra", "0");
    if (budget < 0 || budget > 32 || budget != std::trunc(budget)) {
      throw Lhd_error{"usage", "synth.place.learn.extra must be an integer from 0 to 32", ""};
    }
    extra = measure ? static_cast<unsigned>(budget) : 0;
    calibration = std::make_shared<Calibration>();
    calibration->area_limit = placement_number(opts, "place.learn.area_um2", "0");
    if (calibration->area_limit < 0) {
      throw Lhd_error{"usage", "synth.place.learn.area_um2 must be nonnegative", ""};
    }
    identity = synth_fingerprint(opts, res, true);
    if (can_reuse && !identity.empty()) {
      calibration->load(profile, identity);
    }
    if (!measure && !calibration->reused) {
      calibration.reset();
    } else if (search && tune != "on") {
      cur = calibration->seed(lo, hi, detailed).value_or(cur);
    }
    if (!search) {
      cur = placement_utilization(opts);
    }
  }
  // Ordinary macro searches share pressure only within this invocation.
  // A named calibration additionally persists observations across runs.
  auto area_feedback = calibration;
  if (search && !area_feedback) {
    area_feedback = std::make_shared<Calibration>();
  }
  if (search) {
    area_feedback->initial_utilization = utilization_cap;
  }
  bool remembered = false;
  if (!calibration && search && tune == "auto" && !opts.workdir.empty() && fs::exists(memo)
      && std::ranges::none_of(opts.sets, [](const auto& kv) { return kv.first == "synth.place.area_search.start"; })) {
    std::ifstream in(memo);
    std::string key;
    double value = 0, previous = 0, seed = 0;
    while (in >> key >> value) {
      if (key == variable) {
        previous = value;
      } else if (key == "seed") {
        seed = value;
      }
    }
    if (previous > 0 && previous < 1 && seed == given) {
      cur = std::clamp(previous, lo, hi);
      remembered = cur == previous;
      lo = std::max(lo, cur - .1);
      hi = std::min(hi, cur + .1);
      std::fprintf(stderr, "lhd synth: core search starts from the remembered %s %.4f (%s)\n", variable, cur, memo.c_str());
    }
  }
  const double tolerance = std::stod(synth_set(opts, "place.area_search.tolerance", "0.02"));
  std::optional<Placement_trial> winner;
  bool learned_winner = false;
  const auto start_index = opts.sets.size();
  if (search) {
    if (dense || seeded || calibration) {
      // Update trial keys in place so a warm run has the same cache and step identities.
      opts.sets.emplace_back("synth.place.area_search.start", std::format("{:.17g}", seeded ? utilization_cap : cur));
      if (seeded) {
        opts.sets.emplace_back("synth.place.density", std::format("{:.17g}", cur));
        opts.sets.emplace_back("synth.place.utilization", std::format("{:.17g}", utilization_at(cur)));
      }
    }
    opts.sets.emplace_back("synth.place.area_search", "true");
  }
  // The timed phases of a placement that does not finish (an area retry, a core search point) would be dropped by
  // `res = start`: they are carried into every later result, renamed "area_attempt<N>.<phase>", so the wall and CPU
  // of the attempts stay reported (reporting only: nothing reads them back).
  std::vector<std::pair<std::string, double>> carried_phases;
  std::vector<std::pair<size_t, double>> carried_cpu;  // (index in carried_phases, CPU ms)
  unsigned attempts_carried = 0;

  // Change just this trial's size, GP target and region mesh variant.
  const auto set_point = [&](double point, unsigned variant, const char* why) {
    const double u = utilization_at(point);
    {
      const size_t first = std::min(res.phase_ms.size(), start.phase_ms.size() + carried_phases.size());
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
        carried_phases.emplace_back(std::format("area_attempt{}.{}", attempts_carried, res.phase_ms[row].first), res.phase_ms[row].second);
      }
    }
    res = start;
    for (const auto& [i, cpu_ms] : carried_cpu) {
      res.phase_cpu_ms.emplace_back(res.phase_ms.size() + i, cpu_ms);
    }
    res.phase_ms.insert(res.phase_ms.end(), carried_phases.begin(), carried_phases.end());
    const double density = density_at(point);
    const double scale = variant == 1 ? 1.25 : variant == 2 ? .8 : 1.0;
    if ((dense || seeded || calibration) && !variant) {
      // The physical cache key must describe this point, independent of
      // how many failed points preceded it. A warm search starts here.
      // Match the four decimal places persisted in place_search.txt.
      if (seeded) {
        opts.sets[start_index + 1].second = std::format("{:.17g}", density);
        opts.sets[start_index + 2].second = std::format("{:.17g}", u);
      } else {
        opts.sets[start_index].second = std::format("{:.17g}", std::round(u * 10000) / 10000);
      }
    } else {
      opts.sets.emplace_back("synth.place.utilization", std::format("{:.4f}", u));
      // Four decimal places can round a computed target back up to the hard cap.
      opts.sets.emplace_back("synth.place.density", std::format("{:.17g}", density));
      opts.sets.emplace_back("synth.place.region.max_cells", std::format("{}", std::lround(base_cells * scale)));
      opts.sets.emplace_back("synth.place.mesh_variant", std::format("{}", variant));
    }
    std::fprintf(stderr, "lhd synth: %s: synth.place.utilization=%.4f density=%.17g region.max_cells=%ld (mesh variant %u)\n", why, u, density,
                 std::lround(base_cells * scale), variant);
  };
  // routing growths already taken: each restart rebuilds the placement options, so the count of core growths the
  // plan's leftover overflow asked for (capped by synth.place.legroute.area_restarts) is carried here
  unsigned legroute_area_restarts_used = 0;
  const auto point = [&](const Placement_trial& trial) { return Calibration::Point{trial.point, detailed, trial.complete, trial.area, trial.slack}; };
  const bool automatic_pins = calibration && search && synth_set(opts, "place.fp.pin_adjust", "").empty()
                              && synth_set(opts, "place.macro.pin_adjust", "").empty() && synth_set(opts, "place.floorplan", "").empty();
  const auto record = [&](const std::optional<Placement_trial>& trial) {
    if (area_feedback && !winner && (!trial || !trial->complete) && area_feedback->measured) {
      // Freeze the advice after the first success so the winner can be restored.
      area_feedback->prior = area_feedback->observed;
      area_feedback->escapes = area_feedback->stressed;
    }
    if (!calibration) {
      return;
    }
    calibration->history.push_back(trial ? point(*trial) : Calibration::Point{cur, detailed, false, 0, {}});
    calibration->history.back().tight = calibration->tight();
    if (automatic_pins && !winner && trial && !trial->complete && calibration->port_limited()) {
      calibration->planned_pins = true;
    }
    if (calibration->reused) {
      res.recipe_steps.emplace_back("pass.place.learn.loaded");
    }
    if (measure) {
      calibration->save(profile, identity);
      res.outputs.push_back(profile.string());
    }
  };
  const auto run_attempt = [&](unsigned growths) {
    if (area_feedback) {
      area_feedback->begin();
    }
    if (!truthy(synth_set(opts, "backsynth.clock_feedback", "false"))) {
      synth_command_once(opts, res, placement_session, placement_area_resume, growths, nullptr, {}, area_feedback, learn_phase);
      return;
    }
    if (opts.workdir.empty() || lhd::steps::current()) {
      throw Lhd_error{"usage", "BSYN clock feedback requires a named workdir and a full invocation without step replay", ""};
    }
    // A core growth invalidates both the predicted RC and placement. Never
    // resume either placement on a different binding or share its routes.
    auto plan = std::make_shared<livehd::timing::fast::Clock_plan>();
    std::string pilot_bsyn;
    {
      Phase_timer phase(res, "pass.bsyn.clock_plan");
      Options pilot = opts;
      pilot.workdir = (fs::path(opts.workdir) / "clock_plan").string();
      // Adaptive BSYN replay can continue optimizing the seed on a
      // second invocation. Keep the forecast at the same effort every
      // time. The actual search still uses the requested replay policy.
      pilot.sets.emplace_back("synth.backsynth.replay", "off");
      pilot.emits.clear();
      pilot.emit_dirs.clear();
      Result stage = start;
      synth_command_once(pilot, stage, nullptr, false, growths, plan.get());
      pilot_bsyn = std::move(stage.qor_json);
      if (plan->sinks.empty()) {
        throw Lhd_error{"unsupported", "PCRS could not produce a clock prediction before routing", ""};
      }
    }
    synth_command_once(opts, res, nullptr, false, growths, nullptr, std::move(plan), area_feedback, learn_phase);
    // The pilot is a second BSYN search, even when the final placement
    // hits its cache. Keep its counters separate from the selected map.
    if (!pilot_bsyn.empty() && !res.qor_json.empty()) {
      res.qor_json.pop_back();
      res.qor_json += R"(,"clock_pilot_bsyn":)" + pilot_bsyn + "}";
    }
  };
  for (unsigned restarts = 0;; ++restarts) {
    std::optional<Placement_trial> attempt;
    const bool can_learn = learn_phase && !learn_phase->started;
    try {
      run_attempt(legroute_area_restarts_used);
      if (!search && !calibration) {
        return;
      }
      attempt.emplace(cur, res, calibration && detailed);
      const bool used_plan = calibration && calibration->planned_pins;
      record(attempt);
      // Retain the same frame target once when DR blamed boundary access.
      // This consumes a normal retry. A later failure resumes area search.
      if (automatic_pins && !used_plan && calibration->planned_pins && restarts + 1 < limit) {
        if (active_steps) {
          active_steps->set_attempt(restarts + 1);
        }
        set_point(cur, 0, "calibration retry with planned pins");
        continue;
      }
      if (!search) {
        if (gr_probe) {
          active_steps->stop_after("global_router");
        }
        return;
      }
      if (!attempt->complete) {
        hi = std::min(hi, cur);
      }
    } catch (const livehd::placement::Placement_area_restart& restart) {
      if (auto* steps = lhd::steps::current()) {
        if (steps->restarting()) {  // the restarted step asked for an earlier one (a larger core re-places)
          throw Lhd_error{"step_retry", std::format("the restarted flow asked for an area retry (utilization {:.4f})", restart.utilization),
                          "an area retry re-runs placement: rerun the full flow (fp_plan.frame cannot restart yet)"};
        }
        steps->set_attempt(restarts + 1);
      }
      record(std::nullopt);
      if (!search) {  // the utilization legroute asks for
        if (restarts >= limit) {
          fail_physical(opts, {"unsupported", std::format("not routable: legroute asked for a larger core after {} restarts", restarts),
                               "lower synth.place.utilization, raise synth.place.area_restarts or relax the timing target"});
        }
        if (placement_session) {
          std::fprintf(stderr,
                       "lhd synth: area retry %u retains placement session: cold_starts=%u spent_iterations=%llu "
                       "selected_iteration=%d\n",
                       restarts + 1, placement_session->cold_starts(), placement_session->spent_iterations(), placement_session->iteration());
          if (!opts.workdir.empty()) {
            placement_session->write((fs::path(opts.workdir) / std::format("placement_area_retry{}.json", restarts + 1)).string());
          }
        }
        placement_area_resume = true;
        if (restart.routing) {
          ++legroute_area_restarts_used;
        }
        cur = restart.utilization;
        set_point(cur, restart.mesh_variant, "restarting for routability");
        continue;
      }
      if (restart.mesh_variant > 0 && restarts + 1 < limit) {  // the same point with another region mesh
        set_point(cur, restart.mesh_variant, "the same point with another region mesh");
        continue;
      }
      hi = std::min(hi, cur);  // a failed point
    }
    const bool ok = attempt && attempt->complete;
    std::string wns = "n/a";
    if (ok) {
      lo = std::max(lo, cur);
      const auto& trial = *attempt;
      if (trial.slack) {
        wns = std::format("{:.2f}", *trial.slack);
      }
      if (!winner || (calibration ? calibration->prefer(point(trial), point(*winner)) : trial.rank() > winner->rank())) {
        winner = trial;
        learned_winner = can_learn && learn_phase->started;
      }
    }
    std::fprintf(stderr, "lhd synth: core search: %s %.4f %s; WNS %s ps, routable up to %.4f, upper bound %.4f\n", variable, cur,
                 ok ? "routable" : "not routable", wns.c_str(), winner ? lo : 0., hi);
    // A macro handoff fixes poses for one trial, not the next generated
    // frame. Give a failed warm start the entire allowed range again.
    if (!winner && !ok && remembered) {
      lo = lower;
      remembered = false;
    }
    // Try the lower bound itself before declaring the range infeasible.
    // A midpoint-only search can stop just above a routable minimum.
    std::optional<double> probe;
    if (calibration && winner && extra && restarts + 1 < limit) {
      probe = calibration->neighbor(winner->point, lower, upper, tolerance, detailed);
      --extra;
    }
    const bool stop = !winner       ? hi <= lo + 1e-6
                      : calibration ? !probe
                                    : res.macro_handoff || (ok && !restarts && remembered && opts.incremental) || hi - lo <= tolerance;
    if (stop || restarts + 1 >= limit) {
      if (!winner) {
        fail_physical(opts, {"unsupported", std::format("not routable: no {} between {:.3f} and {:.3f} routes within {} placements", variable, lo, hi, limit),
                             "lower synth.place.area_search.min, raise synth.place.area_restarts or relax the timing target"});
      }
      if (!ok || cur != winner->point) {
        if (auto* steps = lhd::steps::current(); attempt && steps) {
          steps->set_attempt(restarts + 1);
        }
        cur = winner->point;
        set_point(cur, 0, "core search: restore best routed point");
        if (learned_winner) {
          learn_phase->restore = true;
          learn_phase->started = false;
          learn_phase->pending = false;
        }
        try {
          run_attempt(0);
        } catch (const livehd::placement::Placement_area_restart& restart) {
          // The replay can produce a different mapping. Its request for more
          // space is a failed physical result, even though search is over.
          record(std::nullopt);
          fail_physical(opts, {"unroutable", std::format("the restored placement requires a larger core (requested utilization {:.4f})",
                                                        restart.utilization),
                               "inspect the final placement report or lower synth.place.utilization"});
        }
        const Placement_trial restored(cur, res, calibration && detailed);
        record(restored);
        if (!restored.complete) {
          fail_physical(opts, {"unroutable", "the restored placement failed detailed routing", "inspect the final routing findings"});
        }
      }
      if (tune != "off" && !opts.workdir.empty()) {
        std::ofstream out(memo);
        out << "utilization " << std::format("{:.4f}", utilization_at(winner->point)) << "\ndensity " << std::format("{:.17g}", density_at(winner->point))
            << '\n';
        if (seeded) {
          out << "seed " << std::format("{:.17g}", given) << '\n';
        }
      }
      if (auto* steps = lhd::steps::current(); (dense || calibration) && steps && steps->plan().until == "global_router") {
        steps->stop_after("global_router");
      }
      return;
    }
    if (auto* steps = lhd::steps::current(); attempt && steps) {
      steps->set_attempt(restarts + 1);
    }
    const bool replan = res.macro_handoff && !winner;
    cur = probe.value_or(!winner && hi - lo <= tolerance ? lo : std::midpoint(lo, hi));
    if (replan) {
      area_feedback->replanning = true;
      std::fprintf(stderr, "lhd synth: replanning generated macros at %s %.4f with %zu measured colors\n", variable, cur, area_feedback->prior.size());
    }
    set_point(cur, 0, probe ? "calibration neighbor" : ok ? "core search: denser" : "core search: sparser");
  }
}

// ---- flow steps (lhd/flow_steps.hpp) ------------
namespace {
bool spef_output_key(std::string_view k) {
  return k == "synth.map.spef" || k == "synth.place.spef" || k == "synth.gr.spef" || k == "synth.dr.spef";
}

// The run's effective options for the step manifests: every given key (last value wins), minus a synth.* value equal to
// its registered default, with the content hash of a file an option names; the sources, -- flags, lg: inputs and top
// are options of the first step.
lhd::steps::Option_list steps_effective_options(const Options& opts) {
  std::map<std::string, std::string> given;
  for (const auto& [k, v] : opts.sets) {
    given[k] = v;
  }
  // Changing a prerequisite can change placement and even the mapped clock nets. Record
  // those effective options so a restart cannot silently reuse the earlier netlist or frame.
  if (truthy(synth_set(opts, "route", "false"))) {
    given["synth.place.virtual_buffers.after_gr"] = synth_set(opts, "place.virtual_buffers.after_gr", "auto");
  }
  // Persist the provider even when omitted. Old implicit ABC manifests must not match a native run.
  const auto mapper = synth_set(opts, "mapper", kDefaultSynthMapper);
  given["synth.mapper"] = mapper;
  if (mapper == "bsyn") {
    // bsyn changes these defaults: record them, so an explicit search=off differs from the implicit upstream search.
    given.try_emplace("synth.backsynth.search", default_backsearch(opts));
    // lhd.incremental is nonsemantic. A cold restart must still match the entry checkpoint.
    auto keyed = opts;
    keyed.incremental = true;
    given["synth.backsynth.replay"] = synth_set(keyed, "backsynth.replay", "auto");
    // Only the implicit seed admits a native challenger. Keep it distinct from a pinned balanced seed on restart.
    given.try_emplace("synth.backsynth.seed", std::format("auto:{}", kDefaultBsynSeed));
    given.try_emplace("pass.bsyn.topology", livehd::synth::kDefaultBsynTopology);
    // Record what auto means here: a netlist with built trees is not the start of a placement that plans them.
    if (auto& trees = given.try_emplace("synth.backsynth.virtual_buffers", kDefaultBsynVirtualBuffers).first->second; trees == "auto") {
      trees = truthy(synth_set(opts, "place", "false")) ? "true" : "false";
    }
    given.try_emplace("synth.backsynth.cone_target", kDefaultBsynConeTarget);
    given.try_emplace("synth.backsynth.critical_band_percent", kDefaultBsynCriticalBandPercent);
  }
  given["synth.fanout.clock_max"] = synth_set(opts, "fanout.clock_max", kDefaultFanoutClockMax);
  given["synth.clock.icg_fanout"] = synth_set(opts, "clock.icg_fanout", "auto");
  given["synth.clock.icg_input_min"] = synth_set(opts, "clock.icg_input_min", "off");
  lhd::steps::Option_list out;
  for (const auto& [k, v] : given) {
    if (k.starts_with("synth.")) {
      const auto flag = std::string_view(k).substr(6);
      const auto it = std::ranges::find_if(kSynthSetOptions, [&](const auto& o) { return o.name == flag; });
      // Keep mapper-specific defaults in the manifest, including across a change to a BSYN default.
      // An explicit 0.5 seeds automatic placement, while an omitted target follows utilization.
      if (flag != "place.density" && flag != "place.learn.trials" && flag != "place.learn.iterations" && flag != "place.gp_seed"
          && flag != "place.initial_density_weight" && flag != "place.quadratic_seed_rounds" && flag != "place.quadratic_seed_macro"
          && flag != "place.macro.arrangement_search.candidates" && flag != "mapper" && flag != "backsynth.virtual_buffers" && flag != "backsynth.cone_target" && flag != "backsynth.critical_band_percent"
          && it != std::end(kSynthSetOptions) && it->default_value == v) {
        continue;
      }
    }
    // SPEFs emitted by this run can already exist on restart. Keep the
    // requested path in the key, without treating its contents as an input.
    if (spef_output_key(k)) {
      out.emplace_back(k, v);
      continue;
    }
    std::error_code ec;
    auto value = v;
    for (const auto item : absl::StrSplit(v, ',')) {  // a list names one input per item
      const std::string path{absl::StripAsciiWhitespace(item)};
      if (!path.empty() && fs::is_regular_file(path, ec)) {
        value += "#" + lhd::steps::hex(lhd::steps::hash_path(path));
      }
    }
    out.emplace_back(k, std::move(value));
  }
  std::string sources;
  for (const auto& f : opts.files) {
    std::error_code ec;
    sources += f + (fs::is_regular_file(f, ec) ? "#" + lhd::steps::hex(lhd::steps::hash_path(f)) : std::string{}) + "\n";
  }
  for (const auto& in : opts.ins) {
    sources += in.kind + ":" + in.path + "\n";
  }
  out.emplace_back("@sources", sources);
  out.emplace_back("@raw_args", absl::StrJoin(opts.raw_args, " "));
  out.emplace_back("@top", opts.top);
  return out;
}

// The kernel's Result as the flow has built it so far (what a restart puts back before running the next step). Phase
// times are statistics; they come back so the restarted result reports every phase once, in order.
std::string steps_result_snapshot(const Result& res) {
  rapidjson::StringBuffer sb;
  rapidjson::Writer<rapidjson::StringBuffer> w(sb);
  const auto strings = [&](const char* key, const std::vector<std::string>& v) {
    w.Key(key);
    w.StartArray();
    for (const auto& s : v) {
      w.String(s.c_str());
    }
    w.EndArray();
  };
  w.StartObject();
  strings("inputs", res.inputs);
  strings("outputs", res.outputs);
  strings("recipe_steps", res.recipe_steps);
  w.Key("phase_ms");
  w.StartArray();
  for (const auto& [name, ms] : res.phase_ms) {
    w.StartArray();
    w.String(name.c_str());
    w.Double(ms);
    w.EndArray();
  }
  w.EndArray();
  w.Key("phase_cpu_ms");
  w.StartArray();
  for (const auto& [row, ms] : res.phase_cpu_ms) {
    w.StartArray();
    w.Uint64(row);
    w.Double(ms);
    w.EndArray();
  }
  w.EndArray();
  const auto& c = res.compile_cache;
  w.Key("compile_cache");
  w.StartArray();
  w.Bool(c.present);
  w.Bool(c.enabled);
  w.Uint64(c.hits);
  w.Uint64(c.misses);
  w.Double(c.redone_ms);
  w.Uint64(c.store_failed);
  w.Uint64(c.refused);
  w.EndArray();
  w.Key("category");  // the open flow category (flow_trace.hpp): a restart resumes in it
  w.String(livehd::placement::flow_trace::current().c_str());
  w.EndObject();
  return {sb.GetString(), sb.GetSize()};
}

void steps_restore_result(Result& res, const rapidjson::Value& v) {
  const auto strings = [&](const char* key, std::vector<std::string>& out) {
    out.clear();
    for (const auto& s : v[key].GetArray()) {
      out.emplace_back(s.GetString());
    }
  };
  strings("inputs", res.inputs);
  strings("outputs", res.outputs);
  strings("recipe_steps", res.recipe_steps);
  res.phase_ms.clear();
  for (const auto& row : v["phase_ms"].GetArray()) {
    res.phase_ms.emplace_back(row[0].GetString(), row[1].GetDouble());
  }
  res.phase_cpu_ms.clear();
  for (const auto& row : v["phase_cpu_ms"].GetArray()) {
    res.phase_cpu_ms.emplace_back(static_cast<size_t>(row[0].GetUint64()), row[1].GetDouble());
  }
  const auto& c = v["compile_cache"];
  res.compile_cache = {c[0].GetBool(), c[1].GetBool(), c[2].GetUint64(), c[3].GetUint64(), c[4].GetDouble(), c[5].GetUint64(), c[6].GetUint64()};
  if (v.HasMember("category") && v["category"].IsString()) {
    livehd::placement::flow_trace::resume(v["category"].GetString());
  }
}

// The clock/reset role tables placement carries (prects): role metadata by pin and port name, the flow's own state at
// the step boundary (pass.pcrs publishes its drivers into it), small next to the graph.
void steps_write_prects(rapidjson::Writer<rapidjson::StringBuffer>& w, const livehd::placement::Prects_library& p) {
  const auto set = [&](const char* key, const auto& s) {
    w.Key(key);
    w.StartArray();
    for (const auto& v : s) {
      w.String(std::format("{}", v).c_str());
    }
    w.EndArray();
  };
  const auto map = [&](const char* key, const std::map<std::string, std::set<std::string>>& m) {
    w.Key(key);
    w.StartArray();
    for (const auto& [k, v] : m) {
      w.StartArray();
      w.String(k.c_str());
      w.StartArray();
      for (const auto& s : v) {
        w.String(s.c_str());
      }
      w.EndArray();
      w.EndArray();
    }
    w.EndArray();
  };
  w.StartObject();
  map("controls", p.controls);
  map("clocks", p.clocks);
  map("resets", p.resets);
  w.Key("links");
  w.StartArray();
  for (const auto& [k, v] : p.links) {
    w.StartArray();
    w.String(k.c_str());
    w.StartArray();
    for (const auto& [a, b] : v) {
      w.String(a.c_str());
      w.String(b.c_str());
    }
    w.EndArray();
    w.EndArray();
  }
  w.EndArray();
  set("ports", p.ports);
  set("pins", p.pins);
  set("clock_ports", p.clock_ports);
  set("clock_pins", p.clock_pins);
  set("reset_ports", p.reset_ports);
  set("reset_pins", p.reset_pins);
  set("published_clock_drivers", p.published_clock_drivers);
  w.Key("override_controls");
  w.Bool(p.override_controls);
  w.Key("reset_is_data");
  w.Bool(p.reset_is_data);
  w.EndObject();
}

livehd::placement::Prects_library steps_read_prects(const rapidjson::Value& v) {
  livehd::placement::Prects_library p;
  const auto set = [&](const char* key, auto& out) {
    for (const auto& s : v[key].GetArray()) {
      out.insert(std::string(s.GetString()));
    }
  };
  const auto map = [&](const char* key, std::map<std::string, std::set<std::string>>& out) {
    for (const auto& kv : v[key].GetArray()) {
      auto& dst = out[kv[0].GetString()];
      for (const auto& s : kv[1].GetArray()) {
        dst.insert(s.GetString());
      }
    }
  };
  map("controls", p.controls);
  map("clocks", p.clocks);
  map("resets", p.resets);
  for (const auto& kv : v["links"].GetArray()) {
    auto& dst = p.links[kv[0].GetString()];
    const auto& a = kv[1].GetArray();
    for (rapidjson::SizeType i = 0; i + 1 < a.Size(); i += 2) {
      dst.emplace_back(a[i].GetString(), a[i + 1].GetString());
    }
  }
  set("ports", p.ports);
  set("pins", p.pins);
  set("clock_ports", p.clock_ports);
  set("clock_pins", p.clock_pins);
  set("reset_ports", p.reset_ports);
  set("reset_pins", p.reset_pins);
  set("published_clock_drivers", p.published_clock_drivers);
  p.override_controls = v["override_controls"].GetBool();
  p.reset_is_data = v["reset_is_data"].GetBool();
  return p;
}

// The pin locations of a placed frame, as the flow keeps them: every terminal, and every signal pin of a component at
// its LEF offset (the state is not stored: it follows from the frame and the LEF).
livehd::physical::Pin_locations steps_pin_locations(const livehd::physical::Floorplan& fp, const livehd::physical::Technology& lef) {
  livehd::physical::Pin_locations out;
  for (const auto& t : fp.terminals) {
    out[t.name] = {t.x, t.y};
  }
  for (const auto& c : fp.components) {
    const auto m = lef.macros.find(c.macro);
    if (m == lef.macros.end()) {
      continue;
    }
    for (const auto& [name, p] : m->second.pins) {
      if (p.use == "POWER" || p.use == "GROUND") {
        continue;
      }
      const auto [x, y] = livehd::placement::placement_pin_offset(m->second, name, c.place.orientation, fp.dbu);
      out[livehd::physical::connection_label({c.name, name})] = {c.place.x + x, c.place.y + y};
    }
  }
  return out;
}

// The opts.sets an area retry appended (synth_command_flow set_point): a restart past fp_plan.frame re-applies them, so the
// placement options it rebuilds are the ones the recorded attempt ran with.
constexpr std::string_view kStepsAreaKeys[] = {"synth.place.utilization", "synth.place.density", "synth.place.region.max_cells", "synth.place.mesh_variant"};
void steps_apply_area_sets(Options& opts, const fs::path& entry_dir) {
  const auto text = livehd::file_utils::read_file((entry_dir / "state.json").string());
  if (!text) {
    return;
  }
  rapidjson::Document s;
  s.Parse(text->c_str());
  if (s.HasParseError() || !s.IsObject() || !s.HasMember("area_sets") || !s["area_sets"].IsArray()) {
    return;
  }
  for (const auto& kv : s["area_sets"].GetArray()) {
    opts.sets.emplace_back(kv[0].GetString(), kv[1].GetString());
  }
}
// What a route-group entry adds to the placed state: the route Outcome (from detail_router.timing on) and the routed RC
// with its counters (from detail_router.post_size on). `from` is the --from ordinal of a route-group restart (0: none).
struct Steps_route_state {
  uint16_t from = 0;
  livehd::routing::Outcome outcome;
  fs::path routed_def;  // the entry's copy of route/routed.def as detail_router.route wrote it
  bool routed_rc = false;
  int64_t rc_routed = 0, rc_kept = 0, rc_unrouted = 0, rc_loops = 0;
  std::map<std::string, int64_t> rc_fallback;
};

// Name-keyed placement maps in a step entry (net weights, virtual buffer trees) are stored dense, in the order of the
// entry's RC nets (rc.json restores that order exactly): a value per net position, never the names. A key that drives
// no RC net (a net a later edit removed) goes to a short side list, which the state counts.
// A digest of a timing feedback (WNS/TNS and every pin's times): the prior timing a restart recomputes must be the one
// the uninterrupted flow handed over, or the restart says it is not exact.
std::string steps_timing_digest(const livehd::timing::Feedback& fb) {
  uint64_t h = 1021;
  const auto mix = [&](const std::optional<double>& v) {
    const double x = v.value_or(std::numeric_limits<double>::quiet_NaN());
    h = lhd::steps::hash_bytes(std::string_view(reinterpret_cast<const char*>(&x), sizeof(x)), h);
  };
  mix(fb.wns);
  mix(fb.tns);
  mix(fb.hold_wns);
  fb.for_each_pin([&](const std::string& label, const livehd::timing::Feedback::Pin& p) {
    h = lhd::steps::hash_bytes(label, h);
    mix(p.arrival);
    mix(p.required);
    mix(p.slew);
    mix(p.slack);
    mix(p.hold_slack);
  });
  return lhd::steps::hex(h);
}

// The growth budget (shared by every placement of the run, the timing seed's included): its baseline, taken from the
// mapped netlist before IO resynthesis remaps it (the restored netlist would give another one), and what the
// placements so far changed in it.
void steps_write_growth(rapidjson::Writer<rapidjson::StringBuffer>& w, const livehd::placement::Options& o) {
  if (!o.growth_budget) {
    return;
  }
  const auto& b = o.growth_budget->baseline;
  w.Key("growth_baseline");
  w.StartArray();
  w.Uint64(b.cells);
  w.Double(b.area_um2);
  w.Uint64(b.tree_cells);
  w.Double(b.tree_um2);
  w.Uint64(b.constant_cells);
  w.Double(b.constant_um2);
  const auto& g = *o.growth_budget;
  w.Double(g.fraction);
  w.Double(g.sizing_share);
  w.Double(g.electrical_fraction);
  w.Bool(g.electrical);
  w.Uint64(g.rejected);
  w.Double(g.tree_master_um2);
  w.Double(b.macro_um2);
  w.EndArray();
}

void steps_read_growth(const rapidjson::Value& s, livehd::placement::Options& o) {
  if (!o.growth_budget || !s.HasMember("growth_baseline")) {
    return;
  }
  const auto& a = s["growth_baseline"];
  auto& g = *o.growth_budget;
  g.baseline = {.cells = a[0].GetUint64(),
                .area_um2 = a[1].GetDouble(),
                .tree_cells = a[2].GetUint64(),
                .tree_um2 = a[3].GetDouble(),
                .constant_cells = a[4].GetUint64(),
                .constant_um2 = a[5].GetDouble(),
                .macro_um2 = a.Size() > 12 ? a[12].GetDouble() : 0};  // not in the entries of older binaries
  g.fraction = a[6].GetDouble();
  g.sizing_share = a[7].GetDouble();
  g.electrical_fraction = a[8].GetDouble();
  g.electrical = a[9].GetBool();
  g.rejected = a[10].GetUint64();
  g.tree_master_um2 = a[11].GetDouble();
}

// What pass.pcrs built in the last placement (Result::pcrs_stats: which cells serve which reset domain; the timing rounds
// retarget the tree depths from it). Cells are stored as their position in the entry's frame components (frame.def
// restores that order), a name only for a cell the frame does not hold.
void steps_write_pcrs(rapidjson::Writer<rapidjson::StringBuffer>& w, const livehd::pcrs::Stats& s, const livehd::physical::Floorplan& fp) {
  std::unordered_map<std::string, size_t> index;  // transient: the encoding's lookup, never stored
  for (size_t i = 0; i < fp.components.size(); ++i) {
    index.emplace(fp.components[i].name.str(), i);
  }
  const auto cell = [&](const std::string& name) {
    if (const auto it = index.find(name); it != index.end()) {
      w.Uint64(it->second);
    } else {
      w.String(name.c_str());
    }
  };
  w.StartObject();
  w.Key("counts");
  w.StartArray();
  for (const unsigned v : {s.fanout, s.networks, s.sinks, s.flops, s.buffers, s.removed, s.skipped}) {
    w.Uint(v);
  }
  w.EndArray();
  w.Key("flop_um2");
  w.Double(s.flop_um2);
  w.Key("opaque");
  w.StartArray();
  for (const auto& o : s.opaque) {
    w.StartArray();
    cell(o.name);
    w.String(o.reason.c_str());
    w.Uint(o.loads);
    w.EndArray();
  }
  w.EndArray();
  w.Key("domains");
  w.StartArray();
  for (const auto& d : s.domains) {
    w.StartObject();
    w.Key("name");
    w.String(d.name.c_str());
    w.Key("counts");
    w.StartArray();
    for (const unsigned v : {d.depth, d.sinks, d.flops, d.buffers}) {
      w.Uint(v);
    }
    w.EndArray();
    w.Key("kept");
    w.Bool(d.kept);
    w.Key("cells");
    w.StartArray();
    for (const auto& c : d.cells) {
      cell(c);
    }
    w.EndArray();
    w.Key("flop_pins");  // instance:pin, the instance by position
    w.StartArray();
    for (const auto& label : d.flop_pins) {
      const auto colon = label.rfind(':');
      w.StartArray();
      cell(colon == std::string::npos ? label : label.substr(0, colon));
      w.String(colon == std::string::npos ? "" : label.substr(colon + 1).c_str());
      w.Bool(colon != std::string::npos);
      w.EndArray();
    }
    w.EndArray();
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
}

std::shared_ptr<const livehd::pcrs::Stats> steps_read_pcrs(const rapidjson::Value& v, const livehd::physical::Floorplan& fp) {
  const auto cell = [&](const rapidjson::Value& c) {
    if (c.IsString()) {
      return std::string(c.GetString());
    }
    if (c.GetUint64() >= fp.components.size()) {
      throw Lhd_error{"checkpoint", "pcrs_stats names a cell the entry's frame does not hold", ""};
    }
    return fp.components[c.GetUint64()].name.str();
  };
  auto s = std::make_shared<livehd::pcrs::Stats>();
  const auto& n = v["counts"];
  s->fanout = n[0].GetUint();
  s->networks = n[1].GetUint();
  s->sinks = n[2].GetUint();
  s->flops = n[3].GetUint();
  s->buffers = n[4].GetUint();
  s->removed = n[5].GetUint();
  s->skipped = n[6].GetUint();
  s->flop_um2 = v["flop_um2"].GetDouble();
  for (const auto& o : v["opaque"].GetArray()) {
    s->opaque.push_back({cell(o[0]), o[1].GetString(), o[2].GetUint()});
  }
  for (const auto& d : v["domains"].GetArray()) {
    livehd::pcrs::Domain_stats ds;
    ds.name = d["name"].GetString();
    ds.depth = d["counts"][0].GetUint();
    ds.sinks = d["counts"][1].GetUint();
    ds.flops = d["counts"][2].GetUint();
    ds.buffers = d["counts"][3].GetUint();
    ds.kept = d["kept"].GetBool();
    for (const auto& c : d["cells"].GetArray()) {
      ds.cells.push_back(cell(c));
    }
    for (const auto& p : d["flop_pins"].GetArray()) {
      ds.flop_pins.push_back(p[2].GetBool() ? cell(p[0]) + ":" + p[1].GetString() : cell(p[0]));
    }
    s->domains.push_back(std::move(ds));
  }
  return s;
}

std::unordered_map<std::string, size_t> steps_rc_index(const livehd::physical::Parasitics* rc) {
  std::unordered_map<std::string, size_t> index;  // transient: the encoding's lookup, never stored
  if (rc) {
    for (size_t i = 0; i < rc->nets.size(); ++i) {
      index.emplace(rc->nets[i].driver.str(), i);
    }
  }
  return index;
}

size_t steps_write_weights(const fs::path& dir, const std::string& name, const std::map<std::string, double>& weights, const livehd::physical::Parasitics* rc,
                           std::vector<lhd::steps::File_entry>& files) {
  const auto index = steps_rc_index(rc);
  std::vector<double> dense(rc ? rc->nets.size() : 0, std::numeric_limits<double>::quiet_NaN());
  std::string extra;
  size_t leftovers = 0;
  for (const auto& [label, weight] : weights) {
    if (const auto it = index.find(label); it != index.end() && !std::isnan(weight)) {
      dense[it->second] = weight;
    } else {
      extra += std::format("{}\t{}\n", label, weight);  // the shortest text that reads back as the same number
      ++leftovers;
    }
  }
  const uint64_t count = dense.size();
  std::ofstream out((dir / (name + ".f64")).string(), std::ios::binary);
  out.write(reinterpret_cast<const char*>(&count), sizeof(count));
  out.write(reinterpret_cast<const char*>(dense.data()), static_cast<std::streamsize>(dense.size() * sizeof(double)));
  out.close();
  files.push_back({name + ".f64", false});
  if (leftovers) {
    std::ofstream((dir / (name + ".extra.tsv")).string()) << extra;
    files.push_back({name + ".extra.tsv", false});
  }
  return leftovers;
}

std::map<std::string, double> steps_read_weights(const fs::path& dir, const std::string& name, const livehd::physical::Parasitics* rc) {
  std::map<std::string, double> out;
  std::ifstream in((dir / (name + ".f64")).string(), std::ios::binary);
  uint64_t count = 0;
  in.read(reinterpret_cast<char*>(&count), sizeof(count));
  if (!in || count != (rc ? rc->nets.size() : 0)) {
    throw Lhd_error{"checkpoint", std::format("{}.f64 does not match the entry's RC nets", name), dir.string()};
  }
  std::vector<double> dense(count);
  in.read(reinterpret_cast<char*>(dense.data()), static_cast<std::streamsize>(count * sizeof(double)));
  for (size_t i = 0; i < count; ++i) {
    if (!std::isnan(dense[i])) {
      out.emplace(rc->nets[i].driver.str(), dense[i]);
    }
  }
  std::ifstream extra((dir / (name + ".extra.tsv")).string());
  for (std::string line; std::getline(extra, line);) {
    const auto tab = line.rfind('\t');
    const auto number = line.substr(tab + 1);  // older binaries wrote 1.8p-1, without the 0x that strtod needs
    out[line.substr(0, tab)] = std::strtod((number.find('p') == std::string::npos ? number : "0x" + number).c_str(), nullptr);
  }
  return out;
}

// The pulls that the first placement starts with; an entry of an older binary has none.
std::map<std::string, double> steps_read_pulls(const fs::path& dir) {
  return fs::is_regular_file(dir / "option_pulls.f64") ? steps_read_weights(dir, "option_pulls", nullptr) : std::map<std::string, double>{};
}

// The files later steps read back from disk, as the step saw them: the placement cache (W/place_cache, the last full
// placement: the warm start of the next place() of the same environment) and the placement metadata (place/ and
// place/macro/metadata.json). A restart puts them back, or what the recorded run left would steer the steps it reruns
// differently from the uninterrupted flow.
std::vector<std::pair<fs::path, std::string>> steps_disk_files(const fs::path& cache, const fs::path& root, bool run_start) {
  std::vector<std::pair<fs::path, std::string>> out;
  if (run_start) {  // what the run learns from earlier runs of the workdir: the mapper tuning, the placement memory profile
    out.emplace_back(root.parent_path() / "synth_tune/applied.json", "disk/synth_tune/applied.json");
    out.emplace_back(root.parent_path() / "place_memory.json", "disk/place_memory.json");
  }
  if (!cache.empty()) {
    out.emplace_back(cache / "placement.json", "place_cache/placement.json");
    out.emplace_back(cache / "floorplan.def", "place_cache/floorplan.def");
  }
  out.emplace_back(root / "place/metadata.json", "disk/place/metadata.json");
  out.emplace_back(root / "place/macro/metadata.json", "disk/place/macro/metadata.json");
  return out;
}

void steps_save_place_cache(const fs::path& cache, const fs::path& root, const fs::path& edir, std::vector<lhd::steps::File_entry>& files,
                            bool run_start = false) {
  std::string listed;
  std::error_code ec;
  for (const auto& [path, name] : steps_disk_files(cache, root, run_start)) {
    if (fs::is_regular_file(path)) {
      fs::create_directories((edir / name).parent_path(), ec);
      fs::copy_file(path, edir / name, fs::copy_options::overwrite_existing, ec);
      files.push_back({name, false});
      listed += name + "\n";
    }
  }
  std::ofstream((edir / "disk_files.txt").string()) << listed;
  files.push_back({"disk_files.txt", false});
}

void steps_restore_place_cache(const fs::path& cache, const fs::path& root, const fs::path& edir, bool run_start = false) {
  if (!fs::is_regular_file(edir / "disk_files.txt")) {
    return;
  }
  std::error_code ec;
  for (const auto& [path, name] : steps_disk_files(cache, root, run_start)) {
    fs::remove(path, ec);
    if (fs::is_regular_file(edir / name)) {
      fs::create_directories(path.parent_path(), ec);
      fs::copy_file(edir / name, path, fs::copy_options::overwrite_existing, ec);
    }
  }
}

using Steps_virtual_trees = std::map<std::string, livehd::placement::Options::Virtual_buffer>;
size_t steps_write_trees(const fs::path& dir, const Steps_virtual_trees& trees, const livehd::physical::Parasitics* rc,
                         std::vector<lhd::steps::File_entry>& files) {
  const auto index = steps_rc_index(rc);
  std::string text;
  size_t leftovers = 0;
  for (const auto& [label, tree] : trees) {
    const auto it = index.find(label);
    leftovers += it == index.end();
    text += std::format("{}\t{}\t{}\t{}\n", it == index.end() ? "=" + label : std::format("#{}", it->second), tree.master, tree.loads, tree.buffers);
  }
  std::ofstream((dir / "virtual_trees.tsv").string()) << text;
  files.push_back({"virtual_trees.tsv", false});
  return leftovers;
}

Steps_virtual_trees steps_read_trees(const fs::path& dir, const livehd::physical::Parasitics* rc) {
  Steps_virtual_trees out;
  std::ifstream in((dir / "virtual_trees.tsv").string());
  for (std::string line; std::getline(in, line);) {
    const std::vector<std::string> f = absl::StrSplit(line, '\t');
    if (f.size() != 4 || f[0].empty()) {
      throw Lhd_error{"checkpoint", "malformed virtual_trees.tsv", dir.string()};
    }
    std::string label = f[0].substr(1);
    if (f[0][0] == '#') {
      const auto i = std::stoull(label);
      if (!rc || i >= rc->nets.size()) {
        throw Lhd_error{"checkpoint", "virtual_trees.tsv does not match the entry's RC nets", dir.string()};
      }
      label = rc->nets[i].driver.str();
    }
    out[label] = {f[1], unsigned(std::stoul(f[2])), unsigned(std::stoul(f[3]))};
  }
  return out;
}

// Builds the process's step records from the options (null: lhd.steps=off and no step flag). Validates the plan.
std::unique_ptr<lhd::steps::Workdir_steps> steps_open(const Options& opts) {
  namespace st = lhd::steps;
  st::Run_plan plan;
  plan.list = opts.step_list;
  plan.strict_binary = opts.step_strict_binary;
  const auto canon = [](const std::string& key, const char* flag) -> std::string {
    if (key.empty()) {
      return {};
    }
    const auto* s = st::find(key);
    if (!s && !st::retired_step(key).empty()) {
      throw Lhd_error{"usage", std::format("{}: flow step '{}' was renamed to '{}'", flag, key, st::retired_step(key)), "lhd synth --list-steps names them"};
    }
    if (!s) {
      std::string names;
      for (const auto& d : st::table()) {
        names += std::format("{}{} ({})", names.empty() ? "" : ", ", d.name, d.ordinal);
      }
      throw Lhd_error{"usage", std::format("{}: unknown flow step '{}'", flag, key), "the steps: " + names};
    }
    return std::string(s->name);
  };
  plan.from = canon(opts.step_from, "--from");
  plan.until = canon(opts.step_until, "--until");
  plan.only = !plan.from.empty() && plan.from == plan.until;
  std::string mode_text = "off";
  for (const auto& [k, v] : opts.sets) {
    if (k == "lhd.steps") {
      mode_text = v;
    }
  }
  auto mode = *st::parse_mode(mode_text);
  if (plan.any() && mode == st::Mode::off) {
    mode = st::Mode::light;  // a restart writes the manifests of the steps it runs
  }
  if (mode == st::Mode::off) {
    return nullptr;
  }
  if (opts.workdir.empty() || opts.workdir_scratch) {
    throw Lhd_error{"usage", "flow steps (lhd.steps, --from/--until/--only/--list-steps) need --workdir", "add --workdir W"};
  }
  if (!plan.from.empty()) {
    // A step without its own entry starts at the nearest restart point before it (the steps in between run again);
    // a rerun point (compile, pass.color, pass.abc) is a full run from the start through the caches.
    const auto* point = st::restart_point(plan.from);
    if (!point) {
      throw Lhd_error{"usage", std::format("{} has no entry checkpoint yet: it cannot be restarted", plan.from),
                      "the restartable steps: " + st::restartable_names() + "; run the flow (or --until) instead"};
    }
    if (point->name != plan.from) {
      plan.asked = plan.from;
      plan.from = point->name;
      plan.only = false;
    }
    if (point->rerun) {
      plan.rerun = plan.from;
      plan.from.clear();
    }
  }
  if (!plan.from.empty() && !plan.until.empty() && st::find(plan.until)->ordinal < st::find(plan.from)->ordinal) {
    throw Lhd_error{"usage", std::format("--until {} comes before --from {}", plan.until, plan.from), ""};
  }
  const auto salts
      = std::format("{:x}:{:x}:{:x}:{:x}", livehd::kCompileSrcSalt, kAbcMapperSalt, livehd::opentimer::kStaSrcSalt, kPhysicalSrcSalt);
  return std::make_unique<st::Workdir_steps>(fs::absolute(opts.workdir), mode, std::move(plan), steps_effective_options(opts), salts);
}
}  // namespace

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
// The content of a file as one hash, read in blocks: an option can name a library of gigabytes, which this held
// whole (twice over) to hash. A file of one block hashes as it did read whole.
uint64_t file_content_hash(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::vector<char> block(size_t{4} << 20);
  uint64_t hash = 1021;
  bool hashed = false;
  while (in) {
    in.read(block.data(), static_cast<std::streamsize>(block.size()));
    const auto got = in.gcount();
    if (got <= 0) {
      break;
    }
    hash = lh::woothash64(block.data(), static_cast<uint64_t>(got), hash);
    hashed = true;
  }
  return hashed ? hash : lh::woothash64(block.data(), 0, 1021);
}

// The value of an option that decides something about a design: a file counts by what is in it, wherever it is.
std::string option_content(std::string_view value) {
  std::string buf;
  for (const auto item : absl::StrSplit(value, ',')) {
    const std::string path{absl::StripAsciiWhitespace(item)};
    std::error_code ec;
    buf += !path.empty() && fs::is_regular_file(path, ec) ? std::format(",file:{:016x}", file_content_hash(path)) : "," + path;
  }
  return buf;
}

// Everything the synthesis options bring in, by content, and the versions of the passes that read it.
std::string option_identity(std::vector<std::pair<std::string, std::string>> sets) {
  auto buf = std::format("|mapper-defaults:{}", kDefaultSynthMapper);
  buf += std::format("|salts:{:x}:{:x}:{:x}:{:x}", livehd::kCompileSrcSalt, kAbcMapperSalt, livehd::opentimer::kStaSrcSalt, kPhysicalSrcSalt);
  // Every file named by an option (liberty, sdc, ...) is an input whose CONTENT
  // matters; run_id only sees the option text.
  std::ranges::sort(sets);
  for (const auto& [k, v] : sets) {
    if (spef_output_key(k)) {
      continue;  // Only the destination is part of the recipe. Verify its bytes after export.
    }
    std::error_code ec;
    // A comma-separated list (synth.liberty, synth.macro_liberty, synth.lef) names one input per item.
    for (const auto item : absl::StrSplit(v, ',')) {
      const std::string path{absl::StripAsciiWhitespace(item)};
      if (!path.empty() && fs::is_regular_file(path, ec)) {
        buf += std::format("|file:{}={:016x}", k, file_content_hash(path));
      }
    }
  }
  return buf;
}

std::string synth_fingerprint(const Options& opts, const Result& res, bool physical_history = false) {
  if (res.run_id.empty() || (!physical_history && !opts.raw_args.empty()) || opts.workdir.empty()) {
    return {};
  }
  // Display-only switches (`--stats`) must not make a finished run look new:
  // re-showing the stats is exactly what a replay is for.
  Options base = opts;
  // The producer (on) and consumer (auto, often omitted) must agree on
  // the design key. Keep the modes in the completed-run fingerprint.
  std::erase_if(base.sets, [physical_history](const auto& kv) {
    const auto& key = kv.first;
    return key == "lhd.stats"
           || (physical_history
               && (key == "synth.place.tune" || key == "synth.place.learn" || key == "synth.place.learn.extra" || key == "synth.place.watchdog_s"
                   || key == "synth.place.learn.iterations" || key == "synth.place.learn.trials" || key == "synth.place.virtual_buffers.learn"
                   || key == "synth.place.legroute.plan.learn"));
  });
  std::string buf = compute_run_id(base);
  buf += option_identity(base.sets);
  return std::format("{:016x}", lh::woothash64(buf.data(), buf.size(), 1021));
}
}  // namespace

// The judgement of the gate's global route on the capacity that the router has. Null: there was none.
static rapidjson::Value* real_verdict(rapidjson::Value& qor) {
  if (!qor.IsObject() || !qor.HasMember("legroute") || !qor["legroute"].IsObject() || !qor["legroute"].HasMember("failure")) {
    return nullptr;
  }
  auto& verdict = qor["legroute"]["failure"];
  return verdict.IsObject() && verdict.HasMember("model") && std::string_view(verdict["model"].GetString()) == "real" ? &verdict : nullptr;
}

// Keep the gate verdict and the delivered design distinct. A checkpoint can
// be written even if no real-capacity route exists.
static void report_global_route(livehd::placement::Result& placed, const livehd::placement::Options& options, std::optional<livehd::timing::Feedback>& timing,
                                const livehd::placement::Evaluate& evaluate, const std::vector<std::string>& planned, const std::vector<std::string>& inserted,
                                unsigned buffers, unsigned bypassed, bool blocked, bool changed) {
  rapidjson::Document q;
  q.Parse(placed.qor.c_str());
  if (!q.IsObject()) {
    return;
  }
  auto& a = q.GetAllocator();
  rapidjson::Value summary(rapidjson::kObjectType);
  summary.AddMember("checkpoint_completed", true, a);
  const auto roots = [&](const std::vector<std::string>& names) {
    rapidjson::Value result(rapidjson::kArrayType);
    for (const auto& name : names) {
      result.PushBack(rapidjson::Value(name.c_str(), a), a);
    }
    return result;
  };
  summary.AddMember("planned_trees", roots(planned), a);
  summary.AddMember("inserted_trees", roots(inserted), a);
  summary.AddMember("inserted_buffers", buffers, a);
  summary.AddMember("bypassed_buffers", bypassed, a);
  const char* status = options.hold_buffers          ? "virtual"
                       : !options.buffers_after_gr   ? "disabled"
                       : blocked                     ? "blocked"
                       : buffers                     ? "inserted"
                       : planned.empty() || bypassed ? "none_needed"
                                                     : "not_inserted";
  summary.AddMember("buffer_realization", rapidjson::Value(status, a), a);
  const auto untied = q.HasMember("untied_loads") ? q["untied_loads"].GetUint64() : 0;
  summary.AddMember("untied_loads", untied, a);
  summary.AddMember("timing_excludes_ties", untied != 0, a);
  summary.AddMember("rechecked_after_edits", false, a);
  bool failed = false, checked = false;
  if (q.HasMember("legroute") && q["legroute"].IsObject()) {
    auto& gate = q["legroute"];
    bool pg = gate.HasMember("pg_missing") && !gate["pg_missing"].GetBool();
    if (auto* judged = real_verdict(q)) {
      auto& verdict = *judged;
      checked = true;
      if (changed && !blocked) {
        size_t moves = 0;
        const auto report = livehd::placement::realized_frame_plan(placed, options, moves);
        summary.AddMember("local_spread_moves", uint64_t(moves), a);
        if (moves) {
          if (timing) {
            timing = evaluate(placed);
          }
          livehd::physical::write_def(placed.floorplan, options.output_dir + "/out.def");
          placed.graph->get_input_node().attr(livehd::attrs::placement_rc).set(livehd::physical::serialize_parasitics(*placed.parasitics));
        }
        const auto after = livehd::placement::legroute_failure(report, false, "real");
        rapidjson::Document doc;
        doc.Parse(after.json().c_str());
        summary.AddMember("before_edits", rapidjson::Value(verdict, a), a);
        summary["rechecked_after_edits"].SetBool(true);
        pg = !report.pg_missing;
        // The downstream stop must judge the very same route as the summary.
        verdict.CopyFrom(doc, a);
      }
      failed = verdict["failed"].GetBool();
      summary.AddMember("capacity", rapidjson::Value(verdict, a), a);
    }
    summary.AddMember("power_grid_budget", pg, a);
    summary.AddMember("congestion_is_estimate", !pg || untied != 0, a);
  }
  // Realizing buffers or clocks can invalidate a passing plan. Do not let
  // the outer search rank or save a point that failed its capacity recheck.
  if (failed && changed && options.area_search && options.legroute_plan.dense) {
    livehd::placement::Placement_area_restart restart(options.utilization * options.area_step, options.density);
    restart.routing = true;
    throw restart;
  }
  summary.AddMember("verdict", rapidjson::Value(!checked ? "not_checked" : failed ? "failed" : "passed", a), a);
  summary.AddMember("reason", rapidjson::Value(blocked ? "realization_blocked" : failed ? "capacity_failure" : !checked ? "no_real_plan" : "complete", a), a);
  if (timing && timing->wns && std::isfinite(*timing->wns)) {
    summary.AddMember("wns_ps", *timing->wns * timing->time_unit_ps, a);
  }
  if (timing && timing->tns && std::isfinite(*timing->tns)) {
    summary.AddMember("tns_ps", *timing->tns * timing->time_unit_ps, a);
  }
  summary.AddMember("timing_uses_virtual_buffers", options.hold_buffers || blocked, a);
  q.RemoveMember("global_route");
  q.AddMember("global_route", summary, a);
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  q.Accept(writer);
  placed.qor = buffer.GetString();
}

// The checkpoint and area search must use the report of the extracted guides.
// Keep the earlier pin feedback for routing priorities and preroute_slack.tsv.
static void update_global_route_timing(rapidjson::Document& checkpoint, const std::string& report) {
  rapidjson::Document timing;
  timing.Parse<rapidjson::kParseFullPrecisionFlag>(report.c_str());
  if (!timing.IsObject() || !timing.HasMember("designs") || !timing["designs"].IsArray() || timing["designs"].Empty()) {
    throw Lhd_error{"internal", "missing global-route timing report", ""};
  }
  const auto& design = timing["designs"][0];
  if (!design.IsObject() || !design.HasMember("time_unit_ps") || !design["time_unit_ps"].IsNumber()) {
    throw Lhd_error{"internal", "missing global-route timing units", ""};
  }
  auto& a = checkpoint.GetAllocator();
  if (!checkpoint.HasMember("global_route")) {
    checkpoint.AddMember("global_route", rapidjson::Value(rapidjson::kObjectType), a);
  }
  auto& summary = checkpoint["global_route"];
  for (const auto* metric : {"wns", "tns"}) {
    const auto key = std::string(metric) + "_ps";
    summary.RemoveMember(key.c_str());
    if (design.HasMember(metric) && design[metric].IsNumber()) {
      const auto ps = design[metric].GetDouble() * design["time_unit_ps"].GetDouble();
      summary.AddMember(rapidjson::Value(key.c_str(), a), rapidjson::Value(ps), a);
    }
  }
}

static void generate_rcx_rules(const Options& opts, Result& res, const std::string& path) {
  setup_diag(opts, "synth");
  if (!opts.files.empty() || !opts.ins.empty() || !opts.in_dirs.empty() || !opts.raw_args.empty() || !opts.emit_dirs.empty()
      || std::ranges::any_of(opts.emits, [](const auto& slot) { return slot.kind != "rcx-rules" && slot.kind != "diagnostics" && slot.kind != "results"; })) {
    throw Lhd_error{"usage", "--emit rcx-rules:FILE is a standalone technology operation", "omit design inputs and design outputs"};
  }
  const std::vector<std::string> files = absl::StrSplit(synth_set(opts, "lef", ""), ',', absl::SkipEmpty());
  if (files.empty()) {
    throw Lhd_error{"usage", "RCX rules require a routing LEF", "set synth.lef=tech.lef,cells.lef"};
  }
  const auto liberty = resolve_liberty(opts);
  const auto wire = wire_rc_setting(opts);
  std::string rules;
  try {
    const auto tech = livehd::physical::read_lef(files);
    const auto rc = livehd::placement::technology_route_rc(tech, liberty, wire.file);
    rules = livehd::rcx::Rules::nominal(tech, rc);
    std::istringstream check(rules);
    const auto deck = livehd::rcx::Rules::read(check, tech);
    std::vector<std::string> missing;
    for (const auto& layer : tech.routing_layers) {
      if (!deck.layers.contains(layer)) {
        missing.push_back(layer);
      }
    }
    if (!missing.empty()) {
      livehd::diag::warn("synth.rcx", "rcx-partial-rules", "time")
          .msg("No nominal rules for {}. Check LEF pitch and width and supply missing layer RC with synth.wire_rc before routing on these layers",
               absl::StrJoin(missing, ","))
          .emit();
    }
  } catch (const std::exception& e) {
    throw Lhd_error{"config", "cannot generate RCX rules", e.what()};
  }
  std::error_code ec;
  if (const auto parent = fs::path(path).parent_path(); !parent.empty()) {
    fs::create_directories(parent, ec);
  }
  if (ec) {
    throw Lhd_error{"io", "cannot create output directory for " + path, ec.message()};
  }
  if (fs::exists(path, ec) || ec) {
    throw Lhd_error{"io", "cannot create RCX rules " + path, ec ? ec.message() : "file exists, choose a new output path"};
  }
  if (auto error = livehd::file_utils::write_file_atomic(path, rules)) {
    throw Lhd_error{"io", "cannot write RCX rules " + path, error.message()};
  }
  res.inputs.insert(res.inputs.end(), files.begin(), files.end());
  for (auto file : absl::StrSplit(synth_set(opts, "liberty", ""), ',', absl::SkipEmpty())) {
    res.inputs.emplace_back(file);
  }
  if (!wire.file.empty()) {
    res.inputs.push_back(wire.file);
  }
  res.outputs.push_back(path);
  res.recipe_steps.emplace_back("generated nominal-width RCX rules " + path);
}

static void require_rcx_choice(const Options& opts) {
  const auto lib = synth_set(opts, "liberty", "");
  const auto lef = synth_set(opts, "lef", "");
  if (lib.empty() || lef.empty() || std::ranges::any_of(opts.sets, [](const auto& kv) { return kv.first == "synth.rcx_rules"; })) {
    return;
  }
  const auto path = ((opts.workdir_scratch ? fs::path{} : fs::path(opts.workdir)) / "derived.rules").string();
  auto cmd = std::format("{} synth --set synth.liberty={} --set synth.lef={}", shell_quote(opts.invocation_argv.empty() ? "lhd" : opts.invocation_argv.front()),
                         shell_quote(lib), shell_quote(lef));
  if (const auto wire = wire_rc_setting(opts); !wire.file.empty()) {
    cmd += " --set synth.wire_rc=" + shell_quote(wire.file);
  }
  cmd += " --emit rcx-rules:" + shell_quote(path);
  throw Lhd_error{
      "usage", "synth.rcx_rules is required with synth.liberty and synth.lef",
      "Disable rules with --set synth.rcx_rules=\"\" or generate a reusable file with\n" + cmd + "\nThen add --set synth.rcx_rules=" + shell_quote(path)};
}

void synth_command(Options& opts, Result& res) {
#ifndef LHD_DEBUG_BUILD
  // Reject a debug invocation before a replay can return a cached result.
  if (truthy(synth_set(opts, "debug_colors", "false"))) {
    throw Lhd_error{"usage", "synth.debug_colors is only available in a debug build", "leave synth.debug_colors=false"};
  }
#endif
  if (const auto* rules = find_slot(opts.emits, "rcx-rules")) {
    generate_rcx_rules(opts, res, rules->path);
    return;
  }
  if (!opts.step_list) {
    require_rcx_choice(opts);
  }
  const bool preview = truthy(synth_set(opts, "clock.preview", "false"));
  if (preview
      && (opts.workdir.empty() || !opts.emit_dirs.empty() || std::ranges::any_of(opts.emits, [](const auto& slot) { return slot.kind != "diagnostics"; }))) {
    throw Lhd_error{"usage", "clock preview requires a named workdir and produces no implementation outputs", "use --result-json for the prediction"};
  }
  // Flow steps (lhd.steps, --from/--until/--only/--list-steps): the process's step records, current while the flow runs.
  const auto steps = steps_open(opts);
  if (preview && steps) {
    throw Lhd_error{"usage", "clock preview cannot record or resume synthesis steps", ""};
  }
  if (steps && steps->plan().list) {
    const auto table = lhd::steps::Workdir_steps::list(fs::absolute(opts.workdir));
    std::fputs(table.c_str(), stdout);
    res.recipe_steps.emplace_back("steps: listed " + (fs::absolute(opts.workdir) / "steps").string());
    return;
  }
  struct Current_steps {
    explicit Current_steps(lhd::steps::Workdir_steps* s) { lhd::steps::set_current(s); }
    ~Current_steps() { lhd::steps::set_current(nullptr); }
  } current_steps(steps.get());
  if (steps && steps->restarting()) {
    steps_apply_area_sets(opts, steps->entry_dir(steps->plan().from));  // the core the recorded attempt placed in
  }
  // A restart or a partial run is not the recorded run: it never takes the "up to date" shortcut nor replaces the
  // recorded fingerprint (a fresh --until run still records its invocation, so `lhd step` can replay it).
  const bool step_plan = steps && steps->plan().any();
  // Training publishes one state atomically. Resolve it before fingerprinting so a newly trained
  // seed also invalidates a bare synth replay. An explicit method (including free) takes priority.
  if (opts.incremental && !opts.workdir.empty() && truthy(synth_set(opts, "place", "false")) && synth_set(opts, "place.macro", "none") == "none"
      && synth_set(opts, "place.mode", "full") == "full" && synth_set(opts, "place.chunk.run", "flow") == "flow"
      && synth_set(opts, "place.learn", "auto") != "off" && synth_set(opts, "place.macro.seed_method", "auto") == "auto"
      && synth_set(opts, "place.macro.seed_state", "").empty()) {
    const auto selected = fs::absolute(opts.workdir) / "macro_seed/selected.json";
    if (fs::is_regular_file(selected)) {
      const bool authored = opts.metadata && std::ranges::any_of(opts.metadata->records().GetArray(), [&](const auto& r) {
        if (!r.HasMember("class") || !r["class"].IsString()) {
          return false;
        }
        const std::string_view klass = r["class"].GetString();
        return (klass == "livehd.placement.hints" || klass == "livehd.placement.state")
               && (opts.top.empty() || !r.HasMember("design") || !r["design"].IsString() || r["design"].GetString() == opts.top);
      });
      if (!authored) {
        opts.sets.emplace_back("synth.place.macro.seed_state", selected.string());
        opts.macro_seed_from_workdir = true;
      }
    }
  }
  // A prediction must neither restore nor replace the completed implementation
  // in this workdir. In particular it cannot inherit its routed clock audit.
  if (preview) {
    Options provisional = opts;
    provisional.workdir = (fs::path(opts.workdir) / "clock_preview").string();
    provisional.sets.emplace_back("synth.backsynth.replay", "off");
    provisional.sets.emplace_back("synth.clock.report", "true");
    synth_command_flow(provisional, res);
    if (res.qor_json.empty()) {
      throw Lhd_error{"unsupported", "no provisional PCRS timing for this design", ""};
    }
    return;
  }
  const std::string fingerprint = step_plan ? std::string{} : synth_fingerprint(opts, res);
  std::string root;
  if (!opts.workdir.empty()) {
    std::error_code ec;
    root = fs::absolute(opts.workdir, ec).string() + "/synth";
  }
  const auto lint_path = (fs::path(opts.workdir) / "lint.json").string();
  const bool audit = truthy(synth_set(opts, "clock.audit", "false"));
  const auto audit_path = root + "/route/clock_audit.json";
  // Hash outputs only when recording the completed run or checking a replay.
  // An absent file must rerun extraction even if it was absent before the first run.
  std::map<std::string, std::string> spef_outputs;
  for (const auto& [key, value] : opts.sets) {
    if (spef_output_key(key)) {
      spef_outputs[key] = value;
    }
  }
  const auto completed_fingerprint = [&]() {
    std::string key = fingerprint;
    for (const auto& [stage, path] : spef_outputs) {
      if (path.empty()) {
        continue;
      }
      std::error_code ec;
      if (!fs::is_regular_file(path, ec)) {
        return std::string{};
      }
      key += std::format("|{}={:016x}", stage, file_content_hash(path));
    }
    return key;
  };
  const bool measuring = synth_set(opts, "place.learn", "auto") == "on" || synth_set(opts, "place.virtual_buffers.learn", "auto") == "on"
                         || synth_set(opts, "place.legroute.plan.learn", "auto") == "on" || synth_set(opts, "place.tune", "auto") == "on"
                         || synth_set(opts, "tune", "auto") == "on";
  if (!measuring && synth_set(opts, "place.chunk.run", "flow") == "flow" && !step_plan && opts.replayed && !fingerprint.empty() && opts.incremental
      && opts.emits.empty() && opts.emit_dirs.empty()) {
    std::error_code ec;
    if (const auto entry = manifest_get(root, "synth");
        entry && fs::exists(root + "/qor.json", ec) && fs::exists(root + "/net", ec) && fs::is_regular_file(lint_path, ec)
        && (!truthy(synth_set(opts, "route", "false")) || fs::is_regular_file(root + "/route/routed.def", ec))) {
      rapidjson::Document doc;
      doc.Parse(entry->c_str());
      const auto completed = completed_fingerprint();
      if (!completed.empty() && !doc.HasParseError() && doc.IsObject() && doc.HasMember("fingerprint") && doc["fingerprint"].IsString()
          && completed == doc["fingerprint"].GetString() && doc.HasMember("qor") && doc["qor"].IsObject()
          && (!audit
              || (doc.HasMember("clock_audit_hash") && doc["clock_audit_hash"].IsUint64() && fs::is_regular_file(audit_path, ec)
                  && doc["clock_audit_hash"].GetUint64() == file_content_hash(audit_path)))
          && doc.HasMember("lint_hash") && doc["lint_hash"].IsUint64() && doc["lint_hash"].GetUint64() == file_content_hash(lint_path)) {
        rapidjson::StringBuffer sb;
        rapidjson::Writer<rapidjson::StringBuffer> w(sb);
        doc["qor"].Accept(w);
        res.qor_json = std::string{sb.GetString(), sb.GetSize()};
        res.outputs.push_back(lint_path);
        const auto& qor = doc["qor"];
        report_synth_timing(opts, res, qor.HasMember("sta") ? &qor["sta"] : nullptr);
        for (const auto& [stage, path] : spef_outputs) {
          if (!path.empty()) {
            res.outputs.push_back(path);
          }
        }
        if (audit) {
          res.outputs.push_back(audit_path);
        }
        if (doc["qor"].HasMember("place") && routing_failed(doc["qor"]["place"])) {
          suggest_calibration(opts);
        }
        res.recipe_steps.push_back(std::format("synth: up to date, nothing re-run ({})", root));
        return;
      }
    }
  }
  write_synth_lint(opts, res);
  std::string stopped_after;
  try {
    try {
      synth_command_flow(opts, res);
    } catch (const lhd::steps::Stop_after& stop) {  // --until: every output so far is written
      stopped_after = stop.step;
      res.recipe_steps.emplace_back(std::format("steps: stopped after {} (partial run)", stop.step));
    } catch (const lhd::steps::Step_error& e) {
      throw Lhd_error{e.cls, e.what(), e.hint};
    } catch (...) {
      if (steps) {
        steps->close(false);
        res.steps_json = steps->summary_json({});
      }
      throw;
    }
    if (res.routing_failed) {
      suggest_calibration(opts);
    }
    if (steps) {
      steps->close(stopped_after.empty());
      res.steps_json = steps->summary_json(stopped_after);  // result.json "steps": partial, stopped_after, statuses
    }
    if (!stopped_after.empty()) {
      if (!root.empty() && steps && !steps->restarting()) {
        record_invocation(opts, "synth", opts.workdir, root);
      }
      return;
    }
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
      const auto self = fs::read_symlink("/proc/self/exe", self_ec);
      auto exe = self_ec ? opts.invocation_argv.at(0) : self.string(), manifest = ready.manifest, destination = dir.string();
      char* argv[] = {exe.data(), const_cast<char*>("place-chunks"), manifest.data(), const_cast<char*>("--out"), destination.data(), nullptr};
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
      int status = 0;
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
  if (!root.empty() && !livehd::diag::sink().has_errors() && !res.qor_json.empty() && !(steps && steps->restarting())) {
    // A Verilog filelist prevents the whole-flow shortcut, but not replay of
    // the command: the front end must inspect those dependencies again.
    if (!fingerprint.empty()) {
      rapidjson::StringBuffer sb;
      rapidjson::Writer<rapidjson::StringBuffer> w(sb);
      w.StartObject();
      w.Key("fingerprint");
      w.String(completed_fingerprint().c_str());
      w.Key("lint_hash");
      w.Uint64(file_content_hash(lint_path));
      if (audit && fs::is_regular_file(audit_path)) {
        w.Key("clock_audit_hash");
        w.Uint64(file_content_hash(audit_path));
      }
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
// at a high utilization, such as generated SRAM macros in a dense core) on a generated core that may grow is too dense for the core:
// placement runs again at a lower utilization (place.area_step, at most place.area_restarts times). A given
// die/core/floorplan never grows.
bool density_failure(const std::exception& e, const livehd::placement::Options& po) {
  return po.allow_increase_area && po.generated_core
         && (dynamic_cast<const livehd::placement::Macro_placement_no_space*>(&e)
             || std::string_view(e.what()).find("legalization failed") != std::string_view::npos
             || std::string_view(e.what()).find("does not fit core") != std::string_view::npos);
}
// The categories of the physical flow (pass/place/flow_trace.hpp) as result phases: the open one ends when the next
// begins, the last one when the flow leaves (also through an exception).
class Flow_categories {
public:
  explicit Flow_categories(Result& res) : res_(res) {
    livehd::placement::flow_trace::set_hook([this](std::string_view category) {
      phase_.reset();
      if (!category.empty()) {
        phase_.emplace(res_, category);
      }
    });
  }
  Flow_categories(const Flow_categories&) = delete;
  Flow_categories& operator=(const Flow_categories&) = delete;
  ~Flow_categories() {
    livehd::placement::flow_trace::leave();
    livehd::placement::flow_trace::set_hook({});
  }

private:
  Result& res_;
  std::optional<Phase_timer> phase_;
};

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

// A clock trial always starts from the compiled transition. Never
// reconstruct a hold from the residual D cone of an already gated register.
std::unique_ptr<livehd::synth::Clock_trial> input_clock_trial(const Options& opts, hhds::Graph& graph, std::string_view bits, bool hierarchical) {
  const auto text = synth_set(opts, "clock.gate_min_bits", kDefaultClockGateMinBits);
  uint32_t minimum = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), minimum);
  if (error != std::errc{} || end != text.data() + text.size() || !minimum) {
    throw Lhd_error{"usage", "clock trials need a positive synth.clock.gate_min_bits", ""};
  }
  const auto input = synth_set(opts, "clock.data_input", "");
  livehd::clock_gate::Clock_gate_options selection;
  if (!input.empty() && !selection.select_data_input(graph, input)) {
    throw Lhd_error{"usage", std::format("synth.clock.data_input needs one scalar input or indexed bus bit on the selected top, got '{}'", input), ""};
  }
  const auto original = hierarchical ? livehd::synth::Clock_source::capture_hierarchy(graph) : livehd::synth::Clock_source::capture(graph);
  const bool merge_registers = synth_set(opts, "merge_registers", "true") == "true";
  if (bits.empty()) {
    // A definition can be called with different bindings. Factor the private
    // occurrence copy so the late top pin cannot affect an unrelated call.
    // Leave unsupported shapes to ordinary per-definition inference.
    if (!original || !original->states().clocks.empty()) {
      return {};
    }
    return original->build(minimum, {}, {}, input, merge_registers);
  }
  if (!original || !original->states().clocks.empty()) {
    throw Lhd_error{"unsupported", "synth.clock.parent_bits needs source registers on input clocks", ""};
  }
  // A physical leaf can span words. Resolve the request in source space,
  // then count distinct sinks on the proposed gate after register merging.
  const auto& sources = original->states().sources;
  std::map<std::string_view, const livehd::synth::Source_state*> names;
  for (const auto& source : sources) {
    if (auto [it, inserted] = names.emplace(source.name, &source); !inserted) {
      it->second = nullptr;
    }
  }
  std::set<std::pair<uint64_t, uint32_t>> selected;
  for (const auto name : absl::StrSplit(bits, ',')) {
    const auto piece = livehd::bus_name::parse_register_piece(name);
    const auto found = piece ? names.find(piece->base) : names.end();
    const auto* source = found == names.end() ? nullptr : found->second;
    const auto ordinal = source ? livehd::bus_name::ordinal_of(source->packed_lsb, piece->index) : -1;
    if (!source || source->role != livehd::synth::State_role::register_candidate || source->name.empty() || source->bits > 1024 || ordinal < 0
        || ordinal >= source->bits || !selected.emplace(source->node, static_cast<uint32_t>(ordinal)).second) {
      throw Lhd_error{"usage", std::format("invalid or repeated source bit '{}' in synth.clock.parent_bits", name), "select distinct bits of named registers"};
    }
  }
  std::map<uint64_t, size_t> kept;
  std::set<uint64_t> donors;
  const auto restore = [&](const auto& reg, const auto& control, uint32_t bit) {
    const auto requested = [&](uint32_t alias) { return selected.contains({sources.at(alias).node, bit}); };
    if (selected.contains({reg.node, bit}) || std::ranges::any_of(control.aliases, requested)) {
      donors.insert(control.selected_clock.node);
      return true;
    }
    ++kept[control.selected_clock.node];
    return false;
  };
  auto trial = original->build(minimum, restore, {}, input, merge_registers);
  if (!trial
      || static_cast<size_t>(std::ranges::count_if(trial->bits, [&](const auto& bit) { return trial->controls[bit.control].restored; })) != selected.size()) {
    throw Lhd_error{"unsupported", "synth.clock.parent_bits could not restore distinct physical bits and preserve their transitions", ""};
  }
  if (donors.size() != 1 || kept[*donors.begin()] < minimum) {
    throw Lhd_error{"usage", "synth.clock.parent_bits needs one gate with at least synth.clock.gate_min_bits remaining", ""};
  }
  return trial;
}

// Carry the occurrence that owns each trial bit independently of the gate
// eventually selected by the mapper. Several banks may share one gate.
std::string clock_sources_json(const livehd::synth::Clock_trial& trial) {
  std::string rows;
  const auto identity = [&](uint32_t index) {
    const auto& source = trial.origin->states().sources.at(index);
    const auto& origin = trial.origin->occurrence(index);
    return std::format(R"("definition":"{}","scope":"{}","node":{},"register":"{}"{})", json_escape_min(origin.definition), json_escape_min(origin.scope),
                       origin.node, json_escape_min(source.name), origin.anonymous ? R"(,"anonymous":true)" : "");
  };
  for (const auto& bit : trial.bits) {
    const auto& control = trial.controls.at(bit.control);
    rows += std::format(R"({}{{{},"stage":{},"bit":{},"restored":{})", rows.empty() ? "" : ",", identity(control.source), bit.stage, bit.bit, control.restored);
    if (auto lsb = trial.origin->states().sources.at(control.source).packed_lsb) {
      rows += std::format(R"(,"declared_bit":{})", livehd::bus_name::declared_index(lsb, bit.bit));
    }
    if (!control.aliases.empty()) {
      rows += std::format(R"(,"width":{},"aliases":[)", trial.origin->states().sources.at(control.source).bits);
      for (const auto alias : control.aliases) {
        rows += std::format("{}{{{}}}", rows.back() == '[' ? "" : ",", identity(alias));
      }
      rows += ']';
    }
    rows += '}';
  }
  return "[" + rows + "]";
}

// The ports of the netlist that can release have no cell: they stay as Verilog, always drive, or stop a placement.
void resolve_released_ports(const Options& opts, hhds::Graph& top, bool place, bool quiet) {
  namespace gu = livehd::graph_util;
  auto pairs = gu::release_pairs(top);
  const auto drop = [&](const gu::Release_pair& pair) {
    gu::drop_drivers(top.get_output_pin(pair.drive));
    top.get_io()->delete_output(pair.drive);
    top.get_output_pin(pair.value).attr(livehd::attrs::drive_port).del();
  };
  // An enable that the design ties off: the output always drives.
  gu::Mask_tracer tracer;
  std::erase_if(pairs, [&](const gu::Release_pair& pair) {
    if (pair.input || !pair.pad.empty()) {
      return false;
    }
    const auto mask = top.get_output_pin(pair.drive);
    const auto drivers = mask.get_driver_pins();
    const auto bits = std::max(1, gu::bits_of(mask, *top.get_io(), pair.drive));
    if (drivers.empty() || !std::ranges::all_of(std::views::iota(0, bits), [&](int bit) { return tracer.trace(drivers.front(), bit) == 1; })) {
      return false;
    }
    drop(pair);
    return true;
  });
  const bool drive = synth_set(opts, "released_outputs", "keep") == "drive";
  if (drive) {
    if (const auto it = std::ranges::find_if(pairs, [](const auto& pair) { return !pair.pad.empty(); }); it != pairs.end()) {
      throw Lhd_error{"unsupported", std::format("synth.released_outputs=drive: the inout `{}` of {} has to release for its input", it->value, top.get_name()),
                      "keep the pad outside the synthesized module: give it an input, an output and an output enable"};
    }
    for (const auto& pair : pairs) {
      if (!pair.input) {
        drop(pair);
      }
    }
  }
  if (const auto ports = place ? livehd::placement::released_ports(top) : std::string{}; !ports.empty()) {
    throw Lhd_error{"unsupported", std::format("synth.place has no cell that drives or tests high impedance: {} of {}", ports, top.get_name()),
                    "synthesize without synth.place, bring the output enable out as a port, or build outputs that always drive with "
                    "--set synth.released_outputs=drive"};
  }
  if (quiet) {
    return;
  }
  for (const auto& pair : pairs) {
    if (pair.input) {
      if (std::ranges::none_of(pairs, [&](const auto& other) { return other.pad == pair.value; })) {
        livehd::diag::warn("lhd.synth", "input-tests-release", "unsupported")
            .msg("input `{}` of {} is tested for high impedance: the netlist compares it with 1'bz, which no cell does", pair.value, top.get_name())
            .emit();
      }
    } else if (!drive) {
      livehd::diag::warn("lhd.synth", "output-can-release", "unsupported")
          .msg("{} `{}` of {} can release: the netlist keeps an assign with 1'bz, no cell drives it", pair.pad.empty() ? "output" : "inout", pair.value,
               top.get_name())
          .hint(pair.pad.empty() ? "--set synth.released_outputs=drive builds an output that always drives"
                                 : "a pad cell belongs outside the synthesized module: give it an input, an output and an output enable")
          .emit();
    }
  }
}

// Gives the ? of each net with several writers the value that maps to the least area times delay with the cells of `liberty`.
void choose_unknown_nets(const Eprp_var& var, const std::string& liberty) {
  std::optional<std::shared_ptr<const livehd::tmap::Match_library>> cells;  // read for the first net
  const auto price = [&](const livehd::synth::Lnet& net) {
    if (!cells) {
      std::string why;
      cells = liberty.empty() ? nullptr : livehd::tmap::shared_match_library(liberty, why);
    }
    if (!*cells) {
      return livehd::synth::gate_price(net);
    }
    const auto mapped = livehd::tmap::map(livehd::tmap::subject_from_lnet(net, (*cells)->maps_xor()), **cells, {});
    return mapped.ok ? mapped.stats.area * mapped.stats.delay : std::numeric_limits<double>::max();
  };
  livehd::synth::Unknown_choice_stats total;
  for (const auto& graph : var.graphs) {
    if (graph) {
      const auto stats = livehd::synth::choose_unknown_nets(*graph, price);
      total.nets += stats.nets;
      total.zero += stats.zero;
      total.data += stats.data;
      total.mux += stats.mux;
      total.inverse += stats.inverse;
    }
  }
  if (total.nets) {
    livehd::diag::stat("synth", "unknown-choice", "progress")
        .msg("{} shared net(s): {} read 0 where unknown, {} the data of a writer, {} a mux of the writers, {} the complement of the low side", total.nets,
             total.zero, total.data, total.mux, total.inverse)
        .emit();
  }
}

void synth_command_once(Options& opts, Result& res, const std::shared_ptr<livehd::placement::Placement_session>& placement_session, bool placement_area_resume,
                        unsigned legroute_area_restarts_used, livehd::timing::fast::Clock_plan* forecast,
                        std::shared_ptr<const livehd::timing::fast::Clock_plan> clock_plan,
                        const std::shared_ptr<livehd::placement::Calibration>& area_feedback,
                        const std::shared_ptr<livehd::placement::Learn_phase>& learn_phase) {
  // A core search can invoke this flow repeatedly in the same process. The
  // published cover must outlive all placement handles, then release its
  // path so the next attempt can compare covers in the same directory.
  std::optional<livehd::Hhds_graph_library::Scoped_instance> placed_cover;
  // An ordinary first attempt keeps physical replay and avoids building a
  // per-cell profile unless it hands a macro frame to final placement.
  // Only an explicit measurement or a matching workdir profile needs to
  // bypass physical replay. A normal retry must still store its result.
  const bool learning = area_feedback && (area_feedback->reused || synth_set(opts, "place.learn", "auto") == "on");
  const auto calibration = learning || (area_feedback && area_feedback->replanning) ? area_feedback : nullptr;
  const auto prediction = clock_plan ? clock_plan->json() : std::string{};
  const auto plan_key = clock_plan ? std::format("clock_{:016x}", livehd::hash_util::fnv1a64(prediction)) : std::string{};
  const double gui_invocation_start_s = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  setup_diag(opts, "synth");

  auto ir = gather_ir_inputs(opts, "synth");
  const bool has_sources = !opts.files.empty() || (opts.language == "verilog" && !opts.raw_args.empty());
  if (!has_sources && ir.lg_dirs.empty() && ir.ln_dirs.empty()) {
    throw Lhd_error{"usage", "synth requires source files (.prp/.v/.sv) or ln:/lg: inputs",
                    "e.g. `lhd synth cpu.prp --top Cpu --workdir W` or `lhd synth lg:cpu_lg --top Cpu --emit-dir lg:net`"};
  }

  // ---- the synth.* knobs --------------------------------------------------
  // (`pass.abc.library` is refused for every command by check_known_set_passes:
  // synth.liberty is the one spelling, so no two Liberty readers can disagree.)
  const auto timing_percent = [&](std::string_view key, std::string_view fallback) {
    const auto value = synth_set(opts, key, fallback);
    double percent = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), percent);
    if (end != value.data() + value.size() || error != std::errc{} || !std::isfinite(percent) || percent < 0 || percent > 100) {
      throw Lhd_error{"usage", std::format("synth.{} expects a finite percent in [0,100]", key), ""};
    }
    return percent;
  };
  const livehd::timing::fast::Critical_target_policy target_policy{.window_percent = timing_percent("timing.window_percent", kDefaultTimingWindowPercent),
                                                                   .max_cell_percent = timing_percent("timing.max_cell_percent", "10"),
                                                                   .size_explicit_cells = truthy(synth_set(opts, "size_explicit_cells", "true"))};
  // The slack that the last sizing step before the route leaves on every path. Empty: no such step.
  const auto recovery_margin
      = synth_set(opts, "place.recover_area", "off") == "off" ? std::nullopt : std::optional(timing_percent("place.recover_area", "off"));
  // The part of each electrical limit that the gates over it, or close to it, leave free after the late buffers. Empty: they stay.
  const auto limit_margin = synth_set(opts, "place.meet_limits", "off") == "off" ? std::nullopt : std::optional(timing_percent("place.meet_limits", "off"));
  if (limit_margin && *limit_margin > 50) {
    throw Lhd_error{"usage", "synth.place.meet_limits expects off or a percent up to 50", ""};
  }
  const bool use_critical_targets = truthy(synth_set(opts, "timing.targets", "false"));
  if (use_critical_targets && synth_set(opts, "timing.engine", "fast") != "fast") {
    throw Lhd_error{"usage", "synth.timing.targets requires native arc criticality", "set synth.timing.engine=fast"};
  }
  const auto mapper_name = synth_set(opts, "mapper", kDefaultSynthMapper);
  const auto mapped_def = synth_set(opts, "input_mapped_def", "");
  const bool input_mapped = mapped_input(opts);
  // The native mapper (pass/tmap) covers BSYN's logic and remaps the cones of a placement. A mapped input still uses it
  // for the cones.
  const bool native_tmap = mapper_name == "bsyn";
  const bool bsyn = native_tmap && !input_mapped;
  const auto work_setting = synth_set(opts, "timing.work_per_pin", "auto");
  livehd::tmap::Timing_budget timing_budget;
  if (work_setting == "auto") {
    // Keep modest searches intact even for small graphs with deep cones.
    if (bsyn) {
      timing_budget = {.per_pin = 1536, .minimum = 64'000'000};
    }
  } else {
    const auto [end, error] = std::from_chars(work_setting.data(), work_setting.data() + work_setting.size(), timing_budget.per_pin);
    if (end != work_setting.data() + work_setting.size() || error != std::errc{}) {
      throw Lhd_error{"usage", "synth.timing.work_per_pin expects auto or a nonnegative integer", ""};
    }
  }
  std::string backsynth_report;
  const auto* mapper = find_mapper(mapper_name);  // validated by check_known_set_passes
  const auto mapper_method = std::string{mapper->method};
  const std::string cone_provider = native_tmap ? "native" : "abc";
  const auto color_provider = cone_provider + ".color";
  const auto replay_mode = synth_set(opts, "backsynth.replay", "auto");
  if (replay_mode != "off" && replay_mode != "only" && replay_mode != "recover" && replay_mode != "resume" && replay_mode != "adaptive") {
    throw Lhd_error{"usage", "synth.backsynth.replay expects auto|off|only|recover|resume|adaptive", ""};
  }
  if (!bsyn) {
    for (const auto* key : {"backsynth.search", "backsynth.seed"}) {
      if (const auto value = synth_set(opts, key, ""); !value.empty() && value != "off") {
        throw Lhd_error{"usage", std::format("synth.{} requires unmapped input and synth.mapper=bsyn", key), ""};
      }
    }
  }
  const auto backsearch = bsyn ? synth_set(opts, "backsynth.search", default_backsearch(opts)) : std::string{"off"};
  if (backsearch != "off" && backsearch != "check" && backsearch != "upstream") {
    throw Lhd_error{"usage", "synth.backsynth.search expects off|check|upstream", ""};
  }
  if (replay_mode != "off" && (backsearch == "off" || backsearch == "check")) {
    throw Lhd_error{"usage", "replay requires an active backsynth search mode", ""};
  }
  if (backsearch == "off" && !synth_set(opts, "backsynth.def", "").empty()) {
    throw Lhd_error{"usage", "synth.backsynth.def requires backward timing", "select synth.mapper=bsyn or enable synth.backsynth.search"};
  }
  const auto backseed = synth_set(opts, "backsynth.seed", kDefaultBsynSeed);
  if (bsyn && backseed != "balanced" && backseed != "clean" && backseed != "native") {
    throw Lhd_error{"usage", std::format("synth.backsynth.seed expects balanced|clean|native, got '{}'", backseed), ""};
  }
  const auto depth_flag = [&](std::string_view key) {
    const auto flag = str_tools::parse_bool(synth_set(opts, key, "false"));
    if (!flag) {
      throw Lhd_error{"usage", std::format("synth.{} expects true or false", key), ""};
    }
    return *flag;
  };
  uint32_t depth_max = 0;
  const auto depth_text = synth_set(opts, "depth.max", "0");
  const auto [depth_end, depth_error] = std::from_chars(depth_text.data(), depth_text.data() + depth_text.size(), depth_max);
  if (depth_error != std::errc{} || depth_end != depth_text.data() + depth_text.size()) {
    throw Lhd_error{"usage", "invalid synth.depth.max", "expected a nonnegative gate count"};
  }
  const bool depth_adaptive = depth_flag("depth.adaptive_cuts");
  const bool protect_depth = depth_flag("depth.protect") || depth_max || depth_adaptive;
  if (protect_depth && !native_tmap) {
    throw Lhd_error{"usage", "depth optimization requires the native mapper", "use synth.depth.report for other mappers"};
  }
  const bool report_depth = protect_depth || truthy(synth_set(opts, "depth.report", "false"));
  const auto depth_guard = timing_percent("depth.guard_percent", "2") / 100;
  const auto depth_area = timing_percent("depth.area_percent", "1") / 100;
  const bool depth_relax = truthy(synth_set(opts, "depth.relax", "false"));

  const auto reset_max = reset_fanout_override(opts);
  const auto icg_text = synth_set(opts, "clock.icg_fanout", "auto");
  uint32_t icg_fanout = 0;
  const auto [icg_end, icg_error] = std::from_chars(icg_text.data(), icg_text.data() + icg_text.size(), icg_fanout);
  if (icg_error != std::errc{} || icg_end != icg_text.data() + icg_text.size() || icg_fanout == 1) {
    throw Lhd_error{"usage", "invalid synth.clock.icg_fanout", "expected auto, 0 or at least 2"};
  }
  const std::string liberty = resolve_liberty(opts);
  // The scans of the whole library that a mapping asks for start here, beside the first steps of the command. A step that needs
  // one finds it done or waits for it.
  livehd::Async_worker library_scans;
  if (bsyn && !liberty.empty() && livehd::Job_manager::global().ceiling() > 1) {
    library_scans.start([liberty] {
      livehd::run_workers(3, [&](size_t scan) {
        if (scan == 0) {
          std::string why;
          (void)livehd::tmap::shared_match_library(liberty, why, true);
        } else if (scan == 1) {
          (void)livehd::liberty::tech_proxy(liberty);
          (void)livehd::liberty::scan_memory_cells(liberty);
        } else {
          (void)livehd::liberty::resolve_dff_cells(liberty);
        }
      });
    });
  }
  // A synth.liberty list of several corners: `liberty` is the slowest (mapping, sizing, setup), this the fastest
  // (hold). The timers take the pair; every other reader takes `liberty`.
  const std::string liberty_hold = resolve_liberty_hold(opts);
  const std::string sta_liberty = liberty + (liberty_hold.empty() ? "" : "," + liberty_hold);
  bool run_sta = truthy(synth_set(opts, "timing", "true"));
  if (use_critical_targets && !run_sta) {
    throw Lhd_error{"usage", "synth.timing.targets requires timed mapped cells", "enable synth.timing and technology mapping"};
  }
  const bool run_place = truthy(synth_set(opts, "place", "false"));
  // With placement PCRS realizes the clock on physical sites, after the synthesis handoff.
  const bool realize_primary_clock = !run_place && truthy(synth_set(opts, "place.virtual_clock_buffers.realize", "auto"));
  const auto clock_max = static_cast<uint32_t>(std::stoul(synth_set(opts, "fanout.clock_max", kDefaultFanoutClockMax)));
  auto place_options = run_place ? placement_options(opts) : livehd::placement::Options{};
  std::optional<livehd::physical::Unplaced_wire> unplaced_wire;
  const auto wire_estimate = [&]() -> const livehd::physical::Unplaced_wire& {
    if (!unplaced_wire) {
      unplaced_wire = synth_wire_estimate(opts, liberty, place_options.rcx_rules.get());
    }
    return *unplaced_wire;
  };
  place_options.calibration = calibration;
  if (calibration && calibration->planned_pins) {
    place_options.fp_pin_adjust = false;
    place_options.macro_pin_adjust = false;
  }
  if (place_options.area_search) {
    if (area_feedback && area_feedback->initial_utilization > 0) {
      place_options.requested_utilization = area_feedback->initial_utilization;
    }
    place_options.on_macro_handoff = [&res, area_feedback](livehd::placement::Options& cells) {
      res.macro_handoff = true;
      cells.calibration = area_feedback;
    };
  }
  const auto fixed_outputs = synth_set(opts, "clock.fixed_outputs", "");
  if (!fixed_outputs.empty() && (place_options.floorplan.empty() || !truthy(synth_set(opts, "clock.report", "false")))) {
    throw Lhd_error{"usage", "synth.clock.fixed_outputs requires a fixed floorplan and clock report",
                    "enable synth.place, synth.place.floorplan and synth.clock.report"};
  }
  place_options.size_explicit_cells = target_policy.size_explicit_cells;
  place_options.shared_timing_targets = use_critical_targets;
  place_options.timing_window_percent = target_policy.window_percent;
  place_options.timing_max_cell_percent = target_policy.max_cell_percent;
  place_options.legroute_options.crit_max_percent = target_policy.max_cell_percent;
  const bool isolated = !place_options.chunk_manifest.empty();
  if (!run_place && (synth_set(opts, "place.chunk.run", "flow") != "flow" || !synth_set(opts, "place.chunk.only", "").empty())) {
    throw Lhd_error{"usage", "chunk runs require synth.place=true", ""};
  }
  if (isolated) {
    run_sta = false;
  }
  place_options.liberty = liberty;
  const auto buffer_learning = synth_set(opts, "place.virtual_buffers.learn", "auto");
  const bool learn_realization = buffer_learning == "on";
  const auto tile_learning = synth_set(opts, "place.legroute.plan.learn", "auto");
  const fs::path realization_path = fs::path(opts.workdir) / "realization.tsv";
  std::string realization_identity;
  livehd::gcell::Realization_history learned;
  if (learn_realization) {
    if (opts.workdir.empty() || opts.workdir_scratch) {
      throw Lhd_error{"usage", "synth.place.virtual_buffers.learn=on requires --workdir", ""};
    }
    if (!place_options.buffers_after_gr) {
      throw Lhd_error{"usage", "synth.place.virtual_buffers.learn=on requires synth.place.virtual_buffers.after_gr", ""};
    }
  }
  const bool fast_policy = truthy(synth_set(opts, "place.policy.fast", "false"));
  place_options.runtime_policy = std::make_shared<livehd::placement::Mutation_policy>(livehd::placement::Mutation_policy{
      fast_policy || truthy(synth_set(opts, "place.policy.no_resynthesis", "false")), fast_policy || truthy(synth_set(opts, "place.policy.no_sizing", "false")),
      fast_policy || truthy(synth_set(opts, "place.policy.no_buffer_edits", "false"))});
  if (run_place && place_options.legroute && placement_session) {
    place_options.placement_session = placement_session;
    place_options.placement_area_resume = placement_area_resume;
  }
  place_options.legroute_area_restarts_used = legroute_area_restarts_used;
  const auto* optimization_default = run_place && run_sta && place_options.full ? "true" : "false";
  const bool sizing_enabled = !isolated && truthy(synth_set(opts, "place.resize", optimization_default));
  const bool late_resize = sizing_enabled && place_options.plan_global_buffers && !place_options.mutation_policy().no_sizing && !place_options.repair_trials;
  const bool run_resize = sizing_enabled && !late_resize;
  const bool post_size_enabled = truthy(synth_set(opts, "dr.post_size", late_resize ? "true" : "false"));
  bool run_resynth = !isolated && truthy(synth_set(opts, "place.resynth", optimization_default));
  place_options.wl_resynth = truthy(synth_set(opts, "place.wl_resynth", optimization_default));
  // Routing as the last stage: the router owns the final cell sites, so placement keeps the wished positions.
  const bool run_route = truthy(synth_set(opts, "route", "false"));
  const auto synth_rcx = synth_set(opts, "map.spef", "");
  const auto place_rcx = synth_set(opts, "place.spef", "");
  const auto gr_rcx = synth_set(opts, "gr.spef", "");
  const auto dr_rcx = synth_set(opts, "dr.spef", "");
  const bool physical_rcx = !place_rcx.empty() || !gr_rcx.empty() || !dr_rcx.empty();
  const auto rcx_rules_path = synth_set(opts, "rcx_rules", "");
  const bool rcx_timing = run_sta && (physical_rcx || !synth_rcx.empty() || (!rcx_rules_path.empty() && synth_set(opts, "spef", "").empty()));
  place_options.clock_rcx |= rcx_timing;
  const auto fastroute_path = synth_set(opts, "gr.layer_adjustment", "auto") == "auto" ? synth_set(opts, "gr.fastroute", "") : std::string{};
  if (!rcx_rules_path.empty() && place_options.clock_coupling) {
    throw Lhd_error{"usage", "conflicting extraction profiles", "choose synth.rcx_rules or synth.route.timing_coupling"};
  }
  if (!rcx_rules_path.empty()) {
    std::ifstream input(rcx_rules_path);
    if (!input) {
      throw Lhd_error{"io", "cannot read synth.rcx_rules " + rcx_rules_path, ""};
    }
    try {
      const auto read_rules = [&](const livehd::physical::Technology& tech, const std::string& file) {
        const auto rc = livehd::placement::technology_route_rc(tech, liberty, file);
        return std::make_shared<const livehd::rcx::Rules>(livehd::rcx::Rules::read(input, tech, &rc));
      };
      if (run_place) {
        place_options.rcx_rules = read_rules(place_options.technology().lef, place_options.tech_rc_file);
      } else {
        const std::vector<std::string> files = absl::StrSplit(synth_set(opts, "lef", ""), ',', absl::SkipEmpty());
        place_options.rcx_rules = read_rules(livehd::physical::read_lef(files), wire_rc_setting(opts).file);
        res.inputs.push_back(rcx_rules_path);
      }
    } catch (const std::exception& e) {
      throw Lhd_error{"usage", "invalid synth.rcx_rules " + rcx_rules_path, e.what()};
    }
  }
  if (!dr_rcx.empty() && !run_route) {
    throw Lhd_error{"usage", "synth.dr.spef requires detailed routing", "set synth.route=true"};
  }
  if (physical_rcx && !run_place) {
    throw Lhd_error{"usage", "physical RC extraction requires placement", "set synth.place=true"};
  }
  std::set<fs::path> rcx_paths;
  for (const auto* path : {&synth_rcx, &place_rcx, &gr_rcx, &dr_rcx}) {
    if (!path->empty() && !rcx_paths.insert(fs::absolute(*path).lexically_normal()).second) {
      throw Lhd_error{"usage", "duplicate SPEF destination", *path};
    }
  }
  if (run_place && !place_options.io_layers.empty()) {
    try {
      (void)place_options.io_layer_names(place_options.technology().lef);
    } catch (const std::invalid_argument& e) {
      throw Lhd_error{"usage", e.what(), "choose an inclusive LEF range inside synth.route.layers with both routing directions"};
    }
  }
  if (run_route) {
    if (!run_place || (!run_sta && !physical_rcx) || !place_options.full || !place_options.final_cells || isolated) {
      throw Lhd_error{"usage", "synth.route requires full placement with synth.timing", "add synth.place=true"};
    }
    if (!place_options.clock_tree && place_options.floorplan.empty()) {
      throw Lhd_error{"usage", "synth.route needs the clock tree before routing",
                      "drop synth.clock.tree=false or synth.place.virtual_clock_buffers.realize=false"};
    }
    place_options.route_handoff = true;
    place_options.legroute_options.margin_repeaters = true;
  }
  if (truthy(synth_set(opts, "dr.gcell_repair", "auto")) && !truthy(synth_set(opts, "dr.gcell_bind", "true"))) {
    throw Lhd_error{"usage", "synth.dr.gcell_repair requires synth.dr.gcell_bind", ""};
  }
  if (place_options.reset_after_gr && (!place_options.buffers_after_gr || !livehd::placement::pcrs_active(place_options))) {
    throw Lhd_error{"usage", "synth.place.pcrs.reset_after_gr requires PCRS and synth.place.virtual_buffers.after_gr", ""};
  }
  if (place_options.clock_after_gr && (!place_options.buffers_after_gr || !place_options.clock_tree)) {
    throw Lhd_error{"usage", "synth.clock.tree.after_gr requires the clock tree and synth.place.virtual_buffers.after_gr", ""};
  }
  if (place_options.plan_global_buffers && !place_options.buffers_after_gr) {
    throw Lhd_error{"usage", "synth.place.virtual_buffers.gcell_plan requires synth.place.virtual_buffers.after_gr", ""};
  }
  if (place_options.virtual_repeater_model && !place_options.buffers_after_gr && !place_options.hold_buffers) {
    throw Lhd_error{"usage", "synth.place.virtual_buffers.repeaters requires buffers realized late",
                    "set synth.place.virtual_buffers.after_gr=true, or leave synth.place.virtual_data_buffers.realize at auto"};
  }
  if (const auto realize = synth_set(opts, "place.virtual_data_buffers.realize", "auto"); place_options.buffers_after_gr && realize != "auto" && !truthy(realize)) {
    throw Lhd_error{"usage", "synth.place.virtual_data_buffers.realize=false contradicts synth.place.virtual_buffers.after_gr",
                    "after_gr realizes the buffers on the stable global route"};
  }
  if (place_options.hold_buffers && synth_set(opts, "timing.engine", "fast") == "opentimer") {
    livehd::diag::warn("synth", "virtual-buffers-direct-timing", "unsupported")
        .msg("synth.timing.engine=opentimer times the virtual buffer trees the placement holds as direct drives")
        .hint(
            "the virtual-tree estimate is a fast-engine model: use synth.timing.engine=fast, or realize the buffers "
            "(synth.place.virtual_data_buffers.realize=true)")
        .emit();
  }
  if (place_options.buffers_after_gr
      && (!run_route || !place_options.full || !place_options.legroute || !place_options.legroute_verdict_real || !place_options.virtual_buffers)) {
    throw Lhd_error{"usage", "synth.place.virtual_buffers.after_gr requires full routing with virtual buffers and the real legroute verdict", ""};
  }
  // With pre-route legalization enabled, wished=true delays it until the placed DEF is produced.
  place_options.wished = run_route || truthy(synth_set(opts, "place.wished", "false"));
  if (place_options.wished && (!run_place || !place_options.full || isolated)) {
    throw Lhd_error{"usage", "synth.place.wished requires full placement", "add synth.place=true"};
  }
  // Whole-color resynthesis inside the final phase: off unless asked for, and only where the cone step can run.
  place_options.color_resynth = !isolated && truthy(synth_set(opts, "place.color_resynth", "false"));
  if (place_options.color_resynth) {
    if (!run_place || !run_sta || !place_options.full) {
      throw Lhd_error{"usage", "synth.place.color_resynth requires full placement with synth.timing", ""};
    }
    if (!livehd::synth::has_cone_provider(color_provider) || !livehd::synth::has_cone_provider(color_provider + ".delay")) {
      throw Lhd_error{"unsupported", "synth.place.color_resynth requires the " + color_provider + " providers", ""};
    }
    const int cells = std::stoi(synth_set(opts, "place.color_resynth.max_cells", "20000"));
    if (cells < 0) {
      throw Lhd_error{"usage", "invalid synth.place.color_resynth.max_cells", "expected a nonnegative cell count"};
    }
    place_options.color_resynth_max_cells = static_cast<unsigned>(cells);
  }
  // The interactive session serves the whole run and keeps the process alive afterwards.
  std::shared_ptr<livehd::placement::gui::Session> gui_session;
  std::string gui_video_out;
  const std::string gui_replay = synth_set(opts, "place.gui.replay", "");
  if (opts.gui || !gui_replay.empty()) {
    if (!run_place) {
      throw Lhd_error{"usage", "--gui needs placement", "add --set synth.place=true"};
    }
    livehd::placement::gui::Config gc;
    gc.centroid_strength = place_options.centroid_strength;
    // A replay may run later, after an input file was replaced at the same path.
    // Compare the physical inputs by content. Execution shares are local to the worker.
    auto inputs = place_options.lefs;
    inputs.insert(inputs.end(), opts.files.begin(), opts.files.end());
    for (const auto& list : {sta_liberty, resolve_macro_liberty(opts)}) {
      std::istringstream paths(list);
      for (std::string file; std::getline(paths, file, ',');) {
        inputs.push_back(std::move(file));
      }
    }
    for (const auto& file :
         {mapped_def, rcx_rules_path, fastroute_path, place_options.clock_coupling ? synth_set(opts, "route.timing_coupling", "") : std::string{},
          synth_set(opts, "clock.tree.leaf_schedule", ""), synth_set(opts, "clock.tree.arrival_targets", ""), synth_set(opts, "clock.tree.rc_fit", ""),
          synth_set(opts, "clock.tree.gate_activity", ""), synth_set(opts, "sdc", ""), place_options.floorplan, place_options.seed_file,
          place_options.macro_seed_state, place_options.tech_rc_file, place_options.tracks_file}) {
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
      if (key == "lhd.jobs" || key.starts_with("synth.place.gui.")) {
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
    gc.policy = *place_options.runtime_policy;
    gc.evaluator_policy = place_options.runtime_policy;
    const bool resuming = !opts.gui_replay.empty();  // after "replay from a checkpoint": replay, then interactive
    const bool pure_replay = !gui_replay.empty() && !resuming;
    gc.replay_path = resuming ? opts.gui_replay : gui_replay;
    if (resuming) {
      const auto colon = opts.gui_resume.rfind(':');
      gc.resume_label = opts.gui_resume.substr(0, colon);
      gc.resume_nth = colon == std::string::npos ? 1 : std::atoi(opts.gui_resume.c_str() + colon + 1);
      gc.replay_limit_seq = opts.gui_replay_seq;
    }
    if (!pure_replay) {  // a local agent (an assistant, a script) talks to the page's session through this Unix socket
      gc.controller_executable = opts.invocation_argv.at(0);
      if (opts.gui_worker_socket.empty() && !opts.workdir.empty()) {
        std::filesystem::create_directories(std::filesystem::path(opts.workdir) / "synth/place");
      }
      gc.agent_socket = opts.gui_worker_socket.empty() ? livehd::placement::gui::default_agent_socket(opts.workdir) : opts.gui_worker_socket;
      gc.target = opts.gui_worker_id.empty() ? "main" : opts.gui_worker_id;
      gc.batch_worker = opts.gui_worker_tier.starts_with("T");
      gc.timing_call_limit = opts.gui_timing_call_limit;
      gc.scoped_repair_worker = opts.gui_worker_tier == "T3-scoped";
      gc.resynthesis_available = livehd::synth::has_cone_provider(cone_provider);
      const bool repair_worker = opts.gui_worker_tier == "T3" || gc.scoped_repair_worker;
      gc.terminal_sizing = repair_worker ? opts.gui_repair_mode.contains("sizing") : sizing_enabled;
      gc.terminal_buffering = repair_worker ? opts.gui_repair_mode.contains("buffering") : run_resize;
      gc.terminal_resynthesis = repair_worker ? opts.gui_repair_mode.contains("resynthesis") : run_resynth;
      gc.repair_limit = repair_worker ? opts.gui_repair_limit : 0;
      // Repair, the legalize gate and edit mode work on legal cell sites (synth.place.legalize=true).
      gc.repair_available
          = place_options.full && place_options.final_cells && run_sta && !place_options.unresolved_def_nets && !place_options.route_handoff;
      gc.heavy_jobs = std::clamp(std::atoi(synth_set(opts, "place.gui.explore.heavy_jobs", "1").c_str()), 0, 128);
      gc.explore_timeout = std::max(1, std::atoi(synth_set(opts, "place.gui.explore.timeout", "600").c_str()));
      gc.explore_worker = synth_set(opts, "place.gui.explore.worker", "auto");
      if (gc.explore_worker != "auto" && gc.explore_worker != "replay" && gc.explore_worker != "snapshot") {
        throw Lhd_error{"usage", "place.gui.explore.worker expects auto, snapshot or replay", ""};
      }
      gc.snapshot_available = gc.target == "main" && run_sta && synth_set(opts, "timing.engine", "fast") == "fast";
      // auto -> 0 (inherit); an explicit value is a positive integer.
      const auto explore_auto = [&](const std::string& key) {
        const auto text = synth_set(opts, key, "auto");
        if (text == "auto") {
          return 0;
        }
        char* end = nullptr;
        const long value = std::strtol(text.c_str(), &end, 10);
        if (end == text.c_str() || *end != '\0' || value < 1 || value > 1000000000) {
          throw Lhd_error{"usage", std::format("synth.{} expects auto or a positive integer, got '{}'", key, text), ""};
        }
        return static_cast<int>(value);
      };
      gc.worker_memory_bytes = size_limit(opts, "place.gui.explore.memory_gb", "auto");
      if (opts.gui_worker_id.empty()) {
        const auto limit = size_limit(opts, "place.gui.explore.session_memory_gb", "auto");
        gc.session_root_pid = ::getpid();
        gc.session_memory_bytes = limit != 0 ? limit : livehd::host_resources().ram / 2;
      }
      gc.worker_disk_bytes = size_limit(opts, "place.gui.explore.disk_gb", "4");
      gc.history_result_bytes = size_limit(opts, "place.gui.explore.history_gb", "0.015625");
      for (const std::string tier : {"T1", "T2", "T3", "T4", "foreground", "region"}) {
        auto key = tier;
        if (key[0] == 'T') {
          key[0] = 't';
        }
        const auto seconds = explore_auto("place.gui.explore.timeout." + key);
        if (seconds > 0) {
          gc.tier_timeout[tier] = seconds;
        }
      }
      gc.explore_queue = std::clamp(std::atoi(synth_set(opts, "place.gui.explore.queue", "8").c_str()), 1, 1024);
      gc.explore_open = std::clamp(std::atoi(synth_set(opts, "place.gui.explore.open", "12").c_str()), 1, 1024);
      const auto worker_threads = std::atoi(synth_set(opts, "place.gui.explore.threads", "1").c_str());
      if (worker_threads < 1) {
        throw Lhd_error{"usage", "place.gui.explore.threads requires a positive thread count", ""};
      }
      const auto ceiling = livehd::Job_manager::global().ceiling();
      gc.explore_threads = std::min(unsigned(worker_threads), std::max(1u, ceiling - 1));
      gc.explore_jobs = std::clamp(std::atoi(synth_set(opts, "place.gui.explore.jobs", "2").c_str()), 0, 128);
      if (opts.gui_worker_id.empty()) {
        const auto scorer = synth_set(opts, "place.gui.explore.scorer", "");
        if (!scorer.empty()) {
          const std::filesystem::path floorplan = mapped_def.empty() ? std::filesystem::path{} : std::filesystem::absolute(mapped_def);
          const auto flow = synth_set(opts, "place.gui.explore.flow", "");
          const auto name = floorplan.filename().string();
          if (mapped_def.empty() || flow.empty() || (name != "1_1_u60_floorplan.def" && name != "2_1_floorplan.def")) {
            throw Lhd_error{"usage", "T4 validation needs a PlaceReasoner-Bench mapped DEF and synth.place.gui.explore.flow", ""};
          }
          gc.invocation_start_s = gui_invocation_start_s;
          gc.validation_args = {"python3",
                                std::filesystem::absolute(scorer).string(),
                                floorplan.parent_path().parent_path().string(),
                                "--flow",
                                std::filesystem::absolute(flow).string(),
                                "--aspect",
                                name == "2_1_floorplan.def" ? "2:1" : "1:1",
                                "--openroad",
                                synth_set(opts, "place.gui.explore.openroad", "openroad")};
        }
        // Reconstruct normalized inputs; emit slots, result paths and mutable
        // caches are outputs of the parent and never enter the replay recipe.
        gc.worker_args = {gc.controller_executable, "synth", "--reader", opts.reader, "--seed", opts.seed};
        auto& args = gc.worker_args;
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
      rapidjson::StringBuffer buf;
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
      auto cwd = fs::current_path();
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
      entry("macro_liberty", resolve_macro_liberty(opts));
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
    gc.port = opts.gui_port;
    gc.open_browser = !opts.gui_no_open;
    gc.interactive = opts.gui_interactive;
    if (gc.target == "main" && !opts.workdir.empty()) {
      gc.feedback_dir = opts.workdir + "/synth/place/feedback";
      if (!pure_replay) {
        gc.experiment_path = opts.workdir + "/synth/place/experiments.jsonl";
      }
    }
    gc.poll = std::max(1, std::min(20, std::atoi(synth_set(opts, "place.gui.poll", "10").c_str())));
    gc.min_iters = std::max(1, std::atoi(synth_set(opts, "place.gui.min_iters", "20").c_str()));
    gc.start_paused = false;  // the flow runs on its own; synth.place.gui.break arms where it stops
    gc.history_every = std::max(1, std::atoi(synth_set(opts, "place.gui.history_every", "50").c_str()));
    gc.history_bytes = size_limit(opts, "place.gui.history_gb", "0.25");
    gc.timing_budget = std::clamp(std::atoi(synth_set(opts, "place.gui.timing_budget", "10").c_str()), 0, 100);
    gc.trace_path = pure_replay               ? std::string{}
                    : !opts.gui_trace.empty() ? opts.gui_trace
                    : opts.workdir.empty()    ? std::string{}
                                              : opts.workdir + "/synth/place/gui_trace.jsonl";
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
        const auto bare = key.starts_with("synth.") ? key.substr(6) : key;
        static const std::set<std::string> region_owned{"input_mapped_def", "place.die",         "place.core",     "place.floorplan",
                                                        "place.start_map",  "place.utilization", "place.aspect",   "place.core_margin",
                                                        "place.gui.replay", "place.gui.video",   "place.gui.poll", "lhd.jobs"};
        if (!region_owned.contains(bare)) {
          gc.region_args.insert(gc.region_args.end(), {"--set", key + "=" + value});
        }
      }
    }
    gc.restart
        = [worker_id = opts.gui_worker_id, worker_socket = opts.gui_worker_socket, worker_tier = opts.gui_worker_tier, repair_limit = opts.gui_repair_limit,
           timing_limit = opts.gui_timing_call_limit, repair_mode = opts.gui_repair_mode, invocation = opts.invocation_argv, work_directory = opts.workdir,
           trace_path = gc.trace_path](const livehd::placement::gui::Restart_request& r) -> std::string {
      // Re-run the flow with the recorded actions up to the checkpoint under other flags: re-execute this process (same
      // pid, port and token, so the open page just reconnects). Caches that would skip the placement are removed.
      if (!r.from_start && (work_directory.empty() || trace_path.empty())) {
        return "restart needs --workdir (the action trace is what gets replayed)";
      }
      namespace fs = std::filesystem;
      std::error_code ec;
      const auto resume_trace = trace_path + ".resume";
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
      const auto& in = invocation;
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
          if (r.set.contains(key) || r.set.contains("synth." + bare(key))
              || ((key.starts_with("place.") || key.starts_with("clock.")) && r.set.contains("synth." + key))) {
            ++i;
            continue;
          }
        }
        args.push_back(t);
      }
      auto raw = std::find(args.begin(), args.end(), "--");
      std::vector<std::string> tail(raw, args.end());
      args.erase(raw, args.end());
      for (const auto& [key, value] : r.set) {
        args.push_back("--set");
        args.push_back(key + "=" + value);
      }
      args.insert(args.end(), {"--gui", "--gui-no-open", "--gui-port", std::to_string(r.listen_port), "--gui-token", r.token});
      if (!r.from_start) {
        args.insert(args.end(),
                    {"--gui-resume", r.label + ":" + std::to_string(r.nth), "--gui-replay", resume_trace, "--gui-replay-seq", std::to_string(r.seq)});
      }
      args.insert(args.end(), tail.begin(), tail.end());
      int inherited_table = -1;
      if (!worker_id.empty()) {
        inherited_table = fcntl(livehd::Job_manager::global().shared_fd(), F_DUPFD, 3);
        if (inherited_table < 0) {
          return "could not retain admission table across restart";
        }
        args.insert(args.begin() + 1, {"--set", "lhd.role=place_worker", std::to_string(getppid()), worker_socket, worker_id, std::to_string(inherited_table),
                                       worker_tier, std::to_string(repair_limit), repair_mode, std::to_string(timing_limit)});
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

    {  // the flags the page may edit: synth.place.* and the physical clock options with the values this run uses
      std::string json = "[";
      bool first = true;
      for (const auto& opt : kSynthSetOptions) {
        const std::string_view name{opt.name};
        const bool clock = name == "clock.tree" || name.starts_with("clock.tree.") || name == "clock.gate_flatten" || name == "clock.quadratic_seed";
        if (name != "place" && !name.starts_with("place.") && !clock) {
          continue;  // what `lhd list options synth.place` lists, plus the placement-stage synth.clock.* options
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
                            opt.kind == Synth_set_option::Kind::boolean   ? "boolean"
                            : opt.kind == Synth_set_option::Kind::integer ? "integer"
                                                                          : "text",
                            // synth.place itself must stay on for a placement session; source attributes have no run-wide value
                            opt.kind == Synth_set_option::Kind::source_only || opt.name == "place" ? "true" : "false", esc(opt.help));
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
      // Every location in flow order. `available` false: these options never reach it (why: `never`). `reach` not empty:
      // the design decides while the flow runs. synth.place.gui.break arms some at startup. A trial worker builds the same
      // list (its replayed baseline identity must match main's); its replay passes them until its checkpoint.
      const bool clock_view = place_options.full && place_options.clock_tree && place_options.final_cells;
      const std::string by_router = "legalization is handed to the router (synth.place.legalize=true legalizes in placement)";
      const std::map<std::string, std::string> never{
          {"legalize", place_options.route_handoff ? by_router : ""},
          {"edit", place_options.route_handoff ? by_router : ""},
          {"route", place_options.route_handoff ? "" : "placement legalizes itself (synth.place.legalize=true): its last stop is legalize"},
          {"post_cts", clock_view ? "" : "it needs the native clock tree (synth.clock.tree=true with full placement)"}};
      const std::string by_design = "the design and its floorplan decide it while the flow runs";
      std::vector<livehd::placement::gui::Stage_switch> stages{
          {"fp", true, true, false, by_design},
          {"macro", true, true, false, by_design},
          {"macro_legalize", true, true, false, by_design},
          {"final", true, true, false, by_design},
          {"legalize", true, !place_options.route_handoff},
          {"edit", true, !place_options.route_handoff},
          {"route", true, place_options.route_handoff},
          {"post_cts", true, clock_view, false, "only when the flow builds the native clock tree"}
      };
      std::string names;
      for (const auto& s : stages) {
        names += (names.empty() ? "" : ", ") + s.name;
      }
      // synth.place.gui.break arms every occurrence, synth.place.gui.tbreak the next one only (the socket's break and tbreak).
      for (const auto* option : {"place.gui.break", "place.gui.tbreak"}) {
        const bool once = std::string_view(option) == "place.gui.tbreak";
        for (const auto part : absl::StrSplit(synth_set(opts, option, ""), absl::ByAnyChar(", "), absl::SkipEmpty())) {
          const std::string location(part);
          const auto found = std::ranges::find(stages, location, &livehd::placement::gui::Stage_switch::name);
          if (found == stages.end()) {
            throw Lhd_error{"usage", std::format("synth.{}: unknown location '{}'", option, location), "locations: " + names};
          }
          if (!found->available) {
            throw Lhd_error{"usage", std::format("synth.{}: this run never reaches {}: {}", option, location, never.at(location)), ""};
          }
          if (!found->on && found->once != once) {
            throw Lhd_error{"usage", std::format("synth.place.gui.break and synth.place.gui.tbreak both name {}", location), "keep it in one of them"};
          }
          // fp, macro and final are how a run holds at its start: info_break says whether they were reached, no warning.
          if (!found->reach.empty() && location != "fp" && location != "macro" && location != "final") {
            std::fprintf(stderr, "synth.%s: %s is armed; whether this run reaches it is not known yet (%s)\n", option, location.c_str(), found->reach.c_str());
          }
          found->on = false;
          found->once = once;
        }
      }
      gui_session->set_stages(std::move(stages));
      std::fprintf(stderr, "lhd synth --gui: %s\n", gui_session->url().c_str());
      if (!gui_session->agent_socket().empty()) {
        std::fprintf(stderr, "lhd synth --gui agent socket (local, mode 0600): %s   (tools/lhd_gui.py --workdir W help)\n",
                     gui_session->agent_socket().c_str());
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
    int uncaught;
    std::string& video_out;
    std::string workdir;
    std::string adder_scopes;
    livehd::placement::gui::Adder_provider adder_provider;
    ~Gui_finish() {
      if (session && std::uncaught_exceptions() == uncaught) {
        session->wait_finish(std::move(adder_scopes), std::move(adder_provider));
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
  } gui_finish{gui_session, std::uncaught_exceptions(), gui_video_out, opts.workdir, {}, {}};
  Adder_sources adder_sources;
  place_options.capture_exploration_end = opts.gui_worker_tier == "T2-end";
  place_options.gui_post_cts = opts.gui_worker_tier.empty();  // the view is built only if post_cts is armed (place.cpp)
  place_options.resynth_capture = synth_set(opts, "place.resynth.capture", "");
  if (opts.gui_worker_tier == "T3") {
    place_options.repair_trials
        = std::make_shared<livehd::placement::Options::Repair_trials>(livehd::placement::Options::Repair_trials{opts.gui_repair_limit, 0, false});
  }
  // Timing weights are the normal full-placement objective. Synthesis-only
  // and GP-only commands do not enter the full-placement refinement loop.
  const bool geometry_only_rcx = physical_rcx && !run_sta;
  bool run_timing_place = !isolated && truthy(synth_set(opts, "place.timing_driven", run_place && place_options.full && !geometry_only_rcx ? "true" : "false"));
  const bool macro_plan_only = run_place && place_options.full && !place_options.final_cells;
  const bool measure_macro = truthy(synth_set(opts, "place.macro.measure", "false"));
  const bool prepare_final_input = !macro_plan_only || measure_macro;
  const bool build_pcrs_clock = run_place && place_options.full && place_options.clock_tree && !macro_plan_only;
  // A first tree switches the timers to a propagated clock for the steps before the final rebuild. By default there is
  // none: those steps time an ideal clock, and the tree is built once, from the optimized positions. With an early,
  // unbalanced tree, input paths timed against an ideal clock can trip the hold guard during buffer sweeps.
  const bool initial_pcrs_clock = build_pcrs_clock && !place_options.clock_after_gr && truthy(synth_set(opts, "clock.tree.initial", "false"));
  // Bus order is a default refinement. Multi-row placement can skip it unless the user asked for region refinement.
  const bool region_requested = !synth_set(opts, "place.region.busorder", "").empty() || truthy(synth_set(opts, "place.region.boundarypins", "false"))
                                || truthy(synth_set(opts, "place.region.pinalign", "false"));
  place_options.automatic_boundary_mesh = !region_requested;
  // BSYN hands over the same netlist whether or not a placement follows. Its buffers are part of how it met the clock: they
  // take the loads that can wait off a slow gate, mostly on nets that no fanout limit would ever make a tree of. So it builds
  // its trees itself (synth.place.virtual_data_buffers.realize=auto) and the placement adds, late, what the placed wires need.
  // realize=false defers all data trees, including primary inputs. Any placement plans them, and synthesis times every net
  // past synth.fanout.max as such a tree. Trees that no constraint guides, and those of another mapper, group loads without
  // timing: the placement plans them, unless there is none. Then synthesis builds that of a primary input, so that the
  // netlist compares with another tool's.
  const bool fast_sta = run_sta && synth_set(opts, "timing.engine", "fast") == "fast";
  const bool can_defer
      = fast_sta && synth_set(opts, "fanout.trees", "auto") != "mapper" && std::strtoul(synth_set(opts, "fanout.max", kDefaultFanoutMax).c_str(), nullptr, 10) >= 2;
  const auto realize_opt = synth_set(opts, "place.virtual_data_buffers.realize", "auto");
  const std::string sdc = synth_set(opts, "sdc", "");
  const bool realize_trees = (realize_opt == "auto" || truthy(realize_opt)) && (!run_place || (bsyn && can_defer && !sdc.empty()));
  const bool defer_to_place = !run_place || (place_options.virtual_buffers && place_options.virtual_repeater_model);
  const auto data_trees = synth_set(opts, "backsynth.virtual_buffers", kDefaultBsynVirtualBuffers);
  const bool virtual_data = data_trees == "auto" ? run_place && bsyn && can_defer && defer_to_place && !realize_trees : truthy(data_trees);
  if (virtual_data) {
    if (!bsyn || !can_defer) {
      throw Lhd_error{"usage", "BSYN virtual buffers require synth.mapper=bsyn, fast STA, post-mapping trees and a data cap of at least two", ""};
    }
    if (run_place && !defer_to_place) {
      throw Lhd_error{"usage", "Virtual buffers require placement's all-data virtual repeater model", ""};
    }
  }
  // With the data trees already built, the last step adds the stages that shield a loaded register and sizes the result.
  // Trees that were asked to be virtual become cells there too, when no placement will plan them.
  const bool finish_trees = bsyn && !virtual_data && data_trees == "auto" && can_defer && (!run_place || realize_trees);
  const bool realize_at_end = realize_trees && (finish_trees || (virtual_data && !run_place));
  const bool placer_trees = run_place && !finish_trees;
  bool trees_built = false;
  const bool realize_input_trees = !virtual_data && !placer_trees && realize_trees;
  const auto timing_libraries = std::make_shared<livehd::timing::fast::Synth_library_cache>();
  const auto lef_clock_buffers = synth_set(opts, "lef", "").empty() || input_mapped ? std::set<std::string>{} : wire_estimate().clock_buffers;
  const auto add_virtual_inputs = [&](livehd::timing::fast::Report_inputs& in) {
    const auto fanout = std::strtoul(synth_set(opts, "fanout.max", kDefaultFanoutMax).c_str(), nullptr, 10);
    if (realize_input_trees || trees_built || fanout < 2 || liberty.empty()) {
      return;
    }
    std::string why;
    if (const auto cells = livehd::tmap::shared_match_library(liberty, why, false, lef_clock_buffers); cells && cells->buffer()) {
      if (virtual_data) {
        in.virtual_data_limits = [cells, fanout, reset_max](const auto& bound, const auto& binding) {
          return livehd::tmap::virtual_data_limits(bound, binding, *cells, static_cast<uint32_t>(fanout), reset_max);
        };
      }
      in.virtual_input_buffer = cells->gate(*cells->buffer()).name;
      in.virtual_input_fanout = static_cast<uint32_t>(fanout);
      in.virtual_deadline = truthy(synth_set(opts, "fanout.deadline", "false"));
      for (const auto id : cells->sizes(*cells->buffer())) {
        in.virtual_input_strengths.push_back(cells->gate(id).name);
      }
    } else if (virtual_data) {
      throw Lhd_error{"usage", "Virtual buffers require a characterized Liberty buffer", why};
    }
  };
  const int timing_rounds = std::stoi(synth_set(opts, "place.timing_rounds", "3"));
  if (timing_rounds < 1 || timing_rounds > 8) {
    throw Lhd_error{"usage", "synth.place.timing_rounds expects 1..8", ""};
  }
  if ((run_resize || run_timing_place || run_resynth) && (!run_place || !run_sta || !place_options.full)) {
    throw Lhd_error{"usage", "physical optimization requires placement in full mode and OpenTimer", ""};
  }
  place_options.resynth_mffc = native_tmap && use_critical_targets;
  if (run_resynth && !livehd::synth::has_cone_provider(cone_provider)) {
    throw Lhd_error{"unsupported", "cone resynthesis requires the " + cone_provider + " provider", ""};
  }
  if (find_slot(opts.emit_dirs, "def") && (!run_place || !place_options.full)) {
    throw Lhd_error{"usage", "def: output requires synth.place=true and synth.place.mode=full", ""};
  }
  const bool planning = forecast || truthy(synth_set(opts, "clock.preview", "false"));
  if (planning && (!bsyn || input_mapped || !build_pcrs_clock || !fast_sta || sdc.empty() || gui_session || backsearch == "off" || backsearch == "check")) {
    throw Lhd_error{"usage", "BSYN clock feedback requires BSYN search, full PCRS placement, fast timing and an SDC", "use a noninteractive source synthesis"};
  }
  if (measure_macro && (!run_place || !place_options.full || !run_sta || sdc.empty())) {
    throw Lhd_error{"usage", "macro handoff measurement needs full placement and constrained timing", "enable synth.place, synth.timing and set synth.sdc"};
  }
  const std::string spef = synth_set(opts, "spef", "");
  if (!synth_rcx.empty() && !spef.empty()) {
    throw Lhd_error{"usage", "synth.spef input cannot be combined with synth.map.spef", "choose the external or the predicted RC network"};
  }
  if (run_place && !spef.empty()) {
    throw Lhd_error{"usage", "synth.spef cannot be combined with generated placement RC", ""};
  }
  place_options.allow_missing_wire_rc = !physical_rcx && !run_sta && !run_timing_place && !run_resize && !run_resynth;
  {
    std::vector<std::string> extra;
    if (!sdc.empty()) {
      extra.push_back(sdc);
    }
    if (!spef.empty()) {
      extra.push_back(spef);
    }
    check_inputs_exist(extra);
    if (!liberty.empty()) {  // the files the user named, not the library merged from them
      for (const auto& f : liberty_option_files(opts)) {
        res.inputs.push_back(f);
      }
    }
    for (const auto& f : extra) {
      res.inputs.push_back(f);
    }
  }

  // ---- the workdir layout ---------------------------------------------------
  // <workdir>/synth/{lg,net,qor.json,timing.json}; workdir() mints a scratch dir
  // when the user named none (nothing under it is then a declared artifact).
  const bool user_workdir = !opts.workdir.empty();
  const bool explicit_io_resynth = std::any_of(opts.sets.begin(), opts.sets.end(), [](const auto& value) { return value.first == "synth.place.io_resynth"; });
  double io_resynth_percent = 0;
  try {
    const auto text = synth_set(opts, "place.io_resynth", input_mapped ? "0" : "5");
    size_t end = 0;
    io_resynth_percent = std::stod(text, &end);
    if (end != text.size() || !std::isfinite(io_resynth_percent) || io_resynth_percent < 0 || io_resynth_percent > 100) {
      throw std::invalid_argument("percent");
    }
  } catch (const std::exception&) {
    throw Lhd_error{"usage", "synth.place.io_resynth expects a percent in [0,100]", "0 disables whole-color feedback"};
  }
  if (input_mapped && io_resynth_percent > 0) {
    throw Lhd_error{"usage", "synth.input_mapped cannot use mapping or whole-color feedback options", ""};
  }
  if (explicit_io_resynth && io_resynth_percent > 0 && !user_workdir) {
    throw Lhd_error{"usage", "synth.place.io_resynth needs --workdir", "use a separate workdir for each placement configuration"};
  }
  if (explicit_io_resynth && io_resynth_percent > 0 && (!run_place || !place_options.full || !run_sta)) {
    throw Lhd_error{"usage", "synth.place.io_resynth requires full placement with timing", "use 0 to disable"};
  }
  if (gui_session && !sdc.empty()) {
    if (const auto clock_period = sdc_min_clock_period_ps(sdc, liberty)) {
      gui_session->set_clock_period_ps(*clock_period);
    }
  }
  std::shared_ptr<livehd::synth::Io_store> io_store;
  const bool native_io = native_tmap && explicit_io_resynth && io_resynth_percent > 0 && !macro_plan_only;
  if (!macro_plan_only && io_resynth_percent > 0 && user_workdir && run_place && place_options.full && run_sta && (!native_tmap || native_io)) {
    const auto period = sdc.empty() ? std::nullopt : sdc_min_clock_period_ps(sdc, liberty);
    if (!period && explicit_io_resynth) {
      throw Lhd_error{"usage", "synth.place.io_resynth needs a resolvable SDC clock period", "set synth.sdc or disable io_resynth"};
    }
    if (period && !native_tmap) {
      io_store = std::make_shared<livehd::synth::Io_store>(opts.workdir + "/abc_cache", *period, opts.incremental,
                                                         std::format("{:016x}", livehd::opentimer::kStaSrcSalt));
    }
  }
  // The entry of compile (lhd/flow_steps.hpp): the IO store as the run starts. The store learns from every run of the
  // workdir (abc_cache/io_timing.json), so a rerun (--from compile, pass.color or pass.abc) starts from this snapshot,
  // not from what the recorded run left: it repeats the recorded run instead of a later one.
  if (auto* steps = lhd::steps::current(); steps && !steps->restarting() && place_options.chunk_manifest.empty()) {
    if (!steps->plan().rerun.empty()) {
      const auto loaded = steps->load_entry("compile");
      if (io_store) {
        const auto text = livehd::file_utils::read_file((loaded.dir / "io_store.json").string());
        if (!text) {
          throw Lhd_error{"checkpoint", "the compile entry has no IO store snapshot", loaded.dir.string()};
        }
        io_store->restore(*text);
      }
      steps_restore_place_cache(fs::path(opts.workdir) / "place_cache", workdir(opts) + "/synth", loaded.dir, true);
    } else {
      const auto edir = steps->entry_dir("compile");
      std::error_code ec;
      fs::remove_all(edir, ec);
      fs::create_directories(edir, ec);
      std::vector<lhd::steps::File_entry> files;
      if (io_store) {
        std::ofstream((edir / "io_store.json").string()) << io_store->snapshot();
        files.push_back({"io_store.json", false});
      }
      steps_save_place_cache(fs::path(opts.workdir) / "place_cache", workdir(opts) + "/synth", edir, files, true);
      steps->save_entry("compile", files, io_store ? R"({"io_store":true})" : R"({"io_store":false})");
    }
  }
  const std::string root = workdir(opts) + "/synth";
  ensure_dir(root);
  const std::string lg_dir = root + "/lg";
  const auto* lg_emit = find_slot(opts.emit_dirs, "lg");
  const auto* report_emit = find_slot(opts.emit_dirs, "report");
  // --emit-dir lg: RELOCATES the mapped netlist (one copy, not two).
  const std::string net_dir = lg_emit != nullptr ? lg_emit->path : root + "/net";
  const bool publish_net = user_workdir || lg_emit != nullptr;
  if (paths_nest(net_dir, lg_dir)) {
    throw Lhd_error{"usage", std::format("--emit-dir lg:{} is the flow's own compiled-design directory", net_dir),
                    "the mapped netlist goes to <workdir>/synth/net by default; name another directory"};
  }
  for (const auto& in : ir.lg_dirs) {
    if (paths_nest(in, lg_dir)) {
      throw Lhd_error{"usage", std::format("lg:{} is the flow's own compiled-design directory under --workdir", in),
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
  // A step restart (--from S, lhd/flow_steps.hpp) keeps what the recorded run wrote before S: no purge, no compile, no
  // coloring, no mapping; the entry checkpoint of S puts back the state those steps produced.
  auto* const flow_steps = lhd::steps::current();
  const bool gr_checkpoint = flow_steps && flow_steps->plan().until == "global_router";
  const bool steps_resume = flow_steps && flow_steps->restarting();
  // save_resume: --from physical_cache.store, the reports from its entry (the signoff.timing entry plus the report's STA)
  const bool save_resume = flow_steps && flow_steps->resumes_at("physical_cache.store");
  const bool tail_resume = save_resume || (flow_steps && flow_steps->resumes_at("signoff.timing"));
  // a rerun (--from compile, pass.color, pass.abc) recomputes the placement: no completed generation, no placement hint
  const bool steps_rerun = flow_steps && !flow_steps->plan().rerun.empty();
  if (!steps_resume) {
    purge_synth_products(root, lg_dir, ir.lg_dirs);
  }
  const std::vector<Typed_path> user_emits = opts.emits;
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
  if (!steps_resume) {
    try {
      compile_command(opts, res);
    } catch (...) {
      // Frontend failures still owe the caller its requested diagnostics emit.
      // The temporary compile outputs must not hide that slot during unwinding.
      opts.emits = user_emits;
      opts.emit_dirs = user_emit_dirs;
      write_synth_lint(opts, res);
      throw;
    }
  }
  opts.emits = user_emits;
  opts.emit_dirs = user_emit_dirs;
  if (res.status != "pass") {
    write_synth_lint(opts, res);
    return;
  }
  livehd::diag::sink().set_step("synth");

  std::unique_ptr<hhds::GraphLibrary> bypass_library;
  std::unique_ptr<livehd::synth::Clock_trial> clock_trial;
  Eprp_var var;
  load_lg_into_var(lg_dir, var);
  if (var.graphs.empty()) {
    throw Lhd_error{"config", "the design compiled to no LGraphs -- nothing to synthesize", "a type/constant-only unit has no module"};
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
  auto top_g = pick_top_graph(var, "", opts.top, "", "synth", "synth");
  const hhds::Graph* lint_root = top_g.get();
  write_synth_lint(opts, res, {&lint_root, 1});
  if (flow_steps) {
    flow_steps->stop_after("compile");
  }
  const std::string top{top_g->get_name()};
  resolve_released_ports(opts, *top_g, run_place, calibration || planning);
  if (const auto por = synth_set(opts, "power_on_reset", ""); !por.empty()) {
    if (input_mapped || truthy(synth_set(opts, "drop_init", "false"))) {
      throw Lhd_error{"usage", "synth.power_on_reset requires unmapped logic with synth.drop_init=false", ""};
    }
    const bool active_low = por.front() == '!';
    const auto input = std::string_view(por).substr(active_low ? 1 : 0);
    const auto io = top_g->get_io();
    if (!io->has_input(input) || livehd::graph_util::bits_of(top_g->get_input_pin(input), *io, input) != 1) {
      throw Lhd_error{"usage", std::format("synth.power_on_reset requires a one-bit input on {} (got '{}')", top, input),
                      "name an existing top-level port, e.g. por or !por_n for active low"};
    }
    if (!steps_resume) {
      const auto count = livehd::synth::bind_power_on_reset(*top_g, input, active_low);
      livehd::diag::outcome("synth", "power-on-reset", "progress")
          .msg("bound {} resetless register definition(s) to asynchronous power-on reset {}", count, por)
          .emit();
    }
  }
  if (const auto bits = synth_set(opts, "clock.bypass_bits", ""); !bits.empty() && !steps_resume) {
    if (input_mapped || !synth_set(opts, "clock.parent_bits", "").empty() || !synth_set(opts, "clock.bypass_regs", "").empty()
        || !synth_set(opts, "clock.data_input", "").empty()) {
      throw Lhd_error{"usage", "synth.clock.bypass_bits requires unmapped logic without other clock edits", ""};
    }
    bypass_library = std::make_unique<hhds::GraphLibrary>();
    const std::vector<std::string_view> names = absl::StrSplit(bits, ',');
    auto trial = livehd::synth::Clock_source::bypass_bits(*bypass_library, *top_g, names, var.graphs.size() > 1);
    if (!trial) {
      throw Lhd_error{"unsupported", "synth.clock.bypass_bits needs distinct independently gated bits", "use compile.clock.optional_gates=bits"};
    }
    var.graphs.assign(1, trial);
    res.recipe_steps.emplace_back("synth.clock.bypass_bits=" + bits);
  }
  if (const auto regs = synth_set(opts, "clock.bypass_regs", ""); !regs.empty() && !steps_resume) {
    if (input_mapped || !synth_set(opts, "clock.parent_bits", "").empty()) {
      throw Lhd_error{"usage", "synth.clock.bypass_regs requires unmapped logic without synth.clock.parent_bits", ""};
    }
    bypass_library = std::make_unique<hhds::GraphLibrary>();
    const std::vector<std::string_view> names = absl::StrSplit(regs, ',');
    const bool hierarchical = var.graphs.size() > 1;
    auto trial
        = hierarchical ? livehd::synth::Clock_source::bypass_occurrence(*bypass_library, *top_g, names) : livehd::copy_with_callees(*bypass_library, *top_g);
    if (!trial || (!hierarchical && !livehd::clock_gate::bypass_optional_group(*trial, names))) {
      throw Lhd_error{"unsupported", "synth.clock.bypass_regs needs all registers of one optional gate", "use compile.clock.optional_gates=keep"};
    }
    var.graphs.assign(1, trial);
    res.recipe_steps.emplace_back("synth.clock.bypass_regs=" + regs);
  }
  if (!steps_resume) {
    const auto bits = synth_set(opts, "clock.parent_bits", "");
    const auto input = synth_set(opts, "clock.data_input", "");
    const bool hierarchical = var.graphs.size() > 1;
    if (!bits.empty() || (hierarchical && !input.empty())) {
      if (!input_mapped && synth_set(opts, "clock.gate", "true") == "true" && synth_set(opts, "clock.gate_depth", "1") == "1" && !liberty.empty()
          && !livehd::liberty::resolve_dff_cells(liberty, "").icg_ladder.empty()) {
        clock_trial = input_clock_trial(opts, *top_g, bits, hierarchical);
        if (clock_trial) {
          var.graphs.assign(1, clock_trial->root);
          res.recipe_steps.emplace_back(bits.empty() ? "synth.clock.data_input=" + input : "synth.clock.parent_bits=" + bits);
        }
      } else if (!bits.empty()) {
        throw Lhd_error{"usage", "synth.clock.parent_bits requires unmapped logic, one level of clock gating and a Liberty ICG", ""};
      }
    }
    if (!input_mapped && !clock_trial && !bypass_library && truthy(synth_set(opts, "clock.source_names", "false"))) {
      bypass_library = std::make_unique<hhds::GraphLibrary>();
      const auto named = livehd::synth::Clock_source::name_anonymous(*bypass_library, var.graphs);
      if (!named) {
        throw Lhd_error{"unsupported", "cannot preserve unnamed source registers on the synthesis copy", ""};
      }
      if (*named) {
        res.recipe_steps.emplace_back(std::format("synth.clock.source_names:{}", *named));
      }
    }
  }
  if (run_place) {
    const auto records = opts.metadata ? opts.metadata->select("livehd.physical.power_grid", top) : std::vector<const rapidjson::Value*>{};
    const auto pg = synth_set(opts, "place.pg", "");
    const auto taps = synth_set(opts, "place.handoff.taps", "");
    if (records.size() > 1) {
      throw Lhd_error{"config", "multiple power-grid records match this design", "keep one grid per design"};
    }
    const bool native_cts_default = place_options.full && place_options.clock_tree && (taps.empty() || truthy(taps));
    if (pg.empty()
        && (!records.empty()
            || (native_cts_default && livehd::physical::detect_tech_profile(place_options.technology().lef, livehd::physical::Tech_policy::power_grid)))) {
      place_options.pg = "auto";
      // The grid turned on by the native clock tree is a default, not a request: when a block macro of the LEF has no pin for
      // a grid net it cannot be connected, and failing the whole run for it hides the cause ("too dense"). Say so and run
      // without the grid; synth.place.pg=auto asks for it, and then the macro is reported by name.
      if (records.empty()) {
        const auto& lef = place_options.technology().lef;
        const auto* const profile = livehd::physical::detect_tech_profile(lef, livehd::physical::Tech_policy::power_grid);
        const auto grid = livehd::placement::power_grid_profile(*profile);
        for (const auto& [name, macro] : lef.macros) {
          if (!macro.klass.starts_with("BLOCK") || !livehd::physical::hard_macro(macro)) {
            continue;
          }
          for (int n = 0; n < 2; ++n) {
            if (std::ranges::none_of(grid.pin_names[n], [&](const auto& pin) { return macro.pins.contains(pin); })) {
              std::fprintf(stderr, "lhd synth: native power grid left off: macro %s has no %s pin; set synth.place.pg=auto to require it\n", name.c_str(),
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
          if (std::ranges::any_of(frame.special_nets, [](const auto& net) { return (net.use == "POWER" || net.use == "GROUND") && !net.wires.empty(); })) {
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
        const auto& tech = livehd::physical::resolve_tech_profile(place_options.technology().lef, place_options.pg, livehd::physical::Tech_policy::power_grid);
        place_options.tuned_pg = std::make_shared<const livehd::placement::Pg_profile>(livehd::placement::tuned_power_grid(tech, *records.front()));
      }
    }
  }
  if ((truthy(synth_set(opts, "place.preroute", "false")) || truthy(synth_set(opts, "place.satlegalize.route", "false")))
      && (!run_place || !run_sta || !place_options.full || macro_plan_only || !place_options.handoff_taps || place_options.pg == "none"
          || place_options.pg == "off")) {
    throw Lhd_error{"usage", "pre-routing requires final full placement, timing, handoff taps and native power grid", ""};
  }
  if ((truthy(synth_set(opts, "place.preroute", "false")) || truthy(synth_set(opts, "place.satlegalize.route", "false")))
      && place_options.route_handoff) {
    throw Lhd_error{"usage",
                    "pre-routing requires legal cell sites",
                    run_route ? "drop synth.route=true or the pre-routing option" : "add synth.place.legalize=true"};
  }
  if (synth_set(opts, "place.pg.channel.patches", "").find_first_not_of(" \t\n\r\f\v") != std::string::npos
      && (!run_place || !place_options.full || macro_plan_only || !place_options.handoff_taps || place_options.pg == "none" || place_options.pg == "off")) {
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

  if (!place_options.macro_seed_state.empty()) {
    place_options.macro_seed_optional = opts.macro_seed_from_workdir;
    try {
      const auto bundle = livehd::metadata::Bundle::read(place_options.macro_seed_state);
      if (bundle.select("livehd.placement.state", top).size() != 1) {
        throw std::invalid_argument("macro seed needs one placement state for " + top);
      }
      auto poses = livehd::placement::read_macro_state(bundle, top);
      if (!poses.empty()) {
        place_options.macro_replay_poses = std::make_shared<const std::vector<livehd::placement::Macro_pose>>(std::move(poses));
      }
    } catch (const std::exception& error) {
      if (!place_options.macro_seed_optional) {
        throw Lhd_error{"usage", error.what(), ""};
      }
      // The workdir's training belongs to another design or schema: place freely, as without it.
      livehd::diag::warn("lhd.synth", "macro-seed-stale", "io")
          .msg("ignoring the workdir's trained macro arrangement {}: {}", place_options.macro_seed_state, error.what())
          .emit();
    }
  }
  if ((place_options.macro_seed != "free" || place_options.macro_replay_poses) && (!place_options.full || place_options.macro_mode != "none")) {
    throw Lhd_error{"usage", "macro seed selection requires native full placement", ""};
  }
  const bool reuse_realization
      = buffer_learning != "off" && opts.incremental && user_workdir && place_options.buffers_after_gr && fs::is_regular_file(realization_path);
  if (learn_realization || reuse_realization) {
    realization_identity = synth_fingerprint(opts, res, true);
    if (!realization_identity.empty()) {
      // The compiled design also captures included RTL headers and frontend file lists.
      realization_identity += physical_design_digest(lg_dir);
    }
  }
  if (reuse_realization) {
    std::ifstream record(realization_path);
    std::string header, version, id;
    std::getline(record, header);
    std::istringstream intro(header);
    if (!realization_identity.empty() && intro >> version >> id && version == "realization-v1" && id == realization_identity) {
      auto previous = std::make_shared<livehd::gcell::Realization_history>();
      std::string line, tag, name;
      bool complete = false;
      while (std::getline(record, line)) {
        std::istringstream fields(line);
        fields >> tag;
        if (tag == "buffer") {
          unsigned n;
          if (!(fields >> name >> n)) {
            break;
          }
          previous->buffers[name] = n;
        } else if (tag == "flop") {
          double x, y;
          if (!(fields >> name >> x >> y) || !std::isfinite(x) || !std::isfinite(y)) {
            break;
          }
          previous->flop_targets[name] = {x, y};
        } else if (tag == "grid") {
          for (auto& value : previous->grid) {
            fields >> value;
          }
          if (!fields) {
            break;
          }
        } else if (tag == "short") {
          int tile, n;
          if (!(fields >> tile >> n) || tile < 0 || n < 0) {
            break;
          }
          previous->cuts[tile] = n;
        } else if (tag == "end") {
          complete = true;
          break;
        }
      }
      if (complete) {
        place_options.legroute_options.history = std::move(previous);
        res.recipe_steps.emplace_back("pass.place.realization_history.loaded");
      }
    }
  }

  std::unique_ptr<Physical_cache> physical_cache;
  fs::path measured_record;
  std::string selected_cover_cache;
  // An interactive (or replayed) session must run the placement: no whole-flow physical replay, no placement cache.
  // A completed physical replay retains only the last tree, without intermediate guides or coupling nodes.
  // A later trial of a core search places with what the earlier ones measured. It is stored as well: the next run starts at its size,
  // and after an edit it keeps the core and the memories.
  if (!learning && !planning && user_workdir && opts.incremental && run_place && place_options.full && !gui_session && !physical_rcx && !rcx_timing
      && !gr_checkpoint) {
    auto dependencies = place_options.lefs;
    std::string libraries = sta_liberty + "," + resolve_macro_liberty(opts);
    std::replace(libraries.begin(), libraries.end(), ',', ' ');
    std::istringstream paths(libraries);
    for (std::string path; paths >> path;) {
      dependencies.push_back(path);
    }
    for (const auto& path : {mapped_def, sdc, rcx_rules_path, fastroute_path, place_options.clock_coupling ? synth_set(opts, "route.timing_coupling", "") : std::string{},
                             place_options.tech_rc_file, place_options.tracks_file, place_options.floorplan, synth_set(opts, "clock.tree.leaf_schedule", ""),
                             synth_set(opts, "clock.tree.arrival_targets", ""), synth_set(opts, "clock.tree.rc_fit", ""),
                             synth_set(opts, "clock.tree.gate_activity", ""), place_options.seed_file, place_options.macro_seed_state}) {
      if (!path.empty()) {
        dependencies.push_back(path);
      }
    }
    physical_cache = std::make_unique<Physical_cache>(fs::path(opts.workdir) / "physical_cache", lg_dir,
                                                      physical_descriptor(opts, place_options, top, *top_g->get_io(), plan_key), std::move(dependencies));
  }

  // ---- 1a. the ? of shared nets -----------------------------------------------
  // <root>/lg keeps it: it is the reference of a later LEC.
  if (!input_mapped && !steps_resume) {
    choose_unknown_nets(var, liberty);
  }

  // ---- 1b. satopt ahead of either mapper --------------------------------------
  // pass.satopt=true: one independent pass.satopt run on the in-memory design, the same for synth.mapper=abc and bsyn
  // (neither runs satopt itself, and none needs ABC). The synthesis profile may drop obligations that never reach a
  // netlist and refine memory don't-cares (port merges, collision windows proven unreachable). It runs before
  // pass.color: its new cells carry no color. The colored `boundary` stage runs after pass.color (below).
  // <root>/lg stays the compile's output: the rewrite lives on the in-memory graphs only.
  // Unset pass.satopt runs the `memory` stage alone (whole-array clears folded into the reset, port merges,
  // collision windows): the measured win on clear loops, nothing to do without a memory (then no step at all).
  // pass.satopt=true runs every stage (or the pass.satopt.stages list); pass.satopt=false runs none.
  const auto satopt_explicit = satopt_setting(opts);
  std::optional<std::string> satopt_stages;  // the user's pass.satopt.stages, if any
  for (const auto& [key, value] : opts.sets) {
    if (key == "pass.satopt.stages") {
      satopt_stages = value;
    }
  }
  const bool satopt_memory_default = !satopt_explicit && !satopt_stages && [&] {
    for (const auto& g : var.graphs) {
      if (!g) {
        continue;
      }
      for (const auto n : g->body().nodes()) {
        if (livehd::graph_util::type_op_of(n) == Ntype_op::Memory) {
          return true;
        }
      }
    }
    return false;
  }();
  const bool synth_satopt = !input_mapped && !steps_resume && (satopt_explicit.value_or(false) || satopt_memory_default);
  if (synth_satopt) {
    Eprp_var::Eprp_dict labels;
    labels["top"] = top;
    Eprp_var::Eprp_dict forced{{"profile", "synthesis"}};
    if (satopt_memory_default) {
      forced["stages"] = "memory";
    }
    run_satopt_step(var, std::move(labels), opts, res, forced);
  }

  // ---- 2. coloring ------------------------------------------------------------
  // The synthesis regions bound mapper memory and key incremental reuse.
  // The colors live on the in-memory graphs only — <root>/lg is NOT
  // rewritten: the coloring is seeded and deterministic, pass.abc digests
  // region CONTENT, and <root>/lg stays exactly the compile's output.
  if (!input_mapped && !steps_resume) {
    Eprp_var::Eprp_dict labels;
    labels["alg"] = "synth";
    labels["seed"] = opts.seed;
    labels["top"] = top;
    merge_sets(opts, "pass.color", labels);
    labels["liberty"] = liberty;
    if (labels["alg"] != "synth") {
      throw Lhd_error{"usage", std::format("synth controls the coloring algorithm (got --set color.alg={})", labels["alg"]),
                      "another coloring is the manual flow: `lhd pass color <alg>` then `lhd pass abc`"};
    }
    // Inlining alone preserves color boundaries. Only the debug request also replaces the coloring.
    if (flatten_label(opts) == "true") {
      labels["alg"] = "flat";
    }
    if (opts.stats) {
      labels["stats"] = "true";
    }
    run_step("pass.color", var, labels, opts, res);
    // satopt's `boundary` stage reads the final colors: the instance boundaries of the hierarchy, then every value a
    // color reads from another. Shared profile, no cleanup (a fold would leave the new cells uncolored).
    if (synth_satopt && !satopt_memory_default) {
      if (const auto set = livehd::satopt::parse_stages(satopt_stages.value_or(""), livehd::satopt::Profile::shared);
          set && set->has(livehd::satopt::Stage::boundary)) {
        Eprp_var::Eprp_dict sat;
        sat["top"] = top;
        run_satopt_step(var, std::move(sat), opts, res, {{"stages", "boundary"}, {"profile", "shared"}, {"cleanup", "false"}});
      }
    }
  }

  // The synthesis groups as colored.
  const auto write_groups = [&] {
    const auto ceiling = static_cast<uint32_t>(std::strtoul(synth_set(opts, "fanout.max", kDefaultFanoutMax).c_str(), nullptr, 10));
    const auto overrides = synth_set(opts, "region_opts", "");
    livehd::synth::Region_opts_map cli;
    if (!overrides.empty()) {
      auto parsed = livehd::synth::parse_region_opts(overrides, "synth.region_opts");
      if (!parsed) {
        throw Lhd_error{"usage", "invalid synth.region_opts", "expected a JSON object keyed by color id"};
      }
      cli = std::move(*parsed);
    }
    std::map<hhds::Gid, std::shared_ptr<hhds::Graph>> definitions;
    for (const auto& g : var.graphs) {
      if (g) {
        definitions[g->get_gid()] = g;
      }
    }
    std::map<hhds::Gid, uint64_t> occurrences;
    std::vector<hhds::Gid> order;
    std::set<hhds::Gid> visited;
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
    bool first = true;
    for (const auto& graph : var.graphs) {
      if (!first) {
        groups += ",";
      }
      first = false;
      groups += "{\"module\":" + livehd::synth_attr::quote(graph->get_name()) + ",\"physical_instances\":" + std::to_string(occurrences[graph->get_gid()])
                + ",\"specialized\":" + (graph->get_name().find("__s_") != std::string_view::npos ? "true" : "false") + ",\"coloring\":";
      auto info = graph->get_input_node().attr(livehd::attrs::coloring_info);
      groups += info.has() ? std::string(info.get()) : "{}";
      if (auto policy = graph->get_input_node().attr(livehd::attrs::synth_policy); policy.has()) {
        groups += ",\"definition_policy\":" + std::string(policy.get());
      }
      groups += ",\"members\":[";
      const auto embedded = livehd::synth::graph_region_options(*graph);
      std::map<int, uint32_t> pins;
      for (auto node : graph->body().nodes()) {
        if (auto a = node.attr(livehd::attrs::synth_policy); a.has()) {
          const auto pin = livehd::synth_attr::get(livehd::synth_attr::read(a.get()), "fanout.max");
          if (!pin.empty()) {
            pins[livehd::graph_util::node_color_of(node)] = static_cast<uint32_t>(std::stoul(pin));
          }
        }
      }
      bool member_first = true;
      for (auto node : graph->body().nodes()) {
        if (!member_first) {
          groups += ",";
        }
        member_first = false;
        const auto sid = node.attr(hhds::attrs::srcid).has() ? node.attr(hhds::attrs::srcid).get() : 0;
        groups += std::format("{{\"node\":{},\"color\":{},\"source_id\":{}", node.get_debug_nid(), livehd::graph_util::node_color_of(node), sid);
        const auto color = livehd::graph_util::node_color_of(node);
        const auto cap = livehd::synth::region_fanout(color, embedded, cli, pins[color]);
        groups += std::format(R"(,"fanout_max":{},"fanout_origin":"{}")", cap.limit(ceiling), cap.origin);
        // The source locator turns the id into the file and line a person can open.
        if (sid != 0) {
          const auto span = graph->source_locator().resolve_spans(static_cast<hhds::SourceId>(sid)).primary;
          if (!span.is_null()) {
            groups += ",\"file\":" + livehd::synth_attr::quote(span.file) + ",\"line\":" + std::to_string(span.start_line.value_or(0));
            if (gui_session && span.start_line && livehd::graph_util::type_op_of(node) == Ntype_op::Sum) {
              adder_sources.emplace(span.file, *span.start_line);
            }
          }
        }
        if (auto a = node.attr(livehd::attrs::synth_policy); a.has()) {
          groups += ",\"source_policy\":" + std::string(a.get());
        }
        groups += "}";
      }
      groups += "]}";
    }
    groups += "]}";
    const auto path = root + "/synth_groups.json";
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
  if (!input_mapped && !steps_resume) {
    write_groups();
  }
  if (flow_steps) {
    flow_steps->stop_after("pass.color");  // --until pass.color: color_index.json, synth_groups.json (rerun to map)
  }

  // ---- 3. ABC tech-map --------------------------------------------------------
  const std::string qor_path = root + "/qor.json";
  std::mutex sram_model_lock;  // concurrent covers ask for it
  std::optional<livehd::synth::Sram_tech> sram_model;
  const auto sram_tech = [&](bool publish) {
    const std::lock_guard guard(sram_model_lock);
    if (sram_model && !publish) {
      return *sram_model;
    }
    livehd::synth::Sram_tech tech;
    // Area, timing, pin loads and voltage scale with the mapped Liberty's smallest NOT
    // (liberty::tech_proxy); an explicit number overrides one quantity.
    std::string proxy_why;
    const auto proxy = livehd::liberty::tech_proxy(liberty, &proxy_why);
    if (!proxy) {
      throw Lhd_error{"usage", "synth.memory=sram cannot derive the macro model from " + liberty + ": " + proxy_why, ""};
    }
    livehd::synth::scale_to_technology(tech, proxy->not_area, proxy->not_fo4_ps, proxy->not_cin_ff, proxy->voltage);
    // The macro's pins, rails and blockages on the routing layers of synth.lef: the edge pins of the left/right sides on the
    // lowest horizontal layer from the third routing layer up, the top/bottom pins on the lowest vertical one, the rails on
    // the power grid's macro pin layer, the blockage up to the highest.
    if (const auto lefs = synth_set(opts, "lef", ""); !lefs.empty()) {
      std::vector<std::string> files;
      for (const auto f : absl::StrSplit(lefs, ',', absl::SkipEmpty())) {
        files.emplace_back(f);
      }
      const auto lef = livehd::physical::read_lef(files);
      std::string horizontal, vertical;
      size_t top_index = 0;
      for (size_t i = 2; i < lef.routing_layers.size() && (horizontal.empty() || vertical.empty()); ++i) {
        const auto layer = lef.layers.find(lef.routing_layers[i]);
        if (layer == lef.layers.end() || (layer->second.direction != "HORIZONTAL" && layer->second.direction != "VERTICAL")) {
          continue;
        }
        auto& pick = layer->second.direction == "HORIZONTAL" ? horizontal : vertical;
        if (pick.empty()) {
          pick = layer->first;
          top_index = i;
        }
      }
      if (!horizontal.empty() && !vertical.empty()) {
        tech.dbu = lef.dbu;
        tech.grid = livehd::physical::manufacturing_grid_dbu(lef, lef.dbu).value_or(0);
        if (!tech.grid) {
          throw Lhd_error{"config", "SRAM manufacturing grid is not representable in LEF database units", ""};
        }
        // Die-boundary blockages only apply to the placed chip. Compile a private
        // view of the two signal layers for master-local rectangle spacing.
        livehd::physical::Technology local;
        local.clearance_measure = lef.clearance_measure;
        local.manufacturing_grid = lef.manufacturing_grid;
        for (const auto& name : {horizontal, vertical}) {
          auto& rules = local.layers.emplace(name, lef.layers.at(name)).first->second.rules;
          for (const std::string key : {"LEF58_BOUNDARYBLOCKAGE", "LEF58_BOUNDARYEOLBLOCKAGE", "LEF58_BOUNDARYOLDBLOCKAGE"}) {
            rules.properties.erase(key);
            rules.unsupported.erase("PROPERTY " + key);
          }
        }
        livehd::physical::Floorplan units;
        units.dbu = lef.dbu;
        tech.metal = std::make_shared<livehd::physical::Signal_metal_rules>(local, units);
        const auto grid = static_cast<double>(tech.grid) / lef.dbu;
        const auto on_grid = [grid](double v) { return std::ceil(v / grid - 1e-9) * grid; };
        const auto& h = lef.layers.at(horizontal);
        const auto& v = lef.layers.at(vertical);
        tech.lr_layer = tech.supply_layer = horizontal;
        tech.tb_layer = vertical;
        tech.lr_pitch_um = h.pitch_y;
        tech.tb_pitch_um = v.pitch_x;
        tech.lr_width_um = h.width;
        tech.tb_width_um = v.width;
        tech.lr_len_um = on_grid(std::max(tech.lr_len_um, h.width));
        tech.tb_len_um = on_grid(std::max(tech.tb_len_um, v.width));
        tech.supply_inset_um = on_grid(tech.supply_inset_um);
        tech.supply_pitch_um = 2 * on_grid(std::max(tech.supply_pitch_um / 2, 4 * tech.lr_pitch_um));
        // the rails on the layer the power grid lands on macro PG pins (the profile's macro grid), else beside the pins
        double supply_width = 2 * h.width;  // a rail: twice the layer's minimum width, at least the via pad below
        if (const auto* profile = livehd::physical::detect_tech_profile(lef, livehd::physical::Tech_policy::power_grid);
            profile && !profile->pg.macro_grids.empty() && !profile->pg.macro_grids.front().connect.empty()) {
          const auto& layer = profile->pg.macro_grids.front().connect.front()[0];
          if (const auto it = std::ranges::find(lef.routing_layers, layer); it != lef.routing_layers.end()) {
            tech.supply_layer = layer;
            tech.supply_vertical = lef.layers.at(layer).direction == "VERTICAL";
            supply_width = 2 * lef.layers.at(layer).width;
            const auto index = static_cast<size_t>(it - lef.routing_layers.begin());
            top_index = std::max(top_index, index);
            // a rail must hold the via up to the grid: as wide as the rail-layer pad of a LEF via to the layer above
            if (index + 1 < lef.routing_layers.size()) {
              const auto& above = lef.routing_layers[index + 1];
              for (const auto& [via_name, via] : lef.vias) {
                const auto lower = std::ranges::find_if(via.shapes, [&](const auto& s) { return s.layer == layer; });
                const bool upper = std::ranges::any_of(via.shapes, [&](const auto& s) { return s.layer == above; });
                if (lower != via.shapes.end() && upper) {
                  const auto pad = std::min(lower->rect.xh - lower->rect.xl, lower->rect.yh - lower->rect.yl);
                  supply_width = std::max(supply_width, pad);
                }
              }
            }
          }
        }
        tech.supply_width_um = on_grid(std::max(tech.supply_width_um, supply_width));
        tech.obs_layers.assign(lef.routing_layers.begin(), lef.routing_layers.begin() + static_cast<std::ptrdiff_t>(top_index + 1));
      }
    }
    const auto explicit_number = [&](const char* key) -> std::optional<double> {
      const auto text = synth_set(opts, key, "auto");
      if (text == "auto") {
        return std::nullopt;
      }
      char* end = nullptr;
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
      throw Lhd_error{"usage", std::format("synth.memory=sram: the Liberty NOT {} has no delay tables for an FO4 estimate", proxy->not_cell),
                      "set synth.memory.access_ns"};
    }
    tech.min_bits = memory_max_bits(opts);
    if (publish) {
      std::fprintf(stderr, "lhd synth: synth.memory=sram: model from %s (%.4g um2, FO4 %.3g ps): %.3g um2/bit, access %.3g ns\n", proxy->not_cell.c_str(),
                   proxy->not_area, proxy->not_fo4_ps, tech.um2_per_bit, tech.clk_to_q_ns);
    }
    sram_model = tech;
    return tech;
  };
  const auto with_sram_model = [&](bool publish, const auto& make) {
    try {
      return make(sram_tech(publish));
    } catch (const std::invalid_argument& error) {
      throw Lhd_error{"config", error.what(), "check synth.lef routing layers, manufacturing grid and terminal spacing"};
    }
  };
  const auto generate_srams = [&](const auto& graphs, bool publish) {
    return with_sram_model(publish, [&](const auto& tech) { return livehd::synth::macro_memories(graphs, tech); });
  };
  var.synthesis_feedback = io_store;
  std::map<std::string, std::string> io_mapper_options;
  if (steps_resume) {  // the mapped netlist of the recorded run (its entry checkpoint references it)
  } else if (input_mapped) {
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
          if (run_resize || truthy(synth_set(opts, "place.resynth", "false")) || truthy(synth_set(opts, "place.wl_resynth", "false"))) {
            throw std::invalid_argument("directed repair requires a unique driver on every connected net");
          }
          place_options.unresolved_def_nets = std::move(unresolved);
          run_sta = run_timing_place = run_resynth = place_options.wl_resynth = false;
          const auto message = std::format("{} undriven or multiply driven DEF nets retained for placement; directed timing unavailable",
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
    if (publish_net) {
      res.outputs.push_back(net_dir);
    }
    res.recipe_steps.emplace_back("synth.input_mapped");
  } else {
    std::error_code ec;
    fs::remove_all(net_dir, ec);  // a stale netlist must never shadow a region shell the mapper fills
    ensure_dir(net_dir);
    Eprp_var::Eprp_dict labels;
    labels["top"] = top;
    labels["out"] = net_dir;
    if (truthy(synth_set(opts, "memory.require_sram", "false"))) {
      if (effective_memory_mode(opts) != "sram") {
        throw Lhd_error{"usage", "synth.memory.require_sram needs synth.memory=sram", ""};
      }
      const auto minimum = memory_max_bits(opts);
      std::string errors;
      for (const auto& g : var.graphs) {
        if (g) {
          errors += livehd::synth::check_sram_arrays(*g, minimum, truthy(synth_set(opts, "drop_init", "false")));
        }
      }
      if (!errors.empty()) {
        throw Lhd_error{"unsupported", std::move(errors), "synth.memory.require_sram forbids lowering these arrays to flops"};
      }
    }
    labels["qor"] = qor_path;
    labels["specialize"] = synth_set(opts, "specialize", "true");
    labels["state_sweep"] = synth_set(opts, "state_sweep", "true");
    labels["merge_registers"] = synth_set(opts, "merge_registers", "true");
    labels["flat_sweep"] = synth_set(opts, "flat_sweep", "false");
    labels["boundary_bits"] = synth_set(opts, "boundary_bits", "true");
    // No mapper runs satopt: the pass.satopt steps before and after pass.color (section 2) did, for either mapper.
    // Clock gating needs the Liberty's integrated clock-gate cell: without one the gated registers' clock would be computed
    // logic and the registers would stay native flops (no mapped DFF, no timing). The library decides, the user can still say
    // false.
    // A mixed trial already contains the selected gate. Running inference again could re-gate the restored bits.
    const bool infer_gates
        = !clock_trial && synth_set(opts, "clock.gate", "true") == "true" && !livehd::liberty::resolve_dff_cells(liberty, "").icg_ladder.empty();
    labels["clock_gate"] = infer_gates ? "true" : "false";
    labels["clock_gate_min_bits"] = synth_set(opts, "clock.gate_min_bits", kDefaultClockGateMinBits);
    labels["clock_gate_depth"] = synth_set(opts, "clock.gate_depth", "1");
    if (auto input = synth_set(opts, "clock.data_input", ""); !clock_trial && !input.empty()) {
      labels["clock_data_input"] = input;
    }
    // Several coarse regions meet at ports the mapper buffered blind: with the soft bound the outputs read the
    // root of their buffer chain (synth.port_bypass; vortex -738 -> -177 ps). An explicit setting wins.
    if (mapper_method == "pass.abc" && synth_set(opts, "port_bypass", "").empty()) {
      labels["port_bypass"] = "true";
    }
    merge_mapper_sets(opts, mapper_method, labels);
    // Whole-design sizing of the native mapper's cells on the cells the shared selector names
    // (synth.timing.targets): the mapped hierarchy timed as the synthesis report times it, with the
    // constraints and the wire estimate, before it is saved or placed. Without the selector nothing is sized here.
    // synth.design_size=true sizes whichever mapper ran (ABC's regions are sized one at a time against stand-in
    // boundaries, so a net that crosses regions is never sized on its real load).
    const auto design_size = synth_set(opts, "design_size", "auto");
    // auto: the native mapper's result, and any run with constraints. Only a placed one of the region mapper leaves the sizes
    // to the placement.
    const bool placer_sizes = run_place && !bsyn;
    const bool size_design
        = (design_size == "true" || (design_size == "auto" && ((native_tmap && use_critical_targets) || (!placer_sizes && !sdc.empty())))) && run_sta;
    const auto ware_mode = synth_set(opts, "ware.direct", kDefaultWareDirect);
    const bool explicit_ware = ware_mode == "smallest" || ware_mode == "fastest";
    // Map the ordinary BSYN seed first. Only the generated trial extracts
    // operators, so the incumbent can still share logic across their boundaries.
    // A flattened debug run skips the covers block, so its ware choice is made in the initial mapping.
    const bool timed_ware = bsyn && backsearch != "off" && backsearch != "check" && !protect_depth && flatten_label(opts) != "true"
                            && synth_set(opts, "backsynth.def", "").empty() && synth_set(opts, "covers", "auto") != "false" && !labels.contains("ware_plan")
                            && !labels.contains("ware_direct") && ware_mode != "false" && (size_design || run_place);
    bool large_banks = false;
    const bool balanced_arithmetic
        = bsyn && backseed == "balanced" && ware_mode == "auto" && !labels.contains("ware_plan") && !synth_set(opts, "delay", "").empty();
    const auto paired_arithmetic = [&] {
      std::string why;
      auto cells = livehd::tmap::shared_match_library(liberty, why, true, lef_clock_buffers);
      return cells && (livehd::ware::find_stage(cells->pairs(), 3).cell || livehd::ware::find_stage(cells->pairs(), 2).cell);
    };
    if (bsyn || !lef_clock_buffers.empty()) {
      var.ware_wire = std::make_shared<const livehd::physical::Unplaced_wire>(wire_estimate());
    }
    if (bsyn) {
      labels["seed"] = backseed;
      labels["prove"] = backsearch == "check" || truthy(synth_set(opts, "backsynth.prove", "false")) ? "true" : "false";
      // When there is no whole-design cover search, auto prices the
      // individual blocks in the initial mapping. Source pins always win.
      const bool ware_all
          = !timed_ware
            && (explicit_ware
                || (ware_mode == "auto"
                    && (run_place || synth_set(opts, "covers", "auto") == "false" || !synth_set(opts, "delay", "").empty() || labels.contains("ware_plan"))));
      const bool ware_pins = !ware_all && source_ware_pins(lg_dir);
      const auto& wire = wire_estimate();
      if (wire.reference_liberty_area > 0) {
        labels["ware_scale"] = std::format("{}", wire.reference_area_um2 / wire.reference_liberty_area);
      }
      if (ware_mode != "false" || ware_pins) {
        labels["ware_cap"] = std::format("{}", wire.cap_ff_um);
        labels["ware_res"] = std::format("{}", wire.res_ohm_um);
        if (auto lef = synth_set(opts, "lef", ""); !lef.empty()) {
          labels["lef"] = lef;
        }
      }
      // A large register file with few ports is generated in every cover, the first one included. The search only picks its form.
      large_banks = timed_ware && ware_mode == "auto" && !ware_pins && large_memories(lg_dir);
      if (large_banks) {
        labels["ware_direct"] = "true";
        labels["ware_plan"] = "*=logic,large_memory=auto";
      }
      labels.try_emplace("ware_direct", ware_all || ware_pins ? "true" : "false");
      if (ware_all || ware_pins) {
        auto plan = ware_all ? std::format("*={}", ware_mode) : std::string("*=logic");
        const bool auto_plan = ware_all && ware_mode == "auto" && !labels.contains("ware_plan") && labels.at("ware_direct") == "true";
        // With covers disabled there is no native incumbent to compare
        // against. Without a delay budget or paired cells, leave arithmetic
        // in the BSYN seed.
        if (auto_plan && synth_set(opts, "covers", "auto") == "false" && synth_set(opts, "delay", "").empty() && !paired_arithmetic()) {
          plan = "*=logic,memory=auto";
        }
        // An extracted operator has to share its region's deadline with its readers.
        // If the region has a whole clock, leave half for surrounding logic. Keep
        // tighter deadlines, explicit plans, local overrides and memory budgets.
        if (auto_plan && balanced_arithmetic && !sdc.empty() && !synth_set(opts, "delay", "").empty() && labels.contains("delay")) {
          if (auto period = sdc_min_clock_period_ps(sdc, liberty);
              period && *period > 0 && livehd::synth::ware_delay_target(labels.at("delay")) > *period / 2) {
            plan = std::format("*=auto@{},memory=auto", *period / 2);
          }
        }
        labels.try_emplace("ware_plan", std::move(plan));
      }
      labels["depth_max"] = depth_text;
      labels["depth_adaptive"] = depth_adaptive ? "true" : "false";
      labels["depth_protect"] = protect_depth ? "true" : "false";
      labels["wire_cost"] = synth_set(opts, "tmap_wire_cost", "0");
      if (synth_set(opts, "wire_spread", "color") == "color" && wire.active()) {
        const auto proxy = livehd::liberty::tech_proxy(liberty);
        const auto master = proxy ? wire.master_area_um2.find(proxy->not_cell) : wire.master_area_um2.end();
        const double scale = !proxy || proxy->not_area <= 0             ? 0
                             : master != wire.master_area_um2.end()     ? master->second / proxy->not_area
                             : wire.reference_liberty_area > 0          ? wire.reference_area_um2 / wire.reference_liberty_area
                                                                        : 1;
        labels["color_wire"] = std::format("{}", wire.cap_ff_um * livehd::physical::near_wire_length(2, scale, wire.utilization));
      }
      labels["peephole"] = truthy(synth_set(opts, "tmap_peephole", "true")) ? "true" : "false";
    }
    // BSYN leaves data trees intact for the whole-design timer. Where the placement plans them, only bound nets past the cap.
    if (virtual_data) {
      labels["virtual_data"] = "true";
    } else if (placer_trees) {
      labels["fanout_cap_only"] = "true";
    } else if (realize_input_trees) {
      labels["input_trees"] = "true";  // no later stage realizes the primary inputs' fanout: synthesis does
    }
    if (bsyn && use_critical_targets) {
      labels["cover_timing_window"] = std::format("{}", target_policy.window_percent);
    }
    labels["library"] = liberty;  // synth.liberty is the one spelling (pass.abc.library is refused)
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

    // The trees of a net that crosses regions (synth.fanout.trees=post): each region bounded its own loads when it was
    // mapped, and only the design sees their sum. Without trees of its own a placed run leaves these nets to the placer's.
    const auto design_fanout = static_cast<uint32_t>(std::strtoul(synth_set(opts, "fanout.max", kDefaultFanoutMax).c_str(), nullptr, 10));
    const bool repair_fanout = !placer_trees && (design_fanout >= 2 || reset_max >= 2 || icg_fanout >= 2);
    // The logic is mapped, searched and sized against the buffers of the output ports, not against the loads behind them.
    const bool output_buffers = truthy(synth_set(opts, "fanout.output_buffers", "true"));
    // Buffers against the delay of the wires. A placement plans its own from the positions. Before it, only the nets beyond a limit of
    // the library get trees.
    const bool shorten_wires = run_sta && realize_trees && !virtual_data && truthy(synth_set(opts, "fanout.repeaters", "true"));
    const bool repeat_wires = shorten_wires && !run_place;
    // The clocks the unplaced BSYN flow works towards while a requested one is out of reach (synth.backsynth.aim).
    livehd::bsyn::Clock_aim aim;
    // An incremental run goes on asking for what the last one did wherever the design measures about the same.
    livehd::bsyn::Cone_record requests(bsyn && labels.contains("cache_dir") ? labels.at("cache_dir") + "/backsynth/requests" : "", top);
    const auto aim_at = [&](std::string_view stage, const livehd::timing::fast::Clock_reaches& reached, double fraction, bool enlist) {
      if (!requests.move(aim, stage, reached, fraction, enlist)) {
        return false;
      }
      if (opts.stats) {
        for (const auto& [clock, now] : reached) {
          const auto show = [&](const auto& key, float shortest, std::string_view label) {
            if (const auto at = aim.periods().find(key); at != aim.periods().end()) {
              std::print("synth[stats]: aim after {}: {} reaches {:.1f} ps, works towards {:.1f} ps\n", stage, label, shortest, at->second);
            }
          };
          // Preserve the aggregate line for the limiting path, then detail both independent aims.
          show(!now.port_key.empty() && now.paths.ports > now.paths.registers ? now.port_key : clock, now.shortest_ps, clock);
          if (!now.port_key.empty()) {
            show(clock, now.paths.registers, clock + " [reg_to_reg]");
            show(now.port_key, now.paths.ports, now.port_key);
          }
        }
      }
      return true;
    };
    // The synthesis report's view of the mapped hierarchy: the Liberty, the constraints and the wire estimate.
    std::string design_liberty;  // read once for all the steps that time the design
    const auto design_inputs = [&](std::string_view what) {
      livehd::timing::fast::Report_inputs in;
      in.setup_periods = aim.periods();
      in.library_cache = timing_libraries;
      in.threads = std::max(1u, livehd::Job_manager::global().ceiling());
      if (design_liberty.empty()) {
        std::string read;
        for (const auto path : absl::StrSplit(liberty + "," + resolve_macro_liberty(opts), absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
          auto text = livehd::liberty::read_liberty_file(std::string(path));
          if (!text) {
            throw Lhd_error{"io", std::string(what) + " cannot read " + std::string(path), ""};
          }
          read += *text + "\n";
        }
        design_liberty = std::move(read);
      }
      in.liberty_text = design_liberty;
      in.corner_name = liberty;
      if (!run_sta) {
        add_virtual_inputs(in);
        return in;
      }
      if (!sdc.empty()) {
        auto text = livehd::file_utils::read_file(sdc);
        if (!text) {
          throw Lhd_error{"io", std::string(what) + " cannot read " + sdc, ""};
        }
        in.sdc_text = std::move(*text);
      }
      in.io_load_ff = static_cast<float>(std::max(0.0, std::strtod(resolve_io_load(opts, liberty).c_str(), nullptr)));
      in.time_unit_ps = liberty_sdc_units(liberty).time_ps;
      in.wire = wire_estimate();
      add_virtual_inputs(in);
      return in;
    };
    const auto graphs_of = [](hhds::GraphLibrary& lib) {
      std::vector<std::shared_ptr<hhds::Graph>> graphs;
      for (const auto gid : lib.all_gids()) {
        if (auto graph = lib.get_graph(gid)) {
          graphs.push_back(std::move(graph));
        }
      }
      return graphs;
    };
    const auto memory_mode = effective_memory_mode(opts);
    const bool generated_memories = memory_mode == "sram" || memory_mode == "sram_fit";
    // The inputs to time a netlist of `lib`. Its memories keep their bodies to the end: the views of the macros that replace
    // them go along, or the paths through a memory are missing.
    const auto add_memory_views = [&](hhds::GraphLibrary& lib, auto& in) {
      if (generated_memories) {
        for (const auto& [name, text] : with_sram_model(false, [&](const auto& tech) { return livehd::synth::memory_views(graphs_of(lib), tech); })) {
          in.include_macro(name, text);
        }
      }
    };
    const auto timing_inputs = [&](hhds::GraphLibrary& lib, std::string_view what) {
      auto in = design_inputs(what);
      add_memory_views(lib, in);
      return in;
    };
    const auto design_cells = [&](std::string_view what) {
      std::string why;
      auto cells = livehd::tmap::shared_match_library(liberty, why, false, lef_clock_buffers);
      if (!cells) {
        throw Lhd_error{"internal", std::string(what) + " cannot read the mapper's cells: " + why, liberty};
      }
      return cells;
    };
    // The design-level steps on the mapped hierarchy in `dir`: the trees of the nets that cross regions, then the sizing.
    // Keep the metadata the winning trial needs to publish without re-running either operation.
    std::atomic<size_t> full_sizes = 0, local_sizes = 0, replay_sizes = 0;
    const uint64_t ram_target = opts.ram_budget_bytes;
    // A recipe can grow beyond its estimate, or a different process can consume
    // the headroom. Stop speculation together at graph and timing boundaries.
    struct Retry_serially {};
    std::atomic<bool> memory_pressure = false;
    const auto check_cover_memory = [&](bool worker) {
      if (worker && (memory_pressure || livehd::host_resources().batch_room(ram_target) == 0)) {
        memory_pressure = true;
        throw Retry_serially{};
      }
    };
    // Only the coordinator owns Result, the step manifest and process CPU accounting.
    // A concurrent trial records nested slices on its own --bench track.
    struct Mapping_phase {
      std::optional<Phase_timer> phase;
      livehd::bench::Scope slice;
      Mapping_phase(Result& output, bool worker, std::string_view name) {
        if (worker) {
          slice.begin("cover", name);
        } else {
          phase.emplace(output, name);
        }
      }
    };
    struct Wire_buffers {
      livehd::tmap::Repeater_stats repeaters;
      livehd::tmap::Design_fanout_stats trees;
    };
    struct Refinement {
      bool worker = false;
      bool finished = false;
      bool tidy = false;
      std::string history;
      livehd::bsyn::Finished::Modules mapped;  // the modules as the mapper left them
      std::shared_ptr<hhds::GraphLibrary> netlists;
      livehd::tmap::Dead_gates dead;
      std::vector<livehd::partition::Region_entry> regions;
      livehd::tmap::Design_fanout_stats trees;
      Wire_buffers wires;
      std::optional<livehd::tmap::Design_size_stats> sized;
      livehd::tmap::Pair_stats pairs;
    };
    livehd::timing::fast::Design_part settled;  // what has the netlist that the last run ended with
    // Repeaters in the long wires to macros and ports, then narrower trees where a stage waits longer for its wire than for another buffer.
    const auto buffer_wires = [&](hhds::GraphLibrary& design, bool worker) {
      auto in = timing_inputs(design, "repeaters");
      if (worker) {
        in.threads = 1;
      }
      Wire_buffers added;
      try {
        const auto cells = design_cells("repeaters");
        if (repeat_wires) {
          added.repeaters = livehd::tmap::add_repeaters(design, top, in, *cells);
        }
        added.trees = livehd::tmap::bound_design_fanout(design, top, in, *cells, design_fanout,
                                                        {.reset_max = reset_max,
                                                         .icg_fanout = icg_fanout,
                                                         .timing = run_sta,
                                                         .virtual_inputs = !realize_input_trees && !trees_built,
                                                         .color_edges = true,
                                                         .settled = &settled,
                                                         .wire_window = .2F,
                                                         .wire_limits_only = run_place});
      } catch (const std::exception& error) {
        throw Lhd_error{"unsupported", std::string("repeaters: ") + error.what(), ""};
      }
      return added;
    };
    const auto publish_wires = [&](const Wire_buffers& added) {
      const auto& [repeaters, trees] = added;
      if (repeaters.wires) {
        res.recipe_steps.emplace_back(std::format("synth.tmap.repeaters.wires={}.buffers={}", repeaters.wires, repeaters.buffers));
      }
      if (trees.buffers) {
        res.recipe_steps.emplace_back(std::format("synth.tmap.fanout.wires.nets={}.buffers={}", trees.nets, trees.buffers));
      }
      if (opts.stats) {
        if (repeat_wires) {
          std::print("synth[stats]: repeaters: {} wire(s) to macros and ports got {} buffer(s), at most {} in one, area {:.2f}\n", repeaters.wires,
                     repeaters.buffers, repeaters.longest, repeaters.area);
        }
        std::print("synth[stats]: narrower trees: {} net(s) got {} buffer(s), area {:.2f}\n", trees.nets, trees.buffers, trees.tree_area);
      }
    };
    const auto refine = [&](const std::string& dir, bool publish, Refinement& result) {
      auto& trees = result.trees;
      if (repair_fanout && !result.finished) {
        check_cover_memory(result.worker);
        Mapping_phase phase(res, result.worker, "pass.tmap.fanout");
        auto in = timing_inputs(livehd::Hhds_graph_library::instance(dir), "design fanout");
        if (result.worker) {
          in.threads = 1;  // concurrent covers share the job budget
        }
        const auto cells = design_cells("design fanout");
        try {
          trees = livehd::tmap::bound_design_fanout(livehd::Hhds_graph_library::instance(dir), top, in, *cells, design_fanout,
                                                    {.reset_max = reset_max,
                                                     .icg_fanout = icg_fanout,
                                                     .timing = run_sta,
                                                     .virtual_inputs = !realize_input_trees && !trees_built,
                                                     .color_edges = true,
                                                     .output_buffers = output_buffers,
                                                     .weak_inputs = true});
          // The final trees settle the same way. A cover would otherwise lose to its reference on nets that step repairs.
          settle_design_fanout(livehd::Hhds_graph_library::instance(dir), top, in, *cells, design_fanout,
                               {.reset_max = reset_max,
                                .icg_fanout = icg_fanout,
                                .timing = run_sta,
                                .virtual_inputs = !realize_input_trees && !trees_built,
                                .color_edges = true},
                               [&](const auto& more, size_t, const auto&) {
                                 trees.buffers += more.buffers;
                                 trees.splits += more.splits;
                               });
        } catch (const std::exception& error) {
          throw Lhd_error{"unsupported", std::string("design fanout: ") + error.what(), ""};
        }
      }
      if (repair_fanout) {
        if (publish) {
          res.recipe_steps.emplace_back(std::format("synth.tmap.fanout.nets={}.buffers={}.over={}.inputs={}.resets={}.data_cap={}.reset_cap={}.outputs={}",
                                                    trees.nets, trees.buffers, trees.over, trees.inputs, trees.resets, design_fanout,
                                                    reset_max ? reset_max : design_fanout, trees.outputs));
        }
        if (publish && opts.stats) {
          std::print(
              "synth[stats]: design fanout: {} over-limit nets ({} primary inputs, {} resets), data cap {}, reset cap {}, "
              "{} region entr(ies) buffered with {} buffer(s), {} "
              "wiring cop(ies), {} bus bit(s) split; {} net(s) still over the cap{}\n",
              trees.nets, trees.inputs, trees.resets, design_fanout, reset_max ? reset_max : design_fanout, trees.entries, trees.buffers, trees.splits,
              trees.bit_splits, trees.over, virtual_data ? "; data nets are virtual trees here and not counted" : "");
        }
      }
      if (shorten_wires) {
        if (!result.finished) {
          check_cover_memory(result.worker);
          Mapping_phase phase(res, result.worker, "pass.tmap.repeaters");
          result.wires = buffer_wires(livehd::Hhds_graph_library::instance(dir), result.worker);
        }
        if (publish) {
          publish_wires(result.wires);
        }
      }
      if (!size_design) {
        return;
      }
      if (!result.sized) {
        check_cover_memory(result.worker);
        Mapping_phase phase(res, result.worker, "pass.tmap.size");
        auto in = timing_inputs(livehd::Hhds_graph_library::instance(dir), "design sizing");
        if (result.worker) {
          in.threads = 1;
        }
        // Only the most critical cells move: those in the window, at most synth.timing.max_cell_percent of them in one sweep.
        // A clock the design cannot meet puts every cell in violation, and sizing them all spends area off the paths that
        // set the period.
        in.critical_targets = target_policy;
        const auto cells = design_cells("design sizing");
        auto& sized = result.sized.emplace();
        try {
          // The fanout cap bounds the nets the sizer's tree moves may grow.
          livehd::tmap::Design_size_options sizing;
          sizing.work = timing_budget;
          sizing.max_fanout = design_fanout;
          sizing.reset_max = reset_max;
          sizing.history = result.history;
          sizing.cross_boundary = backsearch != "off" && backsearch != "check";
          sized = livehd::tmap::size_design(livehd::Hhds_graph_library::instance(dir), top, in, *cells, sizing);
          if (sized.reused == 0) {
            ++full_sizes;
          } else if (sized.searched) {
            ++local_sizes;
          } else {
            ++replay_sizes;
          }
          // Area recovery can change the critical path. Re-evaluate the
          // repaired design and try one bounded pass on its new worst cells.
          if (var.depth_feedback && sized.wns_after_ps < 0 && (!sized.work_limit || sized.timing_work < sized.work_limit)) {
            sizing.work = {.minimum = sized.work_limit ? sized.work_limit - sized.timing_work : 0};
            in.critical_targets->include_violations = true;
            in.critical_targets->record_arcs = true;
            unsigned remaining = 256;
            sizing.admit = [&] {
              if (!remaining) {
                return false;
              }
              --remaining;
              return true;
            };
            sizing.delay_sweeps = 1;
            sizing.area_sweeps = 0;
            sizing.setup_guard = depth_guard;
            const auto extra = livehd::tmap::size_design(livehd::Hhds_graph_library::instance(dir), top, in, *cells, sizing);
            sized.wns_after_ps = extra.wns_after_ps;
            sized.tns_after_ps = extra.tns_after_ps;
            sized.area_after = extra.area_after;
            sized.sweeps += extra.sweeps;
            sized.trials += extra.trials;
            sized.timing_work += extra.timing_work;
            sized.work_limited |= extra.work_limited;
            if (!extra.reverted) {
              sized.upsized += extra.upsized;
              sized.downsized += extra.downsized;
              sized.swapped += extra.swapped;
              sized.occurrences += extra.occurrences;
              sized.hoisted += extra.hoisted;
              sized.flipped += extra.flipped;
              sized.dissolved += extra.dissolved;
              sized.removed += extra.removed;
            }
          }
        } catch (const std::exception& error) {
          throw Lhd_error{"unsupported", std::string("design sizing: ") + error.what(), ""};
        }
      }
      if (publish) {
        const auto& sized = *result.sized;
        res.recipe_steps.emplace_back(
            std::format("synth.tmap.size.up={}.down={}.swap={}{}", sized.upsized, sized.downsized, sized.swapped, sized.reverted ? ".reverted" : ""));
        if (opts.stats) {
          std::print("synth[stats]: sizing work={} limit={} limited={}\n", sized.timing_work, sized.work_limit, sized.work_limited);
          if (!result.history.empty()) {
            std::print("synth[stats]: sizing scope: {} reused, {} boundary, {} searched definition cells\n", sized.reused, sized.boundary, sized.searched);
          }
          std::print(
              "synth[stats]: design sizing: {} of {} timed cells in the window, {} selected ({} violating); {} sweep(s), "
              "{} trial(s); {} cell(s) up, {} down ({} occurrence(s)), {} pin swap(s), {} input(s) up a tree ({} flipped), {} buffer(s) dissolved, {} tree cell(s) gone{}; wns {:.1f} -> {:.1f} ps, "
              "tns {:.1f} -> {:.1f} ps, area {:.2f} -> {:.2f}\n",
              sized.candidates, sized.population, sized.selected, sized.violating, sized.sweeps, sized.trials, sized.upsized, sized.downsized,
              sized.occurrences, sized.swapped, sized.hoisted, sized.flipped, sized.dissolved, sized.removed, sized.reverted ? ", reverted" : "",
              sized.wns_before_ps, sized.wns_after_ps, sized.tns_before_ps, sized.tns_after_ps, sized.area_before, sized.area_after);
        }
      }
    };
    const bool pack_pairs = native_tmap && truthy(synth_set(opts, "tmap_pairs", "false"));
    // A color that stops reading a signal leaves the gates behind it in the color that computes it.
    const auto drop_dead_gates
        = [&](hhds::GraphLibrary& lib) { return livehd::tmap::remove_dead_gates(*lib.find_io(top)->get_graph(), design_inputs("dead gates")); };
    livehd::bsyn::Finished::Modules mapped_modules;  // of the published mapping
    std::shared_ptr<hhds::GraphLibrary> mapped_netlists;
    const auto tidy_mapping = [&](const std::string& dir, Refinement& result) {
      if (!std::exchange(result.tidy, true)) {
        if (generated_memories) {
          auto graphs = graphs_of(livehd::Hhds_graph_library::instance(dir));
          static_cast<void>(livehd::synth::enclose_memories(graphs, memory_max_bits(opts)));
        }
        result.regions = apply_region_nesting(dir);  // a nested color becomes a submodule of its parent color
        result.dead = drop_dead_gates(livehd::Hhds_graph_library::instance(dir));
        if (bsyn && user_workdir && opts.incremental) {
          result.mapped = livehd::bsyn::Finished::digests(livehd::Hhds_graph_library::instance(dir));
        }
      }
    };
    const auto report_mapping = [&](const Refinement& result) {
      if (result.dead.gates) {
        res.recipe_steps.emplace_back(std::format("synth.dead_gates.mapped={}.area={:.4f}", result.dead.gates, result.dead.area));
        if (opts.stats) {
          std::print("synth[stats]: {} dead gates in the mapping, area {:.4f}\n", result.dead.gates, result.dead.area);
        }
      }
      if (user_workdir && !result.regions.empty()) {
        ensure_dir(root);
        write_color_index(result.regions, root + "/color_index.json");
        res.outputs.push_back(root + "/color_index.json");
      }
    };
    const auto finish_mapping = [&](const std::string& dir, bool publish, Refinement result = {}) {
      tidy_mapping(dir, result);
      if (!result.mapped.empty() && !result.netlists) {
        result.netlists = std::make_shared<hhds::GraphLibrary>();
        if (!livehd::copy_with_callees(*result.netlists, livehd::Hhds_graph_library::instance(dir), top)) {
          throw Lhd_error{"internal", "cannot copy the design before its trees", top};
        }
      }
      if (publish) {
        mapped_modules = result.mapped;
        mapped_netlists = result.netlists;
        report_mapping(result);
      }
      refine(dir, publish, result);
      if (pack_pairs && !result.finished) {
        auto& sized = result.sized;
        Phase_timer phase(res, "pass.tmap.pairs");
        const auto in = timing_inputs(livehd::Hhds_graph_library::instance(dir), "design pairs");
        const auto cells = design_cells("design pairs");
        livehd::tmap::Pair_options packing{.timing = run_sta, .buffers = !placer_trees && !virtual_data, .max_fanout = design_fanout};
        if (run_place) {
          packing.available = [&](const auto& pair) {
            const auto& macros = place_options.technology().lef.macros;
            const auto it = macros.find(pair.name);
            if (it == macros.end() || it->second.virtual_proxy || it->second.width <= 0 || it->second.height <= 0) {
              return false;
            }
            const auto usable = [&](const auto& name, const auto& direction) {
              const auto pin = it->second.pins.find(name);
              return pin != it->second.pins.end() && !pin->second.shapes.empty() && pin->second.direction == direction && !pin->second.tristate;
            };
            return std::ranges::all_of(pair.inputs, [&](const auto& pin) { return usable(pin, "INPUT"); })
                   && std::ranges::all_of(pair.lanes, [&](const auto& lane) { return usable(lane.output, "OUTPUT"); });
          };
        }
        auto& pairs = result.pairs;
        pairs = livehd::tmap::pack_design_pairs(livehd::Hhds_graph_library::instance(dir), top, in, *cells, packing);
        if (sized && (pairs.logic || pairs.buffers)) {
          sized->wns_after_ps = pairs.wns;
          sized->tns_after_ps = pairs.tns;
          sized->area_after = pairs.design_area;
        }
      }
      if (pack_pairs && publish) {
        const auto& pairs = result.pairs;
        res.recipe_steps.emplace_back(std::format("synth.tmap.pairs.candidates={}.logic={}.buffers={}.saved={:.4f}{}", pairs.candidates, pairs.logic,
                                                  pairs.buffers, pairs.saved, pairs.reverted ? ".reverted" : ""));
      }
      result.finished = true;
      return result;
    };

    // Reproduce the publication path on disposable libraries. The originals must
    // remain untouched because the chosen graph will still be refined on publication.
    auto depth_feedback = std::make_shared<livehd::synth::Depth_feedback>();
    depth_feedback->guard = depth_guard;
    depth_feedback->growth = depth_area;
    bool gathering = false;
    const auto hold_inputs = [&] {
      auto in = design_inputs("depth comparison");
      if (!liberty_hold.empty()) {
        for (const auto file : absl::StrSplit(liberty_hold + "," + resolve_macro_liberty(opts), absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
          const auto text = livehd::liberty::read_liberty_file(std::string(file));
          if (!text) {
            throw std::runtime_error("cannot read hold corner");
          }
          in.hold_liberty_text += *text + "\n";
        }
        in.hold_corner_name = liberty_hold;
      }
      return in;
    };
    // SRAM modeling consumes the memory bodies of `lib`: apply it after anything that reads them (the fanout audit).
    const auto add_memory_macros = [&](hhds::GraphLibrary& lib, auto& in) {
      if (generated_memories) {
        const auto macros = generate_srams(graphs_of(lib), false);
        for (const auto& [name, text] : macros.liberties) {
          in.include_macro(name, text);
        }
      }
    };
    const auto trial_inputs = [&](hhds::GraphLibrary& lib) {
      auto in = hold_inputs();
      in.clock_plan = clock_plan;
      in.predict_gate_insertion = !clock_plan && truthy(synth_set(opts, "backsynth.predict_clock", "false"));
      in.clock_fanout = clock_max;
      add_memory_macros(lib, in);
      return in;
    };
    const auto score_finished = [&](hhds::GraphLibrary& lib) {
      auto in = hold_inputs();
      const auto io = lib.find_io(top);
      if (!io || !io->get_graph()) {
        throw std::runtime_error("missing trial top");
      }
      size_t fanout_errors = 0;
      if (repair_fanout) {
        std::ostream discard(nullptr);
        const auto audit = livehd::tmap::audit_design_fanout(
            discard, *io->get_graph(), in, *design_cells("depth audit"), design_fanout,
            {.reset_max = reset_max, .icg_fanout = icg_fanout, .timing = run_sta, .virtual_inputs = !realize_input_trees && !trees_built});
        fanout_errors = audit.over;
      }
      add_memory_macros(lib, in);
      if (gathering) {
        in.critical_targets = target_policy;
        in.critical_targets->include_violations = true;
        in.critical_targets->record_arcs = true;
      }
      livehd::timing::fast::Synth_timing session(*io->get_graph(), in);
      if (gathering) {
        collect_depth_feedback(lib, session, *depth_feedback, depth_max, run_sta && !sdc.empty(), in.wire);
      }
      auto score = livehd::timing::fast::score_depth(session, depth_max, run_sta && !sdc.empty());
      // With deferred realization the mapped cells alone omit the trees
      // whose delay the timer already charged. Real trees are in the graph.
      if (in.virtual_data_limits) {
        score.area += session.engine().virtual_buffer_area();
      }
      score.fanout = fanout_errors;
      return score;
    };
    const bool depth_trial = protect_depth && native_tmap;
    std::optional<livehd::timing::fast::Depth_score> control_score;
    // Let the ordinary recipe search finish first. Its result is the incumbent under the requested constraints.
    const auto requested = labels;
    if (depth_trial) {
      labels["depth_max"] = "0";
      labels["depth_protect"] = labels["depth_adaptive"] = "false";
    }
    const auto backward_limits = [&] {
      livehd::bsyn::Options config;
      config.max_fanout = design_fanout;
      config.fanout = {.reset_max = reset_max, .icg_fanout = icg_fanout, .timing = true, .virtual_inputs = !realize_input_trees, .color_edges = true};
      config.quadratic = timing_percent("backsynth.quadratic_percent", "40") / 100;
      config.strict = truthy(synth_set(opts, "backsynth.strict", "false"));
      config.tie = truthy(synth_set(opts, "backsynth.tie", "true"));
      config.clock_report = truthy(synth_set(opts, "clock.report", "false"));
      config.clock_balance = truthy(synth_set(opts, "backsynth.clock_balance", "false"));
      config.clock_priority = truthy(synth_set(opts, "backsynth.clock_priority", "false"));
      config.price_copies = truthy(synth_set(opts, "backsynth.price_copies", "true"));
      config.scope = truthy(synth_set(opts, "backsynth.scope", "true"));
      const auto read_back = [&](const char* key, auto& dest) {
        const auto text = synth_set(opts, key, std::to_string(dest));
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), dest);
        if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(double(dest)) || double(dest) < 0) {
          throw Lhd_error{"usage", std::format("invalid synth.{}", key), ""};
        }
      };
      read_back("backsynth.work", config.work);
      read_back("backsynth.cell_work", config.cell_work);
      read_back("backsynth.cell_inputs", config.cell_inputs);
      read_back("backsynth.cell_gates", config.cell_gates);
      config.cell_trade = truthy(synth_set(opts, "backsynth.cell_trade", "true"));
      if (config.cell_inputs < 6 || config.cell_inputs > 9 || config.cell_gates < 2 || config.cell_gates > 9) {
        throw Lhd_error{"usage", "synth.backsynth.cell_inputs is 6 to 9 and synth.backsynth.cell_gates 2 to 9", ""};
      }
      read_back("backsynth.rounds", config.rounds);
      read_back("backsynth.max_area", config.max_area);
      const auto exponent = synth_set(opts, "backsynth.delay_exponent", kDefaultBsynDelayExponent);
      if (exponent == "auto") {
        config.delay_exponent = -1;
      } else if (exponent == "inf") {
        config.delay_exponent = std::numeric_limits<double>::infinity();
      } else {
        read_back("backsynth.delay_exponent", config.delay_exponent);
      }
      config.critical_band = timing_percent("backsynth.critical_band_percent", kDefaultBsynCriticalBandPercent) / 100;
      if (bsyn && backseed == "balanced" && size_design && target_policy.max_cell_percent > 0) {
        config.match_window_percent = target_policy.window_percent;
      }
      config.band_passing = truthy(synth_set(opts, "backsynth.critical_band_passing", "true"));
      read_back("backsynth.calls", config.calls);
      return config;
    };
    // Unplaced backward synthesis can price the covers on one common area
    // scale. DEF feedback and explicit depth recovery have their own controls.
    const bool price_covers = backsearch != "off" && !depth_trial && synth_set(opts, "backsynth.def", "").empty();
    std::optional<livehd::bsyn::Cover_selection> cover_selection;
    bool area_priority = false;
    // The mapper and the design-level steps, into `dir`.
    // Every backward-timed winner must publish the measured graph and bindings. Mapping again can
    // consume cache entries written by the trial itself. Keep the graph before SRAM timing substitution.
    struct Candidate {
      std::string path;
      std::unique_ptr<livehd::Hhds_graph_library::Scoped_instance> scope;
      Refinement refinement;
      decltype(var.backsynth_seeds) seeds;
      ~Candidate() {
        scope.reset();
        std::error_code ec;
        if (!path.empty()) {
          fs::remove_all(path, ec);
        }
      }
    };
    // These additional search strategies and parallel workers need the wire estimate: feedback from a DEF has its own search.
    const bool direct_search = bsyn && price_covers && !pack_pairs;
    std::mutex source_lock;
    std::shared_ptr<hhds::Graph> cover_source;
    std::string baseline_history;
    // Every mapping below starts from the same colored source: prepare it once. Dropped with the last cover.
    if (!var.preparation) {
      var.preparation = std::make_shared<livehd::synth::Preparation_memo>();
    }
    // The mapper alone, into with["out"]. finish_mapping() has the design-level steps.
    const auto map_regions = [&](const Eprp_var::Eprp_dict& with, bool publish, std::string_view cover = {}, Candidate* candidate = nullptr,
                                 bool worker = false, std::shared_ptr<const livehd::synth::Cone_plan> cones = {}) {
      Refinement initial;
      initial.worker = worker;
      if (bsyn && size_design && user_workdir && opts.incremental && !depth_trial && !pack_pairs && with.contains("cache_dir")) {
        // Each cover, and each round of one, has its own directory.
        initial.history = std::format("{}/sizing/{:016x}", with.at("cache_dir"), lhd::steps::hash_bytes(top));
      }
      if (publish) {
        var.backsynth_seeds.reset();
        var.cone_plan = std::move(cones);
        run_step(mapper_method, var, with, opts, res);
        var.cone_plan.reset();
      } else {
        // A cover that is only measured maps on a copy of the step variable. A label a step sets stays in the variable
        // for the steps after it, and pass.abc reads its options from there: without the copy a cover ran with the
        // options of the covers before it as well (`adder=prefix` after `pre=resyn2` was both).
        auto measured = var;
        measured.backsynth_seeds.reset();
        if (cones) {
          measured.cone_plan = std::move(cones);
          // A trial owns its sizing journal. Start with the measured baseline
          // so even a cold trial can replay unchanged regions and size only
          // changed cells and their boundary. The sizer validates identities.
          if (!initial.history.empty() && !baseline_history.empty()) {
            std::error_code journal_error;
            fs::create_directories(fs::path(initial.history).parent_path(), journal_error);
            fs::copy_file(baseline_history, initial.history, fs::copy_options::skip_existing, journal_error);
          }
        }
        if (!cover.empty()) {
          measured.cover_refusal.emplace();
        }
        if (worker) {
          // The baseline already expanded and checked the input. HHDS may lazily
          // resolve a callee, so even read-only traversals use private libraries.
          hhds::GraphLibrary input;
          {
            std::lock_guard lock(source_lock);
            check_cover_memory(worker);
            if (!livehd::copy_with_callees(input, *cover_source->get_io()->get_library(), top)) {
              throw Lhd_error{"internal", "cannot copy synthesis input for cover", std::string(cover)};
            }
          }
          measured.graphs = {input.find_io(top)->get_graph()};
          measured.preparation.reset();
          // The coordinator owns the process-wide log for the entire group.
          Mapping_phase phase(res, true, mapper_method);
          check_cover_memory(worker);
          Pass::eprp.run_method_now(mapper_method, measured, with);
          measured.graphs.clear();
        } else {
          run_step(mapper_method, measured, with, opts, res);
        }
        if (candidate) {
          candidate->seeds = std::move(measured.backsynth_seeds);
        }
        if (measured.cover_refusal && !measured.cover_refusal->empty()) {
          livehd::diag::outcome("synth", "cover-refused", "unsupported").msg("discarded cover {}: {}", cover, *measured.cover_refusal).emit();
          throw Lhd_error{"unsupported", std::format("cover {}: {}", cover, *measured.cover_refusal), ""};
        }
      }
      return initial;
    };
    const auto map_design = [&](const Eprp_var::Eprp_dict& with, const std::string& dir, bool publish, std::string_view cover = {},
                                Candidate* candidate = nullptr, bool worker = false, std::shared_ptr<const livehd::synth::Cone_plan> cones = {}) {
      auto result = finish_mapping(dir, publish, map_regions(with, publish, cover, candidate, worker, std::move(cones)));
      if (publish) {
        baseline_history = result.history;
      }
      const auto sized = result.sized;
      if (candidate) {
        candidate->refinement = std::move(result);
      }
      return sized;
    };

    // ---- covers -----------------------------------------------------------
    // A mapper covers the logic against a delay model that does not see loads, so which of its recipes ends fastest
    // after the trees and the sizing differs by design. When the sized design misses its constraints
    // (synth.covers=auto), the alternative recipes are mapped and sized too, each in its own directory, and the design
    // keeps the one that ends with the best slack. With the region mapper a placed run skips them: it repairs timing from
    // positions.
    // BSYN prices covers at any population against its timer budget and optional area ceiling.
    // Only recipes evaluated by the sizer alone use population limits, with a tighter one for stepped sums.
    constexpr size_t kSizerCoverCells = 100000;
    constexpr size_t kSizerStepSumCells = 20000;
    constexpr unsigned kWareRounds = 6;
    constexpr unsigned kPassingWareRounds = 2;  // area-only plans, outside the timing window
    constexpr unsigned kConeRounds = 4;
    constexpr size_t kManyRegions = 16;
    // Measured remaps of the critical regions: how many follow the first one, and the share of the violation a round has to
    // remove to be worth another.
    constexpr unsigned kMeasuredRounds = 6;
    constexpr float kMeasuredGain = .02F;
    constexpr float kFarBehind = .05F;  // of the clock period
    // Share of the slack at its outputs that a region may spend on a smaller form. Regions of one path share its slack.
    constexpr double kSpareShare = .9;
    const std::string kMeasuredCones = "cones_due";
    unsigned measured_rounds = 0;
    std::shared_ptr<const livehd::synth::Cone_plan> smaller_step;  // after the leading cover: only its worst paths
    double cone_target = 0;
    {
      const auto text = synth_set(opts, "backsynth.cone_target", kDefaultBsynConeTarget);
      const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), cone_target);
      if (error != std::errc{} || end != text.data() + text.size() || !(cone_target >= 0 && cone_target <= 1)) {
        throw Lhd_error{"usage", "synth.backsynth.cone_target is a fraction of the clock period from 0 to 1", ""};
      }
    }
    // Share of the shortest period the design passes to work towards while a requested clock is out of reach. 0: keep that clock.
    double ahead = 0;
    if (const auto mode = synth_set(opts, "backsynth.aim", kDefaultBsynAim); mode == "reachable") {
      if (bsyn && cone_target > 0) {
        ahead = 1 - target_policy.window_percent / 100;
      }
    } else if (mode != "requested") {
      throw Lhd_error{"usage", "synth.backsynth.aim is reachable or requested", ""};
    }
    // How large the colors of a slow path may get when they are mapped as one, in subject nodes. 0: each stays by itself.
    size_t join_limit = 0;
    {
      const auto text = synth_set(opts, "backsynth.join", kDefaultBsynJoin);
      if (const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), join_limit);
          error != std::errc{} || end != text.data() + text.size()) {
        throw Lhd_error{"usage", "synth.backsynth.join is a number of subject nodes, or 0", ""};
      }
    }
    std::unique_ptr<Candidate> generated;
    auto direct_labels = requested;
    std::string generated_cover;
    std::vector<Cover_recipe> recipes;
    std::optional<hhds::Node_class> single_sum;
    bool compare_ware = false, covering = false, has_operators = false, has_memory = false, step_sum = false, control_only = false;
    if (const auto covers = synth_set(opts, "covers", "auto");
        labels.at("flatten") != "true" && ((size_design && !placer_sizes && covers != "false") || timed_ware)) {
      recipes = cover_recipes(mapper_method, labels);
      // Direct seeds change the blast itself. Avoid another whole-design
      // map when the operator is absent or its implementation is pinned.
      const auto automatic = [&](const char* key) { return !labels.contains(key) || labels.at(key) == "auto"; };
      // A product cover can also change multiple multiplies in one color,
      // where the one-product critical-region retry is inapplicable.
      const bool try_product = bsyn && automatic("multiplier");
      const bool try_ware = timed_ware || (bsyn && ware_mode == "auto" && synth_set(opts, "delay", "").empty() && !labels.contains("ware_plan"));
      if (try_ware || try_product || (bsyn && (automatic("adder") || automatic("barrel")))) {
        auto& source = livehd::Hhds_graph_library::instance(lg_dir);
        bool standalone = timed_ware && !explicit_ware;
        bool carry = false, shift = false, product = false, preadd = false, local_sum = false, memory = false;
        for (const auto gid : source.all_gids()) {
          auto graph = source.get_graph(gid);
          if (!graph) {
            continue;
          }
          for (const auto& node : graph->body().nodes()) {
            const auto op = livehd::graph_util::type_op_of(node);
            carry |= op == Ntype_op::Sum || op == Ntype_op::LT || op == Ntype_op::GT || op == Ntype_op::Mult;
            memory |= op == Ntype_op::Memory;
            if (balanced_arithmetic && op == Ntype_op::Sum && automatic("adder") && !node.attr(livehd::attrs::synth_policy).has()) {
              local_sum = true;
              const auto pins = node.inp_sorted_pins();
              step_sum |= pins.size() == 2 && std::ranges::any_of(pins, [](auto pin) {
                            const auto d = pin.get_driver_pin();
                            return !d.is_const() && livehd::graph_util::bits_of(d) == 1 && livehd::graph_util::is_unsign(d);
                          });
            }
            if (try_ware) {
              has_memory |= op == Ntype_op::Memory && labels.contains("memory") && labels.at("memory") != "false";
              has_operators
                  |= (op == Ntype_op::Sum || (op == Ntype_op::Mult && try_product)) && automatic("adder") && !node.attr(livehd::attrs::synth_policy).has();
              // A whole-design area and register window can only stand in for
              // the operator when nothing else contributes logic.
              if (standalone && op != Ntype_op::Flop && op != Ntype_op::Get_mask && op != Ntype_op::Sext && op != Ntype_op::Concat) {
                standalone = op == Ntype_op::Sum && !single_sum && has_operators && graph->get_name() == top;
                if (standalone) {
                  const auto pins = node.inp_pins_snapshot();
                  standalone = pins.size() == 2 && pins[0].get_driver_pin().is_const() != pins[1].get_driver_pin().is_const();
                  if (standalone) {
                    single_sum = node;
                  }
                }
              }
            }
            if (try_product && op == Ntype_op::Mult) {
              const auto attr = node.attr(livehd::attrs::synth_policy);
              const auto policy = attr.has() ? livehd::synth_attr::read(attr.get()) : livehd::synth_attr::Policy{};
              const auto kind = livehd::synth_attr::get(policy, "multiplier");
              const auto pins = node.inp_sorted_pins();
              if ((!kind.empty() && kind != "auto") || pins.size() != 2
                  || std::any_of(pins.begin(), pins.end(), [](auto pin) { return pin.get_driver_pin().is_const(); })) {
                continue;
              }
              product = true;
              for (auto pin : pins) {
                preadd |= livehd::graph_util::type_op_of(pin.get_driver_pin().get_master_node()) == Ntype_op::Sum;
              }
            }
            if (bsyn && !shift && (op == Ntype_op::SHL || op == Ntype_op::SRA)) {
              for (auto pin : node.inp_sorted_pins()) {
                if (pin.get_port_id() == 1 && !pin.get_driver_pin().is_const()) {
                  shift = true;
                }
              }
            }
          }
        }
        if (!standalone) {
          single_sum.reset();
        }
        // No extracted operator needs a whole-design alternative on a pure control path.
        control_only = balanced_arithmetic && !carry && !memory && !shift;
        if (balanced_arithmetic && local_sum && !product) {
          // Compare the same native adders before pricing the extracted alternatives.
          recipes.push_back({"brent", {{"adder", "brent"}}});
          recipes.push_back({"sklansky", {{"adder", "sklansky"}}});
        }
        // A seed starts from Dadda: only the carry networks around the products are left to try.
        if (product && automatic("adder") && preadd) {
          recipes.push_back({"sklansky", {{"adder", "sklansky"}}});
        }
        if (bsyn && carry && automatic("adder")) {
          recipes.push_back({"prefix", {{"adder", "prefix"}}});
        }
        if (shift && automatic("barrel")) {
          recipes.push_back({"reverse", {{"barrel", "reverse"}}});
        }
      }
      if (bsyn && labels.at("wire_cost") != "0") {
        recipes.insert(recipes.begin(), Cover_recipe{"unpriced", {{"wire_cost", "0"}}});
      }
      if (!bsyn && !labels.contains("mfs")) {
        // A design with multipliers maps its covers without the flow's `&mfs` steps: on products they are three
        // quarters of the pass for 1% of slack (lhdsuite fma: 629 s with them, 241 s without), and elsewhere they
        // are cheap and worth 1.2% of frequency.
        auto& source = livehd::Hhds_graph_library::instance(lg_dir);
        const auto has_product = [&](const auto gid) {
          const auto graph = source.get_graph(gid);
          if (!graph) {
            return false;
          }
          const auto nodes = graph->body().nodes();
          return std::any_of(nodes.begin(), nodes.end(), [](const auto& node) { return livehd::graph_util::type_op_of(node) == Ntype_op::Mult; });
        };
        const auto gids = source.all_gids();
        if (std::any_of(gids.begin(), gids.end(), has_product)) {
          for (auto& recipe : recipes) {
            recipe.labels.emplace_back("mfs", "false");
          }
        }
      }
      if (timed_ware && explicit_ware) {
        compare_ware = has_operators || has_memory;
        has_operators = has_memory = false;  // same BSYN search as ware.direct=false
      }
      if (has_operators || has_memory) {  // last: the search starts from the cover that won
        recipes.push_back({"ware", {{"ware_direct", "true"}}, true});
      }
      covering = !recipes.empty();
    }
    // ---- the steps after the search -----------------------------------------
    // The limits of the search with the journal of this design.
    const auto search_options = [&] {
      auto config = backward_limits();
      if (generated_memories) {
        config.prepare_timing = [&](hhds::GraphLibrary& candidate) { static_cast<void>(generate_srams(graphs_of(candidate), false)); };
      }
      if (user_workdir && opts.incremental) {
        config.cache_directory = (fs::path(opts.workdir) / mapper->cache_dir / "backsynth").string();
        if (area_priority) {
          config.cache_directory += "/area";  // Never replay delay edits into the area winner.
        }
        if (clock_plan) {
          config.cache_directory += "/" + plan_key;
        }
      }
      if (replay_mode != "off") {
        if (config.cache_directory.empty()) {
          throw Lhd_error{"usage", "backward replay needs a named workdir and lhd.incremental=true", ""};
        }
        config.replay = replay_mode == "only"       ? livehd::bsyn::Replay::only
                        : replay_mode == "recover"  ? livehd::bsyn::Replay::recover
                        : replay_mode == "adaptive" ? livehd::bsyn::Replay::adaptive
                                                    : livehd::bsyn::Replay::resume;
      }
      return config;
    };
    // Price overlapping cuts on the finished netlist. A generated alternative
    // can win after fanout realization, and its cells need not have XAG seeds.
    // At a relaxed clock they have all the slack to give back for area.
    const auto cell_round_options = [&](const livehd::bsyn::Options& config, unsigned calls) -> std::optional<livehd::bsyn::Options> {
      if (!config.cell_work || (!config.rounds && !area_priority) || config.placement || config.replay == livehd::bsyn::Replay::only
          || config.replay == livehd::bsyn::Replay::recover || calls + 4 > config.calls) {
        return {};
      }
      auto rounds = backward_limits();
      rounds.mode = livehd::bsyn::Mode::cells;
      // restore_finished runs before the trees, but its key describes the final netlist.
      rounds.fanout.clock_max = realize_primary_clock ? clock_max : 0;
      rounds.work = config.cell_work;
      rounds.calls -= calls;
      rounds.rounds = 64;  // a ceiling: the rounds end when no path gains
      // A better gate can load its inputs a little more. An exchange may cost the other endpoints that, down to the band.
      rounds.strict = config.strict || !config.cell_trade;
      rounds.prepare_timing = config.prepare_timing;
      rounds.measure_clocks = ahead > 0;
      if (config.replay == livehd::bsyn::Replay::adaptive) {
        rounds.replay = config.replay;
        rounds.cache_directory = config.cache_directory;
      }
      return rounds;
    };
    std::optional<livehd::bsyn::Options> final_cells;
    // Each pass of the cell rounds has its own records, below those of the search.
    const auto cell_rounds_directory = [](const std::string& journal, unsigned pass) { return std::format("{}/cells{}", journal, pass); };
    // Beside those of the rounds, for a later run that goes on from them.
    const auto mapper_directory = [](const std::string& journal) { return journal + "/mapper"; };
    std::optional<livehd::bsyn::Cone_record::Lead::End> goal;  // the slack that a design with such parts has to reach
    bool direct_data = false, generated_direct = false, generated_kept = false;
    std::vector<std::vector<livehd::liberty::Dff_cell>> register_ladders;
    const auto copy_design = [&](hhds::GraphLibrary& source, std::string_view what) {
      auto copy = std::make_unique<hhds::GraphLibrary>();
      if (!livehd::copy_with_callees(*copy, source, top)) {
        throw Lhd_error{"internal", std::format("cannot copy the design before {}", what), top};
      }
      return copy;
    };
    const auto replace_design = [&](hhds::GraphLibrary& library, hhds::GraphLibrary& source, std::string_view what) {
      for (const auto gid : library.all_gids()) {
        library.delete_graphio(library.find_io(gid));
      }
      if (!livehd::copy_with_callees(library, source, top)) {
        throw Lhd_error{"internal", std::format("cannot publish {}", what), top};
      }
    };
    const auto read_registers = [&] {
      if (register_ladders.empty()) {
        auto registers = livehd::liberty::resolve_dff_cells(liberty, "");
        register_ladders.push_back(std::move(registers.ladder));
        for (auto& ladder : registers.areset_ladder) {
          register_ladders.push_back(std::move(ladder));
        }
      }
    };
    // Whether the cells on the realized trees get new sizes. Registers can then grow and drive the loads of a buffer.
    const auto size_trees = [&] {
      const auto limits = backward_limits();
      const bool resize = size_design && backsearch != "check" && backsearch != "off" && !limits.strict && limits.max_area == 0;
      if (resize) {
        read_registers();
      }
      return resize;
    };
    // Builds the trees of a netlist and sizes the result. `again`: on top of an earlier call.
    const auto build_trees = [&](hhds::GraphLibrary& design, bool publish, bool again) {
      trees_built = again;
      Phase_timer phase(res, "pass.tmap.realize");
      livehd::tmap::Design_size_stats sized;
      const auto in = timing_inputs(design, "fanout trees");
      const auto cells = design_cells("fanout trees");
      const bool resize = size_trees();
      const bool speed = bsyn && backseed == "balanced" && resize && !area_priority && target_policy.window_percent > 0 && target_policy.max_cell_percent > 0;
      livehd::tmap::Design_fanout_stats built;
      try {
        built = livehd::tmap::bound_design_fanout(design, top, in, *cells, design_fanout,
                                                  {.reset_max = reset_max,
                                                   .icg_fanout = icg_fanout,
                                                   .timing = run_sta,
                                                   .realize = true,
                                                   .color_edges = true,
                                                   .direct_data = (finish_trees || again) && resize,
                                                   .area_priority = area_priority,
                                                   .settled = &settled,
                                                   .shield_window = speed ? static_cast<float>(target_policy.window_percent / 100) : 0.f,
                                                   .register_ladders = register_ladders});
      } catch (const std::exception& error) {
        throw Lhd_error{"unsupported", std::string("fanout trees: ") + error.what(), ""};
      }
      trees_built = true;  // everything after this times the cells
      // Trees that were cells before this step were sized with their crossings. One within its limits stays as it is.
      (publish ? direct_data : generated_direct) = (finish_trees || again) && resize;
      auto summary
          = std::format("synth.fanout.realized nets={} buffers={} inverters={} area={:.4f} over={} estimated: buffers={} area={:.4f} WNS={:.3f} TNS={:.3f}",
                        built.nets, built.buffers, built.inverters, built.tree_area, built.over, built.estimated_buffers, built.estimated_tree_area,
                        built.estimated_wns_ps, built.estimated_tns_ps);
      if (publish && !again) {
        res.recipe_steps.push_back(summary);
      }
      if (publish && opts.stats) {
        std::print("synth[stats]: {}\n", summary);
      }
      // A hierarchy can force a different branch count or load distribution from the virtual plan.
      // Let the sizer see the actual tree before publishing the netlist.
      if (resize && (built.buffers || again || area_priority || (speed && (built.data_chain || built.estimated_wns_ps >= 0)))) {
        auto actual = timing_inputs(design, "realized fanout");
        actual.critical_targets = target_policy;
        livehd::tmap::Design_size_options sizing;
        sizing.work = timing_budget;
        sizing.max_fanout = design_fanout;
        sizing.reset_max = reset_max;
        sizing.cross_boundary = true;
        sizing.realized = true;
        sizing.realized_cells = built.realized_cells;
        sizing.size_output_buffers = bsyn && size_design;
        sizing.settled = &settled;
        sizing.register_ladders = register_ladders;
        if (area_priority) {
          sizing.recover_area();
        } else {
          sizing.size_passing_path = speed;
          sizing.area_sweeps = speed ? 1 : 0;
        }
        if (!area_priority || built.estimated_wns_ps < 0) {
          sizing.delay_sweeps = 4;
        }
        sizing.setup_guard = 0;
        using Reach = livehd::tmap::Design_size_options::Reach;
        sizing.measure_clocks = ahead <= 0 ? Reach::none : again ? Reach::always : Reach::met;
        unsigned seen = 0;
        // If realization alone lost timing, finish the critical window. Stopping mid-bus can leave
        // one of many tied loads on the slow branch and hide the gain from the other edits.
        if (built.estimated_wns_ps < 0) {
          constexpr unsigned visits = 256;
          sizing.admit = [&] { return seen++ < visits; };
          if (sizing.area_sweeps) {
            sizing.delay_budget = visits * 3 / 4;
          }
        }
        sized = livehd::tmap::size_design(design, top, actual, *cells, sizing);
        if (goal && !goal->holds(sized.wns_after_ps)) {
          // Finished cells give up nothing for area, but a slow path can run through them.
          seen = 0;
          sizing.settled = nullptr;
          sizing.realized = false;
          sizing.realized_cells = {};
          sizing.area_sweeps = 0;
          auto more = livehd::tmap::size_design(design, top, actual, *cells, sizing);
          if (!more.reverted) {
            more.trials += sized.trials;
            more.upsized += sized.upsized;
            more.removed += sized.removed;
            more.flipped += sized.flipped;
            more.wns_before_ps = sized.wns_before_ps;
            more.tns_before_ps = sized.tns_before_ps;
            more.area_before = sized.area_before;
            sized = std::move(more);
          }
        }
        // The final structural pass must not recreate an isolator that the
        // timer just removed. It still enforces all three pin budgets.
        (publish ? direct_data : generated_direct) |= sizing.cross_boundary && !sized.reverted;
        if (publish && opts.stats) {
          std::print("synth[stats]: realized work={} limit={} limited={}, {} modules as in the last run, {} definition cells searched\n", sized.timing_work,
                     sized.work_limit, sized.work_limited, settled.modules.size(), sized.searched);
          std::print(
              "synth[stats]: realized sizing: {} trials up={} removed={} flipped={} WNS {:.2f} -> {:.2f} ps TNS {:.2f} -> {:.2f} ps area {:.4f} -> {:.4f}{}{}\n",
              sized.trials, sized.upsized, sized.removed, sized.flipped, sized.wns_before_ps, sized.wns_after_ps, sized.tns_before_ps, sized.tns_after_ps,
              sized.area_before, sized.area_after, sized.reverted ? ", reverted: " : "", sized.lost);
        }
      }
      return std::pair{std::move(summary), std::move(sized)};
    };
    const auto realize = [&](hhds::GraphLibrary& library, bool publish) {
      auto [summary, sized] = build_trees(library, publish, false);
      // A stage that shields a slow driver can gain its path more than the window that the step looks at. The design then
      // meets its aim, and paths that had no turn yet set the delay. Go on with those while it pays.
      const auto exponent = backward_limits().delay_exponent;
      const auto next_paths = [&](const auto& entry) {
        const auto& [name, clock] = entry;
        if (clock.shortest_ps <= clock.requested_ps) {
          return false;
        }
        if (sized.wns_after_ps >= 0) {
          return true;
        }
        // A tree can meet one group's aim while the other group still misses.
        const auto reached = [&](const auto& key, float period) {
          const auto at = aim.periods().find(key);
          return at != aim.periods().end() && period > clock.requested_ps && period <= at->second;
        };
        return !clock.port_key.empty() && (reached(name, clock.paths.registers) || reached(clock.port_key, clock.paths.ports));
      };
      unsigned rounds = 0;
      while (!generated && std::ranges::any_of(sized.clocks, next_paths) && aim_at("the fanout trees", sized.clocks, ahead, true)) {
        hhds::GraphLibrary before;
        if (!livehd::copy_with_callees(before, library, top)) {
          throw Lhd_error{"internal", "cannot copy the design before the next fanout trees", top};
        }
        auto next = build_trees(library, publish, true).second;
        const auto area = next.area_after / sized.area_after, period = livehd::bsyn::period_ratio(sized.clocks, next.clocks);
        const bool pays = area > 0 && period > 0 && livehd::bsyn::worth(area, period, exponent < 0 ? 2. : exponent);
        if (opts.stats) {
          std::print("synth[stats]: trees for the next paths: area x{:.3f}, clock x{:.3f}, {}\n", area, period, pays ? "kept" : "refused");
        }
        if (!pays) {
          replace_design(library, before, "the last fanout trees");
          break;
        }
        sized = std::move(next);
        ++rounds;
      }
      if (publish && rounds) {
        res.recipe_steps.push_back(std::format("synth.fanout.next_paths.rounds={}.area={:.4f}", rounds, sized.area_after));
      }
      return summary;
    };
    // What the fanout trees of the finished netlist have to respect.
    const auto fanout_policy = [&] {
      // A primary clock has a CTS budget even when synthesis leaves it ideal.
      return livehd::tmap::Design_fanout_options{.reset_max = reset_max,
                                                 .icg_fanout = icg_fanout,
                                                 .timing = false,
                                                 .virtual_inputs = !realize_input_trees && !trees_built,
                                                 .clock_max = realize_primary_clock ? clock_max : 0,
                                                 .deferred_clock_max = clock_max,
                                                 .color_edges = true,
                                                 .direct_data = direct_data,
                                                 .virtual_all = placer_trees || (virtual_data && !trees_built),
                                                 .register_ladders = register_ladders};
    };
    const auto finalize = [&](hhds::GraphLibrary& design, livehd::tmap::Design_fanout_options fanout) {
      if (fanout.virtual_all && !fanout.clock_max && !fanout.icg_fanout) {
        return std::string{};
      }
      const auto in = timing_inputs(design, "final fanout");
      const auto cells = design_cells("final fanout");
      // The entries it adds sit on real paths by now. With the slacks, the urgent loads stay in front of the buffers.
      fanout.timing = run_sta && trees_built;
      fanout.settled = &settled;
      const auto final = livehd::tmap::bound_design_fanout(design, top, in, *cells, design_fanout, fanout);
      auto step = std::format("synth.fanout.final.buffers={}.entries={}.drivers={}", final.buffers, final.entries, final.drivers);
      // The last fanout check can restore mandatory entry buffers. Size
      // them on their actual loads without allowing any topology edits.
      // Without new entries the removed ones still leave their drivers to size.
      if ((area_priority || finish_trees) && trees_built) {
        const auto limits = backward_limits();
        if (!limits.strict && limits.max_area == 0) {
          auto actual = in;
          actual.critical_targets = target_policy;
          livehd::tmap::Design_size_options sizing;
          sizing.work = timing_budget;
          sizing.delay_sweeps = area_priority ? 0 : 4;
          sizing.area_sweeps = area_priority ? 1 : 0;
          sizing.area_priority = area_priority;
          sizing.size_output_buffers = bsyn && size_design;
          sizing.settled = &settled;
          sizing.measure_clocks = ahead > 0 ? livehd::tmap::Design_size_options::Reach::always : livehd::tmap::Design_size_options::Reach::none;
          const auto sized = livehd::tmap::size_design(design, top, actual, *cells, sizing);
          if (opts.stats) {
            std::print("synth[stats]: final entry sizing: {} trials up={} WNS {:.2f} -> {:.2f} ps area {:.4f} -> {:.4f}\n", sized.trials, sized.upsized,
                       sized.wns_before_ps, sized.wns_after_ps, sized.area_before, sized.area_after);
          }
          aim_at("sizing", sized.clocks, ahead, true);
        }
      }
      return step;
    };
    // One pass of the cell rounds.
    const auto cell_rounds = [&](hhds::GraphLibrary& library, const livehd::bsyn::Options& options) {
      const auto timing_copy = copy_design(library, "the cell rounds");
      auto result = livehd::bsyn::optimize_cells(library, top, trial_inputs(*timing_copy), *design_cells("cell rounds"), options);
      if (opts.stats) {
        std::print("synth[stats]: cell rounds: {} rounds {} commits WNS {:.3f} -> {:.3f} ps area {:.4f} -> {:.4f}{}\n", result.cell_rounds, result.commits,
                   result.before, result.after, result.area_before, result.area_after,
                   result.colors ? std::format(", {} modules as in the last run, {} of {} open", result.replayed, result.open_colors, result.colors) : "");
      }
      return result;
    };
    // An edit changes few modules. Instead of sizing and searching the design again, start from the one that the last run ended
    // with: its modules with the same logic come back as they were, and the steps above only work on the others. Null when that
    // gives a slower design than the search did. Then the caller has to go through all steps, for which this leaves no trace.
    bool carried = false;
    const auto carry = [&](const std::string& dir, const Refinement& mapping, const livehd::bsyn::Cone_record::Lead::End& end) {
      std::unique_ptr<hhds::GraphLibrary> design;
      const auto record = requests;
      const auto aims = aim.periods();
      const auto recorded_steps = res.recipe_steps.size();
      const auto margin = std::exchange(ahead, 0.);  // no step moves the aims
      aim.resume(end.aims);
      area_priority = end.area;
      if (auto rounds = cell_round_options(search_options(), 0); rounds && !rounds->cache_directory.empty()) {
        auto& library = livehd::Hhds_graph_library::instance(dir);
        rounds->mapper_directory = mapper_directory(rounds->cache_directory);
        rounds->cache_directory = cell_rounds_directory(rounds->cache_directory, end.pass);
        rounds->mapped = mapping.mapped;
        livehd::bsyn::Finished::Carried taken;
        design = copy_design(library, "its last netlists");
        {
          Phase_timer phase(res, "pass.tmap.carry");
          const auto timing_copy = copy_design(library, "its last netlists");
          read_registers();
          taken = livehd::bsyn::carry_finished(*design, top, trial_inputs(*timing_copy), *design_cells("its last netlists"), *rounds, register_ladders);
          settled = taken.part;
        }
        const auto modules = mapping.mapped.size(), same = settled.modules.size();
        // The new cells had neither the sizing of the whole design nor the search. With many of them that would cost area.
        constexpr double kFreshShare = .1;
        const bool few = static_cast<double>(taken.fresh) <= kFreshShare * static_cast<double>(taken.cells);
        if (area_priority) {
          res.recipe_steps.emplace_back("synth.backsynth.objective=area");
        }
        std::string report;
        bool holds = same == modules;
        if (!holds && few && !taken.exceeds_area && !settled.empty()) {
          if (shorten_wires) {  // the wires of the last run have theirs
            Phase_timer phase(res, "pass.tmap.repeaters");
            publish_wires(buffer_wires(*design, false));
          }
          goal = end;
          realize(*design, true);
          goal.reset();
          {
            Phase_timer phase(res, "pass.tmap.fanout.check");
            res.recipe_steps.push_back(finalize(*design, fanout_policy()));
          }
          Phase_timer phase(res, "pass.tmap.cell_choices");
          rounds->fanout = fanout_policy();
          rounds->finished = settled;
          rounds->accepts = [&](float worst) { return end.holds(worst); };
          const auto result = cell_rounds(*design, *rounds);
          report = result.report_json;
          holds = end.holds(result.after);
        }
        trees_built = true;
        direct_data |= size_trees();
        if (opts.stats) {
          const auto verdict = holds ? "kept" : taken.exceeds_area ? "larger than estimated" : few ? "slower than after the search" : "too many new ones";
          std::print("synth[stats]: goes on from the last netlist: {} of {} modules as they were, {} of {} cells of the others, {}\n", same, modules,
                     taken.kept, taken.kept + taken.fresh, verdict);
        }
        if (holds) {
          mapped_modules = std::move(rounds->mapped);
          backsynth_report = carried_report(slurp_json(qor_path + ".bsyn.json"), same, modules, report);
          res.recipe_steps.emplace_back(std::format("synth.backsynth.carried={}.modules={}.cells={}.fresh={}", same, modules, taken.kept, taken.fresh));
          if (same < modules) {
            livehd::bsyn::Finished::save_mapper(rounds->mapper_directory, library, top, mapping.mapped);
          }
        } else {
          design.reset();
        }
      }
      requests = record;
      ahead = margin;
      if (!design) {
        aim.resume(aims);
        area_priority = trees_built = direct_data = false;
        settled = {};
        res.recipe_steps.resize(recorded_steps);
      }
      return design;
    };
    const auto initial_steps = res.recipe_steps.size(), initial_outputs = res.outputs.size();
    bool mapped = false;
    if (covering) {
      // The first cover is the run's own recipe, in place. Its library is saved and released: when another cover is
      // kept, that one maps into an empty directory, as a run with its settings would.
      std::optional<livehd::Hhds_graph_library::Scoped_instance> scope;
      try {
        scope.emplace(net_dir);
      } catch (const std::logic_error&) {  // the directory is open in this process: no cover can replace it
      }
      if (scope) {
        const auto steps = res.recipe_steps.size(), outputs = res.outputs.size();
        // What decides which mapping wins, besides the design.
        const auto mapping_setting = [&](const Eprp_var::Eprp_dict& with) {
          auto setting = top;
          const std::map<std::string, std::string> ordered(with.begin(), with.end());  // a dictionary iterates in a random order
          for (const auto& [key, value] : ordered) {
            if (key != "out" && key != "qor" && key != "cache_dir" && key != "threads" && key != "stats") {
              setting += std::format("|{}={}", key, option_content(value));
            }
          }
          // How a design is placed and routed does not change its mapping, beyond the density of the wire estimate and who
          // builds the trees. Another floorplan or seed goes on with the netlist of the last run.
          auto sets = opts.sets;
          std::erase_if(sets, [](const auto& kv) {
            constexpr std::string_view kLater[] = {"synth.place", "synth.route", "synth.gr", "synth.dr"};
            const std::string_view key = kv.first;
            return key.starts_with("lhd.") || spef_output_key(key) || std::ranges::any_of(kLater, [&](std::string_view stage) {
                     return key.starts_with(stage) && (key.size() == stage.size() || key[stage.size()] == '.');
                   });
          });
          setting += std::format("|trees={}{}{}|primary={}|density={}", virtual_data, realize_at_end, realize_input_trees, realize_primary_clock,
                                 wire_estimate().utilization);
          for (const auto& master : lef_clock_buffers) {
            setting += std::format("|clock_buffer={}:{}", master.size(), master);
          }
          std::ranges::sort(sets);
          for (const auto& [key, value] : sets) {
            setting += std::format("|{}={}", key, option_content(value));
          }
          return setting + option_identity(std::move(sets));
        };
        // The last run found the mapping to publish through others that this one can leave out. Its first mapping only has to
        // name the regions then.
        std::string lead_setting;
        if (direct_search) {
          lead_setting = mapping_setting(labels);
          if (const auto text = sdc.empty() ? std::nullopt : livehd::file_utils::read_file(sdc)) {
            lead_setting += "|" + *text;
          }
          lead_setting = std::format("{:016x}", lhd::steps::hash_bytes(lead_setting));
        }
        const bool may_resume = direct_search && requests.has_lead(lead_setting);
        Refinement first_mapping;
        std::optional<livehd::tmap::Design_size_stats> base;
        if (may_resume) {
          first_mapping = map_regions(labels, true);
        } else {
          base = map_design(labels, net_dir, true);
        }
        const auto timing_copy = [&](const std::string& path) {
          auto copy = std::make_unique<hhds::GraphLibrary>();
          if (!livehd::copy_with_callees(*copy, livehd::Hhds_graph_library::instance(path), top)) {
            throw Lhd_error{"internal", "cannot copy backward synthesis cover", ""};
          }
          return copy;
        };
        std::optional<livehd::bsyn::Cover_search> search;
        const auto open_search = [&](const std::string& path) {
          const auto limits = backward_limits();
          // Leave room for at least one candidate and the publication check.
          if (limits.calls >= livehd::bsyn::Cover_search::minimum_calls(virtual_data)) {
            Phase_timer phase(res, "pass.tmap.backcover");
            auto copy = timing_copy(path);
            auto in = trial_inputs(*copy);
            if ((has_operators || has_memory) && target_policy.window_percent > 0) {
              in.critical_targets = target_policy;
            }
            search.emplace(std::move(copy), top, std::move(in), design_cells("backward covers"), limits);
          }
        };
        const auto finish_aside = [&](std::unique_ptr<Candidate>& candidate) {
          if (candidate) {
            try {
              candidate->refinement = finish_mapping(candidate->path + "/net", false, std::move(candidate->refinement));
            } catch (const Lhd_error&) {
              candidate.reset();  // a recipe refused on this design is no cover
            }
          }
        };
        // Map the design in a directory of its own, to measure it beside the published one. Null: refused.
        const auto map_aside = [&](const std::string& name, Eprp_var::Eprp_dict with, std::shared_ptr<const livehd::synth::Cone_plan> cones, bool worker,
                                   bool finish = true) {
          auto candidate = std::make_unique<Candidate>();
          auto& path = candidate->path;
          path = root + "/cover/" + name;
          std::error_code cleanup;
          fs::remove_all(path, cleanup);
          with["out"] = path + "/net";
          with["qor"] = path + "/qor.json";
          ensure_dir(with["out"]);
          candidate->scope = std::make_unique<livehd::Hhds_graph_library::Scoped_instance>(with["out"]);
          try {
            candidate->refinement = map_regions(with, false, name, candidate.get(), worker, std::move(cones));
          } catch (const Lhd_error&) {
            candidate.reset();
          }
          if (finish) {
            finish_aside(candidate);
          }
          return candidate;
        };
        // Fill the emptied output with a design mapped aside, its records and its seeds. `labels` already has its recipe.
        const auto publish_aside = [&](std::unique_ptr<Candidate> won, const std::string& name) {
          auto& output = livehd::Hhds_graph_library::instance(net_dir);
          if (!won || !won->seeds || !livehd::copy_with_callees(output, livehd::Hhds_graph_library::instance(won->path + "/net"), top)) {
            throw Lhd_error{"internal", "cannot publish selected BSYN cover", name};
          }
          fs::copy_file(won->path + "/qor.json", qor_path, fs::copy_options::overwrite_existing);
          var.backsynth_seeds = std::move(won->seeds);
          res.recipe_steps.emplace_back(step_desc(mapper_method, labels));
          won->refinement.worker = false;
          return finish_mapping(net_dir, true, std::move(won->refinement));
        };
        // An incremental run repeats the request of whatever did not change.
        const auto settle = [&](const std::string& name, std::shared_ptr<const livehd::synth::Cone_plan> plan) {
          plan = requests.settle(name, std::move(plan), target_policy.window_percent / 100, design_cells("measured requests")->reference_delay_ps());
          if (const auto [all, same] = requests.settled(); opts.stats && same) {
            std::print("synth[stats]: {}: {} of {} requests as in the last run\n", name, same, all);
          }
          return plan;
        };
        // Map the design again with what was measured on the leading mapping, and go on with the better one. True: the new one.
        unsigned mappings = 1;
        bool measured_leads = false;  // the leading mapping was made against measured times
        livehd::bsyn::Cone_record::Lead leads;  // what this run leaves for the next one
        // The recipe of a design mapped aside is now the one of the run.
        const auto take_recipe = [&](Eprp_var::Eprp_dict with) {
          res.recipe_steps.resize(steps);
          res.outputs.resize(outputs);
          labels = std::move(with);
          if (labels.contains("delay")) {
            direct_labels["delay"] = labels.at("delay");
          }
        };
        const auto lead_with = [&](std::unique_ptr<Candidate> rival, const std::string& name, Eprp_var::Eprp_dict with) {
          search.reset();
          scope.reset();
          take_recipe(std::move(with));
          fs::remove_all(net_dir);
          ensure_dir(net_dir);
          scope.emplace(net_dir);
          {
            Phase_timer phase(res, "pass.tmap.publish_mapping");
            auto published = publish_aside(std::move(rival), name);
            baseline_history = published.history;
            base = std::move(published.sized);
          }
          leads.rest = name;
          leads.delay = labels.contains("delay") ? labels.at("delay") : "";
          leads.at_rest = aim.periods();
          open_search(net_dir);
          measured_leads = true;
        };
        // Replace the design in the output with a measured cover of it.
        const auto publish_cover = [&](std::unique_ptr<Candidate> won, const std::string& name) {
          std::error_code clear_ec;
          fs::remove_all(net_dir, clear_ec);
          ensure_dir(net_dir);
          mapped = false;
          if (search) {
            Phase_timer phase(res, "pass.tmap.publish_cover");
            if (run_place) {
              placed_cover.emplace(net_dir);
            }
            publish_aside(std::move(won), name);
            mapped = true;
          }
        };
        // The covers that lost the last search under this recipe, worked out towards these clocks.
        const auto cover_memo = [&](const Eprp_var::Eprp_dict& with, const livehd::timing::fast::Clock_periods& periods) {
          auto setting = mapping_setting(with);
          for (const auto& [clock, period] : periods) {
            setting += std::format("|aim {}={}", clock, period);
          }
          const auto edited = var.backsynth_seeds ? requests.edits() : Cover_memo::remapped(qor_path);
          return Cover_memo((search || carried) && user_workdir && opts.incremental ? root + "/cover_choice.json" : "",
                            std::format("{:016x}", lhd::steps::hash_bytes(setting)), edited);
        };
        // Under another aim the same design has another slack. A clock that is met counts as its period.
        const auto delay_of = [&](double wns) { return (search ? search->shortest_period() : 0) - std::min(wns, 0.); };
        const auto first_cache = labels.contains("cache_dir") ? labels.at("cache_dir") : std::string{};
        const auto map_again = [&](const std::string& name, Eprp_var::Eprp_dict with, std::shared_ptr<const livehd::synth::Cone_plan> request,
                                   bool keeps_regions) {
          if (!request) {
            return false;
          }
          ++mappings;
          // Each mapping finds its own regions on the next run. One that changes a few regions of the one before it starts from there.
          with["cache_dir"] = (first_cache.empty() ? root + "/cover_cache" : first_cache) + "/" + name;
          if (keeps_regions && labels.contains("cache_dir") && !fs::exists(with["cache_dir"])) {
            std::error_code copy_error;
            livehd::bsyn::copy_cover_cache(labels.at("cache_dir"), with["cache_dir"], copy_error);
            if (copy_error) {
              fs::remove_all(with["cache_dir"], copy_error);
            }
          }
          // Regions without measured times have the budget of the run, which can be another one for the new mapping.
          const auto was = labels.find("delay"), is = with.find("delay");
          const double budget = was == labels.end() || (is != with.end() && was->second == is->second) ? 0 : std::strtod(was->second.c_str(), nullptr);
          constexpr int kRetries = 2;
          std::string change;
          for (int retry = 0;; ++retry) {
            request = settle(name, std::move(request));
            if (opts.stats && retry == 0) {
              for (const auto& group : request->rest->groups) {
                std::string colors;
                for (const auto color : group.colors) {
                  colors += std::format("{}{}", colors.empty() ? "" : "+", color);
                }
                std::print("synth[stats]: mapping {} joins colors {} of {}\n", mappings, colors, group.definition);
              }
            }
            auto rival = map_aside(name, with, request, false);
            if (!rival) {
              return false;
            }
            livehd::bsyn::Cover_search::Rival score;
            {
              Phase_timer phase(res, "pass.tmap.backcover");
              auto copy = timing_copy(rival->path + "/net");
              add_memory_macros(*copy, *search);
              score = search->compare(std::move(copy), retry < kRetries ? rival->seeds.get() : nullptr);
            }
            if (opts.stats) {
              std::print("synth[stats]: mapping {}{}: area x{:.3f}, clock x{:.3f}, {}\n", mappings, change, score.area, score.period,
                         score.wins ? "kept" : "refused (" + score.refusal + ")");
            }
            if (score.wins) {
              lead_with(std::move(rival), name, std::move(with));
              return true;
            }
            // One path that got slower than all before it must not cost what the mapping gains elsewhere. With the earlier
            // request for the regions on that path it is as it was.
            request = score.late.empty() ? nullptr : livehd::bsyn::Cover_search::keep_lead(*request, *var.backsynth_seeds, *rival->seeds, score.late, budget);
            if (!request) {
              return false;
            }
            change = std::format(" with {} of {} regions as before", score.late.size(), rival->seeds->regions.size());
          }
        };
        std::optional<livehd::bsyn::Cone_record::Lead> lead;
        std::unique_ptr<Candidate> lead_cover;  // what the last run published, mapped ahead of the search
        bool covered = false;                   // and as fast as then, or carried: there is nothing to search
        if (var.backsynth_seeds) {
          requests.start(*var.backsynth_seeds);
        }
        if (may_resume) {
          auto with = labels;
          std::unique_ptr<Candidate> below;  // the mapping under that cover. Null: the first one.
          if (var.backsynth_seeds && (lead = requests.lead(lead_setting))) {
            const auto rest = lead->rest.empty() ? nullptr : requests.repeat(lead->rest, *var.backsynth_seeds);
            if (rest) {
              requests.resumed(*var.backsynth_seeds);
              aim.resume(lead->at_rest);
              if (!lead->delay.empty()) {
                with["delay"] = lead->delay;
              }
              with["cache_dir"] = first_cache + "/" + lead->rest;
              below = map_aside(lead->rest, with, rest, false, false);
            } else if (lead->rest.empty()) {
              requests.resumed(*var.backsynth_seeds);
              aim.resume(lead->at_rest);
            }
            if (!lead->rest.empty() && !below) {
              lead.reset();
              aim.resume({});
              with = labels;
            }
          }
          const auto& seeds = below ? below->seeds : var.backsynth_seeds;
          auto cover = lead && !lead->cover.empty() && seeds ? requests.repeat_cover(lead->cover, *seeds) : nullptr;
          auto over = with;
          if (cover) {
            baseline_history = (below ? below->refinement : first_mapping).history;
            aim.resume(lead->at_cover);
            cover = settle(lead->cover, std::move(cover));
            over["cache_dir"] += "/cover_" + lead->cover;
            lead_cover = map_aside(lead->cover, over, cover, false, false);
          }
          const auto lead_again = [&] {  // the next run starts from the same mapping
            leads = *lead;
            leads.forms.clear();
            if (lead_cover && lead_cover->seeds) {
              for (const auto& [region, seed] : lead_cover->seeds->regions) {
                if (seed && cover->regions.contains(region)) {
                  leads.forms.emplace(region, seed->form);
                }
              }
            }
          };
          if (lead && lead->end && !compare_ware && realize_at_end && !truthy(synth_set(opts, "clock.report", "false"))
              && (cover ? lead_cover != nullptr : lead->cover.empty())) {
            auto* won = lead_cover ? lead_cover.get() : below.get();  // null: the first mapping
            auto& mapping = won ? won->refinement : first_mapping;
            const auto dir = won ? won->path + "/net" : net_dir;
            tidy_mapping(dir, mapping);
            const auto before = res.recipe_steps.size();
            if (const auto design = carry(dir, mapping, *lead->end)) {
              covered = carried = mapped = true;
              cover_memo(with, lead->at_search).carried();
              lead_again();
              const std::vector<std::string> finishing(res.recipe_steps.begin() + static_cast<std::ptrdiff_t>(before), res.recipe_steps.end());
              if (won) {
                take_recipe(std::move(over));
                fs::copy_file(won->path + "/qor.json", qor_path, fs::copy_options::overwrite_existing);
                res.recipe_steps.emplace_back(step_desc(mapper_method, labels));
              } else {
                res.recipe_steps.resize(before);
              }
              report_mapping(mapping);
              res.recipe_steps.insert(res.recipe_steps.end(), finishing.begin(), finishing.end());
              scope.reset();
              fs::remove_all(net_dir);
              ensure_dir(net_dir);
              if (run_place) {
                placed_cover.emplace(net_dir);
              }
              if (!livehd::copy_with_callees(livehd::Hhds_graph_library::instance(net_dir), *design, top)) {
                throw Lhd_error{"internal", "cannot publish the netlist of the last run", top};
              }
            }
          }
          // The mapping under the cover was only sized to look for one. Size the design with its cover, and that mapping only when
          // the design got slower, to search again.
          if (cover && !carried) {
            finish_aside(lead_cover);
            if (lead_cover && lead_cover->seeds) {
              open_search(lead_cover->path + "/net");
            }
            if (auto memo = cover_memo(with, lead->at_search); search && memo.holds(delay_of(search->initial().worst))) {
              covered = true;
              memo.finish(delay_of(search->initial().worst), {});
              if (aim.active() && aim_at(lead->cover, search->clock_reach(), ahead, false)) {
                search->work_towards(aim.periods());
              }
              lead_again();
              leads.end.reset();
              scope.reset();
              take_recipe(std::move(over));
              publish_cover(std::move(lead_cover), lead->cover);
              const auto& score = search->initial();
              if (opts.stats) {
                std::print("synth[stats]: covers: 1 mapped and sized, {} kept: [{} wns {:.1f} ps area {:.2f}]\n", lead->cover, lead->cover, score.worst,
                           score.area);
              }
              res.recipe_steps.emplace_back(std::format("synth.covers.tried=1.kept={}", lead->cover));
            } else {
              search.reset();
              aim.resume(lead->at_rest);
            }
          }
          if (below && !covered) {
            below->refinement = finish_mapping(below->path + "/net", false, std::move(below->refinement));
            lead_with(std::move(below), lead->rest, std::move(with));
          } else if (!covered) {
            first_mapping = finish_mapping(net_dir, true, std::move(first_mapping));
            baseline_history = first_mapping.history;
            base = first_mapping.sized;
          }
        }
        if (price_covers && !search && !carried && (base || timed_ware)) {
          open_search(net_dir);
        }
        if (opts.stats && direct_search && !lead && requests.has_lead()) {
          std::print("synth[stats]: does not go on from the last run: {}\n",
                     may_resume ? std::format("{:.1f}% of the logic is new since the search", requests.edited().percent()) : "it had other options or constraints");
        }
        if (lead) {
          mappings += !lead->rest.empty();
          if (opts.stats) {
            std::print("synth[stats]: goes on from the last run: mapping {}, cover {}, {} regions edited since the search, {:.1f}% of the logic\n",
                       lead->rest.empty() ? "of the flow" : lead->rest, lead->cover.empty() ? "none" : lead->cover, lead->edited.size(),
                       requests.edited().percent());
          }
          if (search && !covered && aim.periods() != lead->at_search) {
            aim.resume(lead->at_search);
            search->work_towards(aim.periods());
          }
        }
        if (direct_search && !lead && search && search->initial().worst < 0 && var.backsynth_seeds) {
          // Against a clock far out of reach the first mapping makes every region fast, and most of that area buys nothing.
          // Map the design again towards a clock it can reach, each region against the times measured on the whole design.
          const bool far = ahead > 0 && aim_at("the first mapping", search->clock_reach(), cone_target, true);
          if (far) {
            search->work_towards(aim.periods());
            auto with = labels;
            if (synth_set(opts, "delay", "").empty() && with.contains("delay")) {  // the budget of what has no measured time
              const auto share = std::strtod(synth_set(opts, "delay_frac", "0.4").c_str(), nullptr);
              with["delay"] = std::format("{:.3f}", share * search->shortest_period());
            }
            map_again("reachable", std::move(with), search->whole_design(*var.backsynth_seeds), false);
          }
          // Colors fix what one mapper run sees. Map the ones along the slowest paths as one region.
          if (search && join_limit > 0) {
            if (far) {
              aim_at(std::format("mapping {}", mappings), search->clock_reach(), cone_target, false);
              search->work_towards(aim.periods());
            }
            map_again("joined", labels,
                      search->join_critical(*var.backsynth_seeds, search->path_share(cone_target), join_limit, requests.joined("joined", *var.backsynth_seeds)),
                      true);
          }
          if (search && far) {
            aim_at("the whole-design mappings", search->clock_reach(), ahead, false);
            search->work_towards(aim.periods());
          }
        }
        if (direct_search && !lead && search && search->initial().worst >= 0 && var.backsynth_seeds) {
          // The first mapping gave every region the same share of the clock. A smaller form may do where the design leaves more.
          map_again("slower", labels, search->spare_time(*var.backsynth_seeds, kSpareShare, join_limit, requests.joined("slower", *var.backsynth_seeds)), false);
        }
        if (!covered) {
          livehd::Hhds_graph_library::save(net_dir);
          scope.reset();
          mapped = true;
        }
        // After timing closure allow one area trial in the other direction:
        // generated pairs against generic logic, or a prefix shared with the
        // control around an extracted increment/decrement.
        const bool small_enough = base && base->population <= kSizerCoverCells;
        const double ware_budget = labels.contains("delay") ? livehd::synth::ware_delay_target(labels.at("delay")) : 0;
        const bool recover_area = !price_covers && small_enough && base->wns_after_ps >= 0
                                  && ((has_operators && paired_arithmetic()) || (step_sum && base->population <= kSizerStepSumCells));
        if (recover_area) {
          std::erase_if(recipes, [&](const Cover_recipe& recipe) { return step_sum ? recipe.name != "prefix" : !recipe.ware; });
        }
        const bool met = !covered && search && search->initial().worst >= 0;
        if (met && single_sum && !has_memory && ware_mode != "false") {
          if (auto native = search->native_logic()) {
            std::string why;
            if (auto cells = livehd::tmap::shared_match_library(liberty, why, true, lef_clock_buffers)) {
              const auto& wire = *var.ware_wire;
              livehd::synth::Ware_environment env;
              env.wire = var.ware_wire;
              env.cap_ff_um = wire.cap_ff_um;
              env.res_ohm_um = wire.res_ohm_um;
              env.fanout = design_fanout;
              if (wire.reference_liberty_area > 0) {
                env.area_scale = wire.reference_area_um2 / wire.reference_liberty_area;
              }
              const livehd::ware::Generator probe(std::move(cells), {}, true, false);
              // Local pricing estimates loads before sizing and uses the native launch delay. Give a smaller sum within
              // one timing window of the estimate a full trial. Only the assembled design decides whether it meets setup.
              const auto screen_ps = native->window_ps * (1 + target_policy.window_percent / 100);
              const bool compete = probe.competitive_sum(*single_sum, env, native->area, screen_ps);
              livehd::diag::info("synth", "ware-screen", "progress")
                  .msg("constant sum native area={:.4f} window_ps={:.2f} screen_ps={:.2f} try_ware={}", native->area, native->window_ps, screen_ps, compete)
                  .emit();
              if (!compete) {
                std::erase_if(recipes, [](const Cover_recipe& recipe) { return recipe.ware; });
                has_operators = false;
              }
            }
          }
        }
        // Compare nominally passing direct covers by area. Keep the original
        // seed in the competition and respect explicit search budgets.
        const bool automatic_seed = synth_set(opts, "backsynth.seed", "").empty();
        area_priority = met && direct_search && automatic_seed && backseed == "balanced" && backsearch == "upstream"
                        && (replay_mode == "off" || replay_mode == "adaptive") && synth_set(opts, "backsynth.rounds", "").empty()
                        && search->relaxed_setup(target_policy.window_percent / 100);
        bool localized = false;
        bool goes_on = false;  // the first cover is the one that the last run published
        // Few of many regions hold the failing paths. A cover of the whole design then maps all the others again to change
        // those few, which the cone covers already do one by one.
        bool few_critical = false;
        std::shared_ptr<const livehd::synth::Cone_plan> ware_paths;
        // A multi-region direct seed already supplies a legal, sized area
        // baseline. Join choices along the critical paths and time the join
        // once. Keep whole recipes for an indivisible or unattributable cone.
        if (direct_search && search && !met && !covered && var.backsynth_seeds && !var.backsynth_seeds->available.regions.empty()
            && (cone_target > 0 || var.backsynth_seeds->available.regions.size() > 1) && synth_set(opts, "covers", "auto") == "auto"
            && (control_only || large_banks || labels.at("ware_direct") == "false")) {
          const auto& available = var.backsynth_seeds->available;
          const bool widen_late = synth_set(opts, "timing.window_percent", "").empty() && automatic_seed;
          const auto trials = search->cone_trials(available, backseed == "balanced", widen_late);
          Cover_recipe measured{kMeasuredCones, {}, false, trials.critical, kConeRounds};
          if (auto cover = lead && !lead->cover.empty() ? requests.repeat_cover(lead->cover, *var.backsynth_seeds) : nullptr; cover && trials.critical) {
            measured.name = lead->cover;
            measured.cones = std::move(cover);
            const auto round = std::string_view(lead->cover).substr(kMeasuredCones.size());
            measured_rounds = round.empty() ? 0 : std::max(1U, static_cast<unsigned>(std::strtoul(round.data(), nullptr, 10))) - 1;
            goes_on = true;
          }
          if (trials.critical && available.regions.size() == 1) {
            // A cover of the whole design costs no more than one of its only region, so the measured remap follows them.
            recipes.insert(std::ranges::find_if(recipes, &Cover_recipe::ware), measured);
          } else if (trials.critical) {
            localized = true;
            few_critical = available.regions.size() >= kManyRegions && trials.critical->regions.size() * 10 < available.regions.size();
            if (few_critical && has_operators) {
              ware_paths = trials.critical;
            }
            std::erase_if(recipes, [&](const Cover_recipe& recipe) { return !recipe.ware || (!has_operators && (!has_memory || !available.register_file)); });
            if (!trials.critical->regions.empty() && cone_target > 0) {
              recipes.insert(recipes.begin(), measured);
            } else if (!trials.critical->regions.empty()) {
              recipes.insert(recipes.begin(), Cover_recipe{"cones", {}, false, trials.critical});
              if (trials.alternate) {
                recipes.insert(recipes.begin() + (trials.cleanup_first ? 0 : 1), Cover_recipe{trials.alternate_name, {}, false, trials.alternate});
              }
              if (trials.late && automatic_seed) {
                recipes.insert(std::ranges::find_if(recipes, &Cover_recipe::ware), Cover_recipe{"cones_late", {}, false, trials.late});
              }
            }
            if (opts.stats) {
              std::print("synth[stats]: critical cones: {}/{} regions, {} prefix, {} reverse, {} clean\n", trials.critical->regions.size(),
                         available.regions.size(), trials.prefix, trials.reverse, trials.clean);
            }
          }
        }
        // Compare the structure as blasted once, after the local trials, with the same virtual data trees, timing budget and
        // publication checks as the incumbent. Never change a pinned seed. When the colors of the slow paths were joined, a cover
        // that keeps them apart does not catch up.
        if (direct_search && search && (virtual_data || finish_trees) && backseed == "balanced" && !met && automatic_seed && !explicit_ware
            && leads.rest != "joined") {
          recipes.insert(std::ranges::find_if(recipes, &Cover_recipe::ware), Cover_recipe{"native", {{"seed", "native"}}});
        }
        const bool recover = met && std::ranges::any_of(recipes, &Cover_recipe::ware);
        bool keeps_lead = direct_search && (search || carried);
        if (!covered) {
          leads.at_search = aim.periods();
        }
        const bool try_covers = !covered && (price_covers ? search && (!met || recover) : small_enough && (base->wns_after_ps < 0 || recover_area));
        if (try_covers) {
          struct Cover {
            std::string name;
            float wns, tns;
            double area;
          };
          std::vector<Cover> tried{
              {"base", 0, 0, 0}
          };
          if (base) {
            tried.front() = {"base", base->wns_after_ps, base->tns_after_ps, base->area_after};
          }
          if (search) {
            const auto& score = search->initial();
            tried.front() = {"base", score.worst, score.total, score.area};
          }
          constexpr size_t kNone = std::numeric_limits<size_t>::max();
          size_t best = 0, kept = kNone;
          // Each cover has its own region cache and sizing journal, and so does each round of one: both hold one entry per
          // region, and rounds that shared them would undo each other on every run.
          const bool own_cache = !labels.contains("cache_dir");
          const auto cache_of
              = [&](const Cover_recipe& recipe) { return own_cache ? root + "/cover_cache/" + recipe.name : labels.at("cache_dir") + "/cover_" + recipe.name; };
          Ware_search blocks(has_memory, user_workdir && opts.incremental ? root + "/ware_plan.json" : "",
                             std::format("{}|{}|{}|{}|{}|{}", top, liberty, ware_budget, synth_set(opts, "lef", ""), synth_set(opts, "wire_rc", "auto"),
                                         target_policy.window_percent),
                             ware_budget);
          unsigned ware_rounds = 1;
          std::optional<float> last_ware;  // the worst slack of the last generated cover
          Ware_search::Blocks kept_blocks;       // the generated blocks of the leading cover
          std::optional<std::string> selective_plan;  // only the late register files or arithmetic
          bool selective_arithmetic = false;
          // What every plan of the search shares: the cover it starts from, and the generator over the kinds it set.
          std::vector<std::pair<std::string, std::string>> ware_base;
          std::shared_ptr<const livehd::synth::Cone_plan> ware_cones;
          using Wires = livehd::bsyn::Cover_search::Wires;
          const auto cover_wires = [&](const Cover_recipe& recipe) { return recipe.ware ? Wires::nominal : recipe.cones ? Wires::local : Wires::scaled; };
          std::unique_ptr<Candidate> leading, native, passing_ware;
          size_t passing_recipe = kNone;
          std::optional<livehd::bsyn::Score> native_score;
          size_t native_best = 0, native_kept = kNone;
          const bool compare_pass = timed_ware && direct_search && replay_mode != "only";
          const auto first_ware = [&](size_t i) { return compare_pass && recipes[i].ware && (kept == kNone || !recipes[kept].ware); };
          const auto prepare = [&](size_t index, bool worker) {
            const auto& recipe = recipes[index];
            auto with = labels;
            for (const auto& [key, value] : recipe.labels) {
              with[key] = value;
            }
            with["cache_dir"] = cache_of(recipe);
            if (!recipe.seed_cache.empty() && !fs::exists(with["cache_dir"])) {
              // A round changes a few regions of the one before it: start from its regions and sizes.
              std::error_code seed_error;
              livehd::bsyn::copy_cover_cache(recipe.seed_cache, with["cache_dir"], seed_error);
              if (seed_error) {
                fs::remove_all(with["cache_dir"], seed_error);
              }
            }
            auto cones = recipe.cones;
            const bool same_seed = std::ranges::none_of(recipe.labels, [](const auto& label) { return label.first == "seed"; });
            if (!cones && same_seed && var.backsynth_seeds && var.backsynth_seeds->available.rest) {
              cones = livehd::synth::Cone_plan::with_rest(var.backsynth_seeds->available);  // the times measured on the baseline still hold
            }
            return map_aside(recipe.name, std::move(with), std::move(cones), worker);
          };
          // Evaluate independent recipes concurrently, then consume in recipe
          // order. Only the coordinator mutates the incumbent and timer budget.
          std::map<size_t, std::unique_ptr<Candidate>> ready;
          auto& jobs = livehd::Job_manager::global();
          if (direct_search && !localized && !jobs.owns_slot()) {
            for (const auto& graph : var.graphs) {
              if (graph && graph->get_name() == top) {
                cover_source = graph;
                break;
              }
            }
          }
          const auto width = cover_source ? jobs.ceiling() : 1u;
          // One entire measured baseline per simultaneous recipe. The resident
          // hierarchy, previous winner and retained allocator pages are additional.
          const uint64_t baseline_peak = std::max(livehd::cost::process_peak_rss_bytes(), livehd::cost::process_footprint_bytes());
          // The job manager learns bytes per source node from pass.bsyn.
          // A flattened timed-cell count would price each job in different units.
          uint64_t job_units = 0;
          if (width > 1) {
            for ([[maybe_unused]] const auto node : cover_source->body().nodes()) {
              ++job_units;
            }
          }
          auto memo = cover_memo(labels, aim.periods());
          std::map<size_t, livehd::timing::fast::Clock_periods> aims;  // while a cover was mapped
          Cover_memo::Losers losers;
          std::vector<size_t> passed;  // covers that lost the recorded search
          const auto pending = [&](size_t i) {
            if (i >= recipes.size() && !passed.empty()) {
              const auto wins = [&](const Cover_memo::Score& s) { return !search || search->would_lead(s.delay * (1 - Cover_memo::kNoise), s.area); };
              const bool holds = memo.holds(delay_of(tried[best].wns));
              const auto lost = std::exchange(passed, {});
              for (const auto index : lost) {
                if (!holds && memo.reopen(recipes[index].name, wins)) {
                  auto again = recipes[index];
                  recipes.push_back(std::move(again));
                }
              }
              if (opts.stats) {
                std::print("synth[stats]: covers: {} lost the recorded search, {} tried again\n", lost.size(), recipes.size() - i);
              }
            }
            return i < recipes.size() && (search ? search->can_try(cover_wires(recipes[i])) : recover_area || tried[best].wns < 0);
          };
          for (size_t i = 0; pending(i); ++i) {
            const bool measured_round = recipes[i].name.starts_with(kMeasuredCones);
            const auto measure_again = [&](size_t from, std::shared_ptr<const livehd::synth::Cone_plan> plan) {
              Cover_recipe next{std::format("{}{}", kMeasuredCones, ++measured_rounds + 1),
                                recipes[from].labels,
                                false,
                                std::move(plan),
                                kConeRounds,
                                cache_of(recipes[from])};
              recipes.insert(recipes.begin() + static_cast<ptrdiff_t>(i) + 1, std::move(next));
            };
            // A round that lost changed too much at once: from the cover before it, change only the regions of the worst paths.
            const auto step_less = [&] {
              if (!measured_round) {
                return;
              }
              if (const auto plan = std::exchange(smaller_step, {}); plan && plan->regions != recipes[i].cones->regions && measured_rounds < kMeasuredRounds) {
                measure_again(kept, plan);
              }
            };
            if (memo.skips(recipes[i])) {
              passed.push_back(i);
              step_less();  // the winner can be a step behind the round that lost
              continue;
            }
            if ((met && !recipes[i].ware) || (recipes[i].cones && !recipes[i].ware && recipes[i].round == 0 && best != 0)) {
              continue;
            }
            // Only when what leads was mapped against measured times. Otherwise the design still needs another structure.
            const bool skippable
                = few_critical && !explicit_ware && !recipes[i].cones && (kept == kNone ? measured_leads : recipes[kept].cones && !recipes[kept].ware);
            if (skippable && recipes[i].ware && large_banks) {
              selective_plan = blocks.banks(kept_blocks);
            }
            // With only a few critical regions a global ripple trial would undo the
            // measured mapping. Try the fastest circuit in those regions alone.
            if (skippable && recipes[i].ware && !selective_plan && ware_paths && tried[best].wns < 0) {
              const auto& path_seeds = leading ? *leading->seeds : *var.backsynth_seeds;
              const auto colors = livehd::bsyn::Cover_search::arithmetic_colors(*ware_paths, path_seeds);
              if (!colors.empty()) {
                selective_arithmetic = true;
                selective_plan = "*=logic,large_memory=auto";
                for (const auto& [definition, color] : colors) {
                  *selective_plan += "," + livehd::ware::Plan::region_key(definition, color) + "=fastest";
                }
                if (opts.stats) {
                  std::print("synth[stats]: fastest ware trial in {} critical color(s)\n", colors.size());
                }
              }
            }
            if (skippable && !selective_plan) {
              if (opts.stats) {
                std::print("synth[stats]: covers: {} skipped, few regions are critical\n", recipes[i].name);
              }
              continue;
            }
            const bool repeated = goes_on && recipes[i].name == lead->cover;
            if (repeated && aim.periods() != lead->at_cover) {
              aim.resume(lead->at_cover);
              search->work_towards(aim.periods());
              tried[best].wns = search->initial().worst;
              tried[best].tns = search->initial().total;
            }
            aims[i] = aim.periods();
            if (recipes[i].name == kMeasuredCones && !repeated) {
              const auto& from = kept != kNone && recipes[kept].cones && !recipes[kept].ware ? recipes[kept] : recipes[i];
              auto plan = search->clocked(*from.cones, var.backsynth_seeds->available, search->path_share(cone_target));
              if (!plan) {
                continue;
              }
              if (&from != &recipes[i]) {
                recipes[i].labels = from.labels;
                recipes[i].seed_cache = cache_of(from);
              }
              recipes[i].cones = std::move(plan);
            }
            if (recipes[i].ware && ware_base.empty()) {
              if (search && kept != kNone) {
                ware_base = recipes[kept].labels;
                if (recipes[kept].cones) {  // the regions this cover remapped stay remapped, beside the generated blocks
                  auto shared = *recipes[kept].cones;
                  shared.cache_directory.clear();  // not the baseline's regions: those of this search
                  ware_cones = std::make_shared<const livehd::synth::Cone_plan>(std::move(shared));
                }
                for (const std::string kind : {"adder", "multiplier"}) {
                  if (std::ranges::contains(recipes[kept].labels, kind, &std::pair<std::string, std::string>::first)) {
                    ware_base.emplace_back("ware_over_" + kind, "true");
                  }
                }
              }
              ware_base.emplace_back("ware_direct", "true");
              recipes[i].labels = ware_base;
              recipes[i].cones = ware_cones;
              recipes[i].labels.emplace_back("ware_plan", selective_plan ? *selective_plan
                                                          : search       ? blocks.first(has_operators)
                                                                         : std::string(recover_area ? "*=auto,memory=logic,large_memory=auto" : "*=auto"));
            }
            if (recipes[i].cones && !recipes[i].ware) {
              recipes[i].cones = settle(recipes[i].name, std::move(recipes[i].cones));
            }
            // Reserve for each earlier candidate, its possible virtual-tree
            // correction and stretched control. Refill from actual use after scoring.
            // A cone cover starts from the measurements of the covers before it, and its follow-up rounds move the recipes
            // behind it: it never belongs to a group.
            const auto alone = [](const Cover_recipe& recipe) { return recipe.ware || recipe.cones; };
            if (width > 1 && !memory_pressure && ready.empty() && !alone(recipes[i])) {
              std::vector<size_t> batch;
              for (size_t j = i; j < recipes.size() && !alone(recipes[j]); ++j) {
                if (memo.skips(recipes[j])) {
                  continue;
                }
                if (!search->can_try(cover_wires(recipes[j]), batch.size())) {
                  break;
                }
                batch.push_back(j);
              }
              const auto requested_slots = std::min<size_t>(width, batch.size());
              auto slots = jobs.try_batch(livehd::Job_class::bsyn_region, requested_slots, job_units, baseline_peak, ram_target);
              if (opts.stats && requested_slots > 1) {
                std::print("synth[stats]: cover group: {} requested, {} simultaneous, {} MiB estimated per worker\n", requested_slots,
                           std::max<size_t>(1, slots.size()), baseline_peak >> 20);
              }
              if (!slots.empty()) {
                // Never build a backlog of completed graphs. Score and release
                // this entire group before reading the next memory allowance.
                batch.resize(slots.size());
                Phase_timer phase(res, "pass.tmap.covers");
                std::vector<std::unique_ptr<Candidate>> completed(batch.size());
                // Memory import and progress messages also write to stdout.
                // Redirect once across the group, never from competing workers.
                const auto log = next_log_path(opts, "pass.tmap.covers");
                set_crash_context("pass.tmap.covers", opts.workdir_scratch ? std::string_view{} : std::string_view{log});
                {
                  Stdout_to_log redirect(log);
                  livehd::run_workers(batch.size(), [&](size_t k) {
                    slots[k].attach();
                    const auto index = batch[k];
                    livehd::bench::Scope task;
                    task.begin("cover", recipes[index].name);
                    try {
                      completed[k] = prepare(index, true);
                      check_cover_memory(true);
                    } catch (const Retry_serially&) {
                      // Only the coordinator retries, after all workers have joined.
                    }
                    slots[k].detach();  // keep the reservation through the join
                  });
                }
                set_crash_context({}, {});
                if (opts.verbose) {
                  mirror_log_to_stderr(log);
                }
                if (memory_pressure) {
                  livehd::diag::outcome("synth", "cover-memory", "resource").msg("released concurrent covers under memory pressure, retrying serially").emit();
                } else {
                  for (size_t k = 0; k < batch.size(); ++k) {
                    ready.emplace(batch[k], std::move(completed[k]));
                  }
                }
              }
            }
            auto candidate = ready.contains(i)        ? std::move(ready.extract(i).mapped())
                             : repeated && lead_cover ? std::move(lead_cover)
                                                      : prepare(i, false);
            if (recipes[i].memoizable()) {
              losers[recipes[i].name];
            }
            if (!candidate) {
              continue;
            }
            const bool already_fastest = candidate->seeds && candidate->seeds->ware_already_fastest;
            auto& stats = candidate->refinement.sized;
            std::error_code cover_ec;
            std::optional<livehd::bsyn::Cover_search::Trial> priced;
            try {
              if (search) {
                Phase_timer phase(res, "pass.tmap.backcover");
                auto copy = timing_copy(candidate->path + "/net");
                add_memory_macros(*copy, *search);
                try {
                  priced = search->consider(std::move(copy), cover_wires(recipes[i]), first_ware(i) ? &native_score : nullptr);
                } catch (const std::runtime_error&) {  // a cover the backward timer cannot bind is no cover
                  stats.reset();
                }
                if (priced && opts.stats) {
                  std::print("synth[stats]: backward cover {} WNS {:.3f} ps TNS {:.3f} ps area {:.4f} repair {:.4f} {}\n", recipes[i].name, priced->wns,
                             priced->tns, priced->area, priced->repair_area, priced->reason);
                }
              }
            } catch (const Lhd_error&) {  // a recipe the mapper refuses on this design is no cover
              stats.reset();
            }
            if (search ? !priced : !stats) {
              continue;
            }
            tried.push_back(priced ? Cover{recipes[i].name, priced->wns, priced->tns, priced->area}
                                   : Cover{recipes[i].name, stats->wns_after_ps, stats->tns_after_ps, stats->area_after});
            // A standalone increment can hide sharing with the surrounding control.
            // Accept a small area cost only for a material gain in timing margin.
            const auto& trial = tried.back();
            const auto& incumbent = tried[best];
            if (const auto at = losers.find(recipes[i].ware ? "ware" : recipes[i].name); at != losers.end() && !(priced && priced->coverage)) {
              at->second.push_back({(search ? search->shortest_period() : 0) - trial.wns, trial.area + (priced ? priced->repair_area : 0)});
            }
            const bool margin = step_sum && ware_budget > 0 && trial.wns >= incumbent.wns + 0.05 * ware_budget && trial.area <= 1.02 * incumbent.area;
            const bool better = priced         ? priced->keep
                                : recover_area ? margin || (trial.wns >= incumbent.wns && trial.area < incumbent.area)
                                               : trial.wns > incumbent.wns + 0.01F * std::abs(incumbent.wns);
            bool more_ware = false;
            if (priced && recipes[i].ware) {
              if (better && !selective_arithmetic) {
                blocks.save(priced->blocks);
              }
              if (livehd::diag::enabled("synth", "ware-window")) {
                for (const auto& [key, block] : priced->blocks) {
                  livehd::diag::info("synth", "ware-window", "progress")
                      .msg("{} {} slack_ps={:.2f} arrival_ps={:.2f} required_ps={:.2f} window_ps={:.2f} critical={}", recipes[i].name, key, block.slack,
                           block.arrival_ps, block.required_ps, block.window_ps, block.critical)
                      .emit();
                }
              }
            }
            // The blocks took a step and nothing got faster, far behind the best cover: what is late there is no block.
            const bool stuck = priced && recipes[i].ware && last_ware && trial.wns < *last_ware + kMeasuredGain * std::abs(*last_ware)
                               && trial.wns < tried[best].wns - kFarBehind * search->shortest_period();
            if (priced && recipes[i].ware) {
              last_ware = trial.wns;
            }
            // A passing cover can still have a block inside the timing window.
            // Give that block its faster trial before switching to area alone.
            const bool critical_block = priced && recipes[i].ware && std::ranges::any_of(priced->blocks, [](const auto& b) { return b.second.critical; });
            const auto allowed_rounds = tried[best].wns >= 0 && !critical_block ? kPassingWareRounds : kWareRounds;
            if (priced && recipes[i].ware && !selective_arithmetic && ware_rounds < allowed_rounds && !stuck
                && (priced->coverage || critical_block || !(better && memo.holds(delay_of(priced->wns))))) {
              // A refused endpoint set can only change under a plan without the generated register file.
              if (auto plan = priced->coverage ? blocks.without_bank() : blocks.next(priced->blocks, area_priority, already_fastest)) {
                more_ware = true;
                auto with_plan = ware_base;
                with_plan.emplace_back("ware_plan", std::move(*plan));
                recipes.push_back({std::format("ware{}", ++ware_rounds), std::move(with_plan), true, ware_cones, 0, cache_of(recipes[i])});
              }
            }
            const bool same_search = (recipes[i].ware && (more_ware || (kept != kNone && recipes[kept].ware))) || recipes[i].round != 0;
            if (own_cache && !same_search) {  // retain any cover that can still win
              if (better && kept != kNone) {
                fs::remove_all(cache_of(recipes[kept]), cover_ec);
              } else if (!better) {
                fs::remove_all(cache_of(recipes[i]), cover_ec);
              }
            }
            if (!better) {
              if (priced && priced->compare_after_sizing && !passing_ware) {
                passing_ware = std::move(candidate);
                passing_recipe = i;
              }
              step_less();
            } else {
              const auto before = tried[best].wns;
              if (first_ware(i)) {
                native = std::move(leading);
                native_best = best;
                native_kept = kept;
              }
              losers.erase(recipes[i].name);
              best = tried.size() - 1;
              kept = i;
              if (priced) {
                kept_blocks = priced->blocks;
              }
              if (search) {
                leading = std::move(candidate);
              }
              smaller_step.reset();
              const bool gained = tried[best].wns - before > kMeasuredGain * std::abs(before);
              if (search && aim.active() && aim_at(recipes[i].name, search->clock_reach(), ahead, false)) {
                search->work_towards(aim.periods());
                tried[best].wns = search->leading().worst;
                tried[best].tns = search->leading().total;
              }
              if (ware_paths && !recipes[i].ware && recipes[i].cones && search) {
                ware_paths = search->arithmetic_paths(var.backsynth_seeds->available);
              }
              // The rounds after the cover of the last run lost there.
              if (measured_round && measured_rounds < kMeasuredRounds && gained && !(repeated && memo.holds(delay_of(tried[best].wns)))) {
                const auto& available = var.backsynth_seeds->available;
                smaller_step = search->refresh(available, *recipes[i].cones, *leading->seeds, search->path_share(cone_target), true);
                if (auto more = search->refresh(available, *recipes[i].cones, *leading->seeds, search->path_share(cone_target), false)) {
                  measure_again(i, std::move(more));
                }
              }
              // The worst path moved. Remap the regions that limit the design now, on top of this cover.
              if (localized && recipes[i].cones && !recipes[i].ware && recipes[i].round + 1 < kConeRounds) {
                if (auto more = search->follow_up(var.backsynth_seeds->available, *recipes[i].cones)) {
                  if (opts.stats) {
                    std::print("synth[stats]: critical cones: {} more region(s) after {}\n", more->regions.size() - recipes[i].cones->regions.size(),
                               recipes[i].name);
                  }
                  // A cleaned region that fails again goes back to its first form. When that gives a selection this run
                  // has already mapped, mapping it again costs a whole cover for the result that lost.
                  if (std::ranges::none_of(std::span(recipes).first(i), [&](const Cover_recipe& r) { return r.same_forms(*more); })) {
                    const auto& done = recipes[i];
                    Cover_recipe next{std::format("cones_round{}", done.round + 2), {}, false, std::move(more), done.round + 1, cache_of(done)};
                    recipes.insert(recipes.begin() + static_cast<ptrdiff_t>(i) + 1, std::move(next));
                  } else if (opts.stats) {
                    std::print("synth[stats]: critical cones: selection already tried\n");
                  }
                }
              }
            }
          }
          const bool ware_kept = kept != kNone && recipes[kept].ware;
          if (ware_kept || passing_ware) {
            // The final comparison can still select the passing plan. Recording a loss here would skip it on replay.
            losers.erase("ware");
          }
          if (ware_kept) {
            // Whichever round won, the next run starts from its plan under this name: give it the round's regions and sizes.
            auto first = recipes[kept];
            first.name = "ware";
            if (!own_cache && recipes[kept].name != first.name) {
              std::error_code move_ec;
              fs::remove_all(cache_of(first), move_ec);
              fs::rename(cache_of(recipes[kept]), cache_of(first), move_ec);
              if (!move_ec) {
                recipes[kept].name = first.name;
              }
            }
          }
          if (kept != kNone) {
            const auto& cover = recipes[kept];
            leads.cover = cover.name;
            leads.at_cover = aims.at(kept);
            if (cover.cones && leading && leading->seeds) {
              for (const auto& [region, seed] : leading->seeds->regions) {
                if (seed && cover.cones->regions.contains(region)) {
                  leads.forms.emplace(region, seed->form);
                }
              }
            }
          }
          // Another kind of cover, or a result behind the last one: the next run searches from the start.
          keeps_lead = (kept == kNone || recipes[kept].name.starts_with(kMeasuredCones)) && (!lead || memo.holds(delay_of(tried[best].wns)));
          memo.finish(delay_of(tried[best].wns), std::move(losers));
          std::string report;
          for (const auto& cover : tried) {
            report += std::format("{}{} wns {:.1f} ps area {:.2f}", report.empty() ? "" : ", ", cover.name, cover.wns, cover.area);
          }
          if (opts.stats) {
            std::print("synth[stats]: covers: {} mapped and sized, {} kept: [{}]\n", tried.size(), tried[best].name, report);
          }
          // When a ware cover closes timing, the native design can still
          // catch up in backward sizing, or become smaller after fanout
          // realization. Finish both if the timer budget allows it.
          const bool ware_leads = leading && ware_kept;
          if (compare_pass && search && (ware_leads || passing_ware) && tried[best].wns >= 0 && search->can_try(Wires::nominal, 2)) {
            const auto& choice = recipes[ware_leads ? kept : passing_recipe];
            generated = ware_leads ? std::move(leading) : std::move(passing_ware);
            generated_cover = std::format("synth.covers.tried={}.kept={}", tried.size(), ware_leads ? tried[best].name : choice.name);
            for (const auto& [key, value] : choice.labels) {
              direct_labels[key] = value;
            }
            direct_labels["out"] = generated->path + "/net";
            direct_labels["qor"] = generated->path + "/qor.json";
            direct_labels["cache_dir"] = cache_of(choice);
            if (ware_leads) {
              leading = std::move(native);
              best = native_best;
              kept = native_kept;
              search->restore(std::move(native_score));
            }
          }
          if (best != 0) {
            // Replace the baseline's records with those of the measured winner.
            res.recipe_steps.resize(steps);
            res.outputs.resize(outputs);
            for (const auto& [key, value] : recipes[kept].labels) {
              labels[key] = value;
            }
            labels["cache_dir"] = cache_of(recipes[kept]);
            publish_cover(std::move(leading), recipes[kept].name);
          }
          res.recipe_steps.emplace_back(std::format("synth.covers.tried={}.kept={}", tried.size(), tried[best].name));
        }
        if (keeps_lead) {
          leads.setting = lead_setting;
          leads.edited = lead ? lead->edited : livehd::bsyn::Region_edits::Names{};
          requests.lead(std::move(leads));
        }
        if (search) {
          cover_selection = std::move(*search).finish();
        }
        if (run_place && !placed_cover && !depth_trial) {
          placed_cover.emplace(net_dir);
        }
      }
    }
    if (depth_trial) {
      Phase_timer phase(res, "synth.depth.recovery");
      auto with = labels;
      for (const auto* key : {"depth_max", "depth_protect", "depth_adaptive"}) {
        with[key] = requested.at(key);
      }
      if (labels.contains("cache_dir")) {
        with["cache_dir"] = labels.at("cache_dir") + "/depth";
      }
      const auto probe = [&](const auto& config, const std::string& name) {
        const auto dir = root + "/cover/" + name;
        std::error_code remove_ec;
        fs::remove_all(dir, remove_ec);
        auto trial = config;
        trial["out"] = dir + "/net";
        trial["qor"] = dir + "/qor.json";
        ensure_dir(trial["out"]);
        livehd::Hhds_graph_library::Scoped_instance scope(trial["out"]);
        const auto steps = res.recipe_steps.size(), outputs = res.outputs.size();
        const auto cleanup = [&] {
          res.recipe_steps.resize(steps);
          res.outputs.resize(outputs);
          fs::remove_all(dir, remove_ec);
        };
        try {
          map_design(trial, trial["out"], false);
          auto score = score_finished(livehd::Hhds_graph_library::instance(trial["out"]));
          cleanup();
          return score;
        } catch (...) {
          cleanup();
          throw;
        }
      };
      gathering = true;
      // Publish the control once. A rejected recovery must not re-run it
      // (or report cold cache hits from a private probe).
      {
        std::optional<livehd::Hhds_graph_library::Scoped_instance> scope;
        try {
          scope.emplace(net_dir);
        } catch (const std::logic_error&) {
          // A live caller owns this directory. Keep its instance open.
        }
        if ((!scope || run_place) && !mapped) {
          control_score = probe(labels, "depth_control");
        } else {
          if (!mapped) {
            map_design(labels, net_dir, true);
            livehd::Hhds_graph_library::save(net_dir);
            mapped = true;
          }
          control_score = score_finished(livehd::Hhds_graph_library::instance(net_dir));
        }
      }
      const auto& baseline = *control_score;
      gathering = false;
      var.depth_feedback = depth_feedback;
      std::string why;
      bool accept = false;
      std::optional<livehd::timing::fast::Depth_score> measured;
      try {
        measured = probe(with, "depth_candidate");
        accept = livehd::timing::fast::prefer_depth(baseline, *measured, depth_max, depth_guard, depth_area, why, depth_relax);
      } catch (const Lhd_error& error) {
        if (error.cls == "usage") {
          throw;
        }
        why = "trial refused: " + error.msg;
      } catch (const std::runtime_error& error) {
        why = std::string("trial refused: ") + error.what();
      }
      const auto& candidate = measured ? *measured : baseline;
      if (accept) {
        if (mapped) {
          res.recipe_steps.resize(initial_steps);
          res.outputs.resize(initial_outputs);
          std::error_code cleanup;
          fs::remove_all(net_dir, cleanup);
          ensure_dir(net_dir);
          mapped = false;
        }
        labels = std::move(with);
      } else {
        var.depth_feedback.reset();
      }
      const auto merit = baseline.checks ? std::format("WNS {:.3f}->{:.3f} TNS {:.3f}->{:.3f}", baseline.wns, candidate.wns, baseline.tns, candidate.tns)
                                         : std::format("untimed maximum {}->{}", baseline.deepest, candidate.deepest);
      res.recipe_steps.emplace_back(std::format("synth.depth.{}={} {} excess {}->{} area {:.2f}->{:.2f}", accept ? "accepted" : "rejected", why, merit,
                                                baseline.excess, candidate.excess, baseline.area, candidate.area));
    }
    if (!mapped) {
      map_design(labels, net_dir, true);
    }
    var.depth_feedback.reset();
    // Keep a generated contender separate through backward edits and
    // realization. A faster seed can lose once BSYN optimizes its control.
    if (compare_ware && replay_mode != "only" && backward_limits().calls >= 6) {
      generated = std::make_unique<Candidate>();
      generated->path = root + "/cover/direct";
      const auto dir = generated->path + "/net";
      std::error_code cleanup;
      fs::remove_all(generated->path, cleanup);
      ensure_dir(dir);
      generated->scope = std::make_unique<livehd::Hhds_graph_library::Scoped_instance>(dir);
      direct_labels["out"] = dir;
      direct_labels["qor"] = generated->path + "/qor.json";
      direct_labels["ware_direct"] = "true";
      direct_labels["ware_plan"] = std::format("*={}", ware_mode);
      if (direct_labels.contains("cache_dir")) {
        direct_labels["cache_dir"] += "/direct_" + ware_mode;
      }
      const auto steps = res.recipe_steps.size(), outputs = res.outputs.size();
      try {
        map_design(direct_labels, dir, false, "direct", generated.get());
        if (!generated->seeds) {
          generated.reset();
        }
      } catch (const Lhd_error&) {
        generated.reset();
      }
      res.recipe_steps.resize(steps);
      res.outputs.resize(outputs);
    }
    if (bsyn && size_design && opts.stats) {
      std::print("synth[stats]: sizing calls: {} full, {} local, {} replay only\n", full_sizes.load(), local_sizes.load(), replay_sizes.load());
    }
    std::string generated_report, generated_summary, generated_trees;
    unsigned comparison_calls = 0;
    uint64_t comparison_work = 0;
    if (backsearch != "off" && !carried) {
      if (!run_sta || sdc.empty() || synth_set(opts, "timing.engine", "fast") != "fast" || !var.backsynth_seeds) {
        throw Lhd_error{"usage", "backward search requires a mapped XAG seed, native STA and synth.sdc", ""};
      }
      Phase_timer phase(res, "pass.tmap.backsynth");
      auto& lib = livehd::Hhds_graph_library::instance(net_dir);
      const auto cells = design_cells("backward synthesis");
      auto in = [&] {
        hhds::GraphLibrary timing_copy;
        if (!livehd::copy_with_callees(timing_copy, lib, top)) {
          throw Lhd_error{"internal", "cannot prepare backward timing copy", ""};
        }
        return trial_inputs(timing_copy);
      }();
      auto config = search_options();
      if (area_priority) {
        config.rounds = 0;  // No copy or sizing windows to buy additional positive slack.
        res.recipe_steps.emplace_back("synth.backsynth.objective=area");
      }
      if (cover_selection) {
        config.covers = &*cover_selection;
      }
      if (const auto file = synth_set(opts, "backsynth.def", ""); !file.empty()) {
        std::vector<std::string> lefs;
        const auto paths = synth_set(opts, "lef", "");
        for (auto path : absl::StrSplit(paths, ',', absl::SkipEmpty())) {
          lefs.emplace_back(path);
        }
        if (lefs.empty()) {
          throw Lhd_error{"usage", "synth.backsynth.def needs synth.lef", "supply the technology and cell LEFs"};
        }
        try {
          const auto frame = livehd::physical::read_def(file);
          if (frame.dbu <= 0) {
            throw std::runtime_error("bad DEF units");
          }
          auto placed = std::make_shared<livehd::bsyn::Placement>();
          const auto tech = livehd::physical::read_lef(lefs);
          const auto pins = steps_pin_locations(frame, tech);
          for (const auto& [label, xy] : pins) {
            placed->pins.emplace(label.str(), std::pair{xy.first / frame.dbu, xy.second / frame.dbu});
          }
          for (const auto& c : frame.components) {
            placed->masters.emplace(std::string(c.name), std::string(c.macro));
          }
          placed->fit = backsynth_wire_fit(opts, tech, liberty, in.wire, place_options.rcx_rules.get()).fit;
          if (!config.cache_directory.empty()) {
            auto record = livehd::synth::Physical_record::load((fs::path(opts.workdir) / mapper->cache_dir).string());
            for (const auto& [module, region] : record.regions) {
              auto it = var.backsynth_seeds->regions.find(module);
              if (it == var.backsynth_seeds->regions.end() || region.structure != it->second->structure || region.occurrences != 1) {
                continue;
              }
              const auto& seed = *it->second;
              for (size_t i = 0; i < seed.cover.size(); ++i) {
                if (seed.types[i] >= cells->size()) {
                  continue;
                }
                const auto name = std::format("g{}_{}", i, cells->gate(seed.types[i]).name);
                const auto lit = seed.cover[i];
                auto measured_root = std::ranges::lower_bound(region.roots, lit, {}, &livehd::synth::Physical_record::Root::literal);
                if (measured_root != region.roots.end() && measured_root->literal == lit) {
                  placed->measured_ff.emplace(std::pair{module, name}, measured_root->wire_ff);
                }
              }
            }
          }
          config.placement = std::move(placed);
        } catch (const std::exception& e) {
          throw Lhd_error{"config", std::string("backward placement feedback: ") + e.what(), file};
        }
      }
      if (config.calls < (config.placement ? 3u : 2u)) {
        throw Lhd_error{"usage", "synth.backsynth.calls must be at least 2 without a DEF or 3 with one", ""};
      }
      if (backsearch == "check") {
        config.rounds = 0;
      }
      if (run_place) {
        config.available = [&](const auto& pair) {
          const auto& macros = place_options.technology().lef.macros;
          const auto m = macros.find(pair.name);
          if (m == macros.end() || m->second.virtual_proxy || m->second.width <= 0 || m->second.height <= 0) {
            return false;
          }
          const auto usable = [&](const auto& name, const auto& direction) {
            const auto p = m->second.pins.find(name);
            return p != m->second.pins.end() && !p->second.shapes.empty() && p->second.direction == direction && !p->second.tristate;
          };
          return std::ranges::all_of(pair.inputs, [&](const auto& name) { return usable(name, "INPUT"); })
                 && std::ranges::all_of(pair.lanes, [&](const auto& lane) { return usable(lane.output, "OUTPUT"); });
        };
      }
      try {
        var.preparation.reset();
        const auto describe = [&](const livehd::bsyn::Stats& result, const std::string& seed) {
          auto summary = std::format(
              "synth.backsynth.{}.{} windows={} trials={} calls={} work={} exhausted={} rejected={} invalid={} commits={} splits={} upstream={} paired={} WNS={:.3f}->{:.3f} TNS={:.3f}->{:.3f} area={:.4f}->{:.4f}",
              seed, backsearch, result.windows, result.trials, result.calls, result.work, result.exhausted, result.rejected, result.invalid, result.commits,
              result.splits, result.upstream, result.paired, result.before, result.after, result.tns_before, result.tns_after, result.area_before,
              result.area_after);
          summary += std::format(" anchors={} tied={} tie_work={}", result.anchors, result.tied, result.tie_work);
          summary += std::format(" journaled={} matched={} fallback={}", result.journaled, result.matched, result.fallback);
          summary += std::format(" area_price={:.3f} priced_out={}", result.area_price, result.priced_out);
          summary += std::format(" replayed={} skipped={} stored={} reverted={} retries={}", result.replayed, result.skipped, result.stored, result.reverted,
                                 result.retries);
          if (config.replay == livehd::bsyn::Replay::adaptive) {
            summary += std::format(" call_limit={} budget_reason={}", result.call_limit, result.budget_reason);
          }
          if (result.colors) {
            summary += std::format(" scope={}/{} reopened={}", result.open_colors, result.colors, result.reopened);
          }
          if (result.aims) {
            summary += std::format(" aims={}", result.aims);
          }
          return summary;
        };
        config.measure_clocks = ahead > 0;
        if (ahead > 0) {
          config.next_aim = [&](const livehd::timing::fast::Clock_reaches& reached) -> std::optional<livehd::timing::fast::Clock_periods> {
            return aim_at("the backward search", reached, ahead, true) ? std::optional(aim.periods()) : std::nullopt;
          };
        }
        auto result = livehd::bsyn::optimize(lib, top, in, *cells, *var.backsynth_seeds, config);
        config.next_aim = {};
        final_cells = cell_round_options(config, result.calls);
        livehd::bsyn::Finished::crossed(mapped_modules, result.crossing);
        aim_at("the backward search", result.clocks, ahead, true);
        backsynth_report = std::move(result.report_json);
        auto summary = describe(result, labels.at("seed"));
        res.recipe_steps.push_back(summary);
        if (opts.stats) {
          std::print("synth[stats]: {}\n", summary);
        }
        // Preserve the normal control's full search budget. Spend only
        // what remains on the challenger and its two final STA checks.
        if (generated && result.calls + 4 <= config.calls) {
          config.covers = nullptr;
          config.calls -= result.calls + 2;
          if (result.work >= config.work || ware_mode == "smallest") {
            config.rounds = 0;
          } else {
            config.work -= result.work;
          }
          config.cache_directory.clear();
          config.replay = livehd::bsyn::Replay::off;
          in.setup_periods = aim.periods();
          auto& candidate = livehd::Hhds_graph_library::instance(direct_labels.at("out"));
          auto other = livehd::bsyn::optimize(candidate, top, in, *cells, *generated->seeds, config);
          comparison_calls = result.calls + other.calls + 2;
          comparison_work = result.work + other.work;
          generated_report = std::move(other.report_json);
          generated_summary = describe(other, direct_labels.at("seed"));
          livehd::bsyn::Finished::crossed(generated->refinement.mapped, other.crossing);
        } else {
          generated.reset();
        }
      } catch (const std::exception& error) {
        throw Lhd_error{"internal", std::string("backward synthesis: ") + error.what(), ""};
      }
    }
    var.backsynth_seeds.reset();
    if (realize_at_end && !carried) {
      // The cell rounds give every module with the logic of the last run the netlist that it ended with. Do it ahead of the
      // trees already: they, and the sizes on top of them, are then only for the others.
      if (final_cells && !generated && !final_cells->cache_directory.empty()) {
        Phase_timer phase(res, "pass.tmap.realize");
        auto& library = livehd::Hhds_graph_library::instance(net_dir);
        const auto timing_copy = copy_design(library, "its fanout trees");
        auto rounds = *final_cells;
        rounds.cache_directory = cell_rounds_directory(rounds.cache_directory, 1);
        rounds.mapped = mapped_modules;
        settled.modules = livehd::bsyn::restore_finished(library, top, trial_inputs(*timing_copy), rounds);
      }
      if (generated) {
        generated_trees = realize(livehd::Hhds_graph_library::instance(direct_labels.at("out")), false);
      }
      realize(livehd::Hhds_graph_library::instance(net_dir), true);
    }
    // Inspect the winning cover after every topology edit, including replay, sizing and pair packing.
    // The report is optional. Checking the integrated fanout is part of the handoff.
    {
      Phase_timer phase(res, "pass.tmap.fanout.check");
      const bool report = truthy(synth_set(opts, "fanout.audit", "false"));
      if (report && !user_workdir) {
        throw Lhd_error{"usage", "synth.fanout.audit needs a named workdir", "use --workdir DIR"};
      }
      auto& library = livehd::Hhds_graph_library::instance(net_dir);
      const auto in = timing_inputs(library, "fanout check");
      const auto cells = design_cells("fanout check");
      auto policy = fanout_policy();
      auto final_step = carried ? std::string{} : finalize(library, policy);
      if (generated) {
        Phase_timer compare_phase(res, "pass.tmap.ware_compare");
        auto& trial = livehd::Hhds_graph_library::instance(direct_labels.at("out"));
        auto trial_policy = policy;
        trial_policy.direct_data = generated_direct;
        auto trial_step = finalize(trial, trial_policy);
        const auto score = [&](hhds::GraphLibrary& source) {
          hhds::GraphLibrary copy;
          if (!livehd::copy_with_callees(copy, source, top)) {
            throw Lhd_error{"internal", "cannot prepare ware comparison", top};
          }
          return score_finished(copy);
        };
        const auto base = score(library), challenger = score(trial);
        const auto limits = backward_limits();
        std::string reason;
        const bool safe = challenger.checks >= base.checks && challenger.unresolved <= base.unresolved && challenger.loops <= base.loops
                          && challenger.macros == base.macros && challenger.fanout <= base.fanout && (!limits.max_area || challenger.area <= limits.max_area)
                          && (!limits.strict || livehd::timing::fast::prefer_depth(base, challenger, 0, 0, 0, reason));
        const bool smaller = challenger.area < base.area - 1e-6;
        const bool faster = challenger.wns > base.wns + 1e-3;
        const bool automatic = base.wns >= 0 ? challenger.wns >= 0 && smaller : faster && challenger.tns >= base.tns;
        const bool keep = safe && (ware_mode == "smallest" ? smaller : ware_mode == "fastest" ? faster : automatic);
        if (keep) {
          replace_design(library, trial, "generated ware");
          fs::copy_file(direct_labels.at("qor"), qor_path, fs::copy_options::overwrite_existing);
          labels = direct_labels;
          labels["out"] = net_dir;
          labels["qor"] = qor_path;
          res.recipe_steps.resize(initial_steps);
          res.recipe_steps.emplace_back(step_desc(mapper_method, labels));
          if (!generated_cover.empty()) {
            res.recipe_steps.push_back(generated_cover);
          }
          res.recipe_steps.push_back(generated_summary);
          if (!generated_trees.empty()) {
            res.recipe_steps.push_back(generated_trees);
          }
          if (user_workdir && !generated->refinement.regions.empty()) {
            write_color_index(generated->refinement.regions, root + "/color_index.json");
          }
          backsynth_report = std::move(generated_report);
          mapped_modules = std::move(generated->refinement.mapped);
          generated_kept = true;
          policy = trial_policy;
          final_step = std::move(trial_step);
        }
        auto decision
            = std::format("synth.ware.{} kept={} BSYN area={:.4f} WNS={:.3f} generated area={:.4f} WNS={:.3f} total_calls={} total_work={}", ware_mode,
                          keep ? "generated" : "bsyn", base.area, base.wns, challenger.area, challenger.wns, comparison_calls, comparison_work);
        res.recipe_steps.push_back(decision);
        if (opts.stats) {
          std::print("synth[stats]: {}\n", decision);
        }
        generated.reset();
      }
      if (!final_step.empty()) {
        res.recipe_steps.push_back(final_step);
      }
      if (final_cells && (!comparison_calls || comparison_calls + 4 <= backward_limits().calls)) {
        Phase_timer cell_phase(res, "pass.tmap.cell_choices");
        if (comparison_calls) {
          final_cells->calls = backward_limits().calls - comparison_calls;
        }
        final_cells->fanout = policy;
        final_cells->mapped = mapped_modules;
        if (opts.stats) {
          std::print("synth[stats]: cell rounds: up to {} rounds, {} timer calls\n", final_cells->rounds, final_cells->calls);
          std::fflush(stdout);
        }
        // Against a clock out of reach the rounds end where they meet their aim. Go on towards the next one.
        std::string reports;
        unsigned trials = 0, commits = 0;
        const auto journal = final_cells->cache_directory;
        for (unsigned pass = 1;; ++pass) {
          if (!journal.empty()) {
            final_cells->cache_directory = cell_rounds_directory(journal, pass);
          }
          final_cells->finished = pass == 1 ? settled : livehd::timing::fast::Design_part{};
          const auto result = cell_rounds(library, *final_cells);
          std::erase_if(final_cells->mapped, [&](const auto& module) { return result.crossing.contains(module.first); });
          final_cells->edited.insert(result.edited.begin(), result.edited.end());
          trials += result.trials;
          commits += result.commits;
          reports += (reports.empty() ? "" : ",") + result.report_json;
          // After a run with a record end with the same pass as that one did. A pass that all colors skip leaves calls for
          // another one, which would change what an edit elsewhere left alone.
          const auto next = cell_rounds_directory(journal, pass + 1);
          const auto aims = aim.periods();
          if (!aim_at("the cell rounds", result.clocks, ahead, true) || final_cells->calls < result.calls + 4 || (result.recorded && !fs::exists(next))) {
            if (!journal.empty()) {
              std::error_code next_ec;
              fs::remove_all(next, next_ec);
              // The next run can go on from here. Not from a generated design: its mapping is not the one that leads.
              if (std::isfinite(result.after) && !generated_kept) {
                requests.ended({.aims = aims, .worst = result.after, .period = result.period, .pass = pass, .area = area_priority});
                livehd::bsyn::Finished::save_mapper(mapper_directory(journal), *mapped_netlists, top, mapped_modules);
              }
            }
            break;
          }
          final_cells->calls -= result.calls;
          final_cells->work -= std::min(final_cells->work, result.work);
          final_cells->cell_sweeps = false;  // the other cells have had their turn
        }
        backsynth_report.pop_back();
        backsynth_report += R"(,"cell_choices":[)" + reports + "]}";
        res.recipe_steps.emplace_back(std::format("synth.backsynth.cells.trials={}.commits={}", trials, commits));
      }
      if (const auto dead = drop_dead_gates(library); dead.gates) {
        res.recipe_steps.emplace_back(std::format("synth.dead_gates.final={}.area={:.4f}", dead.gates, dead.area));
        if (opts.stats) {
          std::print("synth[stats]: {} dead gates at the end, area {:.4f}\n", dead.gates, dead.area);
        }
      }
      // Run after every cell search, including a restored winner. Feeding smaller drives back into
      // the search can change its critical paths and undo the saving. Use the actual SDC and both
      // corners, with the same generated memory models as the final timing report.
      if (size_design && !policy.virtual_all && (!bsyn || backsearch == "upstream") && target_policy.window_percent > 0 && target_policy.max_cell_percent > 0) {
        const auto limits = backward_limits();
        if (!limits.strict && limits.max_area == 0) {
          auto actual = hold_inputs();
          add_memory_views(library, actual);
          actual.setup_periods.clear();
          actual.critical_targets = target_policy;
          livehd::tmap::Design_size_options sizing;
          sizing.work = timing_budget;
          sizing.delay_sweeps = 0;
          sizing.recovery_margin_percent = target_policy.window_percent;
          sizing.size_output_buffers = bsyn;
          sizing.max_fanout = design_fanout;
          sizing.reset_max = reset_max;
          const auto sized = livehd::tmap::size_design(library, top, actual, *cells, sizing);
          if (opts.stats) {
            std::print("synth[stats]: final area recovery: {} trials down={} removed={} WNS {:.2f} -> {:.2f} ps area {:.4f} -> {:.4f}{}\n", sized.trials,
                       sized.reverted ? 0 : sized.downsized, sized.reverted ? 0 : sized.removed, sized.wns_before_ps, sized.wns_after_ps, sized.area_before,
                       sized.reverted ? sized.area_before : sized.area_after, sized.reverted ? std::format(" reverted: {}", sized.lost) : "");
          }
        }
      }
      const auto io = library.find_io(top);
      auto audit = settle_design_fanout(library, top, in, *cells, design_fanout, policy, [&](const auto& repaired, size_t prior, const auto& now) {
        res.recipe_steps.emplace_back(std::format("synth.fanout.repair.buffers={}.excess={}.remaining={}", repaired.buffers, prior, now.excess));
      });
      if (report) {
        const auto path = root + "/fanout.json";
        std::ofstream out(path);
        policy.timing = run_sta;
        auto asked = in;
        asked.setup_periods.clear();  // its slacks are for the requested clocks, not for the ones the flow works towards
        audit = livehd::tmap::audit_design_fanout(out, *io->get_graph(), asked, *cells, design_fanout, policy);
        out.close();
        if (!out) {
          throw Lhd_error{"io", "cannot write " + path, "check workdir permissions"};
        }
        res.outputs.push_back(path);
        res.recipe_steps.emplace_back(std::format("synth.fanout.audit.over={}.excess={}.unresolved={}", audit.over, audit.excess, audit.unresolved));
      }
      res.recipe_steps.emplace_back(std::format("synth.fanout.check.single={}.broadcast={}.virtual_buffers={}.over={}.unresolved={}", audit.single,
                                                audit.broadcast, audit.virtual_buffers, audit.over, audit.unresolved));
#ifdef LHD_DEBUG_BUILD
      const bool debug_colors = truthy(synth_set(opts, "debug_colors", "false"));
#else
      constexpr bool debug_colors = false;
#endif
      if (!audit.error.empty() && !debug_colors) {
        throw Lhd_error{"internal", "synthesis color fanout: " + audit.error, "inspect the mapped pins with synth.fanout.audit=true"};
      }
    }
    requests.save();
    if (trees_built && !sdc.empty()) {
      livehd::Hhds_graph_library::instance(net_dir).find_io(top)->get_graph()->get_input_node().attr(livehd::attrs::timed_buffers).set({});
    }
    if (covering) {
      std::error_code cover_ec;
      fs::remove(root + "/cover", cover_ec);              // empty by now: every cover removed its directory
      if (fs::exists(root + "/cover_cache", cover_ec)) {  // the caches made for the covers alone
        fs::remove_all(root + "/cover_cache", cover_ec);
        labels.erase("cache_dir");
      }
    }
    // Each candidate records its own cover literals. Placement must measure
    // the selected netlist against those literals, including generated blocks.
    if (bsyn && run_place && user_workdir && opts.incremental && labels.contains("cache_dir")) {
      selected_cover_cache = labels.at("cache_dir");
    }
    if (publish_net) {
      Phase_timer phase(res, "lg.save");
      livehd::Hhds_graph_library::save(net_dir);
      res.outputs.push_back(net_dir);
    }
    if (user_workdir && fs::exists(qor_path)) {
      res.outputs.push_back(qor_path);
    }
  }
  const std::string abc_qor = !input_mapped ? slurp_json(qor_path) : std::string{};
  // hard macros (blackbox cells with a LEF MACRO): their Liberty files, read by the timers after synth.liberty
  const std::string macro_liberty = resolve_macro_liberty(opts);
  std::string sram_liberty_path;  // the generated SRAM macros' Liberty (synth.memory=sram)
  const auto extra_libs = [&] {
    std::string list = sram_liberty_path;
    if (!macro_liberty.empty()) {
      list += (list.empty() ? "" : ",") + macro_liberty;
    }
    return list;
  };
  // The entry of fp_plan.boundary_resynth (lhd/flow_steps.hpp): the mapped netlist as synthesis left it (the recorded run
  // later replaced synth/net with the placed one), the in-memory IO store and the mapper options the IO flow remaps
  // with. A restart there puts the netlist back into synth/net; the result is restored where the flow reaches the step.
  const bool io_resume = flow_steps && flow_steps->resumes_at("fp_plan.boundary_resynth");
  // The lesson this placement would record or reuse, empty when it does not learn. The fp_plan entries keep it: a restart
  // has no core-search point among its options, so it could not compute the same identity again.
  std::optional<std::string> learn_id;
  const auto learn_identity = [&]() -> const std::string& {
    if (!learn_id) {
      if (!learn_phase || learn_phase->started || learn_phase->file.empty()) {
        learn_id.emplace();
      } else {
        learn_id = learn_phase->restore ? learn_phase->identity : synth_fingerprint(opts, res, true) + physical_design_digest(lg_dir);
      }
    }
    return *learn_id;
  };
  const auto restore_learn_identity = [&](const rapidjson::Value& state) {
    learn_id = state.HasMember("learn_identity") ? state["learn_identity"].GetString() : "";
    if (learn_phase && learn_id->empty()) {
      learn_phase->started = true;  // the recorded placement did not learn
    }
  };
  rapidjson::Document io_entry_state;
  if (io_resume) {
    const auto loaded = flow_steps->load_entry("fp_plan.boundary_resynth");
    io_entry_state.Parse<rapidjson::kParseFullPrecisionFlag>(loaded.state.c_str());
    if (io_entry_state.HasParseError() || !io_entry_state.IsObject()) {
      throw Lhd_error{"checkpoint", "unreadable entry state of fp_plan.boundary_resynth", (loaded.dir / "state.json").string()};
    }
    std::error_code ec;
    fs::remove_all(net_dir, ec);
    fs::copy(loaded.dir / "net", net_dir, fs::copy_options::recursive, ec);
    if (ec) {
      throw Lhd_error{"checkpoint", "cannot restore the mapped netlist: " + ec.message(), (loaded.dir / "net").string()};
    }
    if (io_store) {
      const auto text = livehd::file_utils::read_file((loaded.dir / "io_store.json").string());
      if (!text) {
        throw Lhd_error{"checkpoint", "the fp_plan.boundary_resynth entry has no IO store snapshot", loaded.dir.string()};
      }
      io_store->restore(*text);
    }
    io_mapper_options.clear();
    for (const auto& m : io_entry_state["mapper_options"].GetObject()) {
      io_mapper_options.emplace(m.name.GetString(), m.value.GetString());
    }
    if (loaded.binary_differs) {
      io_entry_state.AddMember("binary_differs", true, io_entry_state.GetAllocator());
    }
    io_entry_state.AddMember("dir", rapidjson::Value(loaded.dir.string().c_str(), io_entry_state.GetAllocator()), io_entry_state.GetAllocator());
  } else if (flow_steps && flow_steps->restarting()) {
    // a restart at a placed step (150-180): the mapped netlist its entry holds (or references) goes back into synth/net,
    // where the IO flow and an area retry read it (the entry's hashes are checked when the placed state loads)
    const auto edir = flow_steps->entry_dir(flow_steps->plan().from);
    fs::path source = edir / "net";
    if (const auto ref = livehd::file_utils::read_file((edir / "net.path").string())) {
      source = *ref;
    }
    if (fs::is_directory(source)) {
      std::error_code ec;
      fs::remove_all(net_dir, ec);
      fs::copy(source, net_dir, fs::copy_options::recursive, ec);
      if (ec) {
        throw Lhd_error{"checkpoint", "cannot restore the mapped netlist: " + ec.message(), source.string()};
      }
    }
    if (const auto text = livehd::file_utils::read_file((edir / "mapper_options.json").string())) {  // the IO flow remaps with them
      rapidjson::Document m;
      m.Parse(text->c_str());
      if (m.HasParseError() || !m.IsObject()) {
        throw Lhd_error{"checkpoint", "unreadable mapper_options.json", edir.string()};
      }
      io_mapper_options.clear();
      for (const auto& kv : m.GetObject()) {
        io_mapper_options.emplace(kv.name.GetString(), kv.value.GetString());
      }
    }
  }
  const auto read_timing_inputs = [&](livehd::timing::fast::Report_inputs& in) {
    const auto read_corner = [&](const std::string& corner) {
      std::string result;
      for (const auto path : absl::StrSplit(corner + "," + extra_libs(), absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
        auto text = livehd::liberty::read_liberty_file(std::string(path));
        if (!text) {
          throw Lhd_error{"io", "the timing report cannot read " + std::string(path), ""};
        }
        result += *text + "\n";
      }
      return result;
    };
    in.liberty_text = read_corner(liberty);
    in.corner_name = liberty;
    if (!liberty_hold.empty()) {
      in.hold_liberty_text = read_corner(liberty_hold);
      in.hold_corner_name = liberty_hold;
    }
    if (!sdc.empty()) {
      auto text = livehd::file_utils::read_file(sdc);
      if (!text) {
        throw Lhd_error{"io", "the timing report cannot read " + sdc, ""};
      }
      in.sdc_text = std::move(*text);
    }
    in.io_load_ff = static_cast<float>(std::max(0.0, std::strtod(resolve_io_load(opts, liberty).c_str(), nullptr)));
    in.time_unit_ps = liberty_sdc_units(liberty).time_ps;
  };
  // The selected logical or mapped netlist in the output library (in memory).
  Eprp_var net;
  load_lg_into_var(net_dir, net);
  if (net.graphs.empty()) {
    throw Lhd_error{"internal", mapper_method + " produced an empty netlist library", ""};
  }
  Sram_gate_result sram_gates;
  if (const auto memory_mode = effective_memory_mode(opts); memory_mode == "sram" || memory_mode == "sram_fit") {
    const auto sram = generate_srams(net.graphs, true);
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
          table << m.name << '\t' << m.bits << '\t' << m.size << '\t' << m.read_ports << '\t' << m.write_ports << '\t' << m.width_um << '\t' << m.height_um
                << '\n';
        }
      }
      for (const auto& [macro, text] : sram.liberties) {
        const auto file = lib_dir + "/" + macro + ".lib";
        std::ofstream(file) << text;
        lib_path += (lib_path.empty() ? "" : ",") + file;
      }
      std::ofstream(lef_path) << "VERSION 5.7 ;\nBUSBITCHARS \"[]\" ;\n" << sram.lef << "END LIBRARY\n";
      sram_liberty_path = lib_path;
      if (fast_sta && !sdc.empty() && !input_mapped && !clock_trial && (run_place || !rcx_timing) && synth_set(opts, "clock.gate", "true") == "true"
          && synth_set(opts, "clock.data_input", "").empty()) {
        const auto io = net.graphs.front()->get_io()->get_library()->find_io(top);
        const auto selection = livehd::liberty::resolve_dff_cells(liberty, "");
        if (io && io->get_graph() && !selection.icg_ladder.empty()) {
          Phase_timer phase(res, "synth.sram_clock");
          livehd::timing::fast::Report_inputs in;
          in.library_cache = timing_libraries;
          in.threads = std::max(1u, livehd::Job_manager::global().ceiling());
          read_timing_inputs(in);
          in.wire = wire_estimate();
          add_virtual_inputs(in);
          std::string why;
          const auto cells = livehd::tmap::shared_match_library(liberty, why, false, lef_clock_buffers);
          const auto minimum = std::strtoul(synth_set(opts, "clock.gate_min_bits", kDefaultClockGateMinBits).c_str(), nullptr, 10);
          const auto fanout = std::strtoul(synth_set(opts, "fanout.max", kDefaultFanoutMax).c_str(), nullptr, 10);
          sram_gates = gate_srams(*io->get_graph(), sram.macros, std::move(in), selection.icg_ladder.front(), cells.get(), static_cast<uint32_t>(minimum),
                                  static_cast<uint32_t>(fanout));
          // The accepted trial and subsequent unplaced timing must agree even on nets unrelated to the SRAM.
          unplaced_wire->regions = sram_gates.regions;
          // Update the same snapshot as mapping. Scratch-only timing consumes
          // the live graph and needs no on-disk copy of the entire design.
          if (sram_gates.gated && publish_net) {
            io->get_library()->save(net_dir);
          }
        }
      }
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
        std::string line;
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

  const auto export_rcx = [&](const std::string& path, const std::function<livehd::rcx::Snapshot()>& extract) {
    try {
      const auto snapshot = extract();
      for (const auto& [reason, count] : snapshot.fallback) {
        livehd::diag::warn("synth.rcx", "rcx-fallback", "time").msg("{}: {} nets retained prior RC ({})", path, count, reason).emit();
      }
      if (path.empty()) {
        return;  // Timing feedback without a dump at this stage.
      }
      if (auto ec = stream_export_file(path, [&](std::ostream& out) { livehd::rcx::write_spef(out, top, snapshot); })) {
        throw Lhd_error{"io", "cannot write SPEF " + path, ec.message()};
      }
      res.outputs.emplace_back(path);
    } catch (const std::bad_alloc&) {
      throw;  // Let lhd_main report the memory limit separately from invalid RC data.
    } catch (const std::exception& error) {
      throw Lhd_error{"unsupported", "cannot extract SPEF " + path, error.what()};
    }
  };
  if (!synth_rcx.empty() || (rcx_timing && !run_place)) {
    export_rcx(synth_rcx, [&] {
      const auto& estimate = wire_estimate();
      if (estimate.reference_area_um2 <= 0 && estimate.fanout_um.empty()) {
        throw Lhd_error{"config", "synth.map.spef needs a wire length estimate", "supply synth.lef or synth.tech_node_nm and enable wire RC"};
      }
      const std::vector<std::string> files = absl::StrSplit(synth_set(opts, "lef", ""), ',', absl::SkipEmpty());
      const auto tech = files.empty() ? livehd::physical::Technology{} : livehd::physical::read_lef(files);
      const auto fit = backsynth_wire_fit(opts, tech, liberty, estimate, place_options.rcx_rules.get());
      const auto io = net.graphs.front()->get_io()->get_library()->find_io(top);
      if (!io || !io->get_graph()) {
        throw Lhd_error{"internal", "mapped top missing for synth.map.spef", top};
      }
      std::string contents;
      const std::vector<std::string> corners = absl::StrSplit(liberty + "," + extra_libs(), ',', absl::SkipEmpty());
      for (const auto& file : corners) {
        auto text = livehd::liberty::read_liberty_file(file);
        if (!text) {
          throw Lhd_error{"io", "cannot read Liberty for synth.map.spef", file};
        }
        contents += *text + "\n";
      }
      // Match the two independent clock budgets. Placement and imported netlists keep physical RC.
      std::shared_ptr<const livehd::tmap::Match_library> ideal;
      const bool ideal_primary = !realize_primary_clock && (!icg_fanout || synth_set(opts, "clock.icg_input_min", "off") == "off");
      if (!run_place && !input_mapped && (ideal_primary || !icg_fanout)) {
        std::string why;
        ideal = livehd::tmap::shared_match_library(liberty, why, false, lef_clock_buffers);
        if (!ideal) {
          throw Lhd_error{"internal", "cannot classify synthesis clocks for SPEF", why};
        }
      }
      auto snapshot = livehd::rcx::synthesis(*io->get_graph(), contents, estimate, fit.ware_stretch,
                                             {.cells = ideal.get(), .primary = ideal_primary, .derived = !icg_fanout});
      if (rcx_timing && !run_place) {
        auto rc = std::make_shared<livehd::physical::Parasitics>();
        snapshot.apply(*rc, livehd::physical::Parasitics::Stage::synthesis);
        net.physical_rc = std::move(rc);
      }
      return snapshot;
    });
  }
  std::string clock_structure_path;
  if (truthy(synth_set(opts, "clock.report", "false"))) {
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
    const auto report = livehd::pcrs::clock_census(**found, contents);
    if (!fixed_outputs.empty()) {
      try {
        place_options.fixed_output_names = livehd::pcrs::fixed_output_names(report, fixed_outputs);
      } catch (const std::invalid_argument& error) {
        throw Lhd_error{"usage", error.what(), "check synth.clock.fixed_outputs against the seed DEF"};
      }
    }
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
  std::string memory_profile_path, memory_context;
  std::shared_ptr<const std::string> measured_plan;
  // ---- placement: one persistent flat graph for physical outputs and STA ----
  hhds::GraphLibrary placed_library;
  std::shared_ptr<hhds::GraphLibrary> realized_library;  // keep the accepted graph IO alive through the final STA and save
  std::unique_ptr<hhds::GraphLibrary> restored_library;
  std::unique_ptr<hhds::GraphLibrary> retry_library;
  std::shared_ptr<hhds::GraphLibrary> preroute_library;
  std::shared_ptr<hhds::GraphLibrary> steps_placed_library;  // a route-group restart's graph library, alive to the reports
  livehd::placement::Repair_result repaired;
  livehd::placement::Repair_result design_repaired;
  std::deque<livehd::placement::Repair_result> repair_loop_keep;  // the graph libraries of every repair-loop iteration, accepted or not
  std::string repair_loop_report;                                 // JSON array, one object per iteration
  std::vector<std::unique_ptr<hhds::GraphLibrary>> placed_sizes;  // the same libraries for the sizing on the placement
  std::string sizing_report;                                      // JSON array, one object per round of that sizing
  livehd::placement::Repair_result timed_placement;
  bool late_gate_blocked = false;
  std::vector<std::string> realized_roots;
  livehd::placement::Repair_result virtual_expanded;  // the post-GP expansion of the virtual buffer trees
  livehd::placement::Repair_result region_refined;    // keeps its graph library alive for the placement it returned
  livehd::placement::Repair_result timing_kick;       // timing-driven placement reacting to the region refinement
  livehd::placement::Repair_result sat_aligned;       // the SAT-legalization step (after resize/repair)
  bool sat_step_ran = false;
  livehd::placement::Repair_result resynthesized;
  livehd::placement::Repair_result initial_clock_placement;
  livehd::placement::Repair_result finalized;
  std::vector<livehd::routing::Net_access> clock_access;  // landings of the clock nets the clock stage routed
  std::vector<livehd::routing::Edge_stub> clock_stubs;    // macro edge pin bars the clock stage routed around
  std::string place_qor;
  std::string routed_def;                                   // synth.route: the routed DEF this command delivers
  // synth.route.timing_si: the routed coupling pairs, for the timing report of the routed design (signoff.timing)
  std::shared_ptr<const Route_si> route_si_couplings;
  std::vector<livehd::routing::Pin_slack> route_pin_slack;  // synth.route: the final placement's pin slacks, for the router
  int64_t tie_count = -1, tie_far_count = -1;               // tie cells, and those far from their load
  const std::string place_qor_path = root + "/place/qor.json";
  const fs::path route_dir = run_route ? fs::path(root) / "route" : fs::path{};
  const bool clock_audit = truthy(synth_set(opts, "clock.audit", "false"));
  if (clock_audit && (!run_route || !build_pcrs_clock)) {
    throw Lhd_error{"usage", "synth.clock.audit requires propagated clocks and detailed routing", "enable synth.clock.tree, synth.place and synth.route"};
  }
  std::optional<Lhd_error> unroutable_stop;  // the global router failed (B5): raised once the outputs are written
  const std::string clock_sdc_path = root + "/place/pcrs_clock.sdc";
  bool physical_clock_ready = false;
  // A timed global-router stop reports the current physical netlist with the same
  // constraints, corners, SI and report cache as the final timing step.
  const std::string timing_path = root + "/timing.json";
  const auto report_engine = synth_set(opts, "timing.engine", "fast");
  const auto timing_report = [&](std::string_view stage) {
    Phase_timer phase(res, stage);
    std::string sta_qor;
    if (report_engine == "fast") {
      // The native engine (pass/timing): the placed RC after placement, else the synthesis wire estimate.
      {
        Eprp_var::Eprp_dict ot;
        merge_sets(opts, "pass.opentimer", ot);
        for (const auto* key : {"critical", "critical_percent", "targets"}) {
          if (ot.contains(key)) {
            throw Lhd_error{"usage", std::format("pass.opentimer.{} (critical-path annotations) is an OpenTimer report feature", key),
                            "add --set synth.timing.engine=opentimer; the fast engine does not write critical annotations yet"};
          }
        }
        if (!spef.empty()) {
          throw Lhd_error{"usage", "synth.spef is read by the OpenTimer report only",
                          "add --set synth.timing.engine=opentimer, or drop synth.spef (placement provides RC)"};
        }
      }
      livehd::timing::fast::Report_inputs in;
      in.library_cache = timing_libraries;
      in.threads = std::max(1u, livehd::Job_manager::global().ceiling());
      if (report_depth) {
        in.report_depth = true;
        in.depth_max = depth_max;
        if (const auto proxy = livehd::liberty::tech_proxy(liberty)) {
          in.fo4_ps = proxy->not_fo4_ps;
        }
      }
      in.physical_clock_tree = physical_clock_ready;
      in.clock_audit = clock_audit;
      if (use_critical_targets) {
        in.critical_targets = target_policy;
      }
      read_timing_inputs(in);
      const auto graph = net.graphs.front();
      auto* lib = graph->get_io()->get_library();
      // The placed RC: this run's placement, else the one persisted on the placed graph (a placement-cache hit);
      // none: the synthesis wire estimate.
      auto placed_rc = net.physical_rc;
      if (!placed_rc) {
        if (auto stored = graph->get_input_node().attr(livehd::attrs::placement_rc); stored.has()) {
          placed_rc = std::make_shared<livehd::physical::Parasitics>(livehd::physical::deserialize_parasitics(stored.get()));
        }
      }
      if (!placed_rc) {
        in.wire = wire_estimate();
        add_virtual_inputs(in);
      }
      if (placed_rc && route_si_couplings) {  // synth.route.timing_si: the routed design's report sees the crosstalk too
        in.si_couplings = route_si_couplings;
        in.si.rounds = static_cast<unsigned>(std::max(0L, std::strtol(synth_set(opts, "route.timing_si", "1").c_str(), nullptr, 10)));
      }
      // Incremental reuse (<workdir>/sta_cache, the compile/abc tiers' gate): keyed on the netlist's canonical digest
      // (Merkle-folded through every region body) plus every report input, so a hit is exactly what re-timing writes.
      const bool cache_on = user_workdir && opts.incremental;
      std::string cache_file;
      bool digestable = false, hit = false;
      const auto lookup_t0 = std::chrono::steady_clock::now();
      if (cache_on) {
        std::shared_ptr<hhds::Graph> digest_top = graph;
        if (const auto io = lib->find_io(top); io && io->get_graph()) {
          digest_top = io->get_graph();
        }
        const auto d = livehd::semdiff::canonical_digest(
            digest_top.get(), [lib](hhds::Gid gid) -> hhds::Graph* { return lib->has_graph(gid) ? lib->get_graph(gid).get() : nullptr; },
            livehd::semdiff::Sub_fold::merkle,
            /*matching_io_names=*/true);
        digestable = d.valid;
        if (d.valid) {
          uint64_t h = livehd::hash_util::fnv1a64(in.liberty_text);
          if (!in.hold_liberty_text.empty()) {
            h = livehd::hash_util::fnv1a64(in.hold_liberty_text, h);
            h = livehd::hash_util::fnv1a64(in.corner_name, h);
            h = livehd::hash_util::fnv1a64(in.hold_corner_name, h);
          }
          h = livehd::hash_util::fnv1a64(in.sdc_text, h);
          if (in.report_depth) {
            h = livehd::hash_util::fnv1a64(std::format("logic-depth-v3|{}|{}", in.depth_max, in.fo4_ps), h);
          }
          if (in.physical_clock_tree) {
            h = livehd::hash_util::fnv1a64("pcrs-propagated-v2", h);
          }
          if (in.clock_audit) {
            h = livehd::hash_util::fnv1a64("clock-audit-all-setup-v1", h);
          }
          const auto& w = in.wire;
          h = livehd::hash_util::fnv1a64(std::format("{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}", top, in.io_load_ff, in.time_unit_ps, w.cap_ff_um, w.res_ohm_um,
                                                     w.slope_um, w.utilization, w.reference_area_um2, w.reference_liberty_area, w.length_source, w.rc_source,
                                                     placed_rc ? placed_rc->identity : std::string{}, kFastReportSalt),
                                         h);
          h = livehd::hash_util::fnv1a64(std::format("{}|{}|{}|{}|{}|{}", w.way_ohm, w.turn_ohm, w.access_um, w.turn_length, w.sharing.pins, w.sharing.metal),
                                         h);
          for (const auto& [master, area] : w.master_area_um2) {
            h = livehd::hash_util::fnv1a64(std::format("{}:{}", master, area), h);
          }
          if (w.color) {
            h = livehd::hash_util::fnv1a64("wire-color", h);
            for (const auto& macro : w.macros) {
              h = livehd::hash_util::fnv1a64(macro, h);
            }
            if (w.regions) {
              h = livehd::hash_util::fnv1a64("baseline-regions", h);
              h = livehd::hash_util::fnv1a64_u64(std::bit_cast<uint64_t>(w.regions->design), h);
              h = livehd::hash_util::fnv1a64_u64(std::bit_cast<uint64_t>(w.regions->cells), h);
              for (double area : w.regions->colors) {
                h = livehd::hash_util::fnv1a64_u64(std::bit_cast<uint64_t>(area), h);
              }
            }
          }
          if (!in.virtual_input_buffer.empty()) {  // the primary inputs' fanout is timed as virtual trees
            h = livehd::hash_util::fnv1a64(std::format("vin|{}|{}|{}|{}", in.virtual_input_buffer, in.virtual_input_fanout,
                                                       absl::StrJoin(in.virtual_input_strengths, ","), in.virtual_deadline),
                                           h);
          }
          if (in.virtual_data_limits) {
            h = livehd::hash_util::fnv1a64(std::format("virtual-data|{}", reset_max), h);
          }
          if (placed_rc && placed_rc->has_virtual_buffers()) {  // the report times these trees with the virtual model
            h = livehd::hash_util::fnv1a64(std::format("virtual|{}|{}", placed_rc->virtual_default.master, placed_rc->virtual_default.fanout), h);
            for (const auto& master : placed_rc->virtual_strengths) {
              h = livehd::hash_util::fnv1a64(master, h);
            }
            for (const auto& [driver, tree] : placed_rc->virtual_roots) {
              h = livehd::hash_util::fnv1a64(std::format("{}:{}:{}", driver, tree.master, tree.fanout), h);
            }
          }
          for (const auto& [fanout, um] : w.fanout_um) {
            h = livehd::hash_util::fnv1a64(std::format("{}:{}", fanout, um), h);
          }
          if (in.si_couplings) {  // synth.route.timing_si: the report times the crosstalk of these pairs
            h = livehd::hash_util::fnv1a64(std::format("si|{}|{}|", in.si.rounds, in.si_couplings->size()), h);
            for (const auto& c : *in.si_couplings) {
              // The same total capacitance on different nets can change both setup and hold.
              const auto a = c.a.str(), b = c.b.str();
              h = livehd::hash_util::fnv1a64(std::format("{}:{}{}:{}{:08x}", a.size(), a, b.size(), b, std::bit_cast<uint32_t>(c.cap_ff)), h);
            }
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
                  const auto io = lib->find_io(row["module"].GetString());
                  const auto def = io ? io->get_graph() : nullptr;
                  row["resynth"] = def && def->get_input_node().attr(livehd::attrs::resynth).has() ? 1 : 0;
                }
              }
              rapidjson::StringBuffer buffer;
              rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
              doc.Accept(writer);
              sta_qor = buffer.GetString();
              hit = true;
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
        sta_qor += std::format(R"(,"incremental":{{"enabled":{},"hits":{},"misses":{},"digestable":{},"lookup_ms":{:.3f}}}}})", cache_on ? "true" : "false",
                               hit ? 1 : 0, cache_on && !hit ? 1 : 0, digestable ? "true" : "false", lookup_ms);
      }
      std::ofstream report(timing_path);
      report << sta_qor << '\n';
      report.close();
      if (!report) {
        throw Lhd_error{"io", "cannot write timing report", timing_path};
      }
      res.recipe_steps.emplace_back(std::format("{} engine:fast", stage));
      if (user_workdir) {
        res.outputs.push_back(timing_path);
      }
    } else {
      std::string files = sta_liberty;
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
      if (stage == "signoff.timing" && (labels["critical"] == "true" || labels["critical"] == "1")) {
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
    return sta_qor;
  };
  fs::path previous_clock_report;
  // The physical flow's categories (pass/place/flow_trace.hpp) as result phases, for --stats and lhd --bench.
  Flow_categories flow_categories(res);
  if (run_place && !tail_resume) {
    bool restored = false;
    // the restart of a step continues the recorded run: never its completed generation (the physical cache)
    // clock_resume: the restart enters at a placed boundary (final_plan.clock_tree or global_router): the
    // placement steps before it are skipped and their state comes from the entry checkpoint (legal_resume: the final
    // clock tree too)
    const bool legal_resume = flow_steps && flow_steps->resumes_at("global_router");
    // route_state.from: a restart at a step of the route group (detail_router.route .. detail_router.hold_repair): every placement
    // step, the clock and the final legalization are skipped; the entry holds the frame the router gets
    Steps_route_state route_state;
    for (const auto* s : {"detail_router.route", "detail_router.timing", "detail_router.post_size", "detail_router.hold_repair"}) {
      if (flow_steps && flow_steps->resumes_at(s)) {
        route_state.from = lhd::steps::find(s)->ordinal;
      }
    }
    const bool route_resume = route_state.from != 0;
    const bool clock_resume = legal_resume || route_resume || (flow_steps && flow_steps->resumes_at("final_plan.clock_tree"));
    // vb_resume, opt_resume: the restart enters before final_plan.virtual_buffers or final_plan.optimize; placed_resume:
    // at any placed boundary (fp_plan.frame and the steps before it are skipped)
    const bool vb_resume = flow_steps && flow_steps->resumes_at("final_plan.virtual_buffers");
    const bool opt_resume = flow_steps && flow_steps->resumes_at("final_plan.optimize");
    const bool placed_resume = clock_resume || vb_resume || opt_resume;
    // place_resume: the restart enters before fp_plan.frame (IO resynthesis, buffer cleanup and the timing seed are skipped;
    // the IO flow is rebuilt from its checkpoint)
    const bool place_resume = flow_steps && flow_steps->resumes_at("fp_plan.frame");
    const bool can_restore = physical_cache && !(learn_phase && learn_phase->refresh) && !learn_realization && !place_options.legroute_options.history
                             && tile_learning != "on" && place_options.chunk_manifest.empty() && !steps_resume && !steps_rerun;
    if (can_restore) {
      Phase_timer phase(res, "physical_cache.lookup");
      const auto restored_net = root + "/repaired_net";
      const auto record_path = native_tmap ? livehd::synth::Physical_record::path((fs::path(opts.workdir) / mapper->cache_dir).string()) : std::string{};
      restored = physical_cache->restore(restored_net, root + "/place", route_dir, record_path);
      if (restored) {
        physical_clock_ready = build_pcrs_clock && fs::is_regular_file(clock_sdc_path);
        for (const auto* suffix : {"/place/macro/metadata.json", "/place/metadata.json"}) {
          const auto path = root + suffix;
          livehd::metadata::Bundle merged(place_options.metadata ? place_options.metadata->json() : "[]");
          if (fs::is_regular_file(path)) {
            auto cached = livehd::metadata::Bundle::read(path);
            merged.erase_selected("livehd.placement.state", top);
            for (const auto* klass : {"livehd.placement.state", "livehd.placement.hint_results", "livehd.placement.chunk_plan",
                                      "livehd.placement.chunk_results", livehd::placement::memory_sample_class}) {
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
                  if ((status == "discarded" || status == "relaxed") && h.HasMember("id") && h["id"].IsString() && h.HasMember("reason")
                      && h["reason"].IsString()) {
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
        if (place_options.preroute.enabled && q.HasMember("preroute") && q["preroute"].IsObject() && q["preroute"].HasMember("accepted_nets")
            && q["preroute"]["accepted_nets"].IsUint64() && q["preroute"]["accepted_nets"].GetUint64() != 0) {
          auto frame = livehd::physical::read_def(root + "/place/out.def");
          const auto fixed = std::count_if(frame.nets.begin(), frame.nets.end(), [](const auto& n) {
            return std::any_of(n.wires.begin(), n.wires.end(), [](const auto& w) { return w.type == "FIXED"; });
          });
          const auto replayed = livehd::physical::replay_routes(*io->get_graph(), frame, livehd::physical::route_technology_identity(place_options.lefs));
          if (replayed != static_cast<size_t>(fixed)) {
            throw Lhd_error{"internal", "completed placement graph/DEF routes disagree", restored_net};
          }
        }
        restored_library->save(net_dir);
        auto& a = q.GetAllocator();
        if (run_route) {
          routed_def = (route_dir / "routed.def").string();
          q["route"]["routed_def"].SetString(routed_def.c_str(), a);
          if (fs::is_regular_file(route_dir / "si.json")) {
            route_si_couplings = load_route_si(route_dir / "si.json");
          }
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
          const auto io_path = root + "/place/io_resynth.json";
          const auto feedback = restored_io_report(slurp_json(io_path));
          std::ofstream(io_path) << feedback << '\n';
          rapidjson::Document io_report;
          io_report.Parse(feedback.c_str());
          q.RemoveMember("io_resynth");
          q.AddMember("io_resynth", rapidjson::Value(io_report, a), a);
          res.outputs.push_back(io_path);
        }
        q.AddMember("reused_final_state", true, a);
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        q.Accept(writer);
        place_qor = buffer.GetString();
        res.recipe_steps.emplace_back("physical_cache.lookup");
        res.outputs.push_back(net_dir);
      }
    }
    if (!restored && can_restore && physical_cache->reason() != "no completed generation") {
      // A warm run that places again should say why: a full re-place of a large design costs as much as the cold run.
      livehd::diag::warn("synth", "physical-cache-miss", "io").msg("completed placement not restored: {}", physical_cache->reason()).emit();
    }
    if (!restored) {
      const auto found = std::find_if(net.graphs.begin(), net.graphs.end(), [&](const auto& g) { return g && g->get_name() == top; });
      if (found == net.graphs.end()) {
        throw Lhd_error{"internal", "mapped top missing before placement", ""};
      }
      const std::shared_ptr<hhds::Graph> mapped_top = *found;  // net.graphs becomes the placed design below
      {
        const auto& technology = place_options.technology();
        std::map<std::string, std::string> instances;
        for (const auto& def : mapped_top->definitions().graphs()) {
          // A Liberty model body describes the physical cell itself.
          if (def != mapped_top && technology.lef.macros.contains(std::string(def->get_name()))) {
            continue;
          }
          for (auto node : def->body().nodes()) {
            if (const auto io = node.get_subnode_io()) {
              instances.try_emplace(std::string(io->get_name()), std::string(node.get_name()));
            } else if (livehd::graph_util::type_op_of(node) == Ntype_op::Memory) {
              for (const auto pin : node.inp_sorted_pins()) {
                const auto port = pin.get_port_id() % Ntype::Memory_port_stride;
                const auto drv = pin.get_driver_pin();
                // An explicit zero image also requires initialized storage. The packed
                // contents can be wider than a machine word or name a preload file.
                const bool startup = pin.get_port_id() == Ntype::get_sink_pid(Ntype_op::Memory, "initial");
                // The explicit macro mode permits an uncharacterized geometry proxy.
                if (startup || (port == Ntype::get_sink_pid(Ntype_op::Memory, "clock_pin") && !drv.is_const() && effective_memory_mode(opts) != "macro")) {
                  throw Lhd_error{"unsupported",
                                  std::format("memory {}.{} has no physical implementation for {}", def->get_name(),
                                              livehd::graph_util::default_instance_name(node), startup ? "power-on contents" : "its clock pin"),
                                  "map the memory to supported registers or a characterized macro before placement"};
                }
              }
            } else if (livehd::graph_util::type_op_of(node) == Ntype_op::Flop) {
              const auto init = livehd::graph_util::get_driver_of_sink_name(node, "initial");
              const bool startup = !init.is_invalid() && init.is_const() && livehd::graph_util::get_driver_of_sink_name(node, "reset_pin").is_invalid();
              throw Lhd_error{"unsupported",
                              std::format("register {}.{} has no physical clock sink{}", def->get_name(), node.get_name(),
                                          startup ? " preserving its power-on initialization" : ""),
                              startup ? "provide a matching livehd_power_on cell, name a startup reset with synth.power_on_reset=por, "
                                        "or explicitly discard startup values with synth.drop_init=true"
                                      : "provide a physical register with matching clock and control pins, including asynchronous clear/preset when requested"};
            }
          }
        }
        // Geometry-only placement and the independent stage timer accept
        // abstract pins. Timing-driven placement and CTS need clock arcs.
        if ((run_sta && run_timing_place) || place_options.clock_tree) {
          std::string extra;
          std::set<std::string> seen_libraries{liberty};
          for (const auto path : absl::StrSplit(extra_libs(), absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
            if (seen_libraries.emplace(path).second) {
              const auto contents = livehd::liberty::read_liberty_file(std::string(path));
              if (!contents) {
                throw Lhd_error{"io", "cannot read clock library " + std::string(path), ""};
              }
              extra += "\n" + *contents;
            }
          }
          try {
            technology.check_clock_sinks(instances, extra);
            place_options.macro_clock_pins = technology.macro_clock_pins(std::move(extra));
          } catch (const std::invalid_argument& e) {
            throw Lhd_error{"unsupported", e.what(), "check the LEF and Liberty clock pins before placement"};
          }
        }
        if (place_options.boundarypins.enabled && !region_requested) {
          // A dedicated tall SITE can be one site high but still span several
          // placement rows. Only the sites used by mapped cells set the pitch.
          const auto& tech = technology.lef;
          std::string base;
          std::vector<const livehd::physical::Macro*> used;
          for (const auto& [name, instance] : instances) {
            const auto it = tech.macros.find(name);
            if (it == tech.macros.end() || !it->second.klass.starts_with("CORE") || !tech.sites.contains(it->second.site)) {
              continue;
            }
            used.push_back(&it->second);
            livehd::placement::include_core_site(tech, it->second, base);
          }
          if (std::ranges::any_of(used, [&](const auto* m) { return livehd::placement::multirow_rows(tech, *m, base) != 0; })) {
            place_options.boundarypins.enabled = place_options.boundarypins.order = false;
            res.recipe_steps.emplace_back("pass.place.skip_busorder.multirow");
            livehd::diag::outcome("pass.place", "multirow-refinement", "progress").msg("skipping busorder and boundarypins for multi-row placement").emit();
          }
        }
      }
      for (const auto& def : mapped_top->definitions().graphs()) {
        auto input = def->get_input_node();
        const auto region = input.attr(livehd::attrs::synth_region_id);
        const auto policy = input.attr(livehd::attrs::synth_policy);
        if (region.has() && region.get() && policy.has()) {
          const auto cap = std::stoul(livehd::synth_attr::get(livehd::synth_attr::read(policy.get()), "fanout.max", "0"));
          if (cap >= 2 && cap < place_options.virtual_buffer_fanout) {
            place_options.region_fanout[region.get()] = static_cast<unsigned>(cap);
          }
        }
      }
      place_options.output_dir = root + "/place";
      if (place_options.fp_chunks) {
        memory_profile_path = synth_set(opts, "place.chunk.profile", "");
        if (memory_profile_path.empty() && user_workdir) {
          memory_profile_path = opts.workdir + "/place_memory.json";
          if (flow_steps && flow_steps->restarting()) {
            // a restart predicts with the profile the recorded run started from (the entry of compile), not with what
            // that run learned at its end
            const auto snapshot = flow_steps->entry_dir("compile") / "disk/place_memory.json";
            std::error_code ec;
            if (fs::is_regular_file(snapshot)) {
              fs::copy_file(snapshot, memory_profile_path, fs::copy_options::overwrite_existing, ec);
            } else if (fs::is_regular_file(flow_steps->entry_dir("compile") / "disk_files.txt")) {
              fs::remove(memory_profile_path, ec);
            }
          }
        }
        // Content of all LEF and Liberty views, platform and the downstream schedule.
        // Exclude the budget and metadata paths: one population can train many budgets.
        std::map<std::string, std::string> schedule;
        for (const auto& [key, val] : opts.sets) {
          if ((key.starts_with("synth.place.") || key.starts_with("synth.timing.") || key == "lhd.jobs") && !key.starts_with("synth.place.chunk.")
              && !key.starts_with("synth.place.gui.") && key != "synth.place.fp") {
            schedule[key] = val;
          }
        }
        std::string policy = std::format("placement-rss-v1:{}:{}:{}:{}:{}:{}:{}:{}", run_sta, run_timing_place, run_resize, run_resynth,
                                         synth_set(opts, "timing.engine", "fast"), place_options.threads, place_options.bins, place_options.macro_mode);
        for (const auto& [key, value] : schedule) {
          policy += std::format(":{}:{}:{}:{}", key.size(), key, value.size(), value);
        }
#ifdef __APPLE__
        policy += ":darwin";
#else
        policy += ":linux";
#endif
        memory_context = std::format("{:016x}-{:016x}", place_options.technology().content_hash, livehd::hash_util::fnv1a64(policy));
        if (isolated) {
          memory_context = std::format("home-v1:{:016x}:{}:{}:{}:{}", place_options.technology().content_hash, place_options.threads,
                                       place_options.chunk_seed_detail, place_options.iterations,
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
        place_options.growth_budget->fraction = place_options.growth_fraction;
        place_options.growth_budget->sizing_share = place_options.growth_sizing_share;
        place_options.growth_budget->electrical_fraction = place_options.growth_electrical;
      }
      if (physical_cache && !steps_resume && !steps_rerun) {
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
              place_options.keep_floorplan = true;
              previous_clock_report = std::move(clock_hint);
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
      if (!steps_resume) {
        for (const auto* file : {"macro_handoff.json", "macro_seed.json", "macro/macro_handoff.json", "macro/macro_seed.json", "macro/explore.json"}) {
          fs::remove(fs::path(place_options.output_dir) / file);
        }
        fs::remove_all(fs::path(place_options.output_dir) / "macro/explore");
        fs::remove(fs::path(place_options.output_dir) / "preroute.json");
        fs::remove(fs::path(place_options.output_dir) / "power_grid.json");
        fs::remove(fs::path(place_options.output_dir) / "pcrs_clock.json");
        fs::remove(clock_sdc_path);
      }
      // A prior provisional placement can perturb the next forecast even
      // on identical inputs. Timed SPEF export also rebuilds the route. Reusing only
      // the previous placement as its seed can change the delivered metal on a repeat.
      // The standalone placement cache can skip global placement without
      // checking the active timing libraries. For audited routes and gate
      // trials use only the physical cache and its validated DEF hint above.
      const bool gate_trials = place_options.clock_gated_leaves || place_options.clock_gate_raise_trials || place_options.clock_gate_merge_trials
                               || place_options.clock_gate_clone_trials || place_options.clock_gate_leaf_trials;
      if (!planning && !rcx_timing && !clock_audit && !gate_trials && user_workdir && opts.incremental && !gui_session) {
        const auto cache_dir = opts.workdir + "/place_cache" + (clock_plan ? "/" + plan_key : "");
        if (!calibration) {
          place_options.cache_dir = cache_dir;
        }
        // A learning run still checks real capacity. Its tile hints can be
        // reused independently of the completed placement.
        const auto tile_file = cache_dir + "/plan_tile_fit";
        if (tile_learning == "on" || (tile_learning == "auto" && fs::is_regular_file(tile_file))) {
          place_options.legroute_plan.history_file = tile_file;
          place_options.legroute_plan.save_history = tile_learning == "on";
        }
      }
      Eprp_var timing_options;
      timing_options.dict = {
          {"files", sta_liberty + (sdc.empty() ? "" : "," + sdc)},
          {  "top",                                          top},
          { "hier",                                      "false"}
      };
      timing_options.dict["io_load"] = resolve_io_load(opts, liberty);
      merge_sets(opts, "pass.opentimer", timing_options.dict);
      if (const auto extra = extra_libs(); !extra.empty()) {
        timing_options.dict["extra_libs"] = extra;
      }
      timing_options.dict["cache_dir"] = "";
      timing_options.dict["qor"] = "";
      timing_options.set_stage_labels(timing_options.dict);
      net.physical_timing_session = std::make_shared<livehd::opentimer::Physical_session>(timing_options, place_options.threads);
      auto& timing_session = *net.physical_timing_session;
      place_options.whatif = &timing_session.whatif();
      std::string phase_step;
      std::string phase_log;
      // The session runs in-process (no run_step), so keep Liberty/timer prints off the protocol stdout here.
      // Nested redirects (calls from inside place()/repair, already logged) restore correctly.
      const auto timing_log = next_log_path(opts, "timing.incremental");
      const auto& timing_tech = place_options.technology().lef;
      const bool timing_profile = truthy(synth_set(opts, "place.timing_profile", "false"));
      const livehd::placement::Prects_networks no_prects_exclusions;
      const auto timing_controls = [&](const livehd::placement::Prects_networks& controls) -> const livehd::placement::Prects_networks& {
        return physical_clock_ready ? no_prects_exclusions : controls;
      };
      const auto estimate = [&](const livehd::placement::Ranking_view& state, livehd::opentimer::Physical_session::Purpose purpose, bool sizing = false) {
        Stdout_to_log redirect(timing_log);
        const auto& controls = sizing ? state.controls : timing_controls(state.controls);
        const auto before = timing_session.statistics();
        auto feedback = timing_session.evaluate(state.graph, state.parasitics, controls.timing_cuts, purpose);
        if (timing_profile) {
          const auto& after = timing_session.statistics();
          std::print(
              "physical STA {}: {:.6f}s validation {:.6f}s reconcile {:.6f}s exclusions {:.6f}s propagation {:.6f}s feedback "
              "{:.6f}s updated_nets {}\n",
              after.evaluations, after.seconds - before.seconds, after.validation_seconds - before.validation_seconds,
              after.reconcile_seconds - before.reconcile_seconds, after.exclusions_seconds - before.exclusions_seconds,
              after.propagation_seconds - before.propagation_seconds, after.feedback_seconds - before.feedback_seconds,
              after.updated_nets - before.updated_nets);
        }
        set_crash_context(phase_step, phase_log);
        return livehd::placement::prects_data_timing(std::move(feedback), controls);
      };
      // The ranking engine: OpenTimer's Elmore ranking, the native engine, or both with a comparison.
      const auto timing_engine = synth_set(opts, "timing.engine", "fast");
      if (timing_engine != "opentimer" && timing_engine != "fast" && timing_engine != "compare") {
        throw Lhd_error{"usage", "synth.timing.engine expects opentimer, fast or compare, got '" + timing_engine + "'", ""};
      }
      std::unique_ptr<livehd::timing::fast::Physical_ranker> fast_ranker;
      auto virtual_master = place_options.virtual_repeater_model ? livehd::placement::smallest_buffer(place_options) : std::string{};
      // The global-route plan chooses each stage's strength and shields weak sources: the estimate does the same.
      const auto virtual_strengths
          = place_options.virtual_repeater_model && (place_options.plan_global_buffers || place_options.hold_buffers) && place_options.virtual_planned_strengths
                ? livehd::placement::buffer_strengths(place_options)
                : std::vector<std::string>{};
      const auto make_fast_ranker = [&]() {
        const auto read_text = [](std::string_view path) {
          auto text = livehd::liberty::read_liberty_file(std::string(path));
          if (!text) {
            throw Lhd_error{"io", "synth.timing.engine=fast cannot read " + std::string(path), ""};
          }
          return std::move(*text);
        };
        livehd::timing::fast::Physical_ranker::Options ranker_options;
        if (use_critical_targets) {
          ranker_options.engine.critical_targets = target_policy;
        }
        std::vector<std::string> loaded;  // the files read, in order
        // The setup corner first; the hold corner of a multi-corner synth.liberty list last (the engine's hold
        // corner is its last one, and setup is the worst over all of them).
        for (const auto& path : {liberty, liberty_hold}) {
          if (path.empty()) {
            continue;
          }
          auto text = read_text(path);
          std::vector<std::string> corner{path};
          // Macro libraries (SRAM, hard macros) join every corner. A path listed twice (or equal to
          // synth.liberty) is read once; a macro library that synth.liberty already contains is merged by
          // the parser, which keeps an identical cell once and rejects a conflicting one.
          for (const auto extra : absl::StrSplit(extra_libs(), absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
            if (std::ranges::find(corner, extra) != corner.end()) {
              continue;
            }
            text += "\n" + read_text(extra);
            corner.emplace_back(extra);
          }
          loaded.insert(loaded.end(), corner.begin(), corner.end());
          ranker_options.liberty_texts.push_back(std::move(text));
          ranker_options.corner_names.emplace_back(path);
        }
        if (!sdc.empty()) {
          ranker_options.sdc_text = read_text(sdc);
        }
        // The same no-SDC defaults as the synthesis report: ideal clocks on the clock ports, every output loaded.
        ranker_options.default_constraints = true;
        ranker_options.propagate_clocks = physical_clock_ready;
        ranker_options.output_load_ff = static_cast<float>(std::max(0.0, std::strtod(resolve_io_load(opts, liberty).c_str(), nullptr)));
        try {
          auto ranker = std::make_unique<livehd::timing::fast::Physical_ranker>(std::move(ranker_options));
          ranker->set_virtual_default({virtual_master, place_options.virtual_buffer_fanout, virtual_strengths});
          return ranker;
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
          std::print("fast engine: wns {:.1f} tns {:.1f} endpoints {} unclocked_endpoints {} unclocked_flops {} loops {}\n", r.wns_ps, r.tns_ps, r.endpoints,
                     r.unclocked_endpoints, r.unclocked_flops, fast_ranker->bound()->netlist->loop_pins().size());
          for (const auto& u : fast_ranker->unsupported()) {
            std::print("fast unsupported: {}\n", u);
          }
          const auto& s = fast_ranker->statistics();
          std::print("fast rank {}: binds {} ({:.3f}s) remaps {} ({:.3f}s) wire {:.6f}s engine {:.6f}s feedback {:.6f}s bad_trees {} unresolved {}\n", s.ranks,
                     s.binds, s.bind_seconds, s.remaps, s.map_seconds, s.wire_seconds, s.engine_seconds, s.feedback_seconds, s.bad_trees, s.unresolved_labels);
        }
        return livehd::placement::prects_data_timing(std::move(feedback), timing_controls(state.controls));
      };
      const auto compare_rankings = [&](const livehd::timing::Feedback& reference, const livehd::timing::Feedback& fast) {
        Stdout_to_log redirect(timing_log);
        if (!reference.ranking() || !fast.ranking()) {
          return;
        }
        const auto& a = *reference.ranking();
        const auto& b = *fast.ranking();
        std::vector<double> diffs;
        std::vector<std::tuple<double, std::string, double, double>> worst_labels;
        // Keep source paths visible even when generated names sort first.
        // Sample both classes without changing the comparison population.
        std::array<unsigned, 2> shown_only{};
        std::vector<std::pair<double, double>> pairs;  // (reference, fast) slack of the labels both time
        size_t only_reference = 0, only_fast = 0, clock_mismatch = 0;
        for (size_t i = 0; i < a.layout->labels.size(); ++i) {
          const auto j = b.layout->find(a.layout->labels[i]);
          const bool ra = std::isfinite(a.values[i].slack);
          if (j >= b.values.size()) {
            continue;
          }
          const bool fb = std::isfinite(b.values[j].slack);
          clock_mismatch += a.values[i].clock != b.values[j].clock;
          if (ra && fb) {
            const double sa = a.values[i].slack * reference.time_unit_ps, sb = b.values[j].slack * fast.time_unit_ps;
            pairs.emplace_back(sa, sb);  // both in ps
            diffs.push_back(std::abs(sa - sb));
            worst_labels.emplace_back(std::abs(sa - sb), a.layout->labels[i], sa, sb);
          } else {
            only_reference += ra;
            only_fast += fb;
            if (ra && !fb && shown_only[std::string_view(a.layout->labels[i]).starts_with("__")]++ < 4) {
              std::print("compare only_reference: {} {:.1f} ps\n", a.layout->labels[i], a.values[i].slack * reference.time_unit_ps);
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
        double worst_a = 0, worst_b = 0;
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
        size_t kept = 0;
        if (!fast_sorted.empty()) {
          const double cut = fast_sorted[std::min(fast_sorted.size() - 1, 2 * top_count)];
          for (size_t i = 0; i < std::min(top_count, pairs.size()); ++i) {
            kept += pairs[i].second <= cut;
          }
        }
        std::print(
            "compare rank: pins {} only_reference {} only_fast {} clock_mismatch {} |dslack| p50 {:.2f} p90 {:.2f} p99 {:.2f} max "
            "{:.2f} ps; worst reference {:.1f} fast {:.1f}; top1% kept {}/{}\n",
            pairs.size(), only_reference, only_fast, clock_mismatch, at(.5), at(.9), at(.99), diffs.empty() ? 0. : diffs.back(), worst_a, worst_b, kept,
            std::min(top_count, pairs.size()));
      };
      // The panel shows the numbers every STA evaluation of the flow already computes (read-only).
      const auto show_timing = [&](const livehd::timing::Feedback& fb) {
        if (gui_session && fb.wns) {
          gui_session->set_timing(*fb.wns * fb.time_unit_ps, fb.tns ? *fb.tns * fb.time_unit_ps : std::nan(""), -1);
        }
        // LHD_EVALUATE_PATH: the worst path of every detailed evaluation (pin, arrival, slew, load), to see which nets
        // an estimate before realization charges.
        if (livehd::debug::env<"LHD_EVALUATE_PATH">() != nullptr && fb.wns) {
          std::fprintf(stderr, "evaluate path: wns %.1f ps tns %.0f ps, %zu pins\n", *fb.wns * fb.time_unit_ps, fb.tns.value_or(0) * fb.time_unit_ps,
                       fb.path.size());
          double before = 0;
          for (const auto& label : fb.path) {
            const auto* pin = fb.find_label(label);
            const double arrival = pin && pin->arrival ? *pin->arrival * fb.time_unit_ps : std::nan("");
            std::fprintf(stderr, "evaluate path:   %9.1f %+8.1f slew %6.1f load %6.2f  %s\n", arrival, arrival - before,
                         pin && pin->slew ? *pin->slew * fb.time_unit_ps : std::nan(""), pin && pin->load_ff ? *pin->load_ff : std::nan(""), label.c_str());
            before = arrival;
          }
        }
      };
      const auto compare_detailed = [&](const livehd::timing::Feedback& reference, const livehd::timing::Feedback& fast) {
        Stdout_to_log redirect(timing_log);
        const auto ps = [](const std::optional<double>& v, double unit) { return v ? *v * unit : std::nan(""); };
        std::print(
            "compare detailed: wns {:.1f}/{:.1f} tns {:.0f}/{:.0f} hold_wns {:.1f}/{:.1f} delay {:.1f}/{:.1f} area {:.1f}/{:.1f} "
            "violations {}/{} excess {:.2f}/{:.2f} (reference/fast)\n",
            ps(reference.wns, reference.time_unit_ps), ps(fast.wns, fast.time_unit_ps), ps(reference.tns, reference.time_unit_ps),
            ps(fast.tns, fast.time_unit_ps), ps(reference.hold_wns, reference.time_unit_ps), ps(fast.hold_wns, fast.time_unit_ps),
            reference.delay * reference.time_unit_ps, fast.delay * fast.time_unit_ps, reference.area, fast.area, reference.violations, fast.violations,
            reference.electrical_excess, fast.electrical_excess);
        if (!reference.detailed() || !fast.detailed()) {
          return;
        }
        std::vector<double> setup, hold, arrival, slew;
        size_t missing = 0;
        reference.for_each_pin([&](const std::string& label, const livehd::timing::Feedback::Pin& a) {
          const auto* b = fast.find_label(label);
          if (!b) {
            ++missing;
            return;
          }
          const auto add = [](std::vector<double>& out, const std::optional<double>& x, double ux, const std::optional<double>& y, double uy) {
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
          std::print("compare detailed {}: pins {} |diff| p50 {:.2f} p90 {:.2f} p99 {:.2f} max {:.2f} ps\n", name, v.size(), quant(v, .5), quant(v, .9),
                     quant(v, .99), v.empty() ? 0. : v.back());
        };
        line("slack", setup);
        line("hold_slack", hold);
        line("arrival", arrival);
        line("slew", slew);
        std::print("compare detailed: labels only in reference {}\n", missing);
      };
      const double shortest_period_ps = timing_engine == "fast" || sdc.empty() ? 0 : sdc_min_clock_period_ps(sdc, liberty).value_or(0);
      const auto evaluate_frame = [&](const livehd::placement::Result& state, const std::set<std::string>* reset_cuts) {
        if (gui_session) {
          gui_session->solver_timing_call(true);
        }
        Phase_timer phase(res, "timing.incremental");
        auto controls
            = physical_clock_ready ? livehd::placement::Prects_networks{} : livehd::placement::prects_networks(timing_tech, state.floorplan, state.prects);
        if (reset_cuts) {
          controls.timing_cuts.insert(reset_cuts->begin(), reset_cuts->end());
        }
        if (timing_engine == "fast") {
          ensure_fast_ranker();
          Stdout_to_log redirect(timing_log);
          auto fb = livehd::placement::prects_data_timing(fast_ranker->evaluate(state.graph, state.parasitics, controls.timing_cuts), controls);
          if (timing_profile) {
            const auto& s = fast_ranker->statistics();
            std::print("fast evaluate {}: binds {} ({:.3f}s) remaps {} ({:.3f}s) wire {:.3f}s engine {:.3f}s feedback {:.3f}s\n", s.evaluations, s.binds,
                       s.bind_seconds, s.remaps, s.map_seconds, s.wire_seconds, s.engine_seconds, s.feedback_seconds);
          }
          show_timing(fb);
          return fb;
        }
        auto fb = estimate({state.graph, state.parasitics, controls}, livehd::opentimer::Physical_session::Purpose::detailed, reset_cuts != nullptr);
        if (fb.clock_period <= 0) {
          fb.clock_period = shortest_period_ps / fb.time_unit_ps;
        }
        if (timing_engine == "compare") {
          ensure_fast_ranker();
          Stdout_to_log redirect(timing_log);
          auto fast = livehd::placement::prects_data_timing(fast_ranker->evaluate(state.graph, state.parasitics, controls.timing_cuts), controls);
          compare_detailed(fb, fast);
        }
        show_timing(fb);
        return fb;
      };
      const auto evaluate = [&](const livehd::placement::Result& state) { return evaluate_frame(state, nullptr); };
      if (measure_macro) {
        place_options.macro_handoff_evaluate = [&](const livehd::placement::Result& state) {
          const auto timing = evaluate(state);
          rapidjson::Document report;
          auto& a = report.GetAllocator();
          // Reuse the timer's endpoint coverage and full-cycle checks. The minimum SDC period alone cannot
          // convert WNS into a frequency for a mixed-clock design or an absolute delay constraint.
          if (timing_engine == "fast") {
            report.Parse(livehd::timing::fast::setup_summary_json(*fast_ranker->engine(), *fast_ranker->bound(), true).c_str());
          } else {
            report.SetObject();
            report.AddMember("frequency_mhz", rapidjson::Value{}, a);
            report.AddMember("frequency_status", "unverified_period_dependence", a);
          }
          const auto ps = [&](std::optional<double> value) {
            return value && std::isfinite(*value * timing.time_unit_ps) ? rapidjson::Value(*value * timing.time_unit_ps) : rapidjson::Value{};
          };
          report.AddMember("wns_ps", ps(timing.wns), a);
          report.AddMember("tns_ps", ps(timing.tns), a);
          report.AddMember("rc_identity", rapidjson::Value(state.parasitics->identity.c_str(), a), a);
          const auto& fp = state.floorplan;
          const auto& d = fp.die;
          report.AddMember("die_area_um2", (double(d.xh - d.xl) / fp.dbu) * (double(d.yh - d.yl) / fp.dbu), a);
          rapidjson::StringBuffer buffer;
          rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
          report.Accept(writer);
          return std::string(buffer.GetString());
        };
      }
      if (place_options.arrangement_search != "false" && !sdc.empty()) {
        place_options.arrangement_search_evaluate = evaluate;
      }
      const auto rank = [&](const livehd::placement::Ranking_view& state) {
        if (gui_session) {
          gui_session->solver_timing_call(false);
        }
        if (timing_engine == "fast") {
          Phase_timer phase(res, "timing.rank");
          return fast_rank(state);
        }
        Phase_timer phase(res, "timing.opentimer_rank");
        auto reference = estimate(state, livehd::opentimer::Physical_session::Purpose::ranking);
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
      // A step restart (lhd/flow_steps.hpp) times with fresh engines: the evaluations the recorded run made before the
      // restart point (from the entry) keep the shared budget where the uninterrupted flow had it.
      int64_t steps_evaluations = 0;
      const auto detailed_count = [&]() -> size_t {
        if (timing_engine == "fast") {
          return size_t(int64_t(fast_ranker ? fast_ranker->statistics().evaluations : 0) + steps_evaluations);
        }
        const auto& stats = timing_session.statistics();
        return size_t(int64_t(stats.evaluations - stats.rankings) + steps_evaluations);
      };
      const livehd::placement::Trial_admission admit_trial = [&] { return detailed_count() < eval_budget; };
      // Macro exploration times candidates the flow then discards: what it spends goes back to the shared budget, so
      // the selected arrangement continues exactly as without exploration.
      place_options.arrangement_search_scope = [&, start = std::make_shared<size_t>(0)](bool entering) {
        if (entering) {
          *start = detailed_count();
        } else {
          steps_evaluations -= int64_t(detailed_count()) - int64_t(*start);
        }
      };
      // IO resynthesis and region refinement can spend the shared evaluation budget before electrical repair.
      // Reserve separate attempts for sizing and buffering so an earlier stage cannot starve either one.
      constexpr size_t repair_allowance = 4;
      struct Own_allowance {
        size_t base = 0;
        bool started = false;
      };
      Own_allowance sizing_allowance, buffering_allowance;
      const auto own_allowance = [&](Own_allowance& state) {
        const size_t used = detailed_count();
        if (!state.started) {
          state.started = true;
          state.base = used;
        }
        return used < eval_budget || used - state.base < repair_allowance;
      };
      const livehd::placement::Trial_admission admit_sizing = [&] { return !place_options.mutation_policy().no_sizing && own_allowance(sizing_allowance); };
      const livehd::placement::Trial_admission admit_buffering
          = [&] { return !place_options.mutation_policy().no_buffer_edits && own_allowance(buffering_allowance); };
      // Whole-color resynthesis (synth.place.color_resynth): its own few evaluations, like sizing and buffering, so that
      // the trials before it cannot leave it none. Every flow of every color is one placement and one evaluation.
      Own_allowance color_allowance;
      const livehd::placement::Trial_admission admit_color = [&] { return !place_options.mutation_policy().no_resynthesis && own_allowance(color_allowance); };
      const auto color_mapper = [=](const std::string& provider, bool depth = false) -> livehd::synth::Cone_provider {
        return [=](const auto& logic, const auto& boundary, const auto& library) {
          if (!depth) {
            return livehd::synth::map_cone(provider, logic, boundary, library);
          }
          auto placed_boundary = boundary;
          placed_boundary.depth_max = depth_max;
          placed_boundary.guard = depth_guard;
          placed_boundary.growth = depth_area;
          placed_boundary.protect = true;
          placed_boundary.adaptive_cuts = depth_adaptive;
          return livehd::synth::map_cone(provider, logic, placed_boundary, library);
        };
      };
      std::vector<std::pair<std::string, livehd::synth::Cone_provider>> color_flows{
          {           cone_provider,            color_mapper(color_provider)},
          {cone_provider + ".delay", color_mapper(color_provider + ".delay")}
      };
      if (native_tmap && protect_depth) {
        color_flows.emplace_back("native.depth", color_mapper(color_provider, true));
      }
      unsigned color_serial = 0;
      std::set<std::string> color_area_done;  // occurrences that already gave area back in this run
      // Set once the IO timing flow exists: whether a region's body was mapped with timing, and met it.
      std::function<int(uint32_t)> color_history;
      const auto color_request = [&](livehd::placement::Color_request::Goal goal) {
        livehd::placement::Color_request request;
        request.goal = goal;
        request.prover = cone_provider;
        request.trigger = place_options.color_resynth_trigger;
        request.max_cells = place_options.color_resynth_max_cells;
        request.serial = color_serial;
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
      if (flow_steps && place_options.chunk_manifest.empty()) {
        constexpr auto io_step = "fp_plan.boundary_resynth";
        if (io_resume) {
          steps_evaluations = io_entry_state["evaluations"].GetInt64() - int64_t(detailed_count());
          steps_restore_place_cache(place_options.cache_dir, root, io_entry_state["dir"].GetString());
          steps_restore_result(res, io_entry_state["result"]);
          restore_learn_identity(io_entry_state);
          if (io_entry_state.HasMember("binary_differs")) {
            res.recipe_steps.emplace_back("steps: the fp_plan.boundary_resynth entry was written by another binary");
          }
          res.recipe_steps.emplace_back(std::string("steps: restarted at fp_plan.boundary_resynth from ") + io_entry_state["dir"].GetString());
        } else if (!flow_steps->before_from(io_step)) {
          const auto edir = flow_steps->entry_dir(io_step);
          std::error_code ec;
          fs::remove_all(edir, ec);
          fs::create_directories(edir, ec);
          fs::copy(net_dir, edir / "net", fs::copy_options::recursive, ec);  // synth/net is replaced by the placed netlist later
          {  // the in-memory netlist as an hhds save would write it: a later entry whose save matches references this copy
            (*found)->get_io()->get_library()->save((edir / "net.tmp").string());
            std::ofstream((edir / "net.hhds_hash").string()) << lhd::steps::hex(lhd::steps::hash_path(edir / "net.tmp"));
            fs::remove_all(edir / "net.tmp", ec);
          }
          std::vector<lhd::steps::File_entry> files{
              {                 "net", false},
              {fs::absolute(qor_path),  true}
          };
          if (io_store) {
            std::ofstream((edir / "io_store.json").string()) << io_store->snapshot();
            files.push_back({"io_store.json", false});
          }
          steps_save_place_cache(place_options.cache_dir, root, edir, files);
          rapidjson::StringBuffer sb;
          rapidjson::Writer<rapidjson::StringBuffer> w(sb);
          w.StartObject();
          w.Key("mapper_options");
          w.StartObject();
          for (const auto& [k, v] : io_mapper_options) {
            w.Key(k.c_str());
            w.String(v.c_str());
          }
          w.EndObject();
          w.Key("evaluations");  // the shared trial budget counts every detailed evaluation of the run
          w.Int64(int64_t(detailed_count()));
          w.Key("learn_identity");
          w.String(learn_identity().c_str());
          w.Key("result");
          const auto snapshot = steps_result_snapshot(res);
          w.RawValue(snapshot.data(), snapshot.size(), rapidjson::kObjectType);
          w.EndObject();
          flow_steps->save_entry(io_step, files, std::string_view{sb.GetString(), sb.GetSize()});
        }
        flow_steps->stop_after("pass.abc");  // --until pass.abc (or earlier, after the compile/color stops)
      }
      // A checkpoint opens its own category when its result is restored. Opening one here as well would
      // leave a duplicate in the trace, even though the restore replaces the result rows.
      if (!placed_resume && !place_resume) {
        livehd::placement::flow_trace::enter("fp_plan");
      }
      std::unique_ptr<livehd::placement::Io_timing_flow> io_flow;
      std::string native_io_report;
      if (io_store && !placed_resume) {
        const auto io_log = next_log_path(opts, "fp_plan.boundary_resynth");
        std::optional<Phase_timer> phase;
        if (!place_resume) {
          phase.emplace(res, "fp_plan.boundary_resynth");
        }
        Stdout_to_log redirect(io_log);
        io_flow = std::make_unique<livehd::placement::Io_timing_flow>(*found, place_options, io_store, io_mapper_options, evaluate, io_resynth_percent);
        if (place_resume) {  // the flow as the entry of fp_plan.frame saw it, instead of its pre-placement check
          const auto loaded = flow_steps->load_entry("fp_plan.frame");
          const auto state = livehd::file_utils::read_file((loaded.dir / "io_flow.bin").string());
          if (!state) {
            throw Lhd_error{"checkpoint", "the fp_plan.frame entry has no IO flow state", loaded.dir.string()};
          }
          livehd::placement::checkpoint::restore_io_flow(*io_flow, *state);
        } else if (!place_options.mutation_policy().no_resynthesis) {
          (void)io_flow->before_placement();
        }
        color_history = [&io_flow](uint32_t region) { return io_flow->target_history(region); };
        place_options.after_stage = [&, io_log](auto stage, const auto& state) {
          Phase_timer io_phase(res, livehd::placement::flow_trace::name("boundary_resynth"));
          Stdout_to_log io_redirect(io_log);
          return !place_options.mutation_policy().no_resynthesis && io_flow->after_stage(stage, state);
        };
      }
      // `synth.place.unknown_const=zero` is a refinement of a don't-care, so say how many bits it touched.
      const auto note_unknown_tied = [](const livehd::placement::Result& r) {
        if (r.unknown_const_tied > 0) {
          livehd::diag::warn("synth", "unknown-const-tied-low", "unsupported")
              .msg("{} physical net bit(s) driven by an unknown (X) constant were tied low (synth.place.unknown_const=zero)", r.unknown_const_tied)
              .hint("the RTL assigns 'x on a path that reaches mapped logic; any value is a legal refinement")
              .emit();
        }
      };
      place_options.optimization_pending = !macro_plan_only && (run_resize || run_timing_place || run_resynth || build_pcrs_clock || place_options.buffers_after_gr);
      place_options.persist_parasitics = !place_options.optimization_pending;
      // Both early repair and the GR buffer planner rebuild buffering. Bypass synthesis buffers before either flow:
      // a mapping-time fanout tree groups loads before any position exists, so its buffers' loads end up scattered
      // and global placement cannot untangle them. Timing placement and resynthesis alone retain synthesis buffers.
      // So does a design whose synthesis chose them by timing, unless buffer_cleanup=true: most of them take the loads that can
      // wait off a gate on a slow path, on nets within every limit. Nothing later would put those back.
      const auto buffer_cleanup = synth_set(opts, "place.buffer_cleanup", "auto");
      if (buffer_cleanup != "auto" && buffer_cleanup != "true" && buffer_cleanup != "false") {
        throw Lhd_error{"usage", "invalid synth.place.buffer_cleanup: " + buffer_cleanup, "expected auto, true or false"};
      }
      const bool run_buffer_cleanup
          = buffer_cleanup == "auto" ? (run_resize || place_options.plan_global_buffers) && prepare_final_input : buffer_cleanup == "true";
      place_options.keep_timed_buffers = buffer_cleanup == "auto";
      std::unique_ptr<hhds::GraphLibrary> seed_library;
      std::vector<std::unique_ptr<hhds::GraphLibrary>> prepared_libraries;
      bool prepared_before = false;
      const auto prepare_input = [&]() {
        if (!place_options.full || !run_buffer_cleanup || place_options.mutation_policy().no_buffer_edits) {
          return *found;
        }
        Phase_timer phase(res, "fp_plan.buffer_cleanup");
        auto library = std::make_unique<hhds::GraphLibrary>();
        const auto cleaned = livehd::placement::remove_synthesis_buffers(**found, *library, place_options);
        fs::create_directories(place_options.output_dir);
        const auto mode = prepared_before ? std::ios::app : std::ios::trunc;
        std::ofstream(place_options.output_dir + "/buffer_cleanup.jsonl", mode) << std::format(
            "{{\"removed\":{},\"kept\":{},\"boundary\":{},\"protected\":{},\"unsupported\":{},\"inverter_pairs\":{},\"virtual_trees\":{},"
            "\"clock_gates\":{}}}\n",
            cleaned.removed, cleaned.kept, cleaned.boundary, cleaned.protected_cells, cleaned.unsupported, cleaned.inverter_pairs, cleaned.virtual_trees.size(),
            cleaned.clock_gates);
        if (place_options.virtual_buffers && place_options.virtual_buffer_fanout) {
          place_options.virtual_buffer_trees
              = std::make_shared<const std::map<std::string, livehd::placement::Options::Virtual_buffer>>(std::move(cleaned.virtual_trees));
          // Until the expansion realizes them, the fast timer times each overloaded virtual root as the balanced
          // tree it will become instead of a direct drive of every load (which made post-synthesis timing and the
          // placement weights seeded from it far too pessimistic).
          if (fast_ranker && !place_options.virtual_buffer_trees->empty() && livehd::debug::env<"LHD_NO_VIRTUAL_TREE_TIMING">() == nullptr) {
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
      if (flow_steps) {
        flow_steps->stop_after("fp_plan.boundary_resynth");  // --until: place/io_resynth.json is written
      }
      auto placement_input = placed_resume || place_resume ? decltype(prepare_input()){} : prepare_input();
      if (flow_steps) {
        flow_steps->stop_after("fp_plan.buffer_cleanup");  // --until: place/buffer_cleanup.jsonl is written
      }
      if (run_timing_place && (place_options.fp_timing_interval > 0 || place_options.macro_timing_interval > 0)) {
        place_options.fp_evaluate = evaluate;
        place_options.gp_rank = rank;
        if (timing_engine == "fast") {
          // GP checkpoints rank from numeric wire trees: no RC strings are built for them.
          place_options.gp_rank_trees = [&](const livehd::placement::Trees_view& state) {
            if (gui_session) {
              gui_session->solver_timing_call(false);
            }
            Phase_timer phase(res, "timing.rank");
            Stdout_to_log redirect(timing_log);
            ensure_fast_ranker();
            return livehd::placement::prects_data_timing(
                fast_ranker->rank_trees(state.graph, state.trees, state.skeleton, timing_controls(state.controls).timing_cuts),
                timing_controls(state.controls));
          };
        }
        // GP consumes criticality only. Physical resizing runs after legal GP.
        place_options.fp_resize = false;
      }
      if (isolated && !sdc.empty() && truthy(synth_set(opts, "timing", "true")) && !place_options.unresolved_def_nets) {
        place_options.gp_rank = rank;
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
        auto measure = [&, journal = place_options.gui_journal, timer = std::shared_ptr<livehd::opentimer::Physical_session>{},
                        fast = std::shared_ptr<livehd::timing::fast::Physical_ranker>{}](const livehd::placement::Ranking_view& state, bool full) mutable {
          Stdout_to_log redirect(timing_log);
          const auto& cuts = timing_controls(state.controls).timing_cuts;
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
        place_options.gui_rank = [measure](const auto& state) mutable { return measure(state, false); };
      }
      if (io_flow && !place_options.macro_legalize_cells && !place_options.fp_evaluate) {
        // Resynthesis still needs one selected GP measurement when periodic
        // placement timing is disabled. It replaces the post-macro STA call.
        place_options.fp_evaluate = evaluate;
        place_options.gp_rank = rank;
        place_options.macro_timing_interval = 0;
      }
      std::shared_ptr<livehd::physical::Parasitics> seed_rc;  // the net order the fp_plan.frame entry stores its maps in
      if (run_timing_place && prepare_final_input && !placed_resume && !place_resume) {
        seed_library = std::make_unique<hhds::GraphLibrary>();
        auto seed_options = place_options;
        seed_options.timing_seed = true;
        seed_options.macro_magnet.enabled = false;
        seed_options.cache_dir.clear();
        seed_options.output_dir += "/post_synth";
        Phase_timer phase(res, "fp_plan.net_weights");
        // Like fp_plan.frame below: DREAMPlace prints to stdout, which is reserved
        // for the result protocol, and a refusal is a placement failure.
        const auto seed_log = next_log_path(opts, "fp_plan.net_weights");
        phase_step = "fp_plan.net_weights";
        phase_log = seed_log;
        set_crash_context(phase_step, phase_log);
        livehd::placement::Result seed;
        for (unsigned too_dense = 0;; ++too_dense) {
          try {
            Stdout_to_log redirect(seed_log);
            seed = livehd::placement::place(*placement_input, *seed_library, seed_options);
            break;
          } catch (const std::exception& e) {
            if (!density_failure(e, seed_options) || too_dense >= seed_options.area_restarts) {
              fail_physical(opts, {"unsupported", std::string("timing seed placement failed: ") + e.what(), "see " + seed_log});
            }
            if (seed_options.area_search) {  // the driver's search takes the failed point
              throw livehd::placement::Placement_area_restart(seed_options.utilization * seed_options.area_step,
                                                              seed_options.utilization * seed_options.area_step + .05);
            }
            // too dense for the core: the seed and the placement after it run at a lower utilization
            seed_options.utilization *= seed_options.area_step;
            seed_options.density = std::min(seed_options.density, seed_options.utilization + .05);
            place_options.utilization = seed_options.utilization;
            place_options.density = seed_options.density;
            seed_library = std::make_unique<hhds::GraphLibrary>();
            std::fprintf(stderr, "lhd synth: the timing seed placement cannot legalize; utilization %.3f density %.3f\n", seed_options.utilization,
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
        seed_rc = seed.parasitics;
        prepared_libraries.clear();
        auto timing = [&] {
          const auto controls = livehd::placement::prects_networks(timing_tech, seed.floorplan, seed.prects);
          return rank({seed.graph, seed.parasitics, controls});
        }();
        const auto controls = livehd::placement::prects_networks(place_options.technology().lef, seed.floorplan, seed.prects, timing);
        const auto data_timing = livehd::placement::prects_data_timing(std::move(timing), controls);
        place_options.net_weights
            = livehd::placement::timing_weights(*seed.parasitics, data_timing, place_options.timing_min_weight, place_options.timing_max_weight,
                                                place_options.timing_margin, place_options.timing_exponent);
        if (place_options.net_weights.empty()) {
          throw Lhd_error{"unsupported", "post-synthesis timing has no constrained data nets for placement weighting", "check synth.sdc"};
        }
        if (place_options.timing_pull > 0) {
          place_options.reader_pulls = livehd::placement::critical_readers(*seed.parasitics, data_timing, place_options.timing_exponent);
        }
        res.recipe_steps.emplace_back("fp_plan.net_weights");
      }
      // The placed graph is flat. A restart also needs the mapped hierarchy
      // to attribute placed cells and boundary pins to the winning cover.
      const auto save_mapped_entry = [&](const fs::path& edir, std::vector<lhd::steps::File_entry>& files) {
        mapped_top->get_io()->get_library()->save((edir / "net").string());
        if (const auto io_net = flow_steps->entry_dir("fp_plan.boundary_resynth") / "net";
            fs::is_directory(io_net)
            && lhd::steps::hex(lhd::steps::hash_path(edir / "net"))
                   == livehd::file_utils::read_file((io_net.parent_path() / "net.hhds_hash").string()).value_or("")) {
          std::error_code ec;  // unchanged since fp_plan.boundary_resynth: a reference to that entry's copy
          fs::remove_all(edir / "net", ec);
          std::ofstream((edir / "net.path").string()) << fs::absolute(io_net).string();
          files.push_back({"net.path", false});
          files.push_back({fs::absolute(io_net), true});
        } else {
          files.push_back({"net", false});
        }
      };
      // The entry of fp_plan.frame (lhd/flow_steps.hpp): the graph global placement starts from (the timing seed's flattened
      // copy, or the cleaned netlist), the mapped netlist the IO flow remaps, the IO flow and store, the placement cache,
      // and the options the steps before set: the seed's net weights and the virtual buffer trees (dense, in the order of
      // the seed's RC nets, stored exactly), the core of the attempt and the evaluation count.
      if (flow_steps && !macro_plan_only && place_options.chunk_manifest.empty() && !placed_resume) {
        constexpr auto place_step = "fp_plan.frame";
        if (place_resume) {
          const auto loaded = flow_steps->load_entry(place_step);
          rapidjson::Document s;
          s.Parse<rapidjson::kParseFullPrecisionFlag>(loaded.state.c_str());
          if (s.HasParseError() || !s.IsObject()) {
            throw Lhd_error{"checkpoint", "unreadable entry state of fp_plan.frame", (loaded.dir / "state.json").string()};
          }
          if (!std::string_view(s["io_flow_issue"].GetString()).empty()) {
            throw Lhd_error{"checkpoint", std::format("the fp_plan.frame entry cannot restart: {}", s["io_flow_issue"].GetString()),
                            "restart at fp_plan.boundary_resynth"};
          }
          if (s["io_flow"].GetBool() != (io_flow != nullptr)) {
            throw Lhd_error{"checkpoint", "the fp_plan.frame entry and this run disagree on IO resynthesis", "rerun the flow"};
          }
          if (io_store) {
            io_store->restore(livehd::file_utils::read_file((loaded.dir / "io_store.json").string()).value_or(""));
          }
          seed_library = std::make_unique<hhds::GraphLibrary>();
          seed_library->load((loaded.dir / "input").string());
          const auto io = seed_library->find_io(s["input_top"].GetString());
          if (!io || !io->get_graph()) {
            throw Lhd_error{"checkpoint", "the fp_plan.frame entry graph has no top", (loaded.dir / "input").string()};
          }
          placement_input = io->get_graph();
          if (const auto rc = loaded.dir / "seed_rc.json"; fs::is_regular_file(rc)) {
            seed_rc = std::make_shared<livehd::physical::Parasitics>(
                livehd::physical::deserialize_parasitics_exact(livehd::file_utils::read_file(rc.string()).value_or("")));
          }
          place_options.net_weights = steps_read_weights(loaded.dir, "option_weights", seed_rc.get());
          place_options.reader_pulls = steps_read_pulls(loaded.dir);
          place_options.virtual_buffer_trees.reset();
          if (!s["virtual_trees"].IsNull()) {
            place_options.virtual_buffer_trees = std::make_shared<const Steps_virtual_trees>(steps_read_trees(loaded.dir, seed_rc.get()));
          }
          if (s["virtual_roots"].GetBool() && fast_ranker) {  // as prepare_input left the timer
            auto roots = std::make_shared<std::map<std::string, livehd::timing::fast::Physical_ranker::Virtual_root>>();
            for (const auto& [label, tree] : *place_options.virtual_buffer_trees) {
              roots->emplace(label, livehd::timing::fast::Physical_ranker::Virtual_root{tree.master, place_options.virtual_buffer_fanout});
            }
            fast_ranker->set_virtual_roots(std::move(roots));
          }
          place_options.utilization = s["utilization"].GetDouble();
          place_options.density = s["density"].GetDouble();
          restore_learn_identity(s);
          steps_read_growth(s, place_options);
          if (s.HasMember("pcrs_depth") && place_options.pcrs_depth) {
            const auto& d = s["pcrs_depth"];
            *place_options.pcrs_depth = {};
            place_options.pcrs_depth->max_depth = d["max_depth"].GetUint();
            place_options.pcrs_depth->clustered = d["clustered"].GetBool();
            for (const auto& kv : d["domains"].GetArray()) {
              place_options.pcrs_depth->set(kv[0].GetString(), kv[1].GetUint());
            }
          }
          steps_restore_place_cache(place_options.cache_dir, root, loaded.dir);
          steps_evaluations = s["evaluations"].GetInt64() - (int64_t(detailed_count()) - steps_evaluations);
          steps_restore_result(res, s["result"]);
          if (loaded.binary_differs) {
            res.recipe_steps.emplace_back("steps: the fp_plan.frame entry was written by another binary");
          }
          res.recipe_steps.emplace_back("steps: restarted at fp_plan.frame from " + loaded.dir.string());
        } else if (!flow_steps->before_from(place_step)) {
          const auto edir = flow_steps->entry_dir(place_step);
          std::error_code ec;
          fs::remove_all(edir, ec);
          fs::create_directories(edir, ec);
          std::vector<lhd::steps::File_entry> files{
              {"input", false}
          };
          placement_input->get_io()->get_library()->save((edir / "input").string());
          save_mapped_entry(edir, files);
          {
            rapidjson::StringBuffer mb;
            rapidjson::Writer<rapidjson::StringBuffer> mw(mb);
            mw.StartObject();
            for (const auto& [k, v] : io_mapper_options) {
              mw.Key(k.c_str());
              mw.String(v.c_str());
            }
            mw.EndObject();
            std::ofstream((edir / "mapper_options.json").string()) << std::string_view(mb.GetString(), mb.GetSize());
            files.push_back({"mapper_options.json", false});
          }
          std::string io_flow_issue;
          if (io_flow) {
            try {
              const auto bytes = livehd::placement::checkpoint::io_flow_state(*io_flow);
              if (const auto error = livehd::file_utils::write_file_atomic((edir / "io_flow.bin").string(), bytes); error) {
                throw std::runtime_error(error.message());
              }
              files.push_back({"io_flow.bin", false});
            } catch (const std::exception& e) {
              io_flow_issue = e.what();
            }
          }
          if (io_store) {
            std::ofstream((edir / "io_store.json").string()) << io_store->snapshot();
            files.push_back({"io_store.json", false});
          }
          if (seed_rc) {
            std::ofstream((edir / "seed_rc.json").string()) << livehd::physical::serialize_parasitics(*seed_rc);
            files.push_back({"seed_rc.json", false});
          }
          steps_save_place_cache(place_options.cache_dir, root, edir, files);
          rapidjson::StringBuffer sb;
          rapidjson::Writer<rapidjson::StringBuffer> w(sb);
          w.StartObject();
          w.Key("input_top");
          w.String(std::string(placement_input->get_name()).c_str());
          w.Key("io_flow");
          w.Bool(io_flow != nullptr);
          w.Key("io_flow_issue");
          w.String(io_flow_issue.c_str());
          w.Key("weight_leftovers");
          w.Uint64(steps_write_weights(edir, "option_weights", place_options.net_weights, seed_rc.get(), files));
          steps_write_weights(edir, "option_pulls", place_options.reader_pulls, nullptr, files);
          w.Key("virtual_trees");
          if (place_options.virtual_buffer_trees) {
            w.Uint64(steps_write_trees(edir, *place_options.virtual_buffer_trees, seed_rc.get(), files));
          } else {
            w.Null();
          }
          w.Key("virtual_roots");
          w.Bool(fast_ranker && place_options.virtual_buffer_trees && !place_options.virtual_buffer_trees->empty()
                 && livehd::debug::env<"LHD_NO_VIRTUAL_TREE_TIMING">() == nullptr);
          w.Key("utilization");
          w.Double(place_options.utilization);
          w.Key("density");
          w.Double(place_options.density);
          w.Key("learn_identity");
          w.String(learn_identity().c_str());
          w.Key("evaluations");
          w.Int64(int64_t(detailed_count()));
          steps_write_growth(w, place_options);
          if (place_options.pcrs_depth) {  // the reset-tree depths the timing seed's pass.pcrs set (shared by the placements)
            const auto& d = *place_options.pcrs_depth;
            w.Key("pcrs_depth");
            w.StartObject();
            w.Key("max_depth");
            w.Uint(d.max_depth);
            w.Key("clustered");
            w.Bool(d.clustered);
            w.Key("domains");
            w.StartArray();
            for (const auto& [domain, depth] : d.all()) {
              w.StartArray();
              w.String(domain.c_str());
              w.Uint(depth);
              w.EndArray();
            }
            w.EndArray();
            w.EndObject();
          }
          w.Key("result");
          const auto snapshot = steps_result_snapshot(res);
          w.RawValue(snapshot.data(), snapshot.size(), rapidjson::kObjectType);
          w.EndObject();
          flow_steps->save_entry(place_step, files, std::string_view{sb.GetString(), sb.GetSize()});
        }
      }
      if (flow_steps) {
        flow_steps->stop_after("fp_plan.net_weights");  // --until: place/post_synth/ and the fp_plan.frame entry are written
      }
      const auto log = next_log_path(opts, "fp_plan.frame");
      phase_step = "fp_plan.frame";
      phase_log = log;
      set_crash_context(phase_step, phase_log);
      livehd::placement::Result placed;
      std::vector<Wire_ledger_row> wire_ledger;  // A3: HPWL after each placement stage (statistics only)
      livehd::timing::fast::Wire_check wire_check;  // the estimate of synthesis against the first placement
      livehd::Reset_loads urgent_resets;            // the loads that the sizing took out of the full reset branches
      const auto note_wire
          = [&](std::string stage) { wire_ledger.push_back(wire_ledger_row(std::move(stage), place_options.technology().lef, placed.floorplan)); };
      // The entry of final_plan.clock_tree (lhd/flow_steps.hpp): the placed state after final_plan.optimize. The graph is
      // the flow's own library (hhds save), the frame its DEF, the RC the exact serialization the flow persists; the pin
      // locations follow from the frame (stored only if that ever disagreed), the role tables are small metadata.
      // What every placed entry (150-180) carries beyond the graph, frame and RC (lhd/flow_steps.hpp): the Result fields the
      // later steps read (net weights dense by RC net, the GP density weight), the placement options fp_plan.frame and its
      // seed set (the seed's net weights, the virtual buffer trees), the mapped netlist the IO flow remaps and an area
      // retry cleans again (the recorded run replaces synth/net later), and the detailed evaluations so far (the shared
      // trial budget). A restart at 150 or 160 recomputes the prior timing the step takes (one evaluation, deterministic).
      const auto vb_entry = "final_plan.virtual_buffers";
      const auto opt_entry = "final_plan.optimize";
      const auto write_entry_extra = [&](rapidjson::Writer<rapidjson::StringBuffer>& w, const livehd::placement::Result& state, const fs::path& edir,
                                         std::vector<lhd::steps::File_entry>& files) {
        const auto* rc = state.parasitics.get();
        save_mapped_entry(edir, files);
        {
          rapidjson::StringBuffer mb;
          rapidjson::Writer<rapidjson::StringBuffer> mw(mb);
          mw.StartObject();
          for (const auto& [k, v] : io_mapper_options) {
            mw.Key(k.c_str());
            mw.String(v.c_str());
          }
          mw.EndObject();
          std::ofstream((edir / "mapper_options.json").string()) << std::string_view(mb.GetString(), mb.GetSize());
          files.push_back({"mapper_options.json", false});
        }
        steps_save_place_cache(place_options.cache_dir, root, edir, files);
        w.Key("extra");
        w.StartObject();
        w.Key("evaluations");
        w.Int64(int64_t(detailed_count()));
        w.Key("prior_digest");
        timed_placement.timing ? w.String(steps_timing_digest(*timed_placement.timing).c_str()) : w.Null();
        steps_write_growth(w, place_options);
        w.Key("pcrs_stats");
        if (state.pcrs_stats) {
          steps_write_pcrs(w, *state.pcrs_stats, state.floorplan);
        } else {
          w.Null();
        }
        w.Key("gp_density_weight");
        state.gp_density_weight ? w.Double(*state.gp_density_weight) : w.Null();
        w.Key("fp_auto");
        w.String(state.fp_auto.c_str());
        w.Key("fp_counts");
        w.StartArray();
        w.Uint(state.fp_resized_cells);
        w.Uint(state.fp_repair_edits);
        w.Uint64(state.unknown_const_tied);
        w.EndArray();
        w.Key("fp_buffer_origins");
        w.StartArray();
        for (const auto& [a, b] : state.fp_buffer_origins) {
          w.String(a.c_str());
          w.String(b.c_str());
        }
        w.EndArray();
        w.Key("preroute_design");
        w.Bool(state.preroute_design != nullptr);
        w.Key("weight_leftovers");
        w.Uint64(steps_write_weights(edir, "net_weights", state.net_weights, rc, files));
        w.Key("option_weight_leftovers");
        w.Uint64(steps_write_weights(edir, "option_weights", place_options.net_weights, rc, files));
        steps_write_weights(edir, "option_pulls", place_options.reader_pulls, nullptr, files);
        w.Key("virtual_trees");
        if (place_options.virtual_buffer_trees) {
          w.Uint64(steps_write_trees(edir, *place_options.virtual_buffer_trees, rc, files));  // leftovers
        } else {
          w.Null();
        }
        w.EndObject();
      };
      const auto read_entry_extra = [&](const rapidjson::Value& s, livehd::placement::Result& state, const fs::path& dir, std::string_view step) {
        if (!s.HasMember("extra")) {  // an entry of an older binary
          return;
        }
        const auto& x = s["extra"];
        const auto* rc = state.parasitics.get();
        steps_restore_place_cache(place_options.cache_dir, root, dir);
        if (x["preroute_design"].GetBool()) {
          throw Lhd_error{"checkpoint", std::format("the {} entry holds a preroute design, which is not checkpointed", step), "rerun the flow"};
        }
        state.gp_density_weight = x["gp_density_weight"].IsNumber() ? std::optional<double>(x["gp_density_weight"].GetDouble()) : std::nullopt;
        state.fp_auto = x["fp_auto"].GetString();
        state.fp_resized_cells = x["fp_counts"][0].GetUint();
        state.fp_repair_edits = x["fp_counts"][1].GetUint();
        state.unknown_const_tied = x["fp_counts"][2].GetUint64();
        state.fp_buffer_origins.clear();
        const auto& origins = x["fp_buffer_origins"].GetArray();
        for (rapidjson::SizeType i = 0; i + 1 < origins.Size(); i += 2) {
          state.fp_buffer_origins.emplace(origins[i].GetString(), origins[i + 1].GetString());
        }
        state.net_weights = steps_read_weights(dir, "net_weights", rc);
        place_options.net_weights = steps_read_weights(dir, "option_weights", rc);
        place_options.reader_pulls = steps_read_pulls(dir);
        steps_read_growth(x, place_options);
        if (x.HasMember("pcrs_stats") && !x["pcrs_stats"].IsNull()) {
          state.pcrs_stats = steps_read_pcrs(x["pcrs_stats"], state.floorplan);
        }
        if (!x["virtual_trees"].IsNull()) {
          place_options.virtual_buffer_trees = std::make_shared<const Steps_virtual_trees>(steps_read_trees(dir, rc));
        }
        const bool before_expansion = step == vb_entry;
        if ((before_expansion || place_options.preparing_buffers()) && fast_ranker && place_options.virtual_buffer_trees
            && !place_options.virtual_buffer_trees->empty()
            && livehd::debug::env<"LHD_NO_VIRTUAL_TREE_TIMING">() == nullptr) {  // as prepare_input left the timer
          auto roots = std::make_shared<std::map<std::string, livehd::timing::fast::Physical_ranker::Virtual_root>>();
          for (const auto& [label, tree] : *place_options.virtual_buffer_trees) {
            roots->emplace(label, livehd::timing::fast::Physical_ranker::Virtual_root{tree.master, place_options.virtual_buffer_fanout});
          }
          fast_ranker->set_virtual_roots(std::move(roots));
        }
        if ((before_expansion || step == opt_entry) && s["prior_timing"].GetBool()) {
          timed_placement.timing = evaluate(state);
          if (x.HasMember("prior_digest") && x["prior_digest"].IsString() && steps_timing_digest(*timed_placement.timing) != x["prior_digest"].GetString()) {
            std::fprintf(stderr, "lhd synth: steps: the prior timing recomputed at %s differs from the recorded one\n", std::string(step).c_str());
            res.recipe_steps.emplace_back(std::format("steps: inexact restart: the prior timing recomputed at {} differs", step));
          }
        }
        steps_evaluations = x["evaluations"].GetInt64() - (int64_t(detailed_count()) - steps_evaluations);
      };
      const auto clock_entry = "final_plan.clock_tree";
      // The entry of global_router is the same state after the final clock tree, plus the clock handoff. Both
      // carry what lives only in memory between the steps: the retained placement session (its GpState is what the
      // gate's round-0 re-GP continues), the IO-resynthesis flow and store, the area-retry carry and the reports the
      // later steps append to (pass/place/placed_checkpoint.hpp).
      const auto legal_entry = "global_router";
      // the native ranker's counters at the entry: the restarted flow's report continues them
      livehd::timing::fast::Physical_ranker::Statistics placed_ranker_base{};
      const auto save_clock_entry = [&](const livehd::placement::Result& state, const char* step, bool prior_timing) {
        namespace st = lhd::steps;
        const auto edir = flow_steps->entry_dir(step);
        const auto start = std::chrono::steady_clock::now();
        std::error_code ec;
        fs::remove_all(edir, ec);
        fs::create_directories(edir, ec);
        std::vector<st::File_entry> files{
            {    "graph", false},
            {"frame.def", false}
        };
        state.graph->get_io()->get_library()->save((edir / "graph").string());
        if (livehd::debug::env<"LHD_STEPS_DEBUG">()) {  // R1: does the saved graph iterate as the live one?
          const auto signature = [](hhds::Graph& g) {
            std::string s;
            for (auto node : g.body().nodes()) {
              s += std::string(node.get_name()) + "#" + std::to_string(static_cast<uint64_t>(node.get_debug_nid())) + "|";
              for (auto out : node.out_pins_snapshot()) {
                s += "p" + std::to_string(static_cast<uint64_t>(out.get_debug_pid())) + ":";
                for (const auto& e : out.out_edges()) {
                  s += std::string(e.sink.get_master_node().get_name()) + "." + std::to_string(static_cast<uint64_t>(e.sink.get_debug_pid())) + ",";
                }
              }
              s += "\n";
            }
            return s;
          };
          hhds::GraphLibrary check;
          check.load((edir / "graph").string());
          const auto a = signature(*state.graph), b = signature(*check.find_io(top)->get_graph());
          size_t i = 0;
          while (i < a.size() && i < b.size() && a[i] == b[i]) {
            ++i;
          }
          std::fprintf(stderr, "steps: R1 graph order %s (%zu/%zu bytes; first difference at %zu: '%s' vs '%s')\n", a == b ? "same" : "DIFFERS", a.size(),
                       b.size(), i, a.substr(i > 40 ? i - 40 : 0, 120).c_str(), b.substr(i > 40 ? i - 40 : 0, 120).c_str());
        }
        livehd::physical::write_def(state.floorplan, (edir / "frame.def").string());
        std::string frame_exact = "true";
        try {
          livehd::physical::verify_def_roundtrip(state.floorplan, livehd::physical::read_def((edir / "frame.def").string()));
        } catch (const std::exception& e) {
          frame_exact = e.what();
        }
        if (state.parasitics) {
          std::ofstream((edir / "rc.json").string()) << livehd::physical::serialize_parasitics(*state.parasitics);
          files.push_back({"rc.json", false});
        }
        const bool pins_follow = steps_pin_locations(state.floorplan, place_options.technology().lef) == state.pin_locations;
        if (!pins_follow) {  // a replica, written only because the frame did not reproduce it (reported in the state)
          std::ofstream out((edir / "pin_locations.tsv").string());
          for (const auto& [label, xy] : state.pin_locations) {
            out << std::format("{}\t{:.17g}\t{:.17g}\n", label, xy.first, xy.second);
          }
          files.push_back({"pin_locations.tsv", false});
        }
        if (!previous_clock_report.empty()) {
          fs::copy_file(previous_clock_report, edir / "previous_clock_report.json", fs::copy_options::overwrite_existing, ec);
          files.push_back({"previous_clock_report.json", false});
        }
        if (place_options.metadata) {
          std::ofstream((edir / "metadata.json").string()) << place_options.metadata->json();
          files.push_back({"metadata.json", false});
        }
        // the in-memory state the later steps continue (placed_checkpoint.hpp)
        const bool session = place_options.placement_session != nullptr;
        if (session) {
          livehd::placement::checkpoint::write_session(*place_options.placement_session, (edir / "session.bin").string());
          files.push_back({"session.bin", false});
        }
        std::string io_flow_issue;
        if (io_flow) {
          try {
            const auto bytes = livehd::placement::checkpoint::io_flow_state(*io_flow);
            if (const auto error = livehd::file_utils::write_file_atomic((edir / "io_flow.bin").string(), bytes); error) {
              throw std::runtime_error(error.message());
            }
            files.push_back({"io_flow.bin", false});
          } catch (const std::exception& e) {
            io_flow_issue = e.what();
          }
        }
        if (io_store) {
          std::ofstream((edir / "io_store.json").string()) << io_store->snapshot();
          files.push_back({"io_store.json", false});
        }
        const bool legal = std::string_view(step) == legal_entry;
        if (legal && physical_clock_ready) {  // the clock handoff of final_plan.clock_tree
          fs::copy_file(clock_sdc_path, edir / "pcrs_clock.sdc", fs::copy_options::overwrite_existing, ec);
          files.push_back({"pcrs_clock.sdc", false});
        }
        if (legal && fs::is_regular_file(fs::path(place_options.output_dir) / "pcrs_clock.json")) {
          fs::copy_file(fs::path(place_options.output_dir) / "pcrs_clock.json", edir / "pcrs_clock.json", fs::copy_options::overwrite_existing, ec);
          files.push_back({"pcrs_clock.json", false});
        }
        rapidjson::StringBuffer sb;
        rapidjson::Writer<rapidjson::StringBuffer> w(sb);
        w.StartObject();
        w.Key("session");
        w.Bool(session);
        w.Key("io_flow");
        w.Bool(io_flow && io_flow_issue.empty());
        w.Key("io_flow_issue");
        w.String(io_flow_issue.c_str());
        w.Key("io_store");
        w.Bool(io_store != nullptr);
        {
          auto rs = fast_ranker ? fast_ranker->statistics() : livehd::timing::fast::Physical_ranker::Statistics{};
          w.Key("ranker");
          w.StartArray();
          w.Uint64(rs.binds + placed_ranker_base.binds);
          w.Uint64(rs.ranks + placed_ranker_base.ranks);
          w.Uint64(rs.evaluations + placed_ranker_base.evaluations);
          w.EndArray();
        }
        // the timing the final legalization takes as its prior when no physical clock replaced it (not checkpointed)
        w.Key("prior_timing");
        w.Bool(prior_timing);
        w.Key("area");  // the core the attempt placed on (area retries inside fp_plan.frame and of the whole command)
        w.StartObject();
        w.Key("utilization");
        w.Double(place_options.utilization);
        w.Key("density");
        w.Double(place_options.density);
        if (place_options.channel_refine && place_options.cell_halo) {
          w.Key("macro_halos");
          w.StartObject();
          for (const auto& [name, margin] : place_options.legroute_options.macro_halos) {
            w.Key(name.c_str());
            w.StartArray();
            for (auto side : {margin.left, margin.bottom, margin.right, margin.top}) {
              w.Int64(side);
            }
            w.EndArray();
          }
          w.EndObject();
          w.Key("channel_halo");
          w.StartArray();
          w.Double(place_options.cell_halo->first);
          w.Double(place_options.cell_halo->second);
          w.EndArray();
        }
        w.Key("placement_area_resume");
        w.Bool(place_options.placement_area_resume);
        w.Key("legroute_area_restarts_used");
        w.Uint(place_options.legroute_area_restarts_used);
        w.Key("mesh_variant");
        w.Uint(place_options.mesh_variant);
        w.Key("region_max_cells");
        w.Uint(place_options.region.max_cells);
        w.Key("cache_dir");
        w.String(place_options.cache_dir.c_str());
        w.EndObject();
        if (place_options.growth_budget) {
          const auto& g = *place_options.growth_budget;
          w.Key("growth");
          w.StartArray();
          w.Double(g.fraction);
          w.Bool(g.electrical);
          w.Uint64(g.rejected);
          w.Double(g.tree_master_um2);
          w.EndArray();
        }
        if (place_options.pcrs_depth) {
          const auto& d = *place_options.pcrs_depth;
          w.Key("pcrs_depth");
          w.StartObject();
          w.Key("max_depth");
          w.Uint(d.max_depth);
          w.Key("clustered");
          w.Bool(d.clustered);
          w.Key("domains");
          w.StartArray();
          for (const auto& [domain, depth] : d.all()) {
            w.StartArray();
            w.String(domain.c_str());
            w.Uint(depth);
            w.EndArray();
          }
          w.EndArray();
          w.EndObject();
        }
        if (place_options.clock_net_drivers) {
          w.Key("clock_net_drivers");
          w.StartArray();
          for (const auto& [instance, pin] : *place_options.clock_net_drivers) {
            w.String(instance.c_str());
            w.String(pin.c_str());
          }
          w.EndArray();
        }
        w.Key("color_serial");
        w.Uint(color_serial);
        w.Key("color_area_done");
        w.StartArray();
        for (const auto& c : color_area_done) {
          w.String(c.c_str());
        }
        w.EndArray();
        w.Key("repair_loop_report");
        w.String(repair_loop_report.c_str());
        w.Key("sizing_report");
        w.String(sizing_report.c_str());
        w.Key("wire_ledger");
        w.StartArray();
        for (const auto& row : wire_ledger) {
          w.StartArray();
          w.String(row.stage.c_str());
          for (const double v : {row.hpwl_um, row.clock_hpwl_um, row.cell_area_um2, row.macro_area_um2, row.flute_um, row.clock_flute_um}) {
            w.Double(v);
          }
          for (const size_t v : {row.nets, row.clock_nets, row.pins, row.cells, row.macros, row.flute_failures}) {
            w.Uint64(v);
          }
          w.EndArray();
        }
        w.EndArray();
        write_entry_extra(w, state, edir, files);
        w.Key("frame_exact");
        w.String(frame_exact.c_str());
        w.Key("pins_follow_frame");
        w.Bool(pins_follow);
        w.Key("physical_clock_ready");
        w.Bool(physical_clock_ready);
        w.Key("qor");
        w.String(state.qor.c_str());
        w.Key("cells_legal");
        w.Bool(state.cells_legal);
        w.Key("boundary_refined");
        w.Bool(state.boundary_refined);
        w.Key("accepted_chunk_plan");
        state.accepted_chunk_plan ? w.String(state.accepted_chunk_plan->c_str()) : w.Null();
        w.Key("hold_pin_access");
        w.Bool(state.hold_pin_access != nullptr);
        w.Key("prects");
        steps_write_prects(w, state.prects);
        w.Key("result");
        const auto snapshot = steps_result_snapshot(res);
        w.RawValue(snapshot.data(), snapshot.size(), rapidjson::kObjectType);
        w.EndObject();
        flow_steps->save_entry(step, files, std::string_view{sb.GetString(), sb.GetSize()});
        std::fprintf(stderr,  // statistics only
                     "lhd synth: steps: entry of %s written in %.2f s (%s)\n", step,
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), edir.c_str());
      };
      bool entry_prior_timing = false;  // the entry's final legalization would have taken a prior timing
      bool entry_complete = true;       // a restart's entry holds the state the later steps continue
      const auto load_clock_entry = [&](livehd::placement::Result& state, const char* step) {
        const auto loaded = flow_steps->load_entry(step);
        rapidjson::Document s;
        s.Parse<rapidjson::kParseFullPrecisionFlag>(loaded.state.c_str());
        if (s.HasParseError() || !s.IsObject()) {
          throw Lhd_error{"checkpoint", "unreadable entry state of final_plan.clock_tree", (loaded.dir / "state.json").string()};
        }
        if (std::string_view(s["frame_exact"].GetString()) != "true" || s["hold_pin_access"].GetBool()) {
          throw Lhd_error{"checkpoint",
                          std::format("the final_plan.clock_tree entry cannot restart exactly: {}",
                                      s["hold_pin_access"].GetBool() ? "the SAT pin-access grid is not checkpointed" : s["frame_exact"].GetString()),
                          "rerun the flow"};
        }
        auto library = std::make_shared<hhds::GraphLibrary>();
        library->load((loaded.dir / "graph").string());
        const auto io = library->find_io(top);
        if (!io || !io->get_graph()) {
          throw Lhd_error{"checkpoint", "the final_plan.clock_tree entry graph has no top", (loaded.dir / "graph").string()};
        }
        state.fp_library = library;
        state.graph = io->get_graph();
        state.floorplan = livehd::physical::read_def((loaded.dir / "frame.def").string());
        if (const auto rc = loaded.dir / "rc.json"; fs::is_regular_file(rc)) {
          state.parasitics = std::make_shared<livehd::physical::Parasitics>(
              livehd::physical::deserialize_parasitics_exact(livehd::file_utils::read_file(rc.string()).value_or("")));
        }
        if (s["pins_follow_frame"].GetBool()) {
          state.pin_locations = steps_pin_locations(state.floorplan, place_options.technology().lef);
        } else {
          std::ifstream in((loaded.dir / "pin_locations.tsv").string());
          std::string label;
          double x = 0, y = 0;
          while (in >> label >> x >> y) {
            state.pin_locations[label] = {x, y};
          }
        }
        state.qor = s["qor"].GetString();
        state.cells_legal = s["cells_legal"].GetBool();
        state.boundary_refined = s["boundary_refined"].GetBool();
        if (s["accepted_chunk_plan"].IsString()) {
          state.accepted_chunk_plan = std::make_shared<const std::string>(s["accepted_chunk_plan"].GetString());
        }
        state.prects = steps_read_prects(s["prects"]);
        physical_clock_ready = s["physical_clock_ready"].GetBool();
        previous_clock_report.clear();
        if (const auto prev = loaded.dir / "previous_clock_report.json"; fs::is_regular_file(prev)) {
          previous_clock_report = prev;
        }
        if (const auto meta = loaded.dir / "metadata.json"; fs::is_regular_file(meta)) {
          place_options.metadata = std::make_shared<const livehd::metadata::Bundle>(livehd::metadata::Bundle::read(meta.string()));
        }
        // The in-memory state the later steps continue. --only final_plan.clock_tree needs none of it (an entry of an
        // older binary lacks it); a restart that continues past the clock does.
        const bool continues = !flow_steps->plan().only || std::string_view(step) == legal_entry;
        entry_complete = s.HasMember("session");
        if (continues && !s.HasMember("session")) {
          throw Lhd_error{"checkpoint", std::format("the {} entry has no placement session (written by an older binary)", step),
                          std::format("rerun the flow with --set lhd.steps=light, or use --only {}", clock_entry)};
        }
        if (s.HasMember("session")) {
          if (s["session"].GetBool() != (place_options.placement_session != nullptr)) {
            throw Lhd_error{"checkpoint", std::format("the {} entry and this run disagree on the placement session", step), "rerun the flow"};
          }
          if (s["session"].GetBool()) {
            livehd::placement::checkpoint::read_session(*place_options.placement_session, (loaded.dir / "session.bin").string());
          }
          if (continues && !std::string_view(s["io_flow_issue"].GetString()).empty()) {
            throw Lhd_error{"checkpoint", std::format("the {} entry cannot continue: {}", step, s["io_flow_issue"].GetString()),
                            std::format("use --only {}", clock_entry)};
          }
          if (s["io_store"].GetBool() != (io_store != nullptr)) {
            throw Lhd_error{"checkpoint", std::format("the {} entry and this run disagree on IO resynthesis", step), "rerun the flow"};
          }
          if (io_store) {  // the store as the step boundary saw it (the full run's later stages saved over it)
            io_store->restore(livehd::file_utils::read_file((loaded.dir / "io_store.json").string()).value_or(""));
          }
          if (s["io_flow"].GetBool()) {
            io_flow = std::make_unique<livehd::placement::Io_timing_flow>(*found, place_options, io_store, io_mapper_options, evaluate, io_resynth_percent);
            livehd::placement::checkpoint::restore_io_flow(*io_flow, livehd::file_utils::read_file((loaded.dir / "io_flow.bin").string()).value_or(""));
            color_history = [&io_flow](uint32_t region) { return io_flow->target_history(region); };
          }
          entry_prior_timing = s["prior_timing"].GetBool();
          if (s.HasMember("ranker")) {
            placed_ranker_base.binds = s["ranker"][0].GetUint64();
            placed_ranker_base.ranks = s["ranker"][1].GetUint64();
            placed_ranker_base.evaluations = s["ranker"][2].GetUint64();
          }
          const auto& area = s["area"];
          place_options.utilization = area["utilization"].GetDouble();
          place_options.density = area["density"].GetDouble();
          if (place_options.channel_refine && area.HasMember("channel_halo")) {
            auto& halos = place_options.legroute_options.macro_halos;
            halos.clear();
            if (area.HasMember("macro_halos")) {
              for (const auto& m : area["macro_halos"].GetObject()) {
                const auto& v = m.value;
                halos[m.name.GetString()] = {v[0].GetInt64(), v[1].GetInt64(), v[2].GetInt64(), v[3].GetInt64()};
              }
            }
            const auto& halo = area["channel_halo"];
            place_options.cell_halo = std::pair{halo[0].GetDouble(), halo[1].GetDouble()};
          }
          place_options.placement_area_resume = area["placement_area_resume"].GetBool();
          place_options.legroute_area_restarts_used = area["legroute_area_restarts_used"].GetUint();
          place_options.mesh_variant = area["mesh_variant"].GetUint();
          place_options.region.max_cells = area["region_max_cells"].GetUint();
          place_options.cache_dir = area["cache_dir"].GetString();
          if (continues && !s.HasMember("growth") && place_options.growth_budget) {
            throw Lhd_error{"checkpoint", std::format("the {} entry has no growth budget", step), "rerun the flow"};
          }
          if (s.HasMember("growth") && place_options.growth_budget) {
            const auto& g = s["growth"];
            place_options.growth_budget->fraction = g[0].GetDouble();
            place_options.growth_budget->electrical = g[1].GetBool();
            place_options.growth_budget->rejected = g[2].GetUint64();
            place_options.growth_budget->tree_master_um2 = g[3].GetDouble();
          }
          if (s.HasMember("pcrs_depth") && place_options.pcrs_depth) {
            const auto& d = s["pcrs_depth"];
            *place_options.pcrs_depth = {};
            place_options.pcrs_depth->max_depth = d["max_depth"].GetUint();
            place_options.pcrs_depth->clustered = d["clustered"].GetBool();
            for (const auto& kv : d["domains"].GetArray()) {
              place_options.pcrs_depth->set(kv[0].GetString(), kv[1].GetUint());
            }
          }
          place_options.clock_net_drivers.reset();
          if (s.HasMember("clock_net_drivers")) {
            livehd::placement::Clock_driver_pins drivers;
            const auto& a = s["clock_net_drivers"].GetArray();
            for (rapidjson::SizeType i = 0; i + 1 < a.Size(); i += 2) {
              drivers.emplace(livehd::Name(a[i].GetString()), livehd::Name(a[i + 1].GetString()));
            }
            place_options.clock_net_drivers = std::make_shared<const livehd::placement::Clock_driver_pins>(std::move(drivers));
          }
          color_serial = s["color_serial"].GetUint();
          color_area_done.clear();
          for (const auto& c : s["color_area_done"].GetArray()) {
            color_area_done.insert(c.GetString());
          }
          repair_loop_report = s["repair_loop_report"].GetString();
          sizing_report = s.HasMember("sizing_report") ? s["sizing_report"].GetString() : "";  // absent in the entry of an older binary
          wire_ledger.clear();
          for (const auto& r : s["wire_ledger"].GetArray()) {
            Wire_ledger_row row;
            row.stage = r[0].GetString();
            row.hpwl_um = r[1].GetDouble();
            row.clock_hpwl_um = r[2].GetDouble();
            row.cell_area_um2 = r[3].GetDouble();
            row.macro_area_um2 = r[4].GetDouble();
            row.flute_um = r[5].GetDouble();
            row.clock_flute_um = r[6].GetDouble();
            row.nets = r[7].GetUint64();
            row.clock_nets = r[8].GetUint64();
            row.pins = r[9].GetUint64();
            row.cells = r[10].GetUint64();
            row.macros = r[11].GetUint64();
            row.flute_failures = r[12].GetUint64();
            wire_ledger.push_back(std::move(row));
          }
        }
        if (std::string_view(step) == legal_entry && physical_clock_ready) {
          // the clock handoff of final_plan.clock_tree (build_clock): its constraints, the timers on them
          fs::create_directories(fs::path(clock_sdc_path).parent_path());
          fs::copy_file(loaded.dir / "pcrs_clock.sdc", clock_sdc_path, fs::copy_options::overwrite_existing);
          if (!sdc.empty()) {
            timing_options.dict["files"] = sta_liberty + "," + clock_sdc_path;
            timing_options.set_stage_labels(timing_options.dict);
            timing_session.set_timing_files(timing_options.dict.at("files"));
          }
          if (fast_ranker) {
            fast_ranker->propagate_clocks();
          }
        }
        if (std::string_view(step) == legal_entry && fs::is_regular_file(loaded.dir / "pcrs_clock.json")) {
          fs::copy_file(loaded.dir / "pcrs_clock.json", fs::path(place_options.output_dir) / "pcrs_clock.json", fs::copy_options::overwrite_existing);
        }
        read_entry_extra(s, state, loaded.dir, step);
        steps_restore_result(res, s["result"]);
        if (loaded.binary_differs) {
          res.recipe_steps.emplace_back(std::format("steps: the {} entry was written by another binary", step));
        }
        res.recipe_steps.emplace_back(std::format("steps: restarted at {} from {}", step, loaded.dir.string()));
      };
      // The entries of the route group (lhd/flow_steps.hpp): the frame the router gets and what the steps after it read.
      // detail_router.route owns the placed state (graph, frame DEF, RC, pcrs_clock.json, the clock driver pins); detail_router.timing
      // adds the route's Outcome (routed.def as the router wrote it, access.bin, verify.tsv); detail_router.post_size and
      // detail_router.hold_repair add the routed RC. A later entry references the files of an earlier one (hash checked).
      livehd::timing::fast::Physical_ranker::Statistics steps_ranker_base{};  // the ranker counters a restart continues
      std::string route_entry_inexact;                                        // why a restart cannot be exact (refused)
      bool steps_ranker_bound = false;                                        // the recorded ranker was bound at the entry: a restart's first bind is extra
      const auto save_route_entry = [&](std::string_view step, const livehd::routing::Outcome* outcome, const Steps_route_state* routed) {
        namespace st = lhd::steps;
        const auto start = std::chrono::steady_clock::now();
        const auto edir = flow_steps->entry_dir(step);
        const auto base = flow_steps->entry_dir("detail_router.route");
        const auto t210 = flow_steps->entry_dir("detail_router.timing");
        std::error_code ec;
        fs::remove_all(edir, ec);
        fs::create_directories(edir, ec);
        std::vector<st::File_entry> files;
        const auto own = [&](const char* name) {
          files.push_back({name, false});
          return (edir / name).string();
        };
        const auto ref = [&](const fs::path& p) {
          files.push_back({p, true});
          return p.string();
        };
        const auto note = [&](const std::string& why) {
          if (route_entry_inexact.empty()) {
            route_entry_inexact = why;
          }
        };
        std::string graph, frame, rc_path, clock_json, drivers, pin_slack, routed_copy, access, verify, pins, buffer_plan;
        if (step == "detail_router.route") {
          route_entry_inexact.clear();
          save_mapped_entry(edir, files);
          graph = own("graph");
          placed.graph->get_io()->get_library()->save(graph);
          frame = own("frame.def");
          livehd::physical::write_def(placed.floorplan, frame);
          try {
            livehd::physical::verify_def_roundtrip(placed.floorplan, livehd::physical::read_def(frame));
          } catch (const std::exception& e) {
            note(std::string("the frame DEF does not read back: ") + e.what());
          }
          if (placed.parasitics) {
            rc_path = own("rc.json");
            std::ofstream(rc_path) << livehd::physical::serialize_parasitics(*placed.parasitics);
          }
          if (steps_pin_locations(placed.floorplan, place_options.technology().lef) != placed.pin_locations) {
            // the final legalization's pin positions (its RC geometry): values on the frame's connections, no names
            pins = own("pin_locations.bin");
            if (const auto why = steps_write_pin_locations(pins, placed.pin_locations, placed.floorplan); !why.empty()) {
              note(why);
            }
          }
          if (const auto p = fs::path(place_options.output_dir) / "pcrs_clock.json"; build_pcrs_clock && fs::is_regular_file(p)) {
            clock_json = own("pcrs_clock.json");  // before the route's leaf geometry is added to it
            fs::copy_file(p, clock_json, fs::copy_options::overwrite_existing, ec);
          }
          if (place_options.clock_net_drivers) {
            drivers = own("clock_drivers.bin");
            if (const auto why = steps_write_clock_drivers(drivers, *place_options.clock_net_drivers, placed.floorplan); !why.empty()) {
              note(why);
            }
          }
          if (!route_pin_slack.empty()) {  // place/route_timing.tsv is their saved copy (17 digits): checked to read back
            pin_slack = ref(fs::path(root) / "place/route_timing.tsv");
            std::ifstream in(pin_slack);
            std::string header, pin;
            double slack = 0;
            int clock = 0;
            std::vector<livehd::routing::Pin_slack> back;
            std::getline(in, header);
            while (in >> std::quoted(pin) >> slack >> clock) {
              back.push_back({pin, slack});
            }
            const bool same = back.size() == route_pin_slack.size() && std::ranges::equal(back, route_pin_slack, [](const auto& a, const auto& b) {
                                return a.pin == b.pin && a.slack_ps == b.slack_ps;
                              });
            if (!same) {
              note("place/route_timing.tsv does not read back as the pin slacks the router gets");
            }
          }
          if (placed.buffer_plan) {
            buffer_plan = own("buffer_plan.hints");
            std::ofstream out(buffer_plan);
            out.exceptions(std::ios::failbit | std::ios::badbit);
            out.precision(std::numeric_limits<float>::max_digits10);
            livehd::gcell::write_hints(*placed.buffer_plan, out);
          }
          if (placed.hold_pin_access) {
            note("the SAT pin-access grid is not checkpointed");
          }
          if (placed.preroute_design) {
            note("synth.place.preroute: the pre-routed design is not checkpointed");
          }
          if (!clock_access.empty()) {
            note("synth.clock.route_stage: the clock stage's landings are not checkpointed");
          }
          if (!clock_stubs.empty()) {
            note("synth.clock.route_stage: the clock stage's macro pin bars are not checkpointed");
          }
          if (timing_engine != "fast") {
            note("synth.timing.engine=" + timing_engine + ": the timing session's counters are not checkpointed");
          }
        } else {
          const auto mapped_path = livehd::file_utils::read_file((base / "net.path").string()).value_or(fs::absolute(base / "net").string());
          std::ofstream(own("net.path")) << ref(mapped_path);
          graph = ref(base / "graph");
          frame = ref(base / "frame.def");
          if (fs::is_regular_file(base / "buffer_plan.hints")) {
            buffer_plan = ref(base / "buffer_plan.hints");
          }
          if (fs::is_regular_file(base / "pcrs_clock.json")) {
            clock_json = ref(base / "pcrs_clock.json");
          }
          if (fs::is_regular_file(base / "clock_drivers.bin")) {
            drivers = ref(base / "clock_drivers.bin");
          }
          if (fs::is_regular_file(base / "pin_locations.bin")) {
            pins = ref(base / "pin_locations.bin");
          }
          if (step == "detail_router.post_size") {
            rc_path = own("rc.json");  // the routed RC
            std::ofstream(rc_path) << livehd::physical::serialize_parasitics(*placed.parasitics);
          } else if (step == "detail_router.hold_repair") {
            rc_path = ref(flow_steps->entry_dir("detail_router.post_size") / "rc.json");
          } else if (fs::is_regular_file(base / "rc.json")) {
            rc_path = ref(base / "rc.json");
          }
        }
        if (outcome && step == "detail_router.timing") {
          routed_copy = own("routed.def");  // as the router wrote it: hold repair rewrites route/routed.def later
          fs::copy_file(route_dir / "routed.def", routed_copy, fs::copy_options::overwrite_existing, ec);
          access = own("access.bin");
          if (const auto why = steps_write_access(access, outcome->access, placed.floorplan); !why.empty()) {
            note(why);
          }
          verify = own("verify.tsv");
          steps_write_verify(verify, outcome->verify_findings);
        } else if (outcome) {
          routed_copy = ref(t210 / "routed.def");
          access = ref(t210 / "access.bin");
          verify = ref(t210 / "verify.tsv");
        }
        if (physical_clock_ready) {
          ref(clock_sdc_path);
        }
        rapidjson::StringBuffer sb;
        rapidjson::Writer<rapidjson::StringBuffer> w(sb);
        const auto pairs = [&](const char* key, const auto& kv) {
          w.Key(key);
          w.StartArray();
          for (const auto& [k, v] : kv) {
            w.StartArray();
            w.String(k.c_str());
            if constexpr (std::is_same_v<std::decay_t<decltype(v)>, std::string>) {
              w.String(v.c_str());
            } else {
              w.Int64(v);
            }
            w.EndArray();
          }
          w.EndArray();
        };
        w.StartObject();
        w.Key("inexact");
        w.String(route_entry_inexact.c_str());
        for (const auto& [key, value] : {
                 std::pair{          "graph",       &graph},
                 {          "frame",       &frame},
                 {             "rc",     &rc_path},
                 {"pcrs_clock_json",  &clock_json},
                 {  "clock_drivers",     &drivers},
                 {      "pin_slack",   &pin_slack},
                 {     "routed_def", &routed_copy},
                 {         "access",      &access},
                 {         "verify",      &verify},
                 {  "pin_locations",        &pins}
        }) {
          w.Key(key);
          w.String(value->c_str());
        }
        w.Key("buffer_plan");
        w.String(buffer_plan.c_str());
        w.Key("late_gate_blocked");
        w.Bool(late_gate_blocked);
        w.Key("late_reset_nets");
        w.StartArray();
        for (const auto& net_name : placed.late_reset_nets) {
          w.String(net_name.c_str());
        }
        w.EndArray();
        w.Key("realized_roots");
        w.StartArray();
        for (const auto& driver : realized_roots) {
          w.String(driver.c_str());
        }
        w.EndArray();
        w.Key("physical_clock_ready");
        w.Bool(physical_clock_ready);
        w.Key("qor");
        w.String(placed.qor.c_str());
        w.Key("cells_legal");
        w.Bool(placed.cells_legal);
        w.Key("boundary_refined");
        w.Bool(placed.boundary_refined);
        w.Key("accepted_chunk_plan");
        placed.accepted_chunk_plan ? w.String(placed.accepted_chunk_plan->c_str()) : w.Null();
        w.Key("prects");
        steps_write_prects(w, placed.prects);
        w.Key("ties");
        w.StartArray();
        w.Int64(tie_count);
        w.Int64(tie_far_count);
        w.EndArray();
        const auto ranker = fast_ranker ? fast_ranker->statistics() : livehd::timing::fast::Physical_ranker::Statistics{};
        w.Key("ranker");
        w.StartArray();
        // with the counters a restart continued (placed and route entries alike)
        w.Uint64(ranker.binds + placed_ranker_base.binds + steps_ranker_base.binds);
        w.Uint64(ranker.ranks + placed_ranker_base.ranks + steps_ranker_base.ranks);
        w.Uint64(ranker.evaluations + placed_ranker_base.evaluations + steps_ranker_base.evaluations);
        w.Bool(steps_ranker_bound || (fast_ranker && fast_ranker->binding_current(*placed.graph)));
        w.EndArray();
        std::vector<std::pair<std::string, std::string>> area_sets;
        for (const auto& kv : opts.sets) {
          if (std::ranges::find(kStepsAreaKeys, std::string_view(kv.first)) != std::end(kStepsAreaKeys)) {
            area_sets.push_back(kv);
          }
        }
        if (place_options.area_search) {
          area_sets.emplace_back("synth.place.utilization", std::format("{:.17g}", place_options.utilization));
          area_sets.emplace_back("synth.place.density", std::format("{:.17g}", place_options.density));
        }
        pairs("area_sets", area_sets);
        if (outcome) {
          pairs("findings", outcome->findings);
          w.Key("stats");
          w.String(outcome->stats.c_str());
        }
        if (routed) {
          w.Key("rc_counts");
          w.StartArray();
          for (const auto v : {routed->rc_routed, routed->rc_kept, routed->rc_unrouted, routed->rc_loops}) {
            w.Int64(v);
          }
          w.EndArray();
          pairs("rc_fallback", routed->rc_fallback);
        }
        w.Key("post_size");
        w.Bool(post_size_enabled && !late_resize);
        w.Key("result");
        const auto snapshot = steps_result_snapshot(res);
        w.RawValue(snapshot.data(), snapshot.size(), rapidjson::kObjectType);
        w.EndObject();
        flow_steps->save_entry(step, files, std::string_view{sb.GetString(), sb.GetSize()});
        std::fprintf(stderr,  // statistics only
                     "lhd synth: steps: entry of %s written in %.2f s (%s)\n", std::string(step).c_str(),
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), edir.c_str());
      };
      const auto load_route_entry = [&](livehd::placement::Result& state) {
        const auto step = flow_steps->plan().from;
        const auto loaded = flow_steps->load_entry(step);
        rapidjson::Document s;
        s.Parse<rapidjson::kParseFullPrecisionFlag>(loaded.state.c_str());
        if (s.HasParseError() || !s.IsObject()) {
          throw Lhd_error{"checkpoint", "unreadable entry state of " + step, (loaded.dir / "state.json").string()};
        }
        route_entry_inexact = s["inexact"].GetString();
        if (!route_entry_inexact.empty()) {
          throw Lhd_error{"checkpoint", std::format("the {} entry cannot restart exactly: {}", step, route_entry_inexact), "rerun the flow"};
        }
        if (step == "detail_router.hold_repair" && s["post_size"].GetBool()) {
          throw Lhd_error{"checkpoint", "with synth.dr.post_size the hold repair starts from post-route sizing's result",
                          "use --from detail_router.post_size"};
        }
        const auto text = [&](const char* key) { return std::string(s[key].GetString()); };
        auto library = std::make_shared<hhds::GraphLibrary>();
        library->load(text("graph"));
        const auto io = library->find_io(top);
        if (!io || !io->get_graph()) {
          throw Lhd_error{"checkpoint", "the " + step + " entry graph has no top", text("graph")};
        }
        steps_placed_library = library;  // `placed` ends with the placement block; the reports still read its graph
        state.fp_library = library;
        state.graph = io->get_graph();
        state.floorplan = livehd::physical::read_def(text("frame"));
        if (const auto rc = text("rc"); !rc.empty()) {
          state.parasitics
              = std::make_shared<livehd::physical::Parasitics>(livehd::physical::deserialize_parasitics_exact(livehd::file_utils::read_file(rc).value_or("")));
        }
        state.pin_locations = text("pin_locations").empty() ? steps_pin_locations(state.floorplan, place_options.technology().lef)
                                                            : steps_read_pin_locations(text("pin_locations"), state.floorplan);
        if (s.HasMember("buffer_plan") && !text("buffer_plan").empty()) {
          std::ifstream plan(text("buffer_plan"));
          state.buffer_plan = std::make_shared<livehd::gcell::Hints>(livehd::gcell::read_hints(plan));
          place_options.legroute_options.retained_tile_width = state.buffer_plan->tile_w;
        }
        if (s.HasMember("late_gate_blocked")) {
          late_gate_blocked = s["late_gate_blocked"].GetBool();
          state.stable_global_route = place_options.buffers_after_gr && !late_gate_blocked;
          for (const auto& net_name : s["late_reset_nets"].GetArray()) {
            state.late_reset_nets.emplace(net_name.GetString());
          }
          for (const auto& driver : s["realized_roots"].GetArray()) {
            realized_roots.emplace_back(driver.GetString());
          }
        }
        state.qor = text("qor");
        state.cells_legal = s["cells_legal"].GetBool();
        state.boundary_refined = s["boundary_refined"].GetBool();
        if (s["accepted_chunk_plan"].IsString()) {
          state.accepted_chunk_plan = std::make_shared<const std::string>(s["accepted_chunk_plan"].GetString());
        }
        state.prects = steps_read_prects(s["prects"]);
        physical_clock_ready = s["physical_clock_ready"].GetBool();
        if (const auto drivers = text("clock_drivers"); !drivers.empty()) {
          place_options.clock_net_drivers = std::make_shared<const livehd::placement::Clock_driver_pins>(steps_read_clock_drivers(drivers, state.floorplan));
        }
        if (physical_clock_ready) {  // the clock handoff of final_plan.clock_tree (build_clock): the timers on its constraints
          if (!sdc.empty()) {
            timing_options.dict["files"] = sta_liberty + "," + clock_sdc_path;
            timing_options.set_stage_labels(timing_options.dict);
            timing_session.set_timing_files(timing_options.dict.at("files"));
          }
          if (fast_ranker) {
            fast_ranker->propagate_clocks();
          }
        }
        if (const auto clock_json = text("pcrs_clock_json"); !clock_json.empty()) {
          fs::copy_file(clock_json, fs::path(place_options.output_dir) / "pcrs_clock.json", fs::copy_options::overwrite_existing);
        }
        route_pin_slack.clear();
        if (const auto pin_slack = text("pin_slack"); !pin_slack.empty()) {
          std::ifstream in(pin_slack);
          std::string header, pin;
          double slack = 0;
          int clock = 0;
          std::getline(in, header);
          while (in >> std::quoted(pin) >> slack >> clock) {
            route_pin_slack.push_back({pin, slack});
          }
        }
        tie_count = s["ties"][0].GetInt64();
        tie_far_count = s["ties"][1].GetInt64();
        steps_ranker_base.binds = s["ranker"][0].GetUint64();
        steps_ranker_base.ranks = s["ranker"][1].GetUint64();
        steps_ranker_base.evaluations = s["ranker"][2].GetUint64();
        steps_ranker_bound = s["ranker"][3].GetBool();
        // the final legalization ran in the recorded flow: skipped here, its geometry is the entry's frame
        place_options.optimization_pending = false;
        place_options.persist_parasitics = true;
        if (s.HasMember("findings")) {
          for (const auto& kv : s["findings"].GetArray()) {
            route_state.outcome.findings[kv[0].GetString()] = kv[1].GetInt64();
          }
          route_state.outcome.stats = text("stats");
          route_state.outcome.access = steps_read_access(text("access"), state.floorplan);
          route_state.outcome.verify_findings = steps_read_verify(text("verify"));
          route_state.routed_def = text("routed_def");
        }
        if (s.HasMember("rc_counts")) {
          route_state.routed_rc = true;
          route_state.rc_routed = s["rc_counts"][0].GetInt64();
          route_state.rc_kept = s["rc_counts"][1].GetInt64();
          route_state.rc_unrouted = s["rc_counts"][2].GetInt64();
          route_state.rc_loops = s["rc_counts"][3].GetInt64();
          for (const auto& kv : s["rc_fallback"].GetArray()) {
            route_state.rc_fallback[kv[0].GetString()] = kv[1].GetInt64();
          }
        }
        steps_restore_result(res, s["result"]);
        if (loaded.binary_differs) {
          res.recipe_steps.emplace_back(std::format("steps: the {} entry was written by another binary", step));
        }
        res.recipe_steps.emplace_back(std::format("steps: restarted at {} from {}", step, loaded.dir.string()));
      };
      const auto growth_policy = place_options.mutation_policy();
      if (native_tmap && place_options.legroute_pre_growth && !growth_policy.no_resynthesis && !growth_policy.no_sizing && !growth_policy.no_buffer_edits) {
        place_options.growth_remap = [&](livehd::placement::Result& frame, const livehd::placement::Options& stage,
                                         const std::set<std::string>& pressure) {
          Phase_timer phase(res, "final_plan.pre_growth");
          auto trial = stage;
          trial.growth_remap = {};
          trial.after_stage = {};
          trial.placement_session.reset();
          trial.output_dir += "/pre_growth_" + std::to_string(stage.legroute_area_restarts_used);
          fs::create_directories(trial.output_dir);
          auto request = color_request(livehd::placement::Color_request::Goal::area);
          request.max_colors = 1;
          request.pressure_cells = pressure;
          const auto start = std::chrono::steady_clock::now();
          auto attempt = livehd::placement::resynthesize_colors(frame, trial, evaluate, color_flows, request, {}, admit_color);
          color_serial += static_cast<unsigned>(attempt.colors_tried.size() * color_flows.size());
          const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
          const bool kept = !attempt.colors.empty() && attempt.placed.stable_global_route && attempt.placed.cells_legal;
          res.recipe_steps.emplace_back(kept ? "final_plan.pre_growth.kept" : "final_plan.pre_growth.rejected");
          const auto selection = stage.output_dir + "/legroute_plan_selection.json";
          const auto text = livehd::file_utils::read_file(selection);
          rapidjson::Document plan, detail, score;
          if (text) {
            plan.Parse(text->c_str());
          }
          detail.Parse(attempt.report.c_str());
          score.Parse(attempt.placed.qor.c_str());
          if (!plan.IsObject() || !plan.HasMember("pre_growth") || !detail.IsObject() || !score.IsObject() || (kept && !score.HasMember("legroute"))) {
            return false;
          }
          auto& a = plan.GetAllocator();
          auto& probe = plan["pre_growth"];
          probe.AddMember("remap", rapidjson::Value(detail, a), a);
          probe["seconds"].SetDouble(probe["seconds"].GetDouble() + elapsed);
          if (kept) {
            probe["avoided"].SetBool(true);
            plan["outcome"].SetString("growth_avoided");
            auto& route = score["legroute"];
            plan["failure"].CopyFrom(route["failure"], a);
            auto& verdict = plan["verdict"];
            verdict.SetObject();
            verdict.AddMember("model", "real", a);
            verdict.AddMember("seconds", probe["seconds"].GetDouble(), a);
            verdict.AddMember("plan", rapidjson::Value(route, a), a);
          }
          rapidjson::StringBuffer buffer;
          rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
          plan.Accept(writer);
          if (!opts.workdir.empty()) {
            std::ofstream(fs::path(opts.workdir) / std::format("pre_growth_trial{}.json", stage.legroute_area_restarts_used)) << buffer.GetString() << '\n';
          }
          std::ofstream(trial.output_dir + "/selection.json") << buffer.GetString() << '\n';
          std::ofstream(selection) << buffer.GetString() << '\n';
          if (kept) {
            frame = std::move(attempt.placed);
            repair_loop_keep.push_back(std::move(attempt));
            livehd::physical::write_def(frame.floorplan, stage.output_dir + "/out.def");
            std::ofstream(stage.output_dir + "/qor.json") << frame.qor << '\n';
          }
          return kept;
        };
      }
      if (route_resume) {
        load_route_entry(placed);  // the frame the router gets, instead of placing
      } else if (placed_resume) {  // the state at the entry, instead of placing
        load_clock_entry(placed, legal_resume ? legal_entry : clock_resume ? clock_entry : vb_resume ? vb_entry : opt_entry);
      } else {
        try {
          lhd::steps::Step_scope place_step("fp_plan.frame");
          // the main placement enters fp_plan, macro_plan and final_plan as it reaches them
          const livehd::placement::flow_trace::Stages stages(true);
          Stdout_to_log redirect(log);
          auto* generation = &placed_library;
          unsigned area_restarts = 0, resynthesis_restarts = 0;
          const auto mesh_max_cells = place_options.region.max_cells;  // the mesh as asked; the variants scale it
          for (;;) {
            livehd::placement::flow_trace::enter("fp_plan");  // a placement that runs again starts over
            try {
              if (learn_phase && !learn_phase->started) {
                if (!learn_phase->file.empty()) {
                  learn_phase->identity = learn_identity();
                }
                place_options.learn = learn_phase;
              } else if (learn_phase) {
                place_options.learn.reset();
                learn_phase->pending = false;  // No later retry can claim the first handoff's measurements.
              }
              placed = livehd::placement::place(*placement_input, *generation, place_options, [&] {
                // The last stage has copied all declarations and provenance. Do
                // not carry the seed/cleanup graph through GP and its RC peaks.
                placement_input.reset();
                seed_library.reset();
                prepared_libraries.clear();
              });
              if (place_options.learn && learn_phase->started) {
                res.recipe_steps.emplace_back(learn_phase->reused ? "pass.place.learn.reuse" : "pass.place.learn");
                res.recipe_steps.emplace_back(std::format("pass.place.learn.trials={}.selected={}", learn_phase->attempted, learn_phase->selected));
                if (!learn_phase->file.empty() && fs::is_regular_file(learn_phase->file)) {
                  res.outputs.push_back(learn_phase->file);
                }
              }
              place_options.learn.reset();
              if (placed.channel_halo) {
                place_options.cell_halo = placed.channel_halo;
                place_options.legroute_options.macro_halos = placed.macro_halos;
              }
              break;
            } catch (const livehd::placement::Placement_area_restart& restart) {
              // routability needs a larger core (legroute on a generated core): place again
              // at the lower utilization; in the driver's search the failed point goes back to it
              if (place_options.area_search) {
                throw;
              }
              if (++area_restarts > place_options.area_restarts) {
                throw std::runtime_error(std::format("legroute asked for a larger core more than {} times", place_options.area_restarts));
              }
              placement_input = prepare_input();
              retry_library = std::make_unique<hhds::GraphLibrary>();
              generation = retry_library.get();
              place_options.utilization = restart.utilization;
              place_options.density = std::min(place_options.density, restart.density);
              place_options.placement_area_resume = true;
              place_options.keep_floorplan = false;
              if (restart.routing) {
                ++place_options.legroute_area_restarts_used;
              }
              // the region mesh variant: regions a quarter larger (1) or a fifth smaller (2) than asked, the given mesh (0)
              place_options.mesh_variant = restart.mesh_variant;
              place_options.region.max_cells = unsigned(std::lround(double(mesh_max_cells)
                                                                    * (restart.mesh_variant == 1   ? 1.25
                                                                       : restart.mesh_variant == 2 ? .8
                                                                                                   : 1.0)));
              place_options.cache_dir.clear();
              res.recipe_steps.emplace_back(std::format("pass.place.area_restart.utilization={:.3f}.mesh={}", restart.utilization, restart.mesh_variant));
            } catch (const livehd::placement::Placement_restart& restart) {
              // Enlarging the core does not consume the separate IO-resynthesis
              // retry. Macro legalization can fail before any color is rebuilt.
              if (resynthesis_restarts++ != 0) {
                throw std::runtime_error("whole-color resynthesis exceeded one automatic restart");
              }
              placement_input = prepare_input();
              retry_library = std::make_unique<hhds::GraphLibrary>();
              generation = retry_library.get();
              place_options.restart_seed = std::make_shared<livehd::physical::Floorplan>(restart.seed);
              place_options.keep_floorplan = false;
              place_options.cache_dir.clear();
              res.recipe_steps.emplace_back("fp_plan.boundary_resynth.restart");
            } catch (const std::runtime_error& e) {  // the legalizer cannot close it: too dense for the core
              if (!density_failure(e, place_options) || ++area_restarts > place_options.area_restarts) {
                throw;
              }
              const double utilization = place_options.utilization * place_options.area_step;
              if (place_options.area_search) {
                throw livehd::placement::Placement_area_restart(utilization, utilization + .05);
              }
              std::fprintf(stderr, "lhd synth: %s%s; placement runs again at utilization %.3f\n", e.what(), density_cause(e).c_str(), utilization);
              placement_input = prepare_input();
              retry_library = std::make_unique<hhds::GraphLibrary>();
              generation = retry_library.get();
              place_options.utilization = utilization;
              place_options.density = std::min(place_options.density, utilization + .05);
              place_options.placement_area_resume = true;
              place_options.keep_floorplan = false;
              place_options.cache_dir.clear();
              res.recipe_steps.emplace_back(std::format("pass.place.area_restart.utilization={:.3f}", utilization));
            }
          }
          place_step.done();
        } catch (const livehd::placement::Placement_area_restart&) {
          throw;  // the whole command runs again at another utilization (synth_command)
        } catch (const std::exception& e) {
          fail_physical(opts, {"unsupported", std::string("placement failed: ") + e.what(), "see " + log});
        }
      }
      phase_step.clear();
      phase_log.clear();
      set_crash_context({}, {});
      // Placement has copied its input into the accepted generation. Keep only
      // that generation and the original synthesis netlist needed by resynthesis.
      placement_input.reset();
      seed_library.reset();
      prepared_libraries.clear();
      if (!placed_resume) {  // a restart at a placed boundary restored these with the entry
        if (!run_timing_place) {
          note_unknown_tied(placed);  // the seed (above) already reported it when it ran
        }
        res.recipe_steps.emplace_back("place");
        note_wire("place");
        // How far the wires are from those synthesis worked with, before any step changes its netlist.
        if (fast_sta && !liberty.empty() && placed.graph && placed.parasitics && wire_estimate().active()) {
          livehd::timing::fast::Report_inputs in;
          in.library_cache = timing_libraries;
          read_timing_inputs(in);
          std::ofstream nets;
          if (livehd::debug::env<"LHD_WIRE_CHECK">() != nullptr) {
            nets.open(root + "/place/wire_check.tsv");
          }
          wire_check = livehd::timing::fast::check_wires(*placed.graph, *livehd::timing::fast::cell_types(in), wire_estimate(), placed.parasitics,
                                                         nets.is_open() ? &nets : nullptr);
        }
      }
      if (livehd::placement::flow_trace::current() == "fp_plan") {
        livehd::placement::flow_trace::enter("final_plan");  // a restart at a placed boundary, or a placement without stages
      }
      // Optimization trials can be rejected; only their accepted final state
      // should replace the completed-stage feedback.
      place_options.after_stage = {};
      place_options.restart_seed.reset();
      place_options.keep_floorplan = false;
      // Timing, resizing and gate passes start from the accepted placement.
      place_options.quadratic_seed_rounds = 0;
      // Authored macro hints have already been consumed by macro placement.
      // Cell-only timing/repair trials must retain that decision, rather than
      // replaying the hints against now-fixed macros and reporting them invalid.
      place_options.metadata_finalized = true;
      measured_plan = placed.accepted_chunk_plan;
      place_options.accepted_chunk_plan = placed.accepted_chunk_plan;
      if (place_options.fp_chunks && fs::is_regular_file(root + "/place/metadata.json")) {
        place_options.metadata = std::make_shared<const livehd::metadata::Bundle>(livehd::metadata::Bundle::read(root + "/place/metadata.json"));
      }
      if (io_flow && !placed_resume) {
        // Later entries have already taken this handoff and restored their own prior timing.
        timed_placement.timing = io_flow->take_final_timing();
      }
      // A native cover has no ABC session or ABC boundary cache. Cut the worst
      // failing occurrence from the accepted frame, before buffer realization.
      if (native_io && !placed_resume && !place_options.mutation_policy().no_resynthesis) {
        Phase_timer phase(res, "fp_plan.boundary_resynth.native");
        auto request = color_request(livehd::placement::Color_request::Goal::timing);
        request.boundary_feedback = true;
        request.trigger = io_resynth_percent / 100.0;
        request.max_colors = 1;
        auto feedback = livehd::placement::resynthesize_colors(std::move(placed), place_options, evaluate, color_flows, request, {}, admit_color);
        color_serial += static_cast<unsigned>(feedback.colors_tried.size() * color_flows.size());
        placed = std::move(feedback.placed);
        timed_placement.timing = std::move(feedback.timing);
        native_io_report = feedback.report;
        repair_loop_keep.push_back(std::move(feedback));
        res.recipe_steps.emplace_back("fp_plan.boundary_resynth.native");
      }
      if (flow_steps && !macro_plan_only && !placed_resume && place_options.chunk_manifest.empty() && !flow_steps->before_from(vb_entry)) {
        save_clock_entry(placed, vb_entry, timed_placement.timing.has_value());
      }
      if (flow_steps) {
        flow_steps->stop_after("fp_plan.frame");  // --until fp_plan.frame: the entry of final_plan.virtual_buffers is written
      }
      // LHD_VIRTUAL_TREE_DEBUG: per virtual root, the worst root-to-sink delay the balanced-tree model estimated
      // (timed now, before the expansion) against what the realized netlist gives (timed after it), in
      // <output_dir>/virtual_tree_correlation.jsonl.
      std::map<std::string, std::pair<double, std::vector<std::string>>> virtual_estimate;
      const bool virtual_debug = livehd::debug::env<"LHD_VIRTUAL_TREE_DEBUG">() != nullptr && fast_ranker && place_options.virtual_buffer_trees
                                 && !place_options.virtual_buffer_trees->empty() && placed.parasitics;
      const auto root_delays = [&](const livehd::timing::Feedback& fb, const std::string& driver, const std::vector<std::string>& sinks) -> double {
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
      if (virtual_debug && !place_options.buffers_after_gr) {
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
      if (fast_ranker && !place_options.preparing_buffers()) {
        fast_ranker->set_virtual_roots(nullptr);
      }
      if (!macro_plan_only && !clock_resume && !opt_resume
          && (place_options.wl_resynth
              || (!place_options.preparing_buffers() && place_options.virtual_buffers && place_options.virtual_buffer_trees
                  && !place_options.virtual_buffer_trees->empty()))) {
        // Realize the virtual buffer trees now that global placement has converged: each wide net the mapper had
        // buffered gets a position-aware tree, legalized in place, before timing-driven placement and repair.
        Phase_timer phase(res, "final_plan.virtual_buffers");
        livehd::placement::Virtual_expansion stats;
        Stdout_to_log redirect(next_log_path(opts, "final_plan.virtual_buffers"));
        if (place_options.wl_resynth) {
          // Speculation must not consume later repair's timing budget or
          // leave its incremental solver bound to a rejected netlist.
          std::unique_ptr<livehd::timing::fast::Physical_ranker> trial_fast;
          std::unique_ptr<livehd::opentimer::Physical_session> trial_timer;
          const auto trial_evaluate = [&](const livehd::placement::Result& state) {
            const auto controls = livehd::placement::prects_networks(timing_tech, state.floorplan, state.prects);
            if (timing_engine == "fast") {
              if (!trial_fast) {
                trial_fast = make_fast_ranker();
                if (place_options.preparing_buffers() && fast_ranker) {
                  trial_fast->copy_virtual_model(*fast_ranker);
                }
              }
              return livehd::placement::prects_data_timing(trial_fast->evaluate(state.graph, state.parasitics, controls.timing_cuts), controls);
            }
            if (!trial_timer) {
              trial_timer = std::make_unique<livehd::opentimer::Physical_session>(timing_options, place_options.threads);
            }
            return livehd::placement::prects_data_timing(
                trial_timer->evaluate(state.graph, state.parasitics, controls.timing_cuts, livehd::opentimer::Physical_session::Purpose::detailed), controls);
          };
          virtual_expanded = livehd::placement::wirelength_resynthesize(std::move(placed), place_options, evaluate, trial_evaluate, stats);
          res.recipe_steps.emplace_back("pass.place.wl_resynth." + virtual_expanded.report);
        } else {
          virtual_expanded = livehd::placement::expand_virtual_buffers(std::move(placed), place_options, evaluate, &stats);
        }
        placed = std::move(virtual_expanded.placed);
        if (virtual_expanded.timing) {
          timed_placement.timing = std::move(virtual_expanded.timing);
        }
        res.recipe_steps.emplace_back(std::format("final_plan.virtual_buffers.expanded={}.buffers={}", stats.expanded, stats.buffers));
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
              out << std::format("{{\"driver\":\"{}\",\"loads\":{},\"expanded\":{},\"estimated_ps\":{:.1f},\"realized_ps\":{:.1f}}}\n", driver,
                                 entry.second.size(), still < entry.second.size(), entry.first, root_delays(real, driver, entry.second));
            }
          }
        }
      }
      // A T3 request can ask for a bounded terminal repair on a no-resize run.
      // It starts after replay and legalization; all changes use the ordinary timing acceptance checks.
      if (flow_steps && !macro_plan_only && !clock_resume && !opt_resume && place_options.chunk_manifest.empty() && !flow_steps->before_from(opt_entry)) {
        save_clock_entry(placed, opt_entry, timed_placement.timing.has_value());
      }
      if (flow_steps) {
        flow_steps->stop_after("final_plan.virtual_buffers");  // --until: the entry of final_plan.optimize is written
      }
      const bool experimental_repair = bool(place_options.repair_trials);
      const bool terminal_resize = experimental_repair ? opts.gui_repair_mode.contains("sizing") || opts.gui_repair_mode.contains("buffering") : run_resize;
      const bool terminal_resynth = experimental_repair ? opts.gui_repair_mode.contains("resynthesis") : run_resynth;
      // The sizer of the synthesis, on the wires of the placement. A routed run needs it as much: its later steps only correct
      // single cells.
      const auto sizes_placement = [&] {
        return sizing_enabled && !experimental_repair && !place_options.mutation_policy().no_sizing && native_tmap && run_sta && fast_sta && !sdc.empty()
               && wire_estimate().active();
      };
      std::vector<std::vector<livehd::liberty::Dff_cell>> register_ladders;
      const auto sizing_setup = [&](const livehd::tmap::Match_library& cells) {
        livehd::Placed_sizing setup{.cells = cells};
        setup.timing.library_cache = timing_libraries;
        read_timing_inputs(setup.timing);
        setup.timing.wire = wire_estimate();
        setup.timing.critical_targets = target_policy;
        setup.timing.threads = std::max(1u, livehd::Job_manager::global().ceiling());
        setup.timing.physical_clock_tree = physical_clock_ready;
        setup.sizing.work = timing_budget;
        // 0: no buffer goes and no input moves in front of one. A run that realizes its data buffers after the global route also keeps
        // the buffers that it has: a net that lost them here would get a tree of that plan, and the strengths would no longer fit.
        if (!place_options.mutation_policy().no_buffer_edits && !place_options.buffers_after_gr) {
          setup.sizing.max_fanout = static_cast<uint32_t>(std::strtoul(synth_set(opts, "fanout.max", kDefaultFanoutMax).c_str(), nullptr, 10));
        }
        setup.sizing.reset_max = reset_max;
        setup.sizing.cross_boundary = true;
        if (register_ladders.empty()) {
          auto registers = livehd::liberty::resolve_dff_cells(liberty, "");
          register_ladders.push_back(std::move(registers.ladder));
          std::ranges::move(registers.areset_ladder, std::back_inserter(register_ladders));
        }
        setup.sizing.register_ladders = register_ladders;
        if (fast_ranker) {
          setup.virtual_trees = [&](livehd::physical::Parasitics& rc) { fast_ranker->record_virtual_model(rc); };
        }
        return setup;
      };
      const auto add_sizing_report = [&](std::string_view rounds) {  // one list for all these steps
        if (!sizing_report.empty() && !rounds.empty()) {
          sizing_report.back() = ',';
          sizing_report += rounds.substr(1);
        } else {
          sizing_report += rounds;
        }
      };
      const auto size_placement = [&](std::optional<livehd::placement::Timing_feedback>& timing, bool finished) {
        std::string why;
        const auto cells = livehd::tmap::shared_match_library(liberty, why, false, lef_clock_buffers);
        if (!cells) {
          return;
        }
        auto setup = sizing_setup(*cells);
        setup.apart = std::move(urgent_resets);
        if (finished) {
          setup.finished = true;
          setup.name = "final_size";
        }
        auto sized = livehd::size_placed(std::move(placed), std::move(timing), place_options, evaluate, std::move(setup));
        placed = std::move(sized.placed);
        timing = std::move(sized.timing);
        urgent_resets = std::move(sized.apart);
        std::ranges::move(sized.owners, std::back_inserter(placed_sizes));
        add_sizing_report(sized.report);
      };
      // The cones planned on the incremental timer are cut on the placement that is delivered.
      // When a final solve follows, it moves every cell: cones judged before it are judged on wires the design will not
      // have. Run them before the final solve only when they cannot run afterwards.
      const auto cones_after_final = [&] {
        return !place_options.buffers_after_gr && terminal_resynth && place_options.resynth_mffc && place_options.optimization_pending && !experimental_repair
               && !physical_clock_ready && !place_options.route_handoff && !place_options.mutation_policy().no_resynthesis;
      };
      // The second candidate of a planned cone: the same cone mapped with area recovery.
      const livehd::synth::Cone_provider cone_alternative
          = place_options.resynth_mffc && livehd::synth::has_cone_provider(cone_provider + ".area")
                ? livehd::synth::Cone_provider([&cone_provider](const auto& logic, const auto& boundary, const auto& library) {
                    return livehd::synth::map_cone(cone_provider + ".area", logic, boundary, library);
                  })
                : livehd::synth::Cone_provider{};
      const livehd::synth::Cone_provider depth_candidate
          = native_tmap && protect_depth ? color_mapper(cone_provider + ".area", true) : livehd::synth::Cone_provider{};
      const auto build_clock = [&](bool final) {
        const std::string stage = final ? "final_plan.clock_tree" : "final_plan.clock_tree_initial";
        Phase_timer phase(res, stage);
        const std::vector<std::string> libraries = absl::StrSplit(extra_libs(), absl::ByAnyChar(", \t\n"), absl::SkipEmpty());
        std::string clock_constraints;
        if (!sdc.empty()) {
          auto contents = livehd::file_utils::read_file(sdc);
          if (!contents) {
            throw Lhd_error{"io", "cannot read the physical clock constraints", sdc};
          }
          clock_constraints = std::move(*contents);
        }
        auto clock_options = place_options;
        // The searches for a clock tree are not DREAMPlace's work: they have the jobs of the command where the placer has one thread.
        clock_options.threads = static_cast<int>(std::max(1u, livehd::Job_manager::global().ceiling()));
        if (!final) {
          clock_options.clock_split_scheduled_leaves = clock_options.clock_balance || clock_options.clock_balance_unverified;
          clock_options.clock_balance = false;
          clock_options.clock_balance_unverified = false;
          clock_options.clock_windows = false;
          clock_options.clock_skew_rounds = 0;
          clock_options.clock_hold_area_um2 = 0;
          clock_options.clock_gate_merge_trials = 0;
          clock_options.clock_gate_leaf_trials = 0;
          clock_options.clock_gated_leaves = 0;
          clock_options.clock_gate_raise_trials = 0;
          clock_options.clock_gate_clone_trials = 0;
        }
        const bool clock_search = clock_options.clock_balance || clock_options.clock_balance_unverified || clock_options.clock_windows
                                  || clock_options.clock_skew_rounds || clock_options.clock_hold_area_um2 > 0 || clock_options.clock_gate_merge_trials
                                  || clock_options.clock_gate_leaf_trials || clock_options.clock_gate_clone_trials || clock_options.clock_gate_raise_trials
                                  || clock_options.clock_gated_leaves;
        livehd::placement::Clock_forecast clock_estimate;
        auto tree = livehd::placement::build_clock_handoff(placed, clock_options, libraries, clock_constraints, clock_search ? make_fast_ranker() : nullptr,
                                                           previous_clock_report.string(), final && planning ? &clock_estimate : nullptr);
        if (final && planning) {
          if (!clock_estimate.parasitics) {
            throw Lhd_error{"unsupported", "no physical tree for BSYN clock feedback", ""};
          }
          auto timer = make_fast_ranker();
          timer->propagate_clocks();
          if (!forecast) {
            timer->trace_worst_setup();
          }
          const auto feedback = timer->evaluate(placed.graph, clock_estimate.parasitics, {});
          if (forecast) {
            forecast->capture(*timer, clock_estimate.copies);
            res.qor_json = std::move(backsynth_report);
            return;
          }
          if (!timer->engine() || !timer->bound() || backsynth_report.empty()) {
            throw Lhd_error{"unsupported", "clock preview requires a timed tree and BSYN report", ""};
          }
          livehd::physical::write_def(placed.floorplan, root + "/place/preview.def");
          std::string copies;
          for (const auto& [copy, donor] : clock_estimate.copies) {
            copies += std::format(R"({}"{}":"{}")", copies.empty() ? "" : ",", json_escape_min(copy), json_escape_min(donor));
          }
          res.qor_json
              = std::format(R"({{"schema_version":1,"kind":"clock_preview","top":"{}","copies":{{{}}},"bsyn":{},)"
                            R"("clock_rc":"{}","clock_audit":{},"setup_summary":{},"clock_feedback":{}}})",
                            json_escape_min(top), copies, backsynth_report, json_escape_min(clock_estimate.parasitics->identity),
                            livehd::timing::fast::clock_audit_json(*timer, feedback),
                            livehd::timing::fast::setup_summary_json(*timer->engine(), *timer->bound(), true), prediction.empty() ? "null" : prediction);
          if (clock_trial) {
            res.qor_json.pop_back();
            res.qor_json += R"(,"clock_sources":)" + clock_sources_json(*clock_trial) + "}";
          }
          res.recipe_steps.emplace_back("pass.place.clock_preview");
          return;
        }
        place_options.clock_net_drivers = std::make_shared<const livehd::placement::Clock_driver_pins>(std::move(tree.drivers));
        physical_clock_ready = place_options.has_physical_clock_tree();
        if (physical_clock_ready) {
          std::ofstream handoff(clock_sdc_path);
          handoff.exceptions(std::ios::badbit | std::ios::failbit);
          if (!clock_constraints.empty()) {
            handoff << clock_constraints << '\n';
          }
          handoff << "set_propagated_clock [all_clocks]\n";
          handoff.close();
          if (!sdc.empty()) {
            timing_options.dict["files"] = sta_liberty + "," + clock_sdc_path;
            timing_options.set_stage_labels(timing_options.dict);
            timing_session.set_timing_files(timing_options.dict.at("files"));
          }
          if (fast_ranker) {
            fast_ranker->propagate_clocks();
          }
        }
        res.recipe_steps.emplace_back(std::format("{}.buffers={}", stage, tree.buffers.size()));
      };
      if (!macro_plan_only && !clock_resume && (sizes_placement() || terminal_resize || run_timing_place || terminal_resynth || experimental_repair)) {
        // Every round/trial below re-runs placement (and resynth a fresh ABC frame
        // per cone): keep their output off the protocol stdout, as for fp_plan.frame.
        phase_step = "final_plan.optimize";
        phase_log = next_log_path(opts, phase_step);
        set_crash_context(phase_step, phase_log);
        try {
          Stdout_to_log redirect(phase_log);
          if (initial_pcrs_clock) {
            build_clock(false);
            if (physical_clock_ready) {
              // Size and repair against the legalized physical clock and its routed-net estimates.
              auto clock_options = place_options;
              // This legalized clock feeds further mapped-netlist placement rounds.
              // The final legalization owns the physical-only grid, tap cells and supply pins.
              clock_options.handoff_taps = false;
              clock_options.pg = "off";
              clock_options.pg_channels.clear();
              clock_options.output_dir += "/clock_initial";
              initial_clock_placement = livehd::placement::finalize_placement(placed, clock_options, evaluate, {});
              placed = std::move(initial_clock_placement.placed);
              timed_placement.timing = std::move(initial_clock_placement.timing);
              note_wire("clock_initial");
            }
          }
          if (run_timing_place) {
            Phase_timer phase(res, "final_plan.timing_driven");
            timed_placement = livehd::placement::timing_place(std::move(placed), place_options, evaluate, timing_rounds, std::move(timed_placement.timing),
                                                              admit_refinement);
            placed = std::move(timed_placement.placed);
            res.recipe_steps.emplace_back("final_plan.timing_driven");
            note_wire("timing_driven");
          }
          if (place_options.boundarypins.enabled) {
            // The region refinements (bus order, boundary pins, pin alignment) are pre-legalization steps: once the
            // timing-driven placement has converged, run them exactly once, and let timing react if they moved cells.
            {
              Phase_timer phase(res, "final_plan.regions");
              region_refined = livehd::placement::refine_regions(std::move(placed), place_options, evaluate);
              placed = std::move(region_refined.placed);
              res.recipe_steps.emplace_back("final_plan.regions");
              note_wire("regions");
            }
            timed_placement.timing = std::move(region_refined.timing);
            // A timing-driven placement that ran out of GP budget before converging was refused; the one after the
            // refinement starts from nearly the same placement and weights, with the same budget (159 s on minion).
            if (run_timing_place && region_refined.moved_cells > 0 && !timed_placement.gp_unconverged) {
              Phase_timer phase(res, "final_plan.timing_driven_regions");
              auto kick_options = place_options;
              kick_options.output_dir += "/regions";  // its rounds next to the refinement, not over the first rounds
              timing_kick = livehd::placement::timing_place(std::move(placed), kick_options, evaluate, timing_rounds, std::move(timed_placement.timing),
                                                            admit_refinement);
              placed = std::move(timing_kick.placed);
              timed_placement.timing = std::move(timing_kick.timing);
              res.recipe_steps.emplace_back("final_plan.timing_driven_regions");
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
          if (sizes_placement()) {
            Phase_timer phase(res, "final_plan.size");
            const auto spent = detailed_count();
            size_placement(timed_placement.timing, false);
            if (!terminal_resize) {  // a routed run: the evaluations stay for the steps after it
              steps_evaluations -= int64_t(detailed_count()) - int64_t(spent);
            }
            res.recipe_steps.emplace_back("final_plan.size");
            note_wire("size");
          }
          if (terminal_resize && place_options.resize_engine == "new") {
            Phase_timer phase(res, "final_plan.resize");
            repaired = livehd::placement::resize_placed(std::move(placed), place_options, evaluate);
            placed = std::move(repaired.placed);
            res.recipe_steps.emplace_back("final_plan.resize");
            note_wire("resize");
          } else if (terminal_resize) {
            Phase_timer phase(res, "final_plan.resize");
            repaired = livehd::placement::repair_buffers(std::move(placed), place_options, evaluate, livehd::placement::Repair_scope::sizing,
                                                         std::move(timed_placement.timing), admit_sizing);
            placed = std::move(repaired.placed);
            res.recipe_steps.emplace_back("final_plan.resize");
            note_wire("resize");
          }
          if (terminal_resize && place_options.resize_engine != "new") {
            Phase_timer phase(res, "final_plan.repair");
            design_repaired = livehd::placement::repair_buffers(
                std::move(placed), place_options, evaluate, livehd::placement::Repair_scope::design_after_sizing, std::move(repaired.timing), admit_buffering);
            placed = std::move(design_repaired.placed);
            res.recipe_steps.emplace_back("final_plan.repair");
            note_wire("repair");
          }
          // Whole-color resynthesis, timing call. The first sizing and buffering pass has run, so each color's boundary
          // times are real. A color on a failing path gets a new body mapped against them and is placed again alone;
          // the repair loop below then re-places warm, sizes and buffers it like everything else.
          if (place_options.color_resynth && terminal_resynth && !experimental_repair && !place_options.mutation_policy().no_resynthesis) {
            Phase_timer phase(res, "final_plan.color_resynth");
            auto& carried = terminal_resize ? (place_options.resize_engine == "new" ? repaired.timing : design_repaired.timing) : timed_placement.timing;
            auto request = color_request(livehd::placement::Color_request::Goal::timing);
            auto colored
                = livehd::placement::resynthesize_colors(std::move(placed), place_options, evaluate, color_flows, request, std::move(carried), admit_color);
            placed = std::move(colored.placed);
            carried = std::move(colored.timing);
            color_serial += static_cast<unsigned>(colored.colors_tried.size()) * static_cast<unsigned>(color_flows.size());
            repair_loop_keep.push_back(std::move(colored));
            res.recipe_steps.emplace_back("final_plan.color_resynth");
            note_wire("color_resynth");
          }
          // Repair loop: buffers and sizes change the timing picture and, once they exist, the placement they were
          // computed for is stale. Re-place with the weights of the repaired result (a new buffer is a timed net, so
          // its slack rank pulls it to its loads), repair again, and keep the iteration only while it improves timing.
          // Each iteration may use a larger multiple of the growth allowance: the loop stops when more does not help.
          if (!experimental_repair && run_resize && place_options.resize_engine != "new" && place_options.repair_iterations > 0 && design_repaired.timing
              && !design_repaired.timing->ranking_only) {
            Phase_timer phase(res, "final_plan.repair_loop");
            auto best_timing = *design_repaired.timing;
            repair_loop_report = "[";
            // Detailed evaluations one iteration may use: half for the placement kick and sizing, half for
            // buffering, which would otherwise find the count spent when its turn comes.
            constexpr size_t loop_allowance = 10;
            for (unsigned it = 0; it < place_options.repair_iterations; ++it) {
              if (best_timing.wns && *best_timing.wns >= 0) {
                break;
              }
              auto iter_options = place_options;
              iter_options.output_dir += "/repair_loop_" + std::to_string(it);
              if (place_options.growth_budget) {
                iter_options.growth_budget = std::make_shared<livehd::placement::Growth_budget>(*place_options.growth_budget);
                iter_options.growth_budget->fraction = place_options.growth_budget->fraction * (it + 2);
              }
              const auto base = detailed_count();
              const livehd::placement::Trial_admission admit_iteration
                  = [&] { return !place_options.mutation_policy().no_sizing && detailed_count() - base < loop_allowance / 2; };
              Own_allowance loop_buffering;
              const livehd::placement::Trial_admission admit_loop_buffering = [&] {
                const size_t used = detailed_count();
                if (!loop_buffering.started) {
                  loop_buffering.started = true;
                  loop_buffering.base = used;
                }
                return !place_options.mutation_policy().no_buffer_edits && used - loop_buffering.base < loop_allowance / 2;
              };
              const auto before_wns = best_timing.wns.value_or(0), before_tns = best_timing.tns.value_or(0);
              // a rejected iteration takes its reset-tree depth decisions back with its placement
              const auto pcrs_before = place_options.pcrs_depth ? std::optional{*place_options.pcrs_depth} : std::nullopt;
              auto kick = livehd::placement::timing_place(placed, iter_options, evaluate, 1, best_timing, admit_iteration);
              auto sized = livehd::placement::repair_buffers(std::move(kick.placed), iter_options, evaluate, livehd::placement::Repair_scope::sizing,
                                                             std::move(kick.timing), admit_iteration);
              auto again
                  = livehd::placement::repair_buffers(std::move(sized.placed), iter_options, evaluate, livehd::placement::Repair_scope::design_after_sizing,
                                                      std::move(sized.timing), admit_loop_buffering);
              repair_loop_keep.push_back(std::move(kick));
              repair_loop_keep.push_back(std::move(sized));
              const bool better = again.timing && livehd::placement::timing_improves(best_timing, *again.timing);
              repair_loop_report += std::format(
                  "{}{{\"iteration\":{},\"growth_fraction\":{},\"wns_before\":{},\"tns_before\":{},"
                  "\"wns_after\":{},\"tns_after\":{},\"accepted\":{}}}",
                  it ? "," : "", it, iter_options.growth_budget ? iter_options.growth_budget->fraction : 0.0, before_wns, before_tns,
                  again.timing ? again.timing->wns.value_or(0) : 0.0, again.timing ? again.timing->tns.value_or(0) : 0.0, better);
              if (!better) {
                if (pcrs_before) {
                  *place_options.pcrs_depth = *pcrs_before;
                }
                repair_loop_keep.push_back(std::move(again));
                break;
              }
              placed = std::move(again.placed);
              best_timing = *again.timing;
              repair_loop_keep.push_back(std::move(again));
              // Keep a round that gains less than 1% of the slack that is still missing, but do not pay for another one.
              const double wns_gain = best_timing.wns.value_or(0) - before_wns, tns_gain = best_timing.tns.value_or(0) - before_tns;
              if (wns_gain <= -.01 * before_wns && tns_gain <= -.01 * before_tns) {
                break;
              }
            }
            repair_loop_report += "]";
            design_repaired.timing = std::move(best_timing);  // the prior of the final legalization
            res.recipe_steps.emplace_back("final_plan.repair_loop");
            note_wire("repair_loop");
          }
          // Electrical cleanup: once setup is met, the slew/capacitance violations left (wide nets the timing repair had
          // no reason or no room to split) get one tree sweep with the electrical allowance (synth.place.growth.electrical)
          // open. Transactional like every sweep: fresh STA must keep setup met and lower the electrical excess.
          if (place_options.buffer_repair_allowed() && !experimental_repair && run_resize && place_options.resize_engine != "new"
              && place_options.growth_electrical > 0 && design_repaired.timing && !design_repaired.timing->ranking_only && design_repaired.timing->wns
              && (*design_repaired.timing->wns >= 0 || place_options.repair_electrical_any_wns)
              && (design_repaired.timing->violations > 0 || design_repaired.timing->electrical_excess > 1e-6 || place_options.repair_fanout_limit > 0
                  || place_options.repair_split_wire_um > 0)
              && !place_options.mutation_policy().no_buffer_edits) {
            Phase_timer phase(res, "final_plan.repair_electrical");
            auto cleanup = livehd::placement::repair_buffers(std::move(placed), place_options, evaluate, livehd::placement::Repair_scope::forest,
                                                             design_repaired.timing, {});
            placed = std::move(cleanup.placed);
            if (cleanup.timing) {
              design_repaired.timing = std::move(cleanup.timing);
            }
            repair_loop_keep.push_back(std::move(cleanup));
            res.recipe_steps.emplace_back("final_plan.repair_electrical");
            note_wire("repair_electrical");
          }
          if (terminal_resynth && !place_options.mutation_policy().no_resynthesis) {
            auto prior = terminal_resize ? (place_options.resize_engine == "new" ? std::move(repaired.timing) : std::move(design_repaired.timing))
                                         : std::move(timed_placement.timing);
            if (cones_after_final()) {  // nothing is cut here: the timing goes on to the final solve as it is
              resynthesized.placed = std::move(placed);
              resynthesized.timing = std::move(prior);
            } else {
              Phase_timer phase(res, "final_plan.resynth");
              resynthesized = livehd::placement::resynthesize_cones(
                  std::move(placed), place_options, evaluate, color_mapper(cone_provider), std::move(prior),
                  // Cones planned on the incremental timer need one evaluation to bring the
                  // timer to this placement and one per confirmation: they keep that much when the shared budget is
                  // spent.
                  place_options.resynth_mffc
                      ? livehd::placement::Trial_admission([&, base = detailed_count()] { return admit_trial() || detailed_count() - base < 4; })
                      : admit_trial,
                  "resynth", cone_alternative, depth_candidate);
              res.recipe_steps.emplace_back("final_plan.resynth");
            }
            placed = std::move(resynthesized.placed);
            note_wire("resynth");
          }
          if (place_options.satlegalize) {
            // The last pre-legalization step: nothing resizes after it, and it does not re-run timing-driven placement.
            Phase_timer phase(res, "final_plan.satlegalize");
            sat_aligned = livehd::placement::sat_align_placed(std::move(placed), place_options, evaluate);
            placed = std::move(sat_aligned.placed);
            sat_step_ran = true;
            res.recipe_steps.emplace_back("final_plan.satlegalize");
            note_wire("satlegalize");
          }
        } catch (const livehd::placement::Placement_area_restart&) {
          throw;  // the whole command runs again with a larger core (synth_command)
        } catch (const std::exception& e) {
          if (density_failure(e, place_options)) {
            // Timing and boundary refinements can exhaust row space after the
            // initial placement. Give them the same automatic growth policy.
            const double utilization = place_options.utilization * place_options.area_step;
            std::fprintf(stderr, "lhd synth: %s%s; placement optimization requests utilization %.3f\n", e.what(), density_cause(e).c_str(), utilization);
            throw livehd::placement::Placement_area_restart(utilization, std::min(place_options.density, utilization + .05));
          }
          fail_physical(opts, {"unsupported", std::string("placement optimization failed: ") + e.what(), "see " + phase_log});
        }
        phase_step.clear();
        phase_log.clear();
        set_crash_context({}, {});
        if (flow_steps) {
          flow_steps->mark_done("final_plan.optimize");
        }
      }
      // the timing the final legalization would take as its prior (when no physical clock replaces it): not
      // checkpointed, so an entry that would need it cannot continue into global_router
      const auto final_prior = [&]() -> const std::optional<livehd::placement::Timing_feedback>& {
        return sat_step_ran       ? sat_aligned.timing
               : terminal_resynth ? resynthesized.timing
               : terminal_resize  ? (place_options.resize_engine == "new" ? repaired.timing : design_repaired.timing)
                                  : timed_placement.timing;
      };
      // synth.place.window.*: a windowed macro move on the placed state before the final clock tree (window_edit,
      // pass/place/repair.hpp). The final clock tree and legalization then run as usual, without the route-aware
      // placement rounds: those re-place the whole design, and the window's exterior stays where it is.
      if (const auto move = synth_set(opts, "place.window.move", ""); !move.empty()) {
        if (!clock_resume || legal_resume || route_resume) {
          throw Lhd_error{"usage", "synth.place.window.move edits a finished run's checkpoint",
                          std::format("restart a --set lhd.steps=light workdir with --from {}", clock_entry)};
        }
        livehd::placement::Window_edit window;
        const auto y_at = move.rfind(',');
        const auto x_at = y_at == std::string::npos || y_at == 0 ? std::string::npos : move.rfind(',', y_at - 1);
        const auto coordinate = [&](const std::string& text) {
          char* end = nullptr;
          const auto value = std::strtod(text.c_str(), &end);
          if (text.empty() || *end != '\0' || !std::isfinite(value)) {
            throw Lhd_error{"usage", "invalid synth.place.window.move: " + move, "expected NAME,X_UM,Y_UM"};
          }
          return value;
        };
        if (x_at == std::string::npos || x_at == 0) {
          throw Lhd_error{"usage", "invalid synth.place.window.move: " + move, "expected NAME,X_UM,Y_UM"};
        }
        window.macro = move.substr(0, x_at);
        window.x_um = coordinate(move.substr(x_at + 1, y_at - x_at - 1));
        window.y_um = coordinate(move.substr(y_at + 1));
        window.apply = truthy(synth_set(opts, "place.window.apply", "true"));
        window.unbuffer = truthy(synth_set(opts, "place.window.unbuffer", "false"));
        window.margin_um = coordinate(synth_set(opts, "place.window.margin_um", "5"));
        window.iterations = static_cast<unsigned>(std::clamp(std::atoi(synth_set(opts, "place.window.iterations", "1").c_str()), 1, 10000));
        window.rounds = static_cast<unsigned>(std::clamp(std::atoi(synth_set(opts, "place.window.rounds", "2").c_str()), 0, 8));
        Phase_timer phase(res, "final_plan.window_edit");
        phase_step = "final_plan.window_edit";
        phase_log = next_log_path(opts, phase_step);
        set_crash_context(phase_step, phase_log);
        try {
          Stdout_to_log redirect(phase_log);
          // A saved fixed pose of the edited macro moves with it: for the window edit and every later placement step.
          if (window.apply && place_options.fixed_macro_poses) {
            auto poses = *place_options.fixed_macro_poses;
            for (auto& pose : poses) {
              if (pose.name == window.macro) {
                pose.x_um = window.x_um;
                pose.y_um = window.y_um;
              }
            }
            place_options.fixed_macro_poses = std::make_shared<const std::vector<livehd::placement::Macro_pose>>(std::move(poses));
          }
          auto edited = livehd::placement::window_edit(std::move(placed), place_options, window, evaluate);
          placed = std::move(edited.placed);
          res.recipe_steps.emplace_back("final_plan.window_edit " + edited.report);
          repair_loop_keep.push_back(std::move(edited));
        } catch (const std::exception& e) {
          throw Lhd_error{"unsupported", std::string("window edit failed: ") + e.what(), "see " + phase_log};
        }
        phase_step.clear();
        phase_log.clear();
        set_crash_context({}, {});
        place_options.legroute = false;
      }
      if (flow_steps && build_pcrs_clock && !clock_resume && !flow_steps->before_from(clock_entry)) {
        save_clock_entry(placed, clock_entry, final_prior().has_value());
      }
      if (flow_steps && !clock_resume) {
        flow_steps->stop_after("final_plan.optimize");  // --until final_plan.optimize (or earlier): the clock entry is written
      }
      if (build_pcrs_clock && !place_options.clock_after_gr && !legal_resume && !route_resume) {
        // The final tree gets the same containment as the first one: its output stays off the protocol stdout, a crash names
        // the phase and its log, and a failure of the build is an error of this step, not an internal one.
        phase_step = "final_plan.clock_tree";
        phase_log = next_log_path(opts, phase_step);
        set_crash_context(phase_step, phase_log);
        try {
          Stdout_to_log redirect(phase_log);
          build_clock(true);
          if (planning) {
            set_crash_context({}, {});
            return;
          }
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
        if (flow_steps) {
          // the step's own output, as it left the step (later steps add the final leaf geometry to place/pcrs_clock.json)
          std::error_code ec;
          fs::create_directories(flow_steps->dir(clock_entry) / "out", ec);
          fs::copy_file(fs::path(place_options.output_dir) / "pcrs_clock.json", flow_steps->dir(clock_entry) / "out/pcrs_clock.json",
                        fs::copy_options::overwrite_existing, ec);
        }
      }
      if (flow_steps && (place_options.optimization_pending || experimental_repair) && !legal_resume && !route_resume && entry_complete
          && !flow_steps->before_from(legal_entry)) {
        save_clock_entry(placed, legal_entry, final_prior().has_value());
      }
      if (flow_steps && build_pcrs_clock && !legal_resume) {
        flow_steps->stop_after(clock_entry);  // --until (or --only) final_plan.clock_tree: pcrs_clock.json is written
      }
      if (clock_resume && !route_resume && entry_prior_timing && !physical_clock_ready) {
        throw Lhd_error{"checkpoint",
                        "the restarted final legalization would take the repair's timing as its prior, which is not checkpointed "
                        "(no physical clock tree replaced it)",
                        "rerun the flow"};
      }
      if (place_options.full && !macro_plan_only) {
        livehd::placement::flow_trace::enter("global_router");
      }
      if (place_options.optimization_pending || experimental_repair) {
        lhd::steps::Step_scope global_router_step("global_router");
        const auto final_log = next_log_path(opts, "global_router");
        Stdout_to_log redirect(final_log);
        // Intermediate timing and repair borrowed Result::parasitics. Persist
        // the accepted final geometry before saving or invoking standalone STA.
        place_options.persist_parasitics = true;
        auto prior = sat_step_ran       ? std::move(sat_aligned.timing)
                     : terminal_resynth ? std::move(resynthesized.timing)
                     : terminal_resize  ? (place_options.resize_engine == "new" ? std::move(repaired.timing) : std::move(design_repaired.timing))
                                        : std::move(timed_placement.timing);
        if (physical_clock_ready) {
          prior.reset();  // The pre-CTS timing excluded control paths.
        }
        // Whole-color resynthesis, area call: on a fixed core, cells that do not fit first get area back from the colors
        // (smaller bodies, no timing loss), then the legalizer gives up its padding, and only then may a smaller body
        // cost timing. Fitting comes before timing; a generated core grows instead (Placement_area_restart).
        const bool color_area = place_options.color_resynth && !experimental_repair && !place_options.mutation_policy().no_resynthesis
                                && !(place_options.allow_increase_area && place_options.generated_core);
        std::string unfit;
        const auto finalize = [&](std::optional<livehd::placement::Timing_feedback> with) {
          try {
            finalized = livehd::placement::finalize_placement(placed, place_options, evaluate, std::move(with));
            return true;
          } catch (const livehd::placement::Placement_area_restart&) {
            throw;  // a generated core grows (synth_command)
          } catch (const livehd::placement::Terminal_legalize_unfit& e) {
            if (!color_area) {
              fail_physical(opts, {"unsupported", std::string("final legalization failed: ") + e.what(), "see the final placement diagnostic in " + final_log});
            }
            unfit = e.what();
            return false;
          } catch (const std::bad_alloc&) {
            throw;  // lhd_main reports the RAM ceiling and its override.
          } catch (const std::exception& e) {
            if (density_failure(e, place_options)) {  // a node the inflation made larger than the core: a generated core grows
              const double utilization = place_options.utilization * place_options.area_step;
              std::fprintf(stderr, "lhd synth: final legalization: %s%s; placement restarts at utilization %.3f\n", e.what(), density_cause(e).c_str(),
                           utilization);
              throw livehd::placement::Placement_area_restart(utilization, std::min(place_options.density, utilization + .05));
            }
            fail_physical(opts, {"unsupported", std::string("final legalization failed: ") + e.what(), "see the final placement diagnostic in " + final_log});
          }
        };
        const auto shrink = [&](livehd::placement::Color_request::Goal goal) {
          auto request = color_request(goal);
          auto smaller = livehd::placement::resynthesize_colors(std::move(placed), place_options, evaluate, color_flows, request, {}, {});
          placed = std::move(smaller.placed);
          color_serial += static_cast<unsigned>(smaller.colors_tried.size()) * static_cast<unsigned>(color_flows.size());
          color_area_done.insert(smaller.colors_tried.begin(), smaller.colors_tried.end());
          const bool any = !smaller.colors.empty();
          auto timing = std::move(smaller.timing);
          repair_loop_keep.push_back(std::move(smaller));
          res.recipe_steps.emplace_back("global_router.color_resynth_area");
          return std::pair{any, std::move(timing)};
        };
        place_options.terminal_unfit_keeps_padding = color_area;
        bool fits = finalize(std::move(prior));
        for (int round = 0; !fits && round < 3; ++round) {
          auto [any, timing] = shrink(livehd::placement::Color_request::Goal::area);
          if (!any) {
            break;
          }
          fits = finalize(std::move(timing));
        }
        if (!fits) {
          place_options.terminal_unfit_keeps_padding = false;
          fits = finalize({});
        }
        if (!fits) {
          color_area_done.clear();  // a color that kept its timing may now give it up
          auto [any, timing] = shrink(livehd::placement::Color_request::Goal::area_any);
          fits = any && finalize(std::move(timing));
        }
        place_options.terminal_unfit_keeps_padding = false;
        if (!fits) {
          fail_physical(opts, {"unsupported", "final legalization failed: " + unfit, "see the final placement diagnostic in " + final_log});
        }
        // The clock stage: on the frame the final solve made (rows, taps, power grid)
        // the router sites only the clocked cells and routes only the clock nets. Those cells go back into the frame
        // from before the final solve as FIXED, and the final solve (with its global-route rounds) runs again around
        // them: from here on only combinational cells move. The clock wires are attached to the frame the router gets.
        if (finalized.placed.buffer_plan) {
          place_options.legroute_options.retained_tile_width = finalized.placed.buffer_plan->tile_w;
        }
        if (late_resize && run_sta && finalized.placed.stable_global_route) {
          Phase_timer resize_phase(res, "global_router.resize");
          const auto cuts = place_options.pcrs_depth && place_options.pcrs_depth->max_depth && livehd::placement::pcrs_active(place_options)
                                ? livehd::placement::reset_timing_cuts(finalized.placed)
                                : std::set<std::string>{};
          const auto size_timing = [&](const livehd::placement::Result& frame) { return evaluate_frame(frame, &cuts); };
          const auto timing = size_timing(finalized.placed);
          auto sized = livehd::placement::resize_at_global_route(finalized.placed, place_options, timing, size_timing);
          finalized.timing = std::move(sized.timing);
          res.recipe_steps.emplace_back(std::format("global_router.resize.proposed={}.accepted={}", sized.proposed, sized.accepted));
          std::ofstream(root + "/place/gr_resize.json") << std::format(
              "{{\"proposed\":{},\"batches\":{},\"accepted\":{},\"larger_footprints\":{},\"smaller_footprints\":{},\"accepted_footprint_delta_um2\":{},"
              "\"area_before\":{},\"area_after\":{},\"wns_before\":{},\"wns_after\":{},\"reason\":\"{}\"}}",
              sized.proposed, sized.batches, sized.accepted, sized.larger_footprints, sized.smaller_footprints, sized.accepted_footprint_delta_um2, timing.area,
              finalized.timing->area, timing.wns.value_or(0), finalized.timing->wns.value_or(0), sized.report);
        }
        // Reset pipeline stages clocked from the unconditional domain are real clock loads.
        // Build and retarget them on the accepted grid before PCRS selects and routes its clock tree.
        const auto realize_late_reset = [&] {
          Phase_timer reset_phase(res, "global_router.realize_reset");
          livehd::placement::realize_reset_distribution(placed, place_options);
          auto reset_timing = evaluate(placed);
          while (placed.pcrs_stats && place_options.pcrs_depth && reset_timing.wns.value_or(0) < 0
                 && !livehd::pcrs::retarget_for_wns(*placed.pcrs_stats, reset_timing.path, *place_options.pcrs_depth).empty()) {
            livehd::placement::realize_reset_distribution(placed, place_options);
            reset_timing = evaluate(placed);
          }
          res.recipe_steps.emplace_back(std::format("global_router.realize_reset.nets={}", placed.late_reset_nets.size()));
          return reset_timing;
        };
        // A failed gate still publishes its placement, QoR and detailed failure through the normal route stop.
        late_gate_blocked = place_options.buffers_after_gr && !finalized.placed.stable_global_route;
        if (planning && place_options.clock_after_gr && late_gate_blocked) {
          fail_physical(opts, {"unsupported", "provisional PCRS clock blocked by global routing capacity", ""});
        }
        if (place_options.clock_after_gr && !late_gate_blocked) {
          placed = std::move(finalized.placed);
          if (place_options.reset_after_gr) {
            (void)realize_late_reset();
          }
          const auto before = placed.floorplan;
          const auto wires = placed.parasitics;
          build_clock(true);
          if (planning) {
            set_crash_context({}, {});
            return;
          }
          if (!placed.parasitics) {
            placed.parasitics = wires;  // a tree that replaces earlier clock buffers drops the wires of the whole netlist
          }
          livehd::placement::refresh_changed_parasitics(placed, before, place_options);
          finalized.placed = std::move(placed);
          finalized.timing.reset();
        }
        if (run_route && !late_gate_blocked && (place_options.clock_after_gr || truthy(synth_set(opts, "clock.route_stage", "false")))) {
          Phase_timer clock_phase(res, "global_router.clock_route");
          fs::create_directories(route_dir);
          livehd::routing::Frame creq;
          creq.input_def = root + "/place/out.def";
          creq.output_def = (route_dir / "clock.def").string();
          creq.floorplan = std::make_shared<const livehd::physical::Floorplan>(finalized.placed.floorplan);
          for (const auto& lef : place_options.lefs) {
            creq.lefs.push_back(lef);
          }
          if (const auto proxy = fs::path(root) / "place/memory_proxies.lef"; fs::is_regular_file(proxy)) {
            creq.lefs.push_back(proxy.string());
          }
          std::vector<std::string> cargs{"--hweight",
                                         "1.05",
                                         "--via-cost",
                                         "120",
                                         "--pd-alpha",
                                         "0.3",
                                         "--budget",
                                         "300000",
                                         "--ripup",
                                         "3",
                                         "--rip-width",
                                         "6",
                                         "--final-passes",
                                         "6",
                                         "--reserve",
                                         "--prelegal",
                                         "--flop-reach",
                                         "0",
                                         "--clock-stage",
                                         "--watchdog-s",
                                         synth_set(opts, "dr.watchdog_s", "86400")};
          if (place_options.clock_after_gr) {
            auto guide_options = place_options;
            guide_options.legroute_options.keep_edge_capacity = true;
            guide_options.legroute_options.retained_guides = finalized.placed.buffer_plan;
            creq.gcell_hints = std::make_shared<livehd::gcell::Hints>(livehd::placement::global_route_hints(*creq.floorplan, guide_options));
            cargs.emplace_back("--gcell-bind");
            if (truthy(synth_set(opts, "dr.gcell_repair", "auto"))) {
              cargs.emplace_back("--gcell-repair");
            }
          }
          // The clocked cells come back into the placement as FIXED, where the placer's legality holds: they keep out
          // of the macro halos.
          if (const auto& rows = creq.floorplan->rows; !rows.empty()) {
            const auto& lef = place_options.technology().lef;
            const auto site = lef.sites.find(rows.front().site);
            if (site != lef.sites.end()) {
              const auto [hx, hy] = livehd::placement::placement_cell_halo(place_options, site->second, creq.floorplan->dbu);
              if (hx > 0 || hy > 0) {
                cargs.insert(cargs.end(), {"--macro-halo", std::format("{},{}", hx, hy)});
              }
            }
          }
          // the landings of the data pins of the clocked cells are guarded as in the signal route
          if (const auto guard = synth_set(opts, "dr.pin_guard", "10"); guard != "0") {
            cargs.insert(cargs.end(), {"--pin-guard", guard});
          }
          livehd::routing::Outcome cres;
          try {
            cres = livehd::routing::route_frame(creq, synth_route_settings(opts, cargs, place_options));
          } catch (const std::exception& e) {
            fail_physical(opts, {"unsupported", std::string("clock stage routing failed: ") + e.what(), "see " + route_dir.string()});
          }
          std::ofstream(route_dir / "clock_stats.json") << cres.stats << '\n';
          clock_stubs = std::move(cres.edge_stubs);
          auto clock_fp = livehd::physical::read_def(creq.output_def);
          std::unordered_map<std::string, const livehd::physical::Component*> sited;
          for (const auto& c : clock_fp.components) {
            sited.emplace(c.name.str(), &c);
          }
          std::set<std::string> clocked;
          size_t clock_nets = 0, clock_nets_routed = 0;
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
            // Keep their cells fixed. The signal route retries the remaining clock nets.
            std::fprintf(stderr, "lhd synth: clock stage left %zu of %zu clock nets unrouted; the signal route takes them\n", clock_nets - clock_nets_routed,
                         clock_nets);
          }
          size_t fixed = 0, absent = 0;
          auto& clock_frame = place_options.buffers_after_gr ? finalized.placed.floorplan : placed.floorplan;
          for (auto& c : clock_frame.components) {
            if (!clocked.contains(c.name.str())) {
              continue;
            }
            const auto at = sited.find(c.name.str());
            if (at == sited.end()) {
              ++absent;
              continue;
            }
            if (learn_realization && creq.gcell_hints) {
              const auto& grid = *creq.gcell_hints;
              const auto& pos = at->second->place;
              const auto cx = pos.x + pos.width / 2, cy = pos.y + pos.height / 2;
              if (grid.gcell_of(c.place.x + c.place.width / 2, c.place.y + c.place.height / 2) != grid.gcell_of(cx, cy)) {
                const auto& storage = place_options.technology().cells;
                for (const auto* family : {&storage.dffs, &storage.async_dffs}) {
                  if (std::ranges::any_of(*family, [&](const auto& flop) { return flop.name == c.macro; })) {
                    learned.flop_targets[c.name.str()] = {cx, cy};
                  }
                }
              }
            }
            c.place.x = at->second->place.x;
            c.place.y = at->second->place.y;
            c.place.orientation = at->second->place.orientation;
            c.place.status = livehd::physical::Status::FIXED;
            ++fixed;
          }
          if (fixed != clocked.size()) {
            throw Lhd_error{"unsupported",
                            std::format("clock stage: {} of {} clocked cells are not in the placement frame ({} without a site)", clocked.size() - fixed,
                                        clocked.size(), absent),
                            "see " + creq.output_def};
          }
          // The rows as the first solve cut them around the macros. From the uncut rows the second solve would keep
          // whole every row with a fixed cell in it (cut_macro_rows keeps an imported frame's rows), run rows through
          // the macros, and build another power grid under the clock wires, potentially shorting them to power.
          if (place_options.buffers_after_gr) {
            livehd::placement::refresh_changed_parasitics(finalized.placed, *creq.floorplan, place_options);
          } else {
            placed.floorplan.rows = finalized.placed.floorplan.rows;
            // Seed the second solve with the cell positions after global routing spread them. A fresh placement
            // session starts without that spreading history.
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
              fail_physical(
                  opts, {"unsupported", "final legalization around the fixed clock failed: " + unfit, "see the final placement diagnostic in " + final_log});
            }
          }
          // The clock wires were routed against the power grid of the first solve; the second must build the same one.
          {
            const auto& before = creq.floorplan->special_nets;
            const auto& after = finalized.placed.floorplan.special_nets;
            bool same = before.size() == after.size() && creq.floorplan->rows.size() == finalized.placed.floorplan.rows.size();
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
          size_t attached = 0, moved = 0;
          std::unordered_map<std::string, std::string> renamed;  // clock-stage net name -> its name in the final frame
          for (auto& n : finalized.placed.floorplan.nets) {
            if (const auto it = routed_clock.find(key_of(n)); it != routed_clock.end()) {
              n.wires = it->second->wires;
              n.use = it->second->use;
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
                            std::format("clock stage: {} of {} routed clock nets kept their wires, {} fixed clocked cells moved in the final solve", attached,
                                        clock_nets_routed, moved),
                            "see " + creq.output_def};
          }
          res.recipe_steps.emplace_back(std::format("global_router.clock_route.cells={}.nets={}.routed={}", fixed, clock_nets, clock_nets_routed));
          res.outputs.push_back(creq.output_def);
        }
        placed = std::move(finalized.placed);
        if (!late_gate_blocked && place_options.clock_after_gr && place_options.plan_global_buffers && placed.buffer_plan && !placed.buffer_plan->buffers.empty()) {
          const auto planned = livehd::placement::global_buffer_plan_size(placed.buffer_plan->buffers, place_options.technology().lef);
          auto guide_options = place_options;
          auto& drive = guide_options.legroute_options.buffer_drive;
          drive = livehd::placement::global_buffer_drive(place_options, *placed.graph, &placed.floorplan);
          if (opts.stats) {
            std::print(stderr, "late buffer plan after clock siting: {} cells / {:.6f} um2 planned, {} cells / {:.6f} um2 available\n", planned.cells,
                       planned.area_um2, drive.max_cells, drive.area_budget);
          }
          const auto clock_timing = evaluate(placed);
          const bool clock_branch = livehd::placement::legroute_plan_has_clock(placed.buffer_plan->buffers, clock_timing);
          if (clock_branch && opts.stats) {
            std::fputs("late buffer plan: refreshing data branches after a planned pin joined the propagated clock tree\n", stderr);
          }
          if (clock_branch || planned.cells > drive.max_cells || planned.area_um2 > drive.area_budget + 1e-9) {
            guide_options.legroute_options.keep_edge_capacity = true;
            // This is another real-capacity verdict. Keep the accepted guides and the gate's rescue budget
            // for changed nets, and spend the remaining buffer area in post-clock timing order.
            guide_options.legroute_options.retained_guides = placed.buffer_plan;
            guide_options.legroute_options.rescue_pops = guide_options.legroute_rescue_pops;
            livehd::placement::Legroute_plan_report checked;
            auto updated = livehd::placement::clock_sited_buffer_plan(placed, guide_options, clock_timing, evaluate, checked);
            if (checked.overflow_tracks || checked.unrouted || checked.hard_pin_full_gcells || checked.pin_full_gcells || checked.density_full_gcells) {
              const auto shortage
                  = std::format("clock siting left {} overflow tracks, {} unconnected nets, {} hard-pin, {} pin and {} density shortages",
                                checked.overflow_tracks, checked.unrouted, checked.hard_pin_full_gcells, checked.pin_full_gcells, checked.density_full_gcells);
              // The same stop as the gate's, and the same debugging way past it: every net must still have a global route.
              if (!place_options.legroute_continue_on_failure || checked.unrouted) {
                fail_physical(opts, {"unsupported", shortage, final_log});
              }
              std::fprintf(stderr, "lhd synth: %s; synth.place.legroute.continue_on_failure: realizing and routing it anyway (debugging)\n", shortage.c_str());
            }
            placed.buffer_plan = std::make_shared<livehd::gcell::Hints>(std::move(updated));
          }
        }
        std::vector<std::string> planned_roots;
        const auto list_roots = [&](const livehd::gcell::Hints& plan) {
          const auto drivers = std::views::keys(plan.buffers);
          planned_roots.assign(drivers.begin(), drivers.end());
        };
        if (placed.buffer_plan) {
          list_roots(*placed.buffer_plan);
        }
        unsigned inserted_buffers = 0, bypassed_buffers = 0;
        if (place_options.buffers_after_gr && placed.stable_global_route) {
          Phase_timer realization_phase(res, "global_router.realize_buffers");
          auto late = place_options;
          late.realizing_buffers = true;
          if (!sizing_enabled) {
            late.runtime_policy = std::make_shared<livehd::placement::Mutation_policy>(late.mutation_policy());
            late.runtime_policy->no_sizing = true;
          }
          std::optional<livehd::timing::Feedback> predicted;
          const auto direct = placed.parasitics;
          if (virtual_debug || (late.virtual_repeater_model && timing_engine == "fast")) {
            predicted = evaluate(placed);
          }
          virtual_master.clear();
          if (fast_ranker) {
            fast_ranker->set_virtual_default({});
            fast_ranker->set_virtual_roots(nullptr);
          }
          livehd::placement::Virtual_expansion stats;
          const unsigned rounds = late.plan_global_buffers && placed.buffer_plan ? place_options.buffer_replans : 0;
          std::optional<livehd::placement::Result> frame;
          if (rounds) {
            frame = placed;
          }
          auto expanded = livehd::placement::expand_virtual_buffers(std::move(placed), late, evaluate, &stats);
          if (frame) {
            const auto revised
                = livehd::placement::revise_buffer_plan(*frame, place_options, late, evaluate, rounds, opts.stats, expanded, stats, repair_loop_keep);
            if (revised.plans) {
              res.recipe_steps.emplace_back(std::format("global_router.replan_buffers.plans={}.kept={}", revised.plans, revised.kept));
            }
            if (revised.kept) {
              list_roots(*revised.plan);
            }
          }
          placed = std::move(expanded.placed);
          finalized.timing = expanded.timing ? std::move(expanded.timing) : evaluate(placed);
          realized_roots = std::move(expanded.realized_roots);
          inserted_buffers = stats.buffers;
          bypassed_buffers = stats.bypassed;
          if (stats.resized || stats.bypassed) {
            res.recipe_steps.emplace_back(std::format("global_router.realize_buffers.resized={}.bypassed={}", stats.resized, stats.bypassed));
          }
          if (predicted) {
            std::ofstream correlation(late.output_dir + "/virtual_tree_correlation.tsv");
            correlation.exceptions(std::ios::failbit | std::ios::badbit);
            correlation << "driver\tloads\testimated_ps\trealized_ps\n";
            std::set<livehd::Pin_label> measured_roots(realized_roots.begin(), realized_roots.end());
            for (const auto& rc_net : direct->nets) {
              if (!measured_roots.contains(rc_net.driver)) {
                continue;
              }
              std::vector<std::string> loads;
              for (const auto& node : rc_net.nodes) {
                if (!node.pin.empty() && node.pin != rc_net.driver) {
                  loads.push_back(node.pin);
                }
              }
              const auto predicted_ps = root_delays(*predicted, rc_net.driver, loads);
              const auto actual_ps = root_delays(*finalized.timing, rc_net.driver, loads);
              if (predicted_ps >= 0 && actual_ps >= 0) {
                correlation << rc_net.driver << '\t' << loads.size() << '\t' << predicted_ps << '\t' << actual_ps << '\n';
              }
            }
          }
          livehd::placement::write_tree_shapes(placed.floorplan, late, realized_roots, late.output_dir + "/tree_shapes_realized.tsv");
          repair_loop_keep.push_back(std::move(expanded));
          res.recipe_steps.emplace_back(std::format("global_router.realize_buffers.expanded={}.buffers={}", stats.expanded, stats.buffers));
          if (late.pair_virtual_buffers) {
            res.recipe_steps.emplace_back(std::format("global_router.realize_buffers.paired={}", stats.paired_buffers));
          }
        }
        if (!late_gate_blocked && place_options.reset_after_gr && !place_options.clock_after_gr) {
          finalized.timing = realize_late_reset();
          if (!clock_access.empty()) {
            std::set<std::string> wired;
            for (const auto& n : placed.floorplan.nets) {
              if (!n.wires.empty()) {
                wired.insert(n.name.str());
              }
            }
            std::erase_if(clock_access, [&](const auto& n) { return !wired.contains(n.net); });
          }
        }
        if (place_options.buffers_after_gr && placed.stable_global_route) {
          livehd::physical::write_def(placed.floorplan, root + "/place/out.def");
          placed.graph->get_input_node().attr(livehd::attrs::placement_rc).set(livehd::physical::serialize_parasitics(*placed.parasitics));
        }
        // The final solve may place every cell again, for example to leave more room for the router. The strengths were chosen
        // for the wires before it.
        if (sizes_placement() && !finalized.same_wires && !place_options.buffers_after_gr && !physical_clock_ready) {
          Phase_timer size_phase(res, "global_router.size");
          size_placement(finalized.timing, true);
          res.recipe_steps.emplace_back("global_router.size");
        }
        // The cones of the shared targets once more, on the placement that is delivered: the
        // final solve moved the cells, so what the cones were judged on before it is not what the design has now.
        if (cones_after_final()) {
          Phase_timer cone_phase(res, "global_router.resynth");
          auto again = livehd::placement::resynthesize_cones(
              std::move(placed), place_options, evaluate, color_mapper(cone_provider), std::move(finalized.timing),
              [&, base = detailed_count()] { return detailed_count() - base < 4; }, "resynth_final", cone_alternative, depth_candidate);
          placed = std::move(again.placed);
          finalized.timing = std::move(again.timing);
          repair_loop_keep.push_back(std::move(again));
          res.recipe_steps.emplace_back("global_router.resynth");
        }
        // The resize moves (pin swap, clone, guarded area recovery), also on the placement that is delivered. A routed
        // run sizes late (resize_at_global_route, dr.post_size): run_resize is false there and these moves do not run.
        if ((place_options.resize_pin_swap || place_options.resize_clone || place_options.resize_area_recovery) && run_resize && place_options.whatif
            && !place_options.buffers_after_gr && place_options.optimization_pending && !experimental_repair && !physical_clock_ready) {
          Phase_timer polish_phase(res, "global_router.resize_polish");
          auto polished = livehd::placement::polish_placed(std::move(placed), place_options, evaluate);
          placed = std::move(polished.placed);
          finalized.timing = std::move(polished.timing);
          repair_loop_keep.push_back(std::move(polished));
          res.recipe_steps.emplace_back("global_router.resize_polish");
        }
        // From here to the route no cell comes, goes or moves. Those over an electrical limit get a stronger master, and what the paths can
        // spare becomes area.
        bool resized = false;
        const auto deliver = [&] {
          livehd::physical::write_def(placed.floorplan, root + "/place/out.def");
          placed.graph->get_input_node().attr(livehd::attrs::placement_rc).set(livehd::physical::serialize_parasitics(*placed.parasitics));
        };
        const auto resize_in_place = [&](const std::string& name, const auto& step) {
          Phase_timer resize_phase(res, "global_router." + name);
          std::string why;
          const auto cells = livehd::tmap::shared_match_library(liberty, why, false, lef_clock_buffers);
          if (!cells) {
            return;
          }
          if (!finalized.timing || finalized.timing->ranking_only) {
            finalized.timing = evaluate(placed);
          }
          auto setup = sizing_setup(*cells);
          setup.name = name;
          setup.timing.limit_margin = static_cast<float>(limit_margin.value_or(0) / 100);
          if (!place_options.hold_buffers) {
            setup.virtual_trees = {};  // the planned trees have their cells
          }
          rapidjson::Document qor;
          if (real_verdict(qor.Parse(placed.qor.c_str()))) {  // report_global_route judges the result
            setup.check_route = [&](livehd::placement::Result& trial) {
              size_t moves = 0;
              const auto route = livehd::placement::realized_frame_plan(trial, place_options, moves);
              return livehd::Placed_sizing::Route_check{!livehd::placement::legroute_failure(route, false, "real").failed, moves != 0};
            };
          }
          auto next = step(std::move(setup));
          add_sizing_report(next.report);
          finalized.timing = std::move(next.timing);
          if (next.trial) {
            if (next.accepted) {
              std::swap(placed, *next.trial);
              deliver();
            }
            livehd::placement::Repair_result other;  // the timer can still refer to its netlist
            other.placed = std::move(*next.trial);
            repair_loop_keep.push_back(std::move(other));
          }
          resized |= next.accepted;
          res.recipe_steps.emplace_back(std::format("global_router.{}.kept={}", name, next.accepted));
        };
        // Whether a step that was asked for can run. What a blocked gate leaves out needs no other message.
        const auto runs = [&](bool asked, std::string_view option, std::string_view obstacle) {
          if (!sizes_placement() || !placed.graph || !placed.parasitics) {
            obstacle = "this run does not size the placement";
          }
          if (asked && !late_gate_blocked && !obstacle.empty()) {
            livehd::diag::warn("pass.place", "sizing-step-skipped", "unsupported").msg("synth.place.{} has no effect: {}", option, obstacle).emit();
          }
          return asked && !late_gate_blocked && obstacle.empty();
        };
        if (runs(limit_margin.has_value(), "meet_limits", placed.cells_legal ? "every cell has its sites already, with none for a wider one" : "")) {
          resize_in_place("meet_limits", [&](livehd::Placed_sizing setup) {
            return livehd::meet_placed_limits(placed, *finalized.timing, place_options, evaluate, std::move(setup));
          });
        }
        // Every strength so far was chosen before the clock tree or for one new buffer.
        if (runs(place_options.path_size_trials, "path_size",
                 place_options.buffers_after_gr && placed.stable_global_route ? "" : "it needs a global route with the data buffers after it")) {
          Phase_timer path_phase(res, "global_router.path_size");
          const auto delivered = evaluate(placed);
          auto sized = livehd::placement::size_worst_paths(placed, place_options, delivered, evaluate);
          res.recipe_steps.emplace_back(std::format("global_router.path_size.proposed={}.accepted={}", sized.proposed, sized.accepted));
          std::ofstream(root + "/place/path_size.json") << std::format(
              "{{\"trials\":{},\"crowded\":{},\"proposed\":{},\"batches\":{},\"accepted\":{},\"larger_footprints\":{},\"smaller_footprints\":{},"
              "\"accepted_footprint_delta_um2\":{},\"wns_before\":{},\"wns_after\":{},\"tns_before\":{},\"tns_after\":{}}}",
              sized.trials, sized.crowded, sized.proposed, sized.batches, sized.accepted, sized.larger_footprints, sized.smaller_footprints,
              sized.accepted_footprint_delta_um2, delivered.wns.value_or(0), sized.timing.wns.value_or(0), delivered.tns.value_or(0),
              sized.timing.tns.value_or(0));
          finalized.timing = std::move(sized.timing);
          if (sized.accepted) {
            resized = true;
            deliver();
          }
        }
        if (runs(recovery_margin.has_value(), "recover_area", "")) {
          resize_in_place("recover_area", [&](livehd::Placed_sizing setup) {
            return livehd::recover_placed_area(placed, *finalized.timing, place_options, evaluate, std::move(setup), *recovery_margin);
          });
        }
        report_global_route(placed, place_options, finalized.timing, evaluate, planned_roots, realized_roots, inserted_buffers, bypassed_buffers,
                            late_gate_blocked, inserted_buffers || bypassed_buffers || resized || place_options.clock_after_gr || place_options.reset_after_gr);
        {
          // Report tie cells placed far from their loads. Each needs a long wire to carry a constant.
          const auto& fp = placed.floorplan;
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
          int64_t ties = 0, far = 0;
          double worst = 0;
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
            // Several loads are neighbours: the tie is as far as the nearest of them.
            double near = std::numeric_limits<double>::infinity();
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
              near = std::min(near, std::max({0.0, lx - tx, tx - (lx + lw)}) + std::max({0.0, ly - ty, ty - (ly + lh)}));
            }
            if (std::isfinite(near)) {
              if (row_h > 0 && near > 10 * row_h) {
                ++far;
              }
              if (near > worst) {
                worst = near;
                worst_name = drv->second->name.str();
              }
            }
          }
          tie_far_count = far;
          tie_count = ties;
          if (far > 0) {
            livehd::diag::warn("pass.place", "tie-far-from-load", "time")
                .msg(
                    "{} of {} tie cells are more than 10 rows from their load (worst {} at {:.1f} um); each costs a long wire for a "
                    "constant",
                    far, ties, worst_name, worst / fp.dbu)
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
          // estimate a sign-off comparison sets beside the routed report.
          std::ofstream ends(root + "/place/preroute_slack.tsv");
          ends << "pin\tsetup_ps\thold_ps\n" << std::setprecision(17);
          const auto& fb = *finalized.timing;
          route_pin_slack.clear();
          fb.for_each_pin([&](const auto& pin_name, const auto& pin) {
            const bool finite = pin.slack && std::isfinite(*pin.slack);
            const bool finite_hold = pin.hold_slack && std::isfinite(*pin.hold_slack);
            if (finite || pin.clock || finite_hold) {
              const double slack_ps = finite ? *pin.slack * fb.time_unit_ps : 0.0;
              route_pin_slack.push_back(
                  {std::string(pin_name), slack_ps, finite_hold ? std::optional<double>(*pin.hold_slack * fb.time_unit_ps) : std::nullopt});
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
        res.recipe_steps.emplace_back("global_router");
        note_wire("global_router");
        write_wire_ledger(wire_ledger, wire_check, root + "/place/wire_ledger.json");
        global_router_step.done();
      }
      const auto prepare_physical_timing = [&] {
        // Carry virtual trees into the report only when realization was deferred.
        // A restart's fresh ranker still has virtual defaults even after realization.
        if (place_options.hold_buffers && fast_ranker && fast_ranker->has_virtual_model() && placed.parasitics
            && !placed.parasitics->has_virtual_buffers()) {
          auto stamped = std::make_shared<livehd::physical::Parasitics>(*placed.parasitics);
          fast_ranker->record_virtual_model(*stamped);
          placed.parasitics = std::move(stamped);
          if (placed.graph && placed.graph->get_input_node().attr(livehd::attrs::placement_rc).has()) {
            placed.graph->get_input_node().attr(livehd::attrs::placement_rc).set(livehd::physical::serialize_parasitics(*placed.parasitics));
          }
        }
        net.physical_rc = placed.parasitics;
        net.physical_timing_cuts = placed.parasitics->timing_cuts;
      };
      const bool time_gr = gr_checkpoint && run_sta && !macro_plan_only;
      const bool apply_early_rc = rcx_timing || time_gr;
      const auto stage_rc = [&]() -> const livehd::physical::Parasitics& {
        if (!placed.parasitics) {
          throw Lhd_error{"unsupported", "no physical nets for SPEF extraction", "check the placement and wire RC inputs"};
        }
        return *placed.parasitics;
      };
      const auto apply_rcx = [&](const livehd::rcx::Snapshot& snapshot, livehd::physical::Parasitics::Stage stage) {
        auto rc = std::make_shared<livehd::physical::Parasitics>(stage_rc());
        snapshot.apply(*rc, stage);
        placed.parasitics = std::move(rc);
        placed.graph->get_input_node().attr(livehd::attrs::placement_rc).set(livehd::physical::serialize_parasitics(stage_rc()));
      };
      livehd::rcx::Early_rc early;
      if (!place_rcx.empty() || !gr_rcx.empty() || apply_early_rc) {
        place_options.legroute_options.keep_layer_capacity = true;
        export_rcx(place_rcx, [&] {
          const auto& tech = place_options.technology().lef;
          early = place_options.placement_rcx(place_options.signal_wire(tech));
          livehd::placement::Layer_capacity_grid grid;
          try {
            grid = livehd::placement::placement_capacity(tech, placed.floorplan, place_options.legroute_options);
          } catch (const std::invalid_argument& e) {
            livehd::diag::warn("synth.rcx", "rcx-capacity", "time").msg("Keeping nominal placement capacitance: {}", e.what()).emit();
          }
          auto snapshot = livehd::rcx::placed(placed.floorplan, stage_rc(), placed.pin_locations, grid, early);
          // The next stage also needs the adjusted trees for single-tile nets when STA is disabled.
          if ((apply_early_rc || !gr_rcx.empty()) && !route_resume) {
            apply_rcx(snapshot, livehd::physical::Parasitics::Stage::placement);
          }
          return snapshot;
        });
      }
      const auto export_gr
          = [&](const livehd::physical::Floorplan& frame, const livehd::gcell::Hints& hints, const livehd::placement::Layer_capacity_grid& grid) {
              export_rcx(gr_rcx, [&] {
                auto snapshot = livehd::rcx::global_route(frame, place_options.technology().lef, stage_rc(), hints, grid, early);
                if (apply_early_rc) {
                  apply_rcx(snapshot, livehd::physical::Parasitics::Stage::global_route);
                  if ((!run_route || time_gr) && fast_sta && synth_set(opts, "route.timing_si", "1") != "0") {
                    route_si_couplings = rcx_pairs(snapshot);
                  }
                }
                return snapshot;
              });
            };
      // With GCell binding reuse the exact handoff below, including retained routes.
      if (calibration) {
        place_options.legroute_options.keep_edge_capacity = true;
        for (const auto& pin : route_pin_slack) {
          const auto colon = pin.pin.rfind(':');
          if (colon != std::string::npos && pin.slack_ps < 0) {
            calibration->critical_cells.insert(pin.pin.substr(0, colon));
          }
        }
      }
      const bool gr_only = !run_route || !truthy(synth_set(opts, "dr.gcell_bind", "true")) || gr_checkpoint;
      if (gr_only && (!gr_rcx.empty() || time_gr || calibration)) {
        livehd::placement::Legroute_plan_report global;
        const auto hints = livehd::placement::global_route_hints(placed.floorplan, place_options, &global);
        if (calibration) {
          calibration->observe(placed.floorplan, hints);
        }
        if (!gr_rcx.empty() || time_gr) {
          export_gr(placed.floorplan, hints, global.capacity_grid);
        }
      }
      const bool audit_def = truthy(synth_set(opts, "fanout.audit", "false"));
      const auto recount = [&](const livehd::physical::Floorplan& frame, bool routed) {
        const auto path = root + (routed ? "/place/fanout_routed.json" : "/place/fanout.json");
        const auto over = livehd::placement::write_def_fanout(frame, placed, place_options, path, routed);
        res.recipe_steps.emplace_back(std::format("synth.fanout.{}.over={}", routed ? "routed" : "placed", over));
        res.outputs.push_back(path);
      };
      if (audit_def && placed.graph && gr_checkpoint) {
        recount(placed.floorplan, false);
      }
      if (!gr_checkpoint && learn_phase && learn_phase->pending) {
        learn_phase->observe(placed, place_options.technology().lef);
      }
      const auto add_rounds = [&](const char* name, const std::string& report) {
        if (report.empty()) {
          return;
        }
        rapidjson::Document q, loop;
        q.Parse(placed.qor.c_str());
        loop.Parse(report.c_str());
        if (!q.HasParseError() && q.IsObject() && !loop.HasParseError()) {
          q.RemoveMember(name);
          q.AddMember(rapidjson::StringRef(name), rapidjson::Value(loop, q.GetAllocator()), q.GetAllocator());
          rapidjson::StringBuffer buffer;
          rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
          q.Accept(writer);
          placed.qor = buffer.GetString();
        }
      };
      if (flow_steps) {
        if (gr_checkpoint && !placed.qor.empty()) {
          add_rounds("sizing", sizing_report);
          rapidjson::Document checkpoint;
          checkpoint.Parse<rapidjson::kParseFullPrecisionFlag>(placed.qor.c_str());
          if (!checkpoint.IsObject()) {
            throw Lhd_error{"internal", "invalid placement QoR at the global router", ""};
          }
          if (time_gr) {
            net.graphs = {placed.graph};
            prepare_physical_timing();
            update_global_route_timing(checkpoint, timing_report("global_router.timing"));
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
            checkpoint.Accept(writer);
            placed.qor = buffer.GetString();
          }
          if (learn_phase && learn_phase->pending) {
            learn_phase->observe(placed, place_options.technology().lef);
          }
          res.routing_failed = routing_failed(checkpoint);
          res.qor_json = std::format(R"({{"schema_version":1,"kind":"synth","top":"{}","place":{}}})", json_escape_min(top), placed.qor);
        }
        // A successful GR trial advances the search bracket. Publish the
        // partial run only after the driver has selected and saved the winner.
        if ((calibration || (place_options.area_search && place_options.legroute_plan.dense)) && gr_checkpoint && !steps_resume) {
          return;
        }
        flow_steps->stop_after(legal_entry);  // --until (or --only) global_router: place/out.def is written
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
      if (audit_def && placed.graph) {
        recount(placed.floorplan, false);
      }
      realized_library = placed.fp_library;
      net.graphs = {placed.graph};
      add_rounds("sizing", sizing_report);
      add_rounds("repair_loop", repair_loop_report);
      if (io_flow) {
        Phase_timer io_phase(res, "global_router.boundary_resynth");
        const auto io_log = next_log_path(opts, "global_router.boundary_resynth");
        Stdout_to_log redirect(io_log);
        if (!place_options.mutation_policy().no_resynthesis) {
          (void)io_flow->after_stage(livehd::placement::Placement_stage::final, placed, std::move(finalized.timing));
        }
      }
      if (io_flow || !native_io_report.empty()) {
        rapidjson::Document q, feedback;
        q.Parse(placed.qor.c_str());
        feedback.Parse(io_flow ? io_flow->report().c_str() : native_io_report.c_str());
        if (!q.HasParseError() && q.IsObject() && !feedback.HasParseError()) {
          q.RemoveMember("io_resynth");
          q.AddMember("io_resynth", rapidjson::Value(feedback, q.GetAllocator()), q.GetAllocator());
          rapidjson::StringBuffer buffer;
          rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
          q.Accept(writer);
          placed.qor = buffer.GetString();
        }
        res.outputs.push_back(root + "/place/io_resynth.json");
      }
      if (run_route || place_options.preroute.enabled) {
        livehd::placement::flow_trace::enter("detail_router");
      }
      if (place_options.preroute.enabled) {
        const auto previous_owner = placed.fp_library;
        Phase_timer phase(res, "detail_router.preroute");
        const auto preroute_log = next_log_path(opts, "detail_router.preroute");
        try {
          Stdout_to_log redirect(preroute_log);
          livehd::placement::preroute_placed(placed, place_options, evaluate);
          preroute_library = placed.fp_library;
          net.graphs = {placed.graph};
        } catch (const std::exception& error) {
          fail_physical(opts, {"unsupported", std::string("pre-routing failed: ") + error.what(), "see " + preroute_log});
        }
        res.recipe_steps.emplace_back("detail_router.preroute");
        res.outputs.push_back(root + "/place/preroute.json");
      }
      if (flow_steps && run_route && !route_resume && !flow_steps->before_from("detail_router.route")) {
        save_route_entry("detail_router.route", nullptr, nullptr);
      }
      if (flow_steps) {
        flow_steps->stop_after("detail_router.preroute");  // --until any step before the route stops here (its entry is written)
      }
      // The global router failed (legroute_failure: after the gate's rounds and core growths the plan
      // still has overflow, unconnected nets or a gcell over a real capacity): the flow stops before the detailed route
      // (no pass, no retry, no recovery), with qor route.stopped = "unroutable", route/unroutable.json, and the lhd
      // error class unroutable once the placement's outputs are written. synth.place.legroute.continue_on_failure=true
      // routes it anyway (debugging, not the default).
      bool route_stopped_short = false;
      // synth.place.legroute.verdict_frame: gate (the stop judges the gate's frame, above) or legal (the
      // stop judges the frame the router gets, with a site for every cell, planned at real capacity right
      // before the detailed route; the gate's verdict is then reported, not judged)
      const auto verdict_frame = synth_set(opts, "place.legroute.verdict_frame", "gate");
      if (verdict_frame != "gate" && verdict_frame != "legal") {
        throw Lhd_error{"usage", "place.legroute.verdict_frame must be gate or legal", ""};
      }
      const bool legal_verdict = run_route && verdict_frame == "legal";
      bool legal_stop = false;
      if (run_route) {
        for (const auto* name : {"clock_audit.json", "post_hold.json", "post_size.json"}) {
          fs::remove(route_dir / name);
        }
      }
      if (run_route && route_state.from <= 200) {  // a restart after detail_router.route has routed
        fs::remove(route_dir / "post_window.json");
        fs::remove(route_dir / "post_window_first_pass.json");
        rapidjson::Document q;
        q.Parse(placed.qor.c_str());
        if (!q.HasParseError() && q.IsObject() && q.HasMember("legroute") && q["legroute"].IsObject() && q["legroute"].HasMember("failure")
            && q["legroute"]["failure"].IsObject() && q["legroute"]["failure"].HasMember("failed") && q["legroute"]["failure"]["failed"].IsBool()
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
              worst += std::format("{}{} {:.2f} of capacity at gcell ({},{}) ({:.1f}, {:.1f} um)", worst.empty() ? "" : "; ", g["term"].GetString(),
                                   g["value"].GetDouble(), g["col"].GetInt(), g["row"].GetInt(), g["x_um"].GetDouble(), g["y_um"].GetDouble());
            }
          }
          const auto count = [&](const char* key) { return failure.HasMember(key) && failure[key].IsUint64() ? failure[key].GetUint64() : uint64_t{0}; };
          auto gate_report = fs::path(place_options.output_dir) / "final" / "legroute_plan_selection.json";
          if (!fs::is_regular_file(gate_report)) {
            gate_report = fs::path(place_options.output_dir) / "legroute_plan_selection.json";
          }
          const auto text
              = [&](const char* key) { return failure.HasMember(key) && failure[key].IsString() ? std::string(failure[key].GetString()) : std::string{}; };
          const auto model = text("model");
          const auto over = text("terms_over");
          const auto why = std::format(
              "the global router failed ({}{}): {} overflow tracks, {} nets not connected, gcells over a real capacity: "
              "route {}, density {}, pins {}, hard pins {}{}{}{}{}; gate report {}",
              model.empty() ? "" : model + " capacity route: ", reasons, count("overflow_tracks"), count("unrouted"), count("route_full_gcells"),
              count("density_full_gcells"), count("pin_full_gcells"), count("hard_pin_full_gcells"), over.empty() ? "" : "; over 100%: ", over,
              worst.empty() ? "" : "; worst gcells: ", worst, gate_report.string());
          if (legal_verdict && !late_gate_blocked) {
            std::fprintf(stderr,
                         "lhd synth: gate frame: %s; synth.place.legroute.verdict_frame=legal: reported, the legal frame "
                         "decides\n",
                         why.c_str());
          } else if (place_options.legroute_continue_on_failure && !late_gate_blocked) {
            std::fprintf(stderr, "lhd synth: %s; synth.place.legroute.continue_on_failure: routing it anyway (debugging)\n", why.c_str());
          } else {
            route_stopped_short = true;
            auto& a = q.GetAllocator();
            rapidjson::Value r(rapidjson::kObjectType);
            rapidjson::Value copy(failure, a);
            rapidjson::StringBuffer failure_text;
            rapidjson::Writer<rapidjson::StringBuffer> failure_writer(failure_text);
            copy.Accept(failure_writer);
            fs::create_directories(route_dir);
            std::ofstream(route_dir / "unroutable.json") << failure_text.GetString() << '\n';
            r.AddMember("stopped", "unroutable", a);
            r.AddMember("complete", false, a);
            r.AddMember("failure", copy, a);
            q.AddMember("route", r, a);
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
            q.Accept(writer);
            placed.qor = buffer.GetString();
            std::fprintf(stderr, "lhd synth: %s: stopped before the detailed route\n", why.c_str());
            res.outputs.push_back((route_dir / "unroutable.json").string());
            unroutable_stop = Lhd_error{"unroutable", why + "; stopped before the detailed route (the placement DEF and the gate report are written)",
                                        "synth.place.legroute.continue_on_failure=true routes it anyway (try to see what happens: "
                                        "debugging, not the default)"};
          }
        }
      }
      if (late_gate_blocked && !route_stopped_short) {
        fail_physical(opts, {"unroutable", "late realization requires a connected real-capacity global route",
                             place_options.output_dir + "/final/legroute_plan_selection.json"});
      }
      if (run_route && !route_stopped_short) {
        Phase_timer phase(res, "detail_router.route");
        if (gui_session) {
          gui_session->set_note("Routing and legalizing cells");
        }
        fs::create_directories(route_dir);
        fs::remove(route_dir / "worst_path.txt");
        // The handoff is in memory: the frame the placer holds and the slacks it measured. place/out.def and
        // place/route_timing.tsv are saved copies, not what the router reads.
        livehd::routing::Frame request;
        request.input_def = root + "/place/out.def";
        request.output_def = (route_dir / "routed.def").string();
        request.floorplan = std::make_shared<const livehd::physical::Floorplan>(placed.floorplan);
        request.pin_slack = route_pin_slack;
        request.edge_stubs = clock_stubs;
        // Restore hold priorities on resumed runs from the endpoint report written by this placement solve.
        {
          std::map<std::string, double> hold_slack;
          std::ifstream endpoints(root + "/place/preroute_slack.tsv");
          std::string line;
          std::getline(endpoints, line);
          while (std::getline(endpoints, line)) {
            std::istringstream fields(line);
            std::string pin, setup, hold;
            if (fields >> pin >> setup >> hold && hold != "-") {
              hold_slack.emplace(std::move(pin), std::stod(hold));
            }
          }
          for (auto& pin : request.pin_slack) {
            if (const auto hold = hold_slack.find(pin.pin); hold != hold_slack.end()) {
              pin.hold_slack_ps = hold->second;
            }
          }
        }
        for (const auto& lef : place_options.lefs) {
          request.lefs.push_back(lef);
        }
        if (const auto proxy = fs::path(root) / "place/memory_proxies.lef"; fs::is_regular_file(proxy)) {
          request.lefs.push_back(proxy.string());
        }
        std::vector<std::string> args{"--hweight",
                                      "1.05",
                                      "--via-cost",
                                      synth_set(opts, "dr.via_cost", "120"),
                                      "--pd-alpha",
                                      "0.3",
                                      "--budget",
                                      "300000",
                                      "--shift",
                                      "3",
                                      "--shift-reach",
                                      "6",
                                      "--chain",
                                      "4",
                                      "--flop-reach",
                                      "0",  // clocked cells stay where the clock step put them

                                      "--ripup",
                                      "3",
                                      "--rip-width",
                                      "6",
                                      "--final-passes",
                                      "6",
                                      "--tile-move",
                                      "--reserve",
                                      "--prelegal",
                                      "--report",
                                      (route_dir / "feedback.tsv").string(),
                                      "--verify-report",
                                      (route_dir / "findings.tsv").string()};
        if (!request.pin_slack.empty()) {
          args.insert(args.end(), {"--crit-frac", "1", "--anchor-frac", "0.1"});
        }
        for (const char* layer : {"m2_cost", "m3_cost"}) {  // 0: the router's own, by the layer stack
          if (const auto v = synth_set(opts, std::string("dr.") + layer, "0"); v != "0") {
            args.insert(args.end(), {layer[1] == '2' ? "--m2-cost" : "--m3-cost", v});
          }
        }
        // Deterministic cap of the routing loop in search expansions (route.time_limit, CPU seconds, is retired: no
        // routed result may depend on time); the watchdog only fails a run that livelocks, it never decides.
        if (const auto work = synth_set(opts, "dr.work_limit", "0"); work != "0") {
          args.insert(args.end(), {"--work-limit", work});
        }
        if (const auto dog = synth_set(opts, "dr.watchdog_s", "86400"); dog != "0") {
          args.insert(args.end(), {"--watchdog-s", dog});
        }
        if (const auto frac = synth_set(opts, "dr.retry_frac", "2"); frac != "0") {
          args.insert(args.end(), {"--retry-frac", frac});
        }
        if (const auto repair = synth_set(opts, "dr.repair_retries", "2"); repair != "0") {
          args.insert(args.end(), {"--repair-retries", repair, "--repair-floor", synth_set(opts, "dr.repair_floor", "0.2")});
        }
        if (const auto sat = synth_set(opts, "dr.sat_repair", "12"); sat != "0") {
          args.insert(args.end(), {"--sat-repair", sat});
        }
        args.insert(args.end(), {"--atomic", synth_set(opts, "dr.atomic", "1")});
        args.insert(args.end(), {"--joint-rows", synth_set(opts, "dr.joint_rows", "2")});
        if (const auto ladder = synth_set(opts, "dr.ladder", "2"); ladder != "0") {
          args.insert(args.end(), {"--ladder", ladder});
        }
        if (const auto guard = synth_set(opts, "dr.pin_guard", "10"); guard != "0") {
          args.insert(args.end(), {"--pin-guard", guard});
          if (const auto span = synth_set(opts, "dr.pin_guard_span", "0"); span != "0") {
            args.insert(args.end(), {"--pin-guard-span", span});
          }
        }
        // Every cell gets a legal site before there are guides and wires. A cell that waits for its first net can find its rows full by then,
        // and stands away from the place that its guide was made for.
        const bool sites_first = route_state.from < 210 && (legal_verdict || truthy(synth_set(opts, "dr.sites_first", "true")));
        std::map<std::string, int64_t> seats;
        double seats_s = 0;
        if (sites_first) {
          const auto start = std::chrono::steady_clock::now();
          livehd::physical::Floorplan legal;
          try {
            auto settings = synth_route_settings(opts, args, place_options);
            if (place_options.cell_halo && !placed.floorplan.rows.empty()) {
              const auto& site = place_options.technology().lef.sites.at(placed.floorplan.rows.front().site);
              std::tie(settings.macro_halo_x, settings.macro_halo_y) = livehd::placement::placement_cell_halo(place_options, site, placed.floorplan.dbu);
              settings.macro_halos = place_options.legroute_options.macro_halos;
            }
            seats = livehd::routing::legalize_frame(request, settings, legal);
          } catch (const std::invalid_argument& e) {
            throw Lhd_error{"usage", e.what(), "see lhd describe route"};
          } catch (const std::runtime_error& e) {
            fail_physical(opts, {"unsupported", std::string("no legal sites for the detailed route: ") + e.what(), "see " + route_dir.string()});
          }
          seats_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
          const auto moved = [&](int64_t nm) { return double(nm) / placed.floorplan.dbu; };
          std::fprintf(stderr, "lhd synth: legal sites for %lld cells in %.1f s, moved %.3f um on average and %.2f um at most; %lld cells without a site\n",
                       static_cast<long long>(seats["legalize_only_settled"]), seats_s,
                       moved(seats["settle_disp_nm"]) / double(std::max<int64_t>(1, seats["settle_cells"])), moved(seats["settle_disp_max_nm"]),
                       static_cast<long long>(seats["legalize_only_unsettled"]));
          request.floorplan = std::make_shared<const livehd::physical::Floorplan>(std::move(legal));
          if (seats["legalize_only_unsettled"] == 0) {
            std::erase(args, std::string("--prelegal"));  // otherwise a cell without a site still takes one when a net needs it
          }
        }
        if (truthy(synth_set(opts, "dr.gcell_bind", "true")) && route_state.from < 210) {  // after detail_router.route: routed
          // The guide: the global route of the frame the router gets, as gcell hints. Route-first is bound to them.
          if (truthy(synth_set(opts, "dr.gcell_repair", "auto"))) {
            place_options.legroute_options.keep_edge_capacity = true;
            args.emplace_back("--gcell-repair");
          }
          livehd::placement::Legroute_plan_report global;
          if (place_options.buffers_after_gr) {
            place_options.legroute_options.retained_guides = placed.buffer_plan;
          }
          auto signal_options = place_options;
          signal_options.legroute_options.guide_signal_clocks = true;
          auto hints = std::make_shared<livehd::gcell::Hints>(livehd::placement::global_route_hints(*request.floorplan, signal_options, &global));
          if (!gr_rcx.empty() || rcx_timing) {
            export_gr(*request.floorplan, *hints, global.capacity_grid);
            if (rcx_timing && !request.pin_slack.empty()) {
              const auto feedback = evaluate(placed);
              for (auto& pin : request.pin_slack) {
                if (const auto* timed = feedback.find_label(pin.pin); timed && timed->slack && std::isfinite(*timed->slack)) {
                  pin.slack_ps = *timed->slack * feedback.time_unit_ps;
                }
              }
            }
          }
          hints->reset_nets = placed.late_reset_nets;
          if (learn_realization) {
            learned.grid = {hints->x0, hints->y0, hints->tile_w, hints->tile_h, hints->cols, hints->rows};
          }
          if (placed.buffer_plan) {
            const auto& grid = *placed.buffer_plan;
            if (std::tie(grid.x0, grid.y0, grid.cols, grid.rows, grid.tile_w, grid.tile_h)
                != std::tie(hints->x0, hints->y0, hints->cols, hints->rows, hints->tile_w, hints->tile_h)) {
              throw Lhd_error{"unsupported", "global buffer plan grid changed at handoff", ""};
            }
            hints->buffers = grid.buffers;
            for (const auto& [driver_label, assignment] : hints->buffers) {
              for (size_t i = 0; i < assignment.instances.size() && !sites_first; ++i) {
                hints->cells.at(assignment.instances[i]) = assignment.topology.branches[i].tile;
              }
            }
          }
          {
            std::ofstream out(route_dir / "gcell.hints");
            livehd::gcell::write_hints(*hints, out);
          }
          std::fprintf(stderr,
                       "lhd synth: route guide: %zu nets in %dx%d gcells, global route overflow %zu tracks on %zu edges, %zu unrouted, "
                       "%zu of %zu crossing nets needed the maze\n",
                       hints->nets.size(), hints->cols, hints->rows, global.overflow_tracks, global.overflow_edges, global.unrouted, global.maze_nets,
                       global.crossing_nets);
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
            std::fprintf(stderr, "lhd synth: route guide residual %zu (overflow tracks %zu), gate's selected round %lld (%lld)\n", global.residual(),
                         global.overflow_tracks, static_cast<long long>(gate_residual), static_cast<long long>(gate_overflow));
            std::ofstream gj(route_dir / "guide.json");
            gj << std::format(
                R"({{"timed_signals":{},"guide_residual":{},"guide_overflow_tracks":{},"guide_overflow_edges":{},"guide_unrouted":{},"gate_residual":{},"gate_overflow_tracks":{}}})",
                global.timed_signals, global.residual(), global.overflow_tracks, global.overflow_edges, global.unrouted, gate_residual, gate_overflow)
               << '\n';
          }
          request.gcell_hints = std::move(hints);
          // Bind every net to its global route, including nets that cross an edge over its capacity.
          args.insert(args.end(), {"--gcell-bind", "--gcell-bind-overflow", "--gcell-margin", synth_set(opts, "dr.gcell_margin", "1"), "--gcell-cell-margin",
                                   synth_set(opts, "dr.gcell_cell_margin", "1"), "--gcell-report", (route_dir / "gcell_fail.tsv").string()});
        }
        const auto route_number_default = [](std::string_view name) -> const char* {
          if (name == "via_reduce") {  // two passes of the post-route via reduction: on by default since 2026-12-10 (owner)
            return "2";
          }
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
          if (name == "verify_repair") {
            return "3";
          }
          if (name == "elastic_moves") {
            return "4";
          }
          return name == "post_atomic_stop" ? "40" : "0";
        };
        if (truthy(synth_set(opts, "dr.port_access_retry", "false"))) {
          args.emplace_back("--port-access-retry");
        }
        if (truthy(synth_set(opts, "dr.retry_failed_branch", "true"))) {
          args.emplace_back("--retry-failed-branch");
        }
        if (truthy(synth_set(opts, "dr.access_patterns", "true"))) {
          args.emplace_back("--access-patterns");
        }
        if (truthy(synth_set(opts, "dr.partial_ripup", "true"))) {
          args.emplace_back("--partial-ripup");
        }
        for (const char* flag : {"upper_wide_pads", "guide_heur", "search_closed"}) {
          if (truthy(synth_set(opts, std::string("dr.") + flag, "true"))) {  // all three on by default
            std::string a = std::string("--") + flag;
            std::replace(a.begin(), a.end(), '_', '-');
            args.push_back(a);
          }
        }
        for (const char* number : {"recover_expansion_ratio", "recover_expansion_after_retry", "post_atomic_stop", "budget_retry_mult", "leftover_tube",
                                   "pocket_rip", "shared_pin_first", "retry_branch_history", "seed", "elastic", "elastic_moves",
                                   "verify_repair",  // rounds of the last rip-and-reroute pass (0: off)
                                   // the post-route via reduction (0: off; its knobs unset keep the router's)
                                   "via_reduce", "via_reduce_cost", "via_reduce_wire", "via_reduce_work", "via_reduce_slack_ps",
                                   // the recovery 2 budgets: unset keeps the router's own
                                   // defaults (recover_total 0.5, recover_expand 8, recover_calls 512, victims 8)
                                   "recover_total", "recover_expand", "recover_calls", "recover_victims", "txn_calls"}) {
          // 0 keeps the router's own value, except via_reduce: there 0 is "off" and the router's own default is on.
          if (const auto v = synth_set(opts, std::string("dr.") + number, route_number_default(number));
              v != "0" || std::string_view(number) == "via_reduce") {
            std::string a = std::string("--") + number;
            std::replace(a.begin(), a.end(), '_', '-');
            args.insert(args.end(), {a, v});
          }
        }
        // the bound on detours: on by default since 2026-12-02 (owner): 3, and 1 ps for the critical nets
        for (const char* number : {"detour_max", "detour_slack_ps", "detour_waive_after"}) {
          if (const auto v = synth_set(opts, std::string("dr.") + number,
                                       std::string_view(number) == "detour_max"           ? "3"
                                       : std::string_view(number) == "detour_waive_after" ? "2"
                                                                                          : "1");
              v != "0") {
            std::string a = std::string("--") + number;
            std::replace(a.begin(), a.end(), '_', '-');
            args.insert(args.end(), {a, v});
          }
        }
        livehd::routing::Outcome result;
        // The routed timing reads routed.def back: the router hands on the text and the parse its verify made of it.
        livehd::routing::Delivered_def delivered_route;
        livehd::routing::Delivered_def* const hand_off
            = run_sta && synth_set(opts, "dr.timing", "true") != "false" && placed.parasitics ? &delivered_route : nullptr;
        bool repaired_def = false;      // a post-route step replaced the routed DEF: the route's own check is not of what is delivered
        if (route_state.from >= 210) {  // a restart after detail_router.route: its Outcome and routed.def as the router wrote them
          result = std::move(route_state.outcome);
          fs::copy_file(route_state.routed_def, request.output_def, fs::copy_options::overwrite_existing);
        }
        if (legal_verdict && route_state.from < 210) {
          // The verdict on the frame the router gets (owner rule 2026-12-02: no gcell over 100% of a real capacity may
          // reach the detailed router): the real capacity plan with every cell on its site. A failure stops before pass 0.
          Phase_timer verdict_phase(res, "detail_router.legal_verdict");
          const auto verdict_start = std::chrono::steady_clock::now();
          const auto gate_plan = livehd::placement::frame_verdict_plan(placed.floorplan, place_options);
          const auto legal_plan = livehd::placement::frame_verdict_plan(*request.floorplan, place_options);
          const auto gate_failure = livehd::placement::legroute_failure(gate_plan, false, "real, gate frame");
          const auto legal_failure = livehd::placement::legroute_failure(legal_plan, false, "real, legal frame");
          const double verdict_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - verdict_start).count();
          // the gcells over 100% that the legalization adds and removes (same grid: the frames share die and rows)
          const auto gcells_over = [](const livehd::placement::Legroute_plan_report& r) {
            std::set<std::tuple<std::string, int, int>> over;
            for (const auto& g : r.full_gcells) {
              over.emplace(g.term, g.col, g.row);
            }
            return over;
          };
          const auto gate_over = gcells_over(gate_plan), legal_over = gcells_over(legal_plan);
          size_t added = 0, removed = 0;
          for (const auto& g : legal_over) {
            added += !gate_over.contains(g);
          }
          for (const auto& g : gate_over) {
            removed += !legal_over.contains(g);
          }
          std::ofstream(route_dir / "legal_verdict.json") << std::format(
              R"({{"seconds":{},"legalize_seconds":{},"settled":{},"unsettled":{},"settle_disp_nm":{},"gcells_over_added":{},"gcells_over_removed":{},"gate_frame":{{"failure":{},"plan":{}}},"legal_frame":{{"failure":{},"plan":{}}}}})",
              verdict_s, seats_s, seats["legalize_only_settled"], seats["legalize_only_unsettled"], seats["settle_disp_nm"], added, removed,
              gate_failure.json(), livehd::placement::legroute_plan_json(gate_plan), legal_failure.json(), livehd::placement::legroute_plan_json(legal_plan))
                                                          << '\n';
          std::fprintf(stderr,
                       "lhd synth: legal frame verdict in %.1f s: gate frame %zu "
                       "overflow tracks, %zu nets not connected, %zu gcells over; legal frame %zu, %zu, %zu (%zu gcells over "
                       "added, %zu removed): %s\n",
                       verdict_s, gate_plan.overflow_tracks, gate_plan.unrouted, gate_over.size(), legal_plan.overflow_tracks, legal_plan.unrouted,
                       legal_over.size(), added, removed, legal_failure.line().c_str());
          res.outputs.push_back((route_dir / "legal_verdict.json").string());
          if (legal_failure.failed) {
            const auto why = std::format(
                "the global router fails on the legal frame (every cell on its site, "
                "real capacity): {} overflow tracks, {} nets not connected; {}{}{}; "
                "verdict report {}",
                legal_failure.overflow_tracks, legal_failure.unrouted,
                legal_failure.terms_over().empty() ? "no gcell term over 100%" : "over 100%: ", legal_failure.terms_over(),
                legal_failure.worst.empty() ? "" : "; worst gcells: " + legal_failure.worst_text(), (route_dir / "legal_verdict.json").string());
            if (place_options.legroute_continue_on_failure) {
              std::fprintf(stderr, "lhd synth: %s; synth.place.legroute.continue_on_failure: routing it anyway (debugging)\n", why.c_str());
            } else {
              legal_stop = true;
              rapidjson::Document q;
              q.Parse(placed.qor.c_str());
              if (!q.HasParseError() && q.IsObject()) {
                auto& a = q.GetAllocator();
                rapidjson::Document failure_doc(&a);
                failure_doc.Parse(legal_failure.json().c_str());
                rapidjson::Value r(rapidjson::kObjectType);
                r.AddMember("stopped", "unroutable", a);
                r.AddMember("complete", false, a);
                r.AddMember("verdict_frame", "legal", a);
                r.AddMember("failure", rapidjson::Value(failure_doc, a), a);
                if (q.HasMember("route")) {
                  q.RemoveMember("route");
                }
                q.AddMember("route", r, a);
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
                q.Accept(writer);
                placed.qor = buffer.GetString();
              }
              std::ofstream(route_dir / "unroutable.json") << legal_failure.json() << '\n';
              res.outputs.push_back((route_dir / "unroutable.json").string());
              std::fprintf(stderr, "lhd synth: %s: stopped before the detailed route\n", why.c_str());
              unroutable_stop = Lhd_error{"unroutable", why + "; stopped before the detailed route (the placement DEF and the reports are written)",
                                          "synth.place.legroute.continue_on_failure=true routes it anyway (try to see what "
                                          "happens: debugging, not the default)"};
            }
          }
        }
        if (!legal_stop && route_state.from < 210) {
          // A prior run in this workdir may have stopped at either global routing verdict.
          fs::remove(route_dir / "unroutable.json");
          try {
            auto settings = synth_route_settings(opts, args, place_options);
            const int trials = std::stoi(synth_set(opts, "dr.pin_window_trials", "0"));
            const int probes = std::stoi(synth_set(opts, "dr.pin_window_probes", "0"));
            const int terminals = std::stoi(synth_set(opts, "dr.pin_window_terminals", "0"));
            const int batch = std::stoi(synth_set(opts, "dr.pin_window_batch_terminals", "0"));
            const int handoff = std::stoi(synth_set(opts, "dr.pin_window_handoff_terminals", "0"));
            const int joint = std::stoi(synth_set(opts, "dr.pin_window_joint_checks", "0"));
            const int endpoints = std::stoi(synth_set(opts, "dr.pin_window_endpoint_batch", "0"));
            const double timing_margin = std::stod(synth_set(opts, "dr.pin_window_timing_margin_ps", "0"));
            const bool dp_first_pass = synth_set(opts, "dr.pin_window_first_pass", "false") == "true";
            if (batch < 0 || trials < 0 || probes < 0 || terminals < 0 || handoff < 0 || joint < 0 || endpoints < 0 || !std::isfinite(timing_margin)
                || timing_margin < 0 || timing_margin > 1000 || (timing_margin > 0 && (trials == 0 || joint == 0))
                || (dp_first_pass && (!settings.verify || trials == 0 || joint == 0))) {
              throw std::invalid_argument(
                  "pin-window limits must be nonnegative, timing margin must be between 0 and 1000 ps, and first-pass DP requires verification, trials and joint checks");
            }
            if (trials > 0 && settings.verify) {
              settings.post_atomic_terminals = handoff;
            }
            auto recovery_settings = settings;
            if (dp_first_pass) {
              settings.final_passes = 0;
            }
            // The pin-window repair reads routed.def itself and may write another: no hand-off is held through it.
            auto* const deliver = trials > 0 ? nullptr : hand_off;
            result = livehd::routing::route_frame(request, settings, nullptr, deliver);
            const bool first_route_clean = result.blocked_pins.empty() && result.findings.empty();
            int first_pass_budget = trials;
            double first_pass_margin = timing_margin;
            if (dp_first_pass && timing_margin > 0 && !first_route_clean) {
              first_pass_budget = trials / 2;
              first_pass_margin = 0;
            }
            if (trials > 0) {
              livehd::routing::repair_pin_windows(request, settings, place_options.technology().lef, first_pass_budget, result, probes, terminals, batch, joint,
                                                  endpoints, first_pass_margin);
            }
            int first_pass_trials = 0;
            const auto first_report = route_dir / "post_window.json";
            if (dp_first_pass && fs::is_regular_file(first_report)) {
              std::ifstream input(first_report);
              const std::string json{std::istreambuf_iterator<char>(input), {}};
              rapidjson::Document summary;
              summary.Parse(json.c_str());
              if (summary.IsObject() && summary.HasMember("trials") && summary["trials"].IsInt()) {
                first_pass_trials = summary["trials"].GetInt();
              }
            }
            const bool needs_full_fallback = dp_first_pass && (!result.blocked_pins.empty() || !result.findings.empty());
            const bool needs_second_repair = dp_first_pass && timing_margin > 0 && trials > first_pass_trials && (needs_full_fallback || !first_route_clean);
            if (dp_first_pass && fs::is_regular_file(first_report) && (needs_full_fallback || needs_second_repair)) {
              fs::rename(first_report, route_dir / "post_window_first_pass.json");
            }
            if (needs_full_fallback) {
              result = livehd::routing::route_frame(request, recovery_settings, nullptr, deliver);
              if (trials > first_pass_trials) {
                livehd::routing::repair_pin_windows(request, recovery_settings, place_options.technology().lef, trials - first_pass_trials, result, probes,
                                                    terminals, batch, joint, endpoints, timing_margin);
              }
            } else if (needs_second_repair) {
              livehd::routing::repair_pin_windows(request, recovery_settings, place_options.technology().lef, trials - first_pass_trials, result, probes,
                                                  terminals, batch, joint, endpoints, timing_margin);
            }
            if (fs::is_regular_file(route_dir / "post_window_first_pass.json")) {
              res.outputs.push_back((route_dir / "post_window_first_pass.json").string());
            }
            if (fs::is_regular_file(route_dir / "post_window.json")) {
              res.outputs.push_back((route_dir / "post_window.json").string());
            }
          } catch (const std::invalid_argument& e) {
            throw Lhd_error{"usage", e.what(), "see lhd describe route"};
          } catch (const livehd::routing::Watchdog_error& e) {
            throw Lhd_error{"internal", e.what(), "a livelock or a bug: see " + route_dir.string() + "; synth.dr.watchdog_s"};
          } catch (const std::runtime_error& e) {
            fail_physical(opts, {"unsupported", std::string("routing failed: ") + e.what(), "see " + route_dir.string()});
          }
        }
        if (!legal_stop) {
          res.routing_failed = !result.blocked_pins.empty() || !result.findings.empty();
        }
        if ((calibration || (res.macro_handoff && area_feedback && res.routing_failed)) && request.gcell_hints) {
          area_feedback->observe(*request.floorplan, *request.gcell_hints, legal_stop ? fs::path{} : route_dir / "feedback.tsv");
        }
        std::ofstream(route_dir / "stats.json") << result.stats << '\n';
        std::optional<livehd::rcx::Snapshot> extracted;
        const auto extract_dr = [&](const livehd::physical::Floorplan& frame) {
          const auto& tech = place_options.technology().lef;
          auto model = livehd::placement::technology_route_rc(tech, place_options.liberty, place_options.tech_rc_file);
          if (place_options.clock_coupling) {
            static_cast<livehd::placement::Wire_coupling&>(model) = *place_options.clock_coupling;
          }
          livehd::rcx::Access access;
          if (!repaired_def) {
            for (const auto& n : result.access) {
              auto& pins = access[n.net];
              for (const auto& pin : n.pins) {
                pins.push_back({pin.pin, pin.layer, pin.x, pin.y});
              }
            }
          }
          extracted = livehd::rcx::detailed_route(frame, tech, stage_rc(), std::move(model), access, place_options.rcx_rules.get());
          if (rcx_timing) {
            apply_rcx(*extracted, livehd::physical::Parasitics::Stage::detailed_route);
          }
        };
        const auto publish_dr = [&] {
          export_rcx(dr_rcx, [&] {
            if (!extracted) {
              extract_dr(livehd::physical::read_def(request.output_def));
            }
            return std::move(*extracted);
          });
        };
        if (flow_steps && !legal_stop && route_state.from < 210 && !flow_steps->before_from("detail_router.timing")) {
          save_route_entry("detail_router.timing", &result, nullptr);
        }
        result.access.insert(result.access.end(), clock_access.begin(), clock_access.end());
        if (flow_steps && !legal_stop) {
          if (!dr_rcx.empty() && flow_steps->plan().until == "detail_router.route") {
            publish_dr();
          }
          flow_steps->stop_after("detail_router.route");  // --until detail_router.route: routed.def is written
        }
        // Use reported pin landings where available. When all nets have jogs or stubs the
        // access list can be empty, but derive_route_pins can still recover them from DEF.
        std::optional<double> route_wns, route_tns;
        // synth.route.timing_si (crosstalk): the statistics of the cold windowed evaluation (at extraction or final audit) and the
        // seconds spent finding the coupled pairs; written to qor route.si
        std::optional<livehd::timing::fast::Physical_ranker::Si_statistics> route_si;
        double route_si_couplings_s = 0;
        size_t route_si_fp_pairs = 0;
        livehd::timing::fast::Physical_ranker::Si_statistics prior_si{};
        int64_t rc_routed = 0, rc_kept = placed.parasitics ? int64_t(placed.parasitics->nets.size()) : 0;
        // Why a net kept the placement estimate after routing (reason -> nets); written to qor route.rc_fallback and
        // route/rc_fallback.tsv. Nets without wires (unrouted) are timed on the estimate and counted apart.
        std::map<std::string, int64_t> rc_fallback;
        int64_t rc_unrouted = 0;
        int64_t rc_loop_nets = 0;  // extracted nets whose metal loop was cut to a spanning tree
        // The post-route steps' router runs share the route's watchdog; post-size and hold repair catch a router error
        // as a failed round, so a fired watchdog is also recorded here and fails the run after them.
        const std::string route_watchdog = synth_set(opts, "dr.watchdog_s", "86400");
        std::string route_watchdog_fired;
        const auto watched_route = [&](const livehd::routing::Frame& f, const std::vector<std::string>& rargs, livehd::physical::Floorplan& routed) {
          try {
            return livehd::routing::route_frame(f, synth_route_settings(opts, rargs, place_options), &routed);
          } catch (const livehd::routing::Watchdog_error& e) {
            route_watchdog_fired = e.what();
            throw;
          }
        };
        if (!legal_stop && hand_off) {
          try {
            Phase_timer route_timing_phase(res, "detail_router.timing");
            auto routed_fp = delivered_route.take(request.output_def);
            const auto& rtech = place_options.technology().lef;
            auto model = livehd::placement::technology_route_rc(rtech, place_options.liberty, place_options.tech_rc_file);
            // synth.route.timing_coupling: a per-layer ground + coupling capacitance profile; each routed wire's C then
            // follows the occupancy of its adjacent tracks instead of the platform's constant layer C
            std::optional<livehd::placement::Route_tracks> route_tracks;
            if (place_options.clock_coupling) {
              static_cast<livehd::placement::Wire_coupling&>(model) = *place_options.clock_coupling;
              route_tracks = livehd::placement::route_tracks(rtech, routed_fp);
            }
            const auto extract_routed_rc = [&] {
              if (rcx_timing) {
                extract_dr(routed_fp);
                rc_unrouted = extracted->fallback.contains("unrouted") ? extracted->fallback.at("unrouted") : 0;
                rc_loop_nets = std::ranges::count_if(extracted->nets, [](const auto& n) { return !n.parallel.empty(); });
                rc_routed = int64_t(extracted->nets.size()) - int64_t(extracted->failed.size()) - rc_unrouted;
                rc_kept = int64_t(stage_rc().nets.size()) - rc_routed;
                rc_fallback.clear();
                for (const auto& [reason, count] : extracted->fallback) {
                  if (reason != "unrouted") {
                    rc_fallback[reason] = count;
                  }
                }
                std::ofstream tsv(route_dir / "rc_fallback.tsv");
                tsv << "net\treason\n";
                for (const auto& [name, reason] : extracted->failed) {
                  tsv << name << '\t' << reason << '\n';
                }
                return;
              }
              const livehd::physical::Route_components components(routed_fp);
              rc_routed = rc_unrouted = rc_loop_nets = 0;
              rc_kept = static_cast<int64_t>(placed.parasitics->nets.size());
              rc_fallback.clear();
              auto rc = *placed.parasitics;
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
              if (!repaired_def) {
                for (const auto& na : result.access) {
                  access_of.emplace(na.net, &na);
                }
                for (const auto& na : clock_access) {
                  access_of.emplace(na.net, &na);
                }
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
                  continue;  // no timed pin (power, ties already counted in the estimate), or a second DEF net of the same timing
                             // net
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
                  auto rc_net = livehd::placement::routed_rc(rtech, routed_fp, n, rc.nets[idx].driver.str(), pins, model, &components, &loops,
                                                             route_tracks ? &*route_tracks : nullptr);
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
                    .msg("post-route timing: {} routed nets kept the placement RC estimate ({}); see route/rc_fallback.tsv", fallback_nets.size(), summary)
                    .emit();
              }
              if (!rc.identity.ends_with(":routed")) {
                rc.identity += ":routed";
              }
              placed.parasitics = std::make_shared<livehd::physical::Parasitics>(std::move(rc));
            };
            if (route_state.routed_rc && !rcx_timing) {  // a restart after the extraction: the entry's routed RC is placed.parasitics
              rc_routed = route_state.rc_routed;
              rc_kept = route_state.rc_kept;
              rc_unrouted = route_state.rc_unrouted;
              rc_loop_nets = route_state.rc_loops;
              rc_fallback = route_state.rc_fallback;
            } else {
              extract_routed_rc();
            }
            // synth.route.timing_si: crosstalk. The coupling the extraction counts at a fixed Miller factor of 1 (the coupling
            // profile's tracks) is rescaled per net by the switching windows of each coupled pair (pass/timing/si.hpp) in
            // this and every later evaluation (post-route sizing, hold repair). 0: off; 1 by default since 2026-12-11 (owner:
            // worse but more realistic).
            const auto si_rounds = std::strtol(synth_set(opts, "route.timing_si", "1").c_str(), nullptr, 10);
            const auto extract_si = [&] {
              const auto si_start = std::chrono::steady_clock::now();
              if (extracted) {
                auto pairs = rcx_pairs(*extracted);
                route_si_fp_pairs = pairs->size();
                route_si_couplings = pairs;
                ensure_fast_ranker();
                fast_ranker->set_si(std::move(pairs), {static_cast<unsigned>(si_rounds)});
                route_si_couplings_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - si_start).count();
                return;
              }
              // Without synth.route.timing_coupling the pairs come from an estimated profile: per adjacent track a quarter
              // of the layer C (so both neighbours occupied are the layer C the extraction charges, the ratio of the
              // picorv32 estimate in pass/timing/README.md). Only the crosstalk uses it; the extraction keeps the layer C.
              livehd::placement::Wire_coupling si_profile;
              std::optional<livehd::placement::Route_tracks> si_tracks;
              if (!route_tracks) {
                for (const auto& [name, layer] : model.layers) {
                  if (layer.c > 0) {
                    si_profile.coupling_ff_um[name] = {0.5 * layer.c, 0.25 * layer.c};
                  }
                }
                si_tracks = livehd::placement::route_tracks(rtech, routed_fp);
              }
              const auto pairs = route_tracks ? livehd::placement::route_couplings(rtech, routed_fp, *route_tracks, model)
                                              : livehd::placement::route_couplings(rtech, routed_fp, *si_tracks, si_profile);
              std::unordered_map<std::string, size_t> timed_net_of_pin;
              for (size_t i = 0; i < placed.parasitics->nets.size(); ++i) {
                for (const auto& node : placed.parasitics->nets[i].nodes) {
                  if (!node.pin.empty()) {
                    timed_net_of_pin.emplace(node.pin.str(), i);
                  }
                }
              }
              std::vector<const livehd::Pin_label*> si_driver(routed_fp.nets.size(), nullptr);
              for (size_t j = 0; j < routed_fp.nets.size(); ++j) {
                for (const auto& c : routed_fp.nets[j].connections) {
                  if (const auto f = timed_net_of_pin.find(livehd::physical::connection_label(c)); f != timed_net_of_pin.end()) {
                    if (const auto& d = placed.parasitics->nets[f->second].driver; !d.empty()) {
                      si_driver[j] = &d;
                    }
                    break;
                  }
                }
              }
              auto couplings = std::make_shared<std::vector<livehd::timing::fast::Physical_ranker::Si_coupling>>();
              for (const auto& p : pairs) {
                const auto* a = si_driver[p.a];
                const auto* b = si_driver[p.b];
                if (a && b && !(*a == *b)) {
                  couplings->push_back({*a, *b, static_cast<float>(p.cap_ff)});
                }
              }
              route_si_fp_pairs = pairs.size();
              route_si_couplings = couplings;
              ensure_fast_ranker();
              fast_ranker->set_si(std::move(couplings), {static_cast<unsigned>(si_rounds)});
              route_si_couplings_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - si_start).count();
            };
            if (si_rounds > 0 && timing_engine != "fast") {
              if (std::any_of(opts.sets.begin(), opts.sets.end(), [](const auto& s) { return s.first == "synth.route.timing_si"; })) {
                livehd::diag::warn("pass.route", "route-timing-si-off", "time")
                    .msg("synth.route.timing_si needs synth.timing.engine=fast: crosstalk is not modeled")
                    .emit();
              }
            } else if (si_rounds > 0) {
              extract_si();
            }
            // Clock/reset retargeting is finished. Carry the actual reset-domain exceptions with
            // these routed parasitics through hold repair, final sizing, saved-graph replay and reporting.
            if ((late_resize || place_options.reset_after_gr) && place_options.pcrs_depth && place_options.pcrs_depth->max_depth && placed.pcrs_stats
                && !placed.pcrs_stats->domains.empty()) {
              placed.parasitics->timing_cuts.merge(livehd::placement::reset_timing_cuts(placed));
            }
            placed.graph->get_input_node().attr(livehd::attrs::placement_rc).set(livehd::physical::serialize_parasitics(*placed.parasitics));
            if (flow_steps && route_state.from < 220) {  // the entries of the steps after the extraction (fb is re-timed)
              Steps_route_state counts;
              counts.rc_routed = rc_routed;
              counts.rc_kept = rc_kept;
              counts.rc_unrouted = rc_unrouted;
              counts.rc_loops = rc_loop_nets;
              counts.rc_fallback = rc_fallback;
              if (!flow_steps->before_from("detail_router.post_size")) {
                save_route_entry("detail_router.post_size", &result, &counts);
              }
              if (!flow_steps->before_from("detail_router.hold_repair")) {
                save_route_entry("detail_router.hold_repair", &result, &counts);
              }
            }
            auto fb = evaluate(placed);
            if (si_rounds > 0 && fast_ranker && fast_ranker->si_statistics().first) {
              route_si = fast_ranker->si_statistics();
            }
            const auto write_route_timing = [&] {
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
                // The clock network as the post-route timer sees it, to set beside a sign-off extraction (debugging): every
                // clock pin's arrival and slew, and every net driven from a clock pin with its routed wire R and C.
                if (livehd::debug::env<"LHD_CLOCK_TIMING_DUMP">()) {
                  std::ofstream cp(route_dir / "clock_pins.tsv");
                  cp << "pin\tarrival_ps\tslew_ps\tload_ff\n";
                  const auto dump_pin = [&](const std::string& label, const livehd::timing::Feedback::Pin& t) {
                    if (t.clock) {
                      cp << label << '\t' << ps(t.arrival) << '\t' << ps(t.slew) << '\t' << (t.load_ff ? std::format("{:.2f}", *t.load_ff) : std::string("-"))
                         << '\n';
                    }
                  };
                  fb.for_each_pin(dump_pin);
                  std::ofstream cn(route_dir / "clock_nets.tsv");
                  cn << "driver\tpins\twire_um\twire_ff\twire_ohm\n";
                  for (const auto& cnet : placed.parasitics->nets) {
                    const auto* d = fb.find_label(cnet.driver.str());
                    if (!d || !d->clock) {
                      continue;
                    }
                    double c = 0, r = 0;
                    size_t pins = 0;
                    for (const auto& node : cnet.nodes) {
                      c += node.capacitance_ff;
                      pins += !node.pin.empty();
                    }
                    for (const auto& e : cnet.edges) {
                      r += e.resistance_ohm;
                    }
                    cn << cnet.driver.str() << '\t' << pins << '\t' << std::format("{:.2f}\t{:.3f}\t{:.1f}", cnet.wire_length_um, c, r) << '\n';
                  }
                }
              }
            };
            write_route_timing();
            if (flow_steps) {
              if (!dr_rcx.empty() && flow_steps->plan().until == "detail_router.timing") {
                publish_dr();
              }
              flow_steps->stop_after("detail_router.timing");  // --until detail_router.timing: the routed timing files are written
            }
            bool post_size_changed = false;  // fb no longer times the routed design
            // A reroute changes coupling on untouched neighbours too. Use the
            // same pin access, RC and SI windows as a repaired clock handoff.
            // Keep the published snapshot and its pairs until a trial wins.
            livehd::placement::Route_trial_rcx trial_rcx;
            if (rcx_timing && build_pcrs_clock) {
              trial_rcx = [&](const livehd::physical::Floorplan& frame, livehd::physical::Parasitics& rc) {
                const auto snapshot = livehd::rcx::detailed_route(frame, rtech, rc, model, {}, place_options.rcx_rules.get());
                snapshot.apply(rc, livehd::physical::Parasitics::Stage::detailed_route);
                if (!rc.approximate && route_si_couplings) {
                  fast_ranker->set_si(rcx_pairs(snapshot), {static_cast<unsigned>(si_rounds)});
                }
              };
            }
            // Post-route in-place sizing on the routed RC (synth.dr.post_size; B9 first version, pass/place/post_route_size).
            auto finish_sizing = [&] {
              Phase_timer post_phase(res, late_resize ? "detail_router.final_size" : "detail_router.post_size");
              livehd::placement::Post_route_size_io io;
              io.extract_rcx = trial_rcx;
              io.model = model;
              io.dir = route_dir.string();
              io.grid = late_resize ? (request.gcell_hints ? request.gcell_hints.get() : placed.buffer_plan.get()) : nullptr;
              io.hold_target_ps = std::stod(synth_set(opts, "dr.hold_target_ps", "10"));
              if (late_resize && !io.grid) {
                throw std::runtime_error("missing accepted gcell grid for final sizing");
              }
              io.rounds = static_cast<unsigned>(
                  std::max<int64_t>(0, std::strtoll(synth_set(opts, "dr.post_size_rounds", late_resize ? "1" : "2").c_str(), nullptr, 10)));
              io.route = [&](livehd::physical::Floorplan fp, const std::string& only, const std::string& out_def) {
                livehd::routing::Frame frame;
                frame.output_def = out_def;
                frame.lefs = request.lefs;
                frame.floorplan = std::make_shared<const livehd::physical::Floorplan>(std::move(fp));
                // the recovery router alone on the listed nets: cells keep their sites, every other net its metal
                // A deterministic budget: two repair passes, one rip-up, 100k expansions a search; the whole written design is
                // verified (--verify), so new metal is checked against every fixed net and every cell, changed ones included.
                std::vector<std::string> rargs{"--hweight",        "1.05",
                                               "--via-cost",       "120",
                                               "--pd-alpha",       "0.3",
                                               "--budget",         "100000",
                                               "--shift",          "0",
                                               "--chain",          "0",
                                               "--flop-reach",     "0",
                                               "--ripup",          "1",
                                               "--rip-width",      "6",
                                               "--final-passes",   "2",
                                               "--reserve",        "--recovery-only",
                                               "--only",           only,
                                               "--retry-frac",     "2",
                                               "--repair-retries", "2",
                                               "--repair-floor",   "0.2",
                                               "--ladder",         "2",
                                               "--pin-guard",      "10",
                                               "--verify",         "--watchdog-s",
                                               route_watchdog};
                livehd::placement::Route_check check;
                for (auto& f : watched_route(frame, rargs, check.routed.emplace()).verify_findings) {
                  check.findings.push_back({std::move(f.kind), std::move(f.nets), f.xl, f.yl, f.xh, f.yh});
                }
                return check;
              };
              io.setup_target_ps = std::stod(synth_set(opts, "dr.post_size_target_ps", "0"));
              io.max_cells = static_cast<size_t>(
                  std::max<int64_t>(1, std::strtoll(synth_set(opts, "dr.post_size_cells", late_resize ? "8" : "100").c_str(), nullptr, 10)));
              std::vector<livehd::placement::Verify_record> baseline;
              for (const auto& f : result.verify_findings) {
                baseline.push_back({f.kind, f.nets, f.xl, f.yl, f.xh, f.yh});
              }
              auto post = livehd::placement::post_route_size(placed, place_options, evaluate, std::move(routed_fp), baseline, fb, io);
              routed_fp = std::move(post.routed);
              res.recipe_steps.emplace_back(std::format("detail_router.{}.changed={}", late_resize ? "final_size" : "post_size", post.changed));
              std::ofstream(route_dir / "post_size.json") << post.report << '\n';
              if (post.changed) {
                fb = post.timing;
                post_size_changed = true;
                repaired_def = true;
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
            };
            if (post_size_enabled && !late_resize) {
              finish_sizing();
            }
            if (flow_steps) {
              if (!dr_rcx.empty() && flow_steps->plan().until == "detail_router.post_size") {
                if (repaired_def) {
                  extract_dr(routed_fp);
                }
                publish_dr();
              }
              flow_steps->stop_after("detail_router.post_size");
            }
            // Post-route hold repair on the routed RC (synth.dr.hold_repair, pass/place/post_route_hold).
            // On by default (2026-12-02). A design whose routed timing already meets the target pays nothing: no re-timing,
            // no DEF read and no router call (route/post_hold.json says so).
            const double hold_target_ps = std::strtod(synth_set(opts, "dr.hold_target_ps", "10").c_str(), nullptr);
            const bool hold_wanted = truthy(synth_set(opts, "dr.hold_repair", "true"));
            if (hold_wanted && !post_size_changed && livehd::placement::hold_failing_pins(fb, hold_target_ps) == 0) {
              std::ofstream(route_dir / "post_hold.json") << std::format(
                  R"({{"stop":"hold met","checked":"routed timing","hold_wns_ps":{:.2f},"target_ps":{:g}}})", fb.hold_wns ? *fb.hold_wns * fb.time_unit_ps : 0.,
                  hold_target_ps) << '\n';
              livehd::diag::outcome("pass.route", "hold-repair", "time").msg("post-route hold repair: hold met, skipped").emit();
            } else if (hold_wanted) {
              Phase_timer hold_phase(res, "detail_router.hold_repair");
              livehd::placement::Post_route_hold_io io;
              io.extract_rcx = trial_rcx;
              if (trial_rcx && route_si_couplings) {
                // Start hold from the accepted sizing result, even if the
                // ranker last evaluated a rejected swap.
                if (post_size_changed) {
                  extract_routed_rc();
                  extract_si();
                } else {
                  fast_ranker->set_si(route_si_couplings, {static_cast<unsigned>(si_rounds)});
                }
              }
              io.model = model;
              io.dir = route_dir.string();
              const auto number
                  = [&](const char* key, const char* fallback) { return std::strtod(synth_set(opts, std::string("dr.") + key, fallback).c_str(), nullptr); };
              io.rounds = static_cast<unsigned>(std::max(0., number("hold_repair_rounds", "3")));
              io.plan.target_ps = number("hold_target_ps", "10");
              io.plan.setup_margin_ps = number("hold_setup_margin_ps", "10");
              io.plan.max_chain = static_cast<unsigned>(std::max(1., number("hold_max_chain", "16")));
              io.plan.min_share = static_cast<unsigned>(std::max(1., number("hold_min_share", "2")));
              io.plan.max_cells = static_cast<size_t>(std::max(0., number("hold_max_cells", "0")));
              io.protect_fanout = static_cast<size_t>(std::max(0., number("hold_protect_fanout", "0")));
              io.buffer = synth_set(opts, "dr.hold_buffer", "auto");
              io.route_attempts = static_cast<unsigned>(std::clamp(number("hold_route_attempts", "8"), 1., double(UINT_MAX)));
              io.keep_wns = truthy(synth_set(opts, "dr.hold_keep_wns", "true"));
              io.capture_after_shared = truthy(synth_set(opts, "dr.hold_capture_after_shared", "false"));
              io.max_area_frac = std::max(0., number("hold_max_area_frac", "0.05"));
              io.setup_tolerance_ps = std::max(0., number("hold_setup_tolerance_ps", "1"));
              io.on_incomplete = truthy(synth_set(opts, "dr.hold_on_incomplete", "false"));
              io.skip_unfixable = truthy(synth_set(opts, "dr.hold_skip_unfixable", "false"));
              io.min_gain_ps = std::max(0., number("hold_min_gain_ps", "0"));
              io.min_gain_frac = std::max(0., number("hold_min_gain_frac", "0"));
              io.route = [&](livehd::physical::Floorplan fp, const std::string& only, const std::string& out_def) {
                livehd::routing::Frame frame;
                frame.output_def = out_def;
                frame.lefs = request.lefs;
                frame.floorplan = std::make_shared<const livehd::physical::Floorplan>(std::move(fp));
                // the recovery router alone on the listed nets (the budget of post-route sizing): cells keep their sites,
                // every other net its metal, and the whole written design is verified
                std::vector<std::string> rargs{"--hweight", "1.05", "--via-cost", "120", "--pd-alpha", "0.3", "--budget", "100000", "--shift", "0", "--chain",
                                               "0", "--flop-reach", "0", "--ripup", "1", "--rip-width", "6", "--final-passes", "2", "--reserve",
                                               "--recovery-only", "--only", only, "--retry-frac", "2", "--repair-retries", "2", "--repair-floor", "0.2",
                                               "--ladder", "2", "--pin-guard", "10",
                                               // a deterministic cap (was 300 CPU s; 2,000,000 expansions per old CPU
                                               // second): a net left unrouted is a finding and its fix goes back
                                               "--work-limit", "600000000", "--watchdog-s", route_watchdog, "--verify"};
                livehd::placement::Route_check check;
                for (auto& f : watched_route(frame, rargs, check.routed.emplace()).verify_findings) {
                  check.findings.push_back({std::move(f.kind), std::move(f.nets), f.xl, f.yl, f.xh, f.yh});
                }
                return check;
              };
              if (timing_engine == "fast" && fast_ranker) {
                io.starts = [&](const std::vector<std::string>& endpoints) { return fast_ranker->hold_starts(endpoints); };
              }
              // the routed DEF before the repair (a paired sign-off check): steps/230-detail_router.hold_repair/entry with
              // lhd.steps=light, and --from detail_router.hold_repair repeats the repair from it
              std::vector<livehd::placement::Verify_record> baseline;
              for (const auto& f : result.verify_findings) {
                baseline.push_back({f.kind, f.nets, f.xl, f.yl, f.xh, f.yh});
              }
              auto hold = livehd::placement::post_route_hold(placed, place_options, evaluate, std::move(routed_fp), baseline, fb, io);
              routed_fp = std::move(hold.routed);
              fb = std::move(hold.timing);
              std::ofstream(route_dir / "post_hold.json") << hold.report << '\n';
              if (hold.changed) {
                repaired_def = true;
                fs::copy_file(hold.routed_def, request.output_def, fs::copy_options::overwrite_existing);
                fs::remove(hold.routed_def);
                if (fb.wns) {
                  route_wns = *fb.wns * fb.time_unit_ps;
                }
                if (fb.tns) {
                  route_tns = *fb.tns * fb.time_unit_ps;
                }
              }
              livehd::diag::outcome("pass.route", "hold-repair", "time").msg("post-route hold repair: {}", hold.report).emit();
            }
            if (post_size_enabled && late_resize) {
              finish_sizing();
            }
            if (rcx_timing && repaired_def && !clock_audit) {
              extract_routed_rc();
              if (route_si_couplings) {
                extract_si();
              }
              fb = evaluate(placed);
              write_route_timing();
            }
            if (clock_audit) {
              // A rejected repair can leave the ranker on the last trial. Bind the delivered design again.
              if (!fast_ranker) {
                throw Lhd_error{"usage", "synth.clock.audit requires the fast physical timer", "enable the fast timing engine"};
              }
              if (repaired_def) {
                // Sizing and hold repair can move pin accesses, add nets and use
                // estimates on failed extractions. Audit the delivered metal and
                // its actual coverage, including any newly introduced loop cuts.
                if (route_tracks) {
                  route_tracks = livehd::placement::route_tracks(rtech, routed_fp);
                }
                extract_routed_rc();
                placed.graph->get_input_node().attr(livehd::attrs::placement_rc).set(livehd::physical::serialize_parasitics(*placed.parasitics));
              }
              if (route_si_couplings) {
                // Start the same SI rounds as signoff. Incremental trials reuse the previous
                // window factors, including those of rejected edits. A repaired DEF can
                // also have different neighbours and new drivers on the edited wires.
                prior_si = fast_ranker->si_statistics();
                if (repaired_def) {
                  extract_si();
                } else {
                  fast_ranker->set_si(route_si_couplings, {static_cast<unsigned>(si_rounds)});
                }
              }
              fast_ranker->trace_worst_setup();
              fb = evaluate(placed);
              if (!fast_ranker->engine() || !fast_ranker->bound() || !fast_ranker->binding_current(*placed.graph)) {
                throw Lhd_error{"internal", "clock audit has no current routed timing binding", route_dir.string()};
              }
              if (route_si_couplings) {
                route_si = fast_ranker->si_statistics();
              }
              write_route_timing();
              const auto audit = livehd::timing::fast::clock_audit_json(*fast_ranker, fb);
              std::ofstream out(route_dir / "clock_audit.json");
              out << audit << '\n';
              out.close();
              if (!out) {
                throw Lhd_error{"io", "failed to write clock audit", route_dir.string()};
              }
            }
            livehd::diag::outcome("pass.route", "route-timing", "time")
                .msg(
                    "post-route timing on {} extracted nets ({} kept the estimate): WNS {} ps, TNS {} ps; worst path {} pins, "
                    "see route/worst_path.txt",
                    rc_routed, rc_kept, route_wns ? std::format("{:.1f}", *route_wns) : std::string("n/a"),
                    route_tns ? std::format("{:.1f}", *route_tns) : std::string("n/a"), fb.path.size())
                .emit();
          } catch (const livehd::routing::Watchdog_error& e) {  // never a skipped step: the run fails
            throw Lhd_error{"internal", e.what(), "a livelock or a bug: see " + route_dir.string() + "; synth.dr.watchdog_s"};
          } catch (const std::exception& e) {
            if (rcx_timing) {
              throw Lhd_error{"unsupported", "detailed RC timing failed", e.what()};
            }
            if (clock_audit) {
              throw Lhd_error{"internal", "clock audit requires completed route timing", e.what()};
            }
            livehd::diag::warn("pass.route", "route-timing-skipped", "time").msg("post-route timing skipped: {}", e.what()).emit();
          }
          if (!route_watchdog_fired.empty()) {  // a post-route step caught it as a failed round: the run still fails
            throw Lhd_error{"internal", route_watchdog_fired, "a livelock or a bug: see " + route_dir.string() + "; synth.dr.watchdog_s"};
          }
        }
        if (clock_audit && !legal_stop && !fs::is_regular_file(route_dir / "clock_audit.json")) {
          throw Lhd_error{"usage", "clock audit requires routed timing", "enable the physical timer with a Liberty and clock constraints"};
        }
        delivered_route = {};  // what the routed timing did not take
        if (repaired_def) {
          // The findings reported are those of the DEF that is delivered. Sizing and hold repair route their nets again
          // and keep a round only without new findings, but one they remove (or, were the rule to change, one they
          // add) has to show: the whole written design is read back once, and route/findings.tsv with it.
          livehd::routing::Frame delivered;
          delivered.input_def = request.output_def;
          delivered.lefs = request.lefs;
          try {
            auto checked = livehd::routing::verify_frame(
                delivered, synth_route_settings(opts, {"--verify", "--verify-report", (route_dir / "findings.tsv").string()}, place_options));
            result.findings = std::move(checked.findings);
            result.verify_findings = std::move(checked.verify_findings);
            res.recipe_steps.emplace_back(std::format("pass.route.recheck.findings={}", result.verify_findings.size()));
          } catch (const std::exception& e) {
            // The previous verdict belongs to a different DEF.
            throw Lhd_error{"internal", "could not verify the repaired routed DEF", e.what()};
          }
        }
        int64_t bare = 0, disconnected = 0, findings = 0;
        for (const auto& [name, count] : result.findings) {
          findings += count;
          if (name == "verify_nets_without_wires") {
            bare = count;
          } else if (name == "verify_open_nets") {
            disconnected = count;
          }
        }
        rapidjson::Document q;
        q.Parse(placed.qor.c_str());
        if (!legal_stop && !q.HasParseError() && q.IsObject()) {
          rapidjson::Value r(rapidjson::kObjectType);
          auto& a = q.GetAllocator();
          r.AddMember("unrouted", bare, a);
          r.AddMember("open_nets", bare + disconnected, a);
          r.AddMember("findings", findings, a);
          r.AddMember("complete", findings == 0, a);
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
          if (route_si) {  // synth.route.timing_si: the extraction's timing at factor 1 (base) and windowed, the overhead
            const auto all = fast_ranker ? fast_ranker->si_statistics() : *route_si;
            rapidjson::Value si(rapidjson::kObjectType);
            si.AddMember("fp_pairs", static_cast<int64_t>(route_si_fp_pairs), a);
            si.AddMember("pairs", static_cast<int64_t>(route_si->resolved_pairs), a);
            si.AddMember("nets", static_cast<int64_t>(route_si->nets_coupled), a);
            si.AddMember("rounds", route_si->first_rounds, a);
            si.AddMember("base_wns_ps", route_si->base_wns_ps, a);
            si.AddMember("base_tns_ps", route_si->base_tns_ps, a);
            si.AddMember("base_hold_wns_ps", route_si->base_hold_wns_ps, a);
            si.AddMember("base_hold_tns_ps", route_si->base_hold_tns_ps, a);
            si.AddMember("wns_ps", route_si->wns_ps, a);
            si.AddMember("tns_ps", route_si->tns_ps, a);
            si.AddMember("hold_wns_ps", route_si->hold_wns_ps, a);
            si.AddMember("hold_tns_ps", route_si->hold_tns_ps, a);
            si.AddMember("late_nets_1ff", static_cast<int64_t>(route_si->late_nets_1ff), a);
            si.AddMember("early_nets_1ff", static_cast<int64_t>(route_si->early_nets_1ff), a);
            si.AddMember("max_late_ff", route_si->max_late_ff, a);
            si.AddMember("max_early_ff", route_si->max_early_ff, a);
            si.AddMember("sum_late_ff", route_si->sum_late_ff, a);
            si.AddMember("sum_early_ff", route_si->sum_early_ff, a);
            si.AddMember("evaluations", static_cast<int64_t>(all.evaluations + prior_si.evaluations), a);
            si.AddMember("total_rounds", static_cast<int64_t>(all.rounds + prior_si.rounds), a);
            si.AddMember("couplings_s", route_si_couplings_s, a);
            si.AddMember("windows_s", all.seconds + prior_si.seconds, a);
            r.AddMember("si", si, a);
          }
          q.AddMember("route", r, a);
          rapidjson::StringBuffer buffer;
          rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
          q.Accept(writer);
          placed.qor = buffer.GetString();
        }
        if (!legal_stop) {
          routed_def = request.output_def;
          if (!dr_rcx.empty() || rcx_timing) {
            publish_dr();
          }
          if (place_options.buffers_after_gr || audit_def) {
            const auto final_frame = livehd::physical::read_def(routed_def);
            if (audit_def) {
              recount(final_frame, true);
            }
            if (place_options.buffers_after_gr) {
              livehd::placement::write_tree_shapes(final_frame, place_options, realized_roots, place_options.output_dir + "/tree_shapes_routed.tsv");
            }
          }
          if (learn_realization && !realization_identity.empty() && placed.stable_global_route) {
            const auto tmp = realization_path.string() + std::format(".{}.tmp", ::getpid());
            std::ofstream record(tmp);
            record.exceptions(std::ios::failbit | std::ios::badbit);
            record << "realization-v1 " << realization_identity << "\ngrid";
            for (auto value : learned.grid) {
              record << ' ' << value;
            }
            record << '\n';
            for (const auto& [name, xy] : learned.flop_targets) {
              record << "flop " << name << ' ' << xy.first << ' ' << xy.second << '\n';
            }
            std::ifstream shapes(place_options.output_dir + "/tree_shapes_routed.tsv");
            std::string line, name;
            std::getline(shapes, line);
            while (std::getline(shapes, line)) {
              unsigned n;
              if (std::istringstream(line) >> name >> n) {
                record << "buffer " << name << ' ' << n << '\n';
              }
            }
            std::ifstream failures(route_dir / "gcell_fail.tsv");
            while (std::getline(failures, line)) {
              int col, row, tile, count;
              std::string kind;
              if (std::istringstream(line) >> col >> row >> tile >> kind >> count && count > 0) {
                if (tile >= 0) {
                  learned.cuts[tile] = 1;
                }
                record << "observation " << line << '\n';
              }
            }
            for (const auto& [tile, n] : learned.cuts) {
              record << "short " << tile << ' ' << n << '\n';
            }
            record << "end\n";
            record.close();
            fs::rename(tmp, realization_path);
          }

          res.recipe_steps.emplace_back("detail_router.route");
          res.outputs.push_back(routed_def);
          res.outputs.push_back((route_dir / "findings.tsv").string());
          if (gui_session) {
            publish_routed_gui(place_options, livehd::physical::read_def(routed_def), request.lefs);
            gui_session->set_note(std::format("Routing finished with {} open nets and {} verification findings", bare + disconnected, findings));
          }
        }
      }
      livehd::placement::flow_trace::leave();
      if (build_pcrs_clock && physical_clock_ready) {
        livehd::placement::record_final_clock_leaf_geometry(placed, place_options.output_dir);
      }
      prepare_physical_timing();
      {
        rapidjson::Document report, statistics;
        report.Parse(placed.qor.c_str());
        if (place_options.reset_after_gr && placed.pcrs_stats) {
          const auto flops = std::ranges::count_if(placed.floorplan.components,
                                                   [](const auto& cell) { return livehd::pcrs::instance_leaf(cell.name).starts_with("__pcrs_rstf"); });
          livehd::pcrs::write_qor(report, *placed.pcrs_stats, place_options.reset_fanout, flops);
        }
        if (timing_engine == "fast") {
          // The native ranker's counters, in the OpenTimer session's field names.
          auto st = fast_ranker ? fast_ranker->statistics() : livehd::timing::fast::Physical_ranker::Statistics{};
          st.binds += steps_ranker_base.binds + placed_ranker_base.binds;  // a restart continues the recorded counters
          st.ranks += steps_ranker_base.ranks + placed_ranker_base.ranks;
          st.evaluations += steps_ranker_base.evaluations + placed_ranker_base.evaluations;
          if (steps_ranker_bound && fast_ranker && fast_ranker->statistics().binds > 0) {
            --st.binds;  // the restart's fresh ranker bound once where the recorded one was still bound
          }
          const auto js = std::format(R"({{"engine":"fast","evaluations":{},"builds":{},"ranking_evaluations":{},"detailed_evaluations":{},)"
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
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        report.Accept(writer);
        placed.qor = buffer.GetString();
      }
      place_qor = placed.qor;
      // The workdir physical record: this placement measured at the roots of the native
      // mapper's covers, kept for the next mapping of the same logic. It costs one evaluation of the placed design.
      if (native_tmap && timing_engine == "fast" && user_workdir && opts.incremental && placed.parasitics && placed.graph) {
        Phase_timer phase(res, "pass.tmap.record");
        const auto directory = (fs::path(opts.workdir) / mapper->cache_dir).string();
        try {
          const auto& cover_directory = selected_cover_cache.empty() ? directory : selected_cover_cache;
          auto record = livehd::synth::Physical_record::load(cover_directory);
          if (!record.regions.empty()) {
            livehd::synth::Physical_sample sample;
            absl::flat_hash_map<const hhds::Graph*, std::string_view> modules;
            size_t declared = 0;  // port bits the measured regions declare
            for (const auto& graph : mapped_top->definitions().graphs()) {
              const auto entry = record.regions.find(graph->get_name());
              if (entry == record.regions.end()) {
                continue;
              }
              const bool generated = entry->second.structure.starts_with("ware/");
              if (!generated && !graph->get_input_node().attr(livehd::attrs::synth_region).has()) {
                continue;
              }
              const auto& module = entry->first;
              modules.emplace(graph.get(), module);
              auto& ports = sample.ports[module];
              ports = livehd::synth::region_ports(*graph);
              if (generated) {
                livehd::diag::info("pass.tmap", "ware-record", "progress").msg("{} has {} boundary pins", module, ports.size()).emit();
              }
              for (const auto* decls : {&graph->get_io()->get_input_pin_decls(), &graph->get_io()->get_output_pin_decls()}) {
                for (const auto& decl : *decls) {
                  declared += std::max<size_t>(1, static_cast<size_t>(decl.bits));
                }
              }
            }
            // The placed cells that are cells of a mapped region body, by the hierarchy of the mapped design. A cell
            // the placement added is not one, whatever its name: `__place_rebuffer_<instance>_<n>` ends like the
            // cell it buffers.
            absl::flat_hash_set<std::string_view> placed_names;
            for (auto node : placed.graph->body().nodes()) {
              if (node.get_subnode_io()) {
                placed_names.insert(node.get_name());
              }
            }
            // Resolve each cell type once, even when a definition occurs many times.
            absl::flat_hash_map<const hhds::GraphIO*, hhds::Instance_action> actions;
            auto leaf_cells = [&](const hhds::Instance_site& site) {
              const auto& io = site.target_io();
              const auto [it, fresh] = actions.try_emplace(&io, hhds::Instance_action::descend);
              if (fresh && timing_tech.macros.contains(std::string(io.get_name()))) {
                it->second = hhds::Instance_action::opaque;
              }
              return it->second;
            };
            const auto hierarchy = mapped_top->grouped_hierarchy(hhds::Hierarchy_policy{leaf_cells});
            auto* const library = mapped_top->get_io()->get_library();
            struct Region_cell {
              std::string_view module;
              std::string cell, occurrence;
              bool state = false;  // not a gate of the mapper's library: a register of the body
            };
            absl::flat_hash_set<std::string_view> cover_gates;
            {
              std::string why;
              if (const auto gates = livehd::tmap::shared_match_library(liberty, why, false, lef_clock_buffers)) {
                for (uint32_t id = 0; id < gates->size(); ++id) {
                  cover_gates.insert(gates->gate(id).name);
                }
              }
            }
            size_t state_cells = 0;  // registers in the bodies of the measured regions, per occurrence
            absl::flat_hash_map<std::string, Region_cell> owner;
            absl::flat_hash_map<const hhds::GraphIO*, bool> is_state;
            const bool trace_ware = livehd::diag::enabled("pass.tmap", "ware-record");
            absl::flat_hash_set<const hhds::Graph*> reported;
            for (const auto& occurrence : hierarchy.nodes()) {
              const auto node = occurrence.base_node();
              const auto io = node.get_subnode_io();
              if (!io || node.get_name().empty()) {
                continue;
              }
              const auto module = modules.find(node.get_graph());
              if (module == modules.end()) {
                continue;
              }
              auto steps = occurrence.path().steps();
              if (!steps.empty() && steps.back().subnode == node.get_definition_index()) {
                steps = steps.first(steps.size() - 1);  // the leaf instance's name is appended below
              }
              std::string name;
              for (const auto& step : steps) {
                name += livehd::graph_util::physical_instance_prefix(library->get_node(step.subnode));
              }
              auto region_path = name;
              name += node.get_name();
              bool is_placed = placed_names.contains(name);
              if (!is_placed) {
                name = livehd::graph_util::logical_hier_name(name, true);
                is_placed = placed_names.contains(name);
              }
              const auto [kind, fresh] = is_state.try_emplace(io.get(), false);
              if (fresh) {
                kind->second = !cover_gates.empty() && !cover_gates.contains(io->get_name());
              }
              const bool state = kind->second;
              state_cells += state ? 1 : 0;
              if (trace_ware && node.attr(livehd::attrs::ware_slot).has() && reported.insert(module->first).second) {
                livehd::diag::info("pass.tmap", "ware-record", "progress").msg("{} sample {} placed={}", module->second, name, is_placed).emit();
              }
              if (is_placed) {
                owner.emplace(std::move(name), Region_cell{module->second, std::string(node.get_name()), std::move(region_path), state});
              }
            }
            const auto timed = evaluate(placed);
            sample.stage = "final";
            sample.timing = "fast";
            sample.dbu_per_um = static_cast<double>(placed.floorplan.dbu);
            sample.parasitics = placed.parasitics.get();
            sample.timing_pins = &timed;
            sample.region_of = [&](std::string_view instance) -> livehd::synth::Physical_sample::Owner {
              const auto at = owner.find(instance);
              if (at == owner.end()) {
                return {};
              }
              return {at->second.module, at->second.cell, at->second.state, at->second.occurrence};
            };
            // A later round can inherit blocks from an earlier recipe. Only
            // publish regions that belong to the selected design.
            std::erase_if(record.regions, [&](const auto& entry) { return !sample.ports.contains(entry.first); });
            const auto measured = record.measure(sample);
            record.save(directory);
            measured_record = livehd::synth::Physical_record::path(directory);
            res.recipe_steps.emplace_back(std::format("pass.tmap.record.regions={}.roots={}.ports={}", measured.regions, measured.roots, measured.ports));
            if (opts.stats) {
              std::print(
                  "pass.tmap.record: {} region(s) of {} instance(s), {} root(s), {} register(s) ({} in the bodies, {} "
                  "placed under their name), {} of {} port bit(s), {} timing relation(s)\n",
                  measured.regions, measured.occurrences, measured.roots, measured.state, state_cells,
                  std::ranges::count_if(owner, [](const auto& cell) { return cell.second.state; }), measured.ports, declared, record.relations.size());
            }
          }
        } catch (const std::runtime_error& error) {  // the record is advice: a failure to keep it never fails the run
          livehd::diag::warn("synth", "physical-record", "io").msg("{}", error.what()).emit();
        }
      }
      placed.graph->get_io()->get_library()->save(net_dir);
      if (gui_session && !opts.workdir.empty() && opts.gui_worker_tier.empty() && placed.cells_legal && fast_ranker
          && !place_options.mutation_policy().no_resynthesis && livehd::synth::has_cone_provider(color_provider)) {
        const auto scopes = find_adder_scopes(*placed.graph, adder_sources);
        if (!scopes.empty()) {
          auto trials = std::make_shared<Adder_trials>();
          trials->provider = color_provider;
          trials->options = place_options;
          trials->options.gui.reset();
          trials->options.gui_rank = {};
          trials->options.gui_evaluate = {};
          trials->options.gui_journal.reset();
          trials->options.pg = "off";
          trials->options.repair_trials.reset();
          trials->options.growth_budget.reset();
          trials->options.output_dir = root + "/place";
          trials->ranker = std::move(fast_ranker);
          trials->propagated_clock = physical_clock_ready;
          trials->initial_scene = gui_session->scene();
          trials->net_directory = net_dir;
          trials->net_top = placed.graph->get_name();
          trials->baseline = placed;
          trials->baseline.graph.reset();
          trials->baseline.publish_exploration = {};
          trials->baseline.fp_library.reset();
          std::string catalog = "[";
          for (const auto& [scope, source] : scopes) {
            if (!trials->scopes.empty()) {
              catalog += ',';
            }
            catalog += std::format(R"({{"id":"{}","occurrence":{},"source":{}}})", trials->scopes.size(), livehd::synth_attr::quote(scope.first),
                                   livehd::synth_attr::quote(source));
            trials->scopes.push_back(scope);
          }
          gui_finish.adder_scopes = catalog + "]";
          gui_finish.adder_provider
              = [search = std::move(trials)](auto action, const auto& scope, const auto& choice) { return search->run(action, scope, choice); };
        }
      }
      place_options.arrangement_search_scope = {};  // captures this block's evaluation counters by reference
    }
    for (const auto& path : place_options.lefs) {
      res.inputs.push_back(path);
    }
    if (!place_options.tech_rc_file.empty()) {
      res.inputs.push_back(place_options.tech_rc_file);
    }
    if (!fastroute_path.empty()) {
      res.inputs.push_back(fastroute_path);
    }
    if (!rcx_rules_path.empty()) {
      res.inputs.push_back(rcx_rules_path);
    }
    if (place_options.clock_coupling) {
      res.inputs.push_back(synth_set(opts, "route.timing_coupling", ""));
    }
    if (!place_options.tracks_file.empty()) {
      res.inputs.push_back(place_options.tracks_file);
    }
    if (!place_options.macro_seed_state.empty()) {
      res.inputs.push_back(place_options.macro_seed_state);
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
  if (run_sta && !macro_plan_only && !tail_resume) {
    // A tail restart opens signoff when it restores the entry below.
    livehd::placement::flow_trace::enter("signoff");
  }
  // The entry of signoff.timing (lhd/flow_steps.hpp): what the report and its STA read from the steps before it. A flow
  // with lhd.steps writes it here; `--from signoff.timing` puts it back instead of running the steps before.
  std::unique_ptr<hhds::GraphLibrary> steps_library;  // the placed netlist of a restart, alive through the reports
  std::string steps_sta_qor;                          // --from physical_cache.store: the report's STA as the recorded run wrote it
  const bool steps_tail = flow_steps && run_place && run_sta && !macro_plan_only && place_options.chunk_manifest.empty();
  if (steps_tail) {
    namespace st = lhd::steps;
    if (tail_resume) {
      const auto loaded = flow_steps->load_entry(flow_steps->plan().from);  // signoff.timing or physical_cache.store
      rapidjson::Document s;
      s.Parse<rapidjson::kParseFullPrecisionFlag>(loaded.state.c_str());
      if (s.HasParseError() || !s.IsObject()) {
        throw Lhd_error{"checkpoint", "unreadable entry state of " + flow_steps->plan().from, (loaded.dir / "state.json").string()};
      }
      if (save_resume) {
        steps_sta_qor = s["sta_qor"].GetString();
      }
      place_qor = s["place_qor"].GetString();
      physical_clock_ready = s["physical_clock_ready"].GetBool();
      routed_def = s["routed_def"].GetString();
      if (s["unroutable_stop"].IsArray()) {
        const auto& u = s["unroutable_stop"];
        unroutable_stop = Lhd_error{u[0].GetString(), u[1].GetString(), u[2].GetString()};
      }
      steps_library = std::make_unique<hhds::GraphLibrary>();
      steps_library->load(net_dir);
      const auto io = steps_library->find_io(top);
      if (!io || !io->get_graph()) {
        throw Lhd_error{"checkpoint", "the placed netlist of the signoff.timing entry has no top", net_dir};
      }
      net.graphs = {io->get_graph()};
      // the placed RC the flow held in memory: the graph's own copy, read back exactly (or the entry's, if they differed)
      const auto rc_file = loaded.dir / "rc.json";
      std::string rc_text;
      if (fs::is_regular_file(rc_file)) {
        rc_text = livehd::file_utils::read_file(rc_file.string()).value_or("");
      } else if (auto stored = io->get_graph()->get_input_node().attr(livehd::attrs::placement_rc); stored.has()) {
        rc_text = stored.get();
      }
      if (!rc_text.empty()) {
        auto rc = std::make_shared<livehd::physical::Parasitics>(livehd::physical::deserialize_parasitics_exact(rc_text));
        net.physical_timing_cuts = rc->timing_cuts;
        net.physical_rc = std::move(rc);
      }
      // synth.route.timing_si: the routed coupling pairs detail_router.timing gave the report (a restart skips that step)
      if (s.HasMember("si") && s["si"].GetBool()) {
        route_si_couplings = load_route_si(loaded.dir / "si.json");
      }
      steps_restore_result(res, s["result"]);
      if (loaded.binary_differs) {
        res.recipe_steps.emplace_back("steps: the signoff.timing entry was written by another binary");
      }
      res.recipe_steps.emplace_back("steps: restarted at " + flow_steps->plan().from + " from " + loaded.dir.string());
    } else if (!flow_steps->before_from("signoff.timing")) {
      std::vector<st::File_entry> files{
          { fs::absolute(net_dir), true},
          {fs::absolute(qor_path), true}
      };
      std::string rc_note = "graph";
      if (net.physical_rc) {
        const auto io = net.graphs.empty() ? nullptr : net.graphs.front();
        const auto text = livehd::physical::serialize_parasitics(*net.physical_rc);
        bool same = false;
        if (io) {
          if (auto stored = io->get_input_node().attr(livehd::attrs::placement_rc); stored.has()) {
            same = stored.get() == text;
          }
        }
        if (!same) {
          std::error_code ec;
          fs::create_directories(flow_steps->entry_dir("signoff.timing"), ec);
          std::ofstream(flow_steps->entry_dir("signoff.timing") / "rc.json") << text;
          files.push_back({"rc.json", false});
          rc_note = "entry";
        }
      }
      // synth.route.timing_si: the routed coupling pairs the report times, set by detail_router.timing (skipped by a restart)
      if (route_si_couplings) {
        fs::create_directories(flow_steps->entry_dir("signoff.timing"));
        save_route_si(flow_steps->entry_dir("signoff.timing") / "si.json", *route_si_couplings);
        files.push_back({"si.json", false});
      }
      rapidjson::StringBuffer sb;
      rapidjson::Writer<rapidjson::StringBuffer> w(sb);
      w.StartObject();
      w.Key("place_qor");
      w.String(place_qor.c_str());
      w.Key("physical_clock_ready");
      w.Bool(physical_clock_ready);
      w.Key("routed_def");
      w.String(routed_def.c_str());
      w.Key("unroutable_stop");
      if (unroutable_stop) {
        w.StartArray();
        w.String(unroutable_stop->cls.c_str());
        w.String(unroutable_stop->msg.c_str());
        w.String(unroutable_stop->hint.c_str());
        w.EndArray();
      } else {
        w.Null();
      }
      w.Key("rc");
      w.String(rc_note.c_str());
      w.Key("si");
      w.Bool(route_si_couplings != nullptr);
      w.Key("result");
      const auto snapshot = steps_result_snapshot(res);
      w.RawValue(snapshot.data(), snapshot.size(), rapidjson::kObjectType);
      w.EndObject();
      if (!routed_def.empty()) {
        files.push_back({fs::absolute(routed_def), true});
      }
      flow_steps->save_entry("signoff.timing", files, std::string_view{sb.GetString(), sb.GetSize()});
    }
  }
  if (flow_steps) {
    // A rejected gate skips the detailed router. Its error normally waits for
    // the final outputs, but --until would bypass it via a successful Stop_after.
    // The placement and gate reports are already on disk at this boundary.
    if (unroutable_stop && !flow_steps->plan().until.empty()) {
      fail_physical(opts, *unroutable_stop);
    }
    flow_steps->stop_after("detail_router.hold_repair");  // --until any step up to here stops at this boundary
  }

  // ---- 4. STA -----------------------------------------------------------------
  std::string sta_qor = steps_sta_qor;  // --from physical_cache.store: the recorded report, not run again
  if (report_depth && !macro_plan_only && !save_resume && (!run_sta || report_engine != "fast")) {
    Phase_timer phase(res, "signoff.depth");
    livehd::timing::fast::Report_inputs inputs;
    inputs.depth_max = depth_max;
    inputs.corner_name = liberty;
    for (const auto path : absl::StrSplit(liberty + "," + extra_libs(), absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
      const auto text = livehd::liberty::read_liberty_file(std::string(path));
      if (!text) {
        throw Lhd_error{"io", "the depth report cannot read " + std::string(path), ""};
      }
      inputs.liberty_text += *text + "\n";
    }
    const auto path = root + "/depth.json";
    std::ofstream report(path);
    report << livehd::timing::fast::structural_depth_json(*net.graphs.front()->get_io()->get_library(), top, inputs) << '\n';
    report.close();
    if (!report) {
      throw Lhd_error{"io", "cannot write " + path, ""};
    }
    if (user_workdir) {
      res.outputs.push_back(path);
    }
  }
  if (run_sta && !macro_plan_only && !save_resume) {
    sta_qor = timing_report("signoff.timing");
  }

  if (flow_steps && run_sta && !macro_plan_only) {
    flow_steps->stop_after("signoff.timing");  // --until signoff.timing (or --only signoff.timing): timing.json is written
  }
  // The entry of physical_cache.store: the signoff.timing entry (its files and state) plus the report's STA and the result so far.
  if (steps_tail && !save_resume && !flow_steps->before_from("physical_cache.store")) {
    namespace st = lhd::steps;
    const auto t240 = flow_steps->entry_dir("signoff.timing");
    const auto edir = flow_steps->entry_dir("physical_cache.store");
    const auto e240 = livehd::file_utils::read_file((t240 / "entry.json").string());
    const auto s240 = livehd::file_utils::read_file((t240 / "state.json").string());
    std::error_code ec;
    fs::remove_all(edir, ec);
    fs::create_directories(edir, ec);
    rapidjson::Document entry, s;
    if (e240) {
      entry.Parse(e240->c_str());
    }
    if (s240) {
      s.Parse<rapidjson::kParseFullPrecisionFlag>(s240->c_str());
    }
    if (entry.IsObject() && entry.HasMember("files") && s.IsObject() && s.HasMember("result")) {
      std::vector<st::File_entry> files;
      for (const auto& f : entry["files"].GetArray()) {
        const std::string path = f["path"].GetString();
        if (f["ref"].GetBool()) {
          files.push_back({path, true});
        } else if (path != "state.json") {  // an owned file of the signoff.timing entry (rc.json): copied, it is small
          fs::copy_file(t240 / path, edir / path, fs::copy_options::overwrite_existing, ec);
          files.push_back({path, false});
        }
      }
      files.push_back({fs::absolute(timing_path), true});
      auto& a = s.GetAllocator();
      const auto snapshot = steps_result_snapshot(res);
      rapidjson::Document result(&a);
      result.Parse<rapidjson::kParseFullPrecisionFlag>(snapshot.c_str());
      s["result"] = rapidjson::Value(result, a);
      s.AddMember("sta_qor", rapidjson::Value(sta_qor.c_str(), a), a);
      rapidjson::StringBuffer sb;
      rapidjson::Writer<rapidjson::StringBuffer> w(sb);
      s.Accept(w);
      flow_steps->save_entry("physical_cache.store", files, std::string_view{sb.GetString(), sb.GetSize()});
    }
  }
  if (run_place) {
    rapidjson::Document placement, timing;
    placement.Parse(place_qor.c_str());
    res.routing_failed = routing_failed(placement);
    timing.Parse(sta_qor.c_str());
    auto& allocator = placement.GetAllocator();
    if (!timing.HasParseError() && timing.IsObject() && timing.HasMember("designs") && timing["designs"].IsArray() && !timing["designs"].Empty()) {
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
      if (gui_session && design.IsObject() && design.HasMember("setup_summary") && design["setup_summary"].IsObject() && design.HasMember("wns")
          && design["wns"].IsNumber() && design.HasMember("time_unit_ps") && design["time_unit_ps"].IsNumber()) {
        rapidjson::StringBuffer endpoint_buffer;
        rapidjson::Writer<rapidjson::StringBuffer> endpoint_writer(endpoint_buffer);
        design["setup_summary"].Accept(endpoint_writer);
        const auto unit = design["time_unit_ps"].GetDouble();
        const double tns = design.HasMember("tns") && design["tns"].IsNumber() ? design["tns"].GetDouble() * unit : std::nan("");
        gui_session->set_final_timing(design["wns"].GetDouble() * unit, tns, endpoint_buffer.GetString(), routed_def.empty() ? "placement_rc" : "routed_rc");
      }
    }
    rapidjson::StringBuffer buffer;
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
    }
  }

  // ---- reports ----------------------------------------------------------------
  // The envelope's "qor" member: {kind:"synth", abc:<technology-map>, sta:<sta>}, each sub-report byte-identical to what
  // its pass alone embeds. `abc` is the mapping report of either mapper (its `mapper` member says which); an already
  // mapped input has none.
  const auto timing_target = [&]() {
    rapidjson::Document sta;
    if (!sta_qor.empty() && !sta.Parse(sta_qor.c_str()).HasParseError()) {
      report_synth_timing(opts, res, &sta);
    }
    return timing_target_json(abc_qor, sta, sdc);
  }();
  res.qor_json = std::format(R"({{"schema_version":1,"kind":"synth","top":"{}","abc":{}{}{}}})", json_escape_min(top),
                             abc_qor.empty() ? std::string{"null"} : abc_qor, sta_qor.empty() ? std::string{} : std::format(R"(,"sta":{})", sta_qor),
                             timing_target.empty() ? std::string{} : std::format(R"(,"timing_target":{})", timing_target));
  if (sram_gates.candidates) {
    res.qor_json.pop_back();
    res.qor_json
        += std::format(R"(,"sram_clock":{{"candidates":{},"gated":{},"added_area":{}}}}})", sram_gates.candidates, sram_gates.gated, sram_gates.added_area);
  }
  if (clock_plan) {
    res.qor_json.pop_back();
    res.qor_json += R"(,"clock_feedback":)" + prediction + "}";
  }
  if (clock_trial) {
    res.qor_json.pop_back();
    res.qor_json += R"(,"clock_sources":)" + clock_sources_json(*clock_trial) + "}";
  }
  // The search report exists only in the run that mapped the design. Keep it beside the mapper's
  // report, so a restart past synthesis returns the same QoR as the run it resumes.
  if (bsyn && user_workdir) {
    const auto path = qor_path + ".bsyn.json";
    if (!backsynth_report.empty()) {
      std::ofstream(path) << backsynth_report << '\n';
    } else if (steps_resume) {
      backsynth_report = slurp_json(path);
    } else {
      std::error_code ec;
      fs::remove(path, ec);
    }
  }
  if (!backsynth_report.empty()) {
    res.qor_json.pop_back();
    res.qor_json += R"(,"bsyn":)" + backsynth_report + "}";
  }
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
        reused = inc.HasMember("reused_blocks") && inc["reused_blocks"].IsUint64() && inc["reused_blocks"].GetUint64() > 0;
      }
    }
    if (measured_plan && !reused && fs::is_regular_file(path)) {
      auto bundle = livehd::metadata::Bundle::read(path);
      const auto plans = bundle.select("livehd.placement.chunk_plan", top);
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
    // Never export a timing.json an earlier run left in the same workdir.
    for (const auto& src :
         {qor_path, run_sta && !macro_plan_only ? timing_path : std::string{},
          report_depth && !macro_plan_only && (!run_sta || report_engine != "fast") ? root + "/depth.json" : std::string{}, clock_structure_path}) {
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
  }

  // The mapped netlist as Verilog: --emit verilog:FILE / --emit-dir verilog:DIR
  // (cgen over the cell-instantiating netlist, as `lhd compile lg:net` would).
  emit_verilog_outputs(opts, res, net);
  if (unroutable_stop) {
    // after every output of the placement is written, and before the physical cache keeps it
    fail_physical(opts, *unroutable_stop);
  }
  livehd::placement::flow_trace::leave();
  if (clock_audit) {
    const auto path = route_dir / "clock_audit.json";
    if (!fs::is_regular_file(path)) {
      throw Lhd_error{"internal", "requested routed clock audit is missing", path.string()};
    }
    res.outputs.push_back(path.string());
  }
  if (physical_cache && !restored_library) {
    Phase_timer phase(res, "physical_cache.store");
    try {
      if (run_route) {
        if (route_si_couplings) {
          save_route_si(route_dir / "si.json", *route_si_couplings);
        } else {
          fs::remove(route_dir / "si.json");
        }
      }
      physical_cache->publish(net_dir, root + "/place", route_dir, measured_record);
    } catch (const std::exception& error) {
      livehd::diag::warn("synth", "physical-cache-save", "io").msg("cannot retain completed placement: {}", error.what()).emit();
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

// lhd pcrs-replay DEF OUT_DIR [--clock-port PORT]... synth ARGS...: the final PCRS clock build (final_plan.clock_tree) alone
// on a placed DEF, with the placement options the given `lhd synth` arguments resolve to. The graph is rebuilt from the DEF
// connectivity, so it carries no clock roles: the clock ports are the --clock-port names, else the DEF pins with USE CLOCK,
// else the ports of the SDC's create_clock. pcrs_clock.json and pcrs_clock.def go to OUT_DIR.
int pcrs_replay(int argc, char** argv) {
  std::vector<std::string> ports;
  int synth_at = -1;
  for (int i = 4; i < argc; ++i) {
    if (std::string_view(argv[i]) == "--clock-port" && i + 1 < argc) {
      ports.emplace_back(argv[++i]);
    } else if (std::string_view(argv[i]) == "synth") {
      synth_at = i;
      break;
    }
  }
  if (argc < 5 || synth_at < 0) {
    std::fprintf(stderr, "usage: lhd pcrs-replay DEF OUT_DIR [--clock-port PORT]... synth ARGS...\n");
    return 2;
  }
  try {
    std::vector<char*> args{const_cast<char*>("lhd")};
    args.insert(args.end(), argv + synth_at, argv + argc);
    const auto opts = parse_args(static_cast<int>(args.size()), args.data());
    auto options = placement_options(opts);
    options.liberty = resolve_liberty(opts);
    options.output_dir = argv[3];
    fs::create_directories(options.output_dir);
    const auto sdc_path = synth_set(opts, "sdc", "");
    std::string sdc;
    if (!sdc_path.empty()) {
      sdc = livehd::file_utils::read_file(sdc_path).value_or("");
    }
    const auto& tech = options.technology();
    livehd::placement::Result placed;
    placed.floorplan = livehd::physical::read_def(argv[2]);
    const auto& fp = placed.floorplan;
    placed.fp_library = std::make_shared<hhds::GraphLibrary>();
    placed.graph = livehd::physical::mapped_graph(*placed.fp_library, fp, tech.lef);
    placed.prects = livehd::placement::prects_library(tech.cells);
    if (ports.empty()) {
      for (const auto& t : fp.terminals) {
        if (t.use == "CLOCK") {
          ports.push_back(t.name);
        }
      }
    }
    if (ports.empty()) {
      static const std::regex clock_port(R"(create_clock[^\n]*get_ports\s+\{?\s*([A-Za-z_][\w\[\]]*))");
      for (auto it = std::sregex_iterator(sdc.begin(), sdc.end(), clock_port); it != std::sregex_iterator(); ++it) {
        ports.push_back((*it)[1].str());
      }
      // Resolve an indirect get_ports reference such as set clk_name X followed by get_ports $clk_name.
      static const std::regex named(R"(set\s+(\w+)\s+(\w+)\s*\n)");
      std::map<std::string, std::string> vars;
      for (auto it = std::sregex_iterator(sdc.begin(), sdc.end(), named); it != std::sregex_iterator(); ++it) {
        vars[(*it)[1].str()] = (*it)[2].str();
      }
      static const std::regex var_port(R"(get_ports\s+\$(\w+)\])");
      for (auto it = std::sregex_iterator(sdc.begin(), sdc.end(), var_port); it != std::sregex_iterator(); ++it) {
        if (const auto v = vars.find((*it)[1].str()); v != vars.end()) {
          ports.push_back(v->second);
        }
      }
    }
    for (const auto& port : ports) {
      placed.prects.clock_ports.insert(port);
    }
    for (const auto& t : fp.terminals) {
      placed.pin_locations[t.name] = {t.x, t.y};
    }
    for (const auto& c : fp.components) {
      const auto m = tech.lef.macros.find(c.macro);
      if (m == tech.lef.macros.end()) {
        continue;
      }
      for (const auto& [name, p] : m->second.pins) {
        if (p.use == "POWER" || p.use == "GROUND") {
          continue;
        }
        const auto [x, y] = livehd::placement::placement_pin_offset(m->second, name, c.place.orientation, fp.dbu);
        placed.pin_locations[livehd::physical::connection_label({c.name, name})] = {c.place.x + x, c.place.y + y};
      }
    }
    std::unique_ptr<livehd::timing::fast::Physical_ranker> ranker;
    const bool search = options.clock_balance || options.clock_balance_unverified || options.clock_windows || options.clock_skew_rounds
                        || options.clock_hold_area_um2 > 0 || options.clock_gate_merge_trials || options.clock_gate_leaf_trials
                        || options.clock_gate_clone_trials || options.clock_gate_raise_trials || options.clock_gated_leaves;
    if (search) {
      livehd::timing::fast::Physical_ranker::Options r;
      for (const auto path : absl::StrSplit(options.liberty, absl::ByAnyChar(", \t\n"), absl::SkipEmpty())) {
        r.liberty_texts.push_back(livehd::liberty::read_liberty_file(std::string(path)).value());
        r.corner_names.emplace_back(path);
        break;
      }
      r.sdc_text = sdc;
      r.default_constraints = true;
      ranker = std::make_unique<livehd::timing::fast::Physical_ranker>(std::move(r));
    }
    std::vector<std::string> libraries = absl::StrSplit(resolve_macro_liberty(opts), absl::ByAnyChar(", \t\n"), absl::SkipEmpty());
    std::fprintf(stderr, "pcrs-replay: %zu components, %zu nets, clock ports %s, timed search %s\n", fp.components.size(), fp.nets.size(),
                 absl::StrJoin(ports, ",").c_str(), search ? "on" : "off");
    const auto start = std::chrono::steady_clock::now();
    const auto tree = livehd::placement::build_clock_handoff(placed, options, libraries, sdc, std::move(ranker), "");
    std::fprintf(stderr, "pcrs-replay: %zu clock buffers, %zu clock nets, %.1f s\n", tree.buffers.size(), tree.drivers.size(),
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    livehd::physical::write_def(placed.floorplan, (fs::path(options.output_dir) / "pcrs_clock.def").string());
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "pcrs-replay: final clock tree build failed: %s\n", e.what());
    return 7;
  }
}
}  // namespace lhd
