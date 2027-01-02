// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pass_bsyn.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <new>
#include <print>

#include "backseed.hpp"
#include "design_prepare.hpp"
#include "graph_library_singleton.hpp"
#include "host_mem.hpp"
#include "inou/lefdef/physical.hpp"
#include "job_manager.hpp"
#include "memory_module.hpp"
#include "pass_partition.hpp"
#include "physical_record.hpp"
#include "property_types.hpp"
#include "query.hpp"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "synth/ware/generator.hpp"
#include "tmap_provider.hpp"
#include "width_validation.hpp"

static Pass_plugin plugin("pass_bsyn", Pass_bsyn::setup);

namespace {
namespace fs = std::filesystem;
using livehd::synth::Tmap_options;

struct Options {
  Tmap_options mapping;
  std::string cache_dir;
  // This mapping's own cover and any boundary times for its generated blocks.
  std::shared_ptr<const livehd::synth::Physical_record> record;
  bool record_wires = false;
};

bool invalid(std::string_view key, std::string_view value, std::string_view hint) {
  livehd::diag::err("pass.bsyn", "invalid-options", "syntax").msg("invalid pass.bsyn.{} '{}'", key, value).hint(hint).emit();
  return false;
}

// Reads one label into `value`, or reports it and stays failed: no silent fallback, a mistyped value would quietly move
// every mapped netlist.
class Reader {
public:
  explicit Reader(const Eprp_var& var) : var_(var) {}

  template <typename T>
  void number(std::string_view key, const char* fallback, T& value, std::string_view hint, auto&& legal) {
    const auto text = var_.get_stage(key, fallback);
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    bool ok = error == std::errc{} && end == text.data() + text.size();
    if constexpr (std::is_floating_point_v<T>) {
      ok = ok && std::isfinite(value);
    }
    check(key, text, hint, ok && legal(value));
  }
  template <typename T>
  void number(std::string_view key, const char* fallback, T& value, std::string_view hint) {
    number(key, fallback, value, hint, [](const T& v) { return v >= T{}; });
  }
  void flag(std::string_view key, const char* fallback, bool& value) {
    const auto text = var_.get_stage(key, fallback);
    value = text == "true" || text == "1" || text == "on";
    check(key, text, "true|false", value || text == "false" || text == "0" || text == "off");
  }
  std::string text(std::string_view key, const char* fallback, std::string_view hint, auto&& legal) {
    std::string value(var_.get_stage(key, fallback));
    check(key, value, hint, legal(value));
    return value;
  }
  void check(std::string_view key, std::string_view value, std::string_view hint, bool ok) {
    if (ok_ && !ok) {
      ok_ = invalid(key, value, hint);
    }
  }
  [[nodiscard]] bool ok() const { return ok_; }

private:
  const Eprp_var& var_;
  bool ok_ = true;
};

bool one_of(std::string_view value, std::initializer_list<std::string_view> names) { return std::ranges::find(names, value) != names.end(); }

void read_arithmetic(Reader& in, const Eprp_var& var, Tmap_options& mapping) {
  namespace arith = livehd::synth::arith;
  auto& wanted = mapping.seed_arithmetic;  // unset: the automatic choice
  if (const auto adder = var.get_stage("adder", "auto"); adder != "auto") {
    const auto kind = arith::parse_adder_kind(adder);
    in.check("adder", adder, "auto|rca|cska|cla|prefix|brent|sklansky", kind.has_value());
    wanted.adder = kind;
  }
  if (const auto multiplier = var.get_stage("multiplier", "auto"); multiplier != "auto") {
    const auto kind = arith::parse_mult_kind(multiplier);
    in.check("multiplier", multiplier, "auto|csa|tree|array|tdm|dadda", kind.has_value());
    wanted.multiplier = kind;
  }
  if (const auto barrel = in.text("barrel", "auto", "auto|log|reverse", [](auto& v) { return one_of(v, {"auto", "log", "reverse"}); }); barrel != "auto") {
    wanted.reverse_barrel = barrel == "reverse";
  }
  int block = 0;
  in.number("block_size", "0", block, "a non-negative group width; 0 derives it from the operating width");
  wanted.block_size = block;
}

void read_fanout_and_clocks(Reader& in, const Eprp_var& var, Tmap_options& mapping) {
  in.number("max_fanout", "16", mapping.max_fanout, "an integer in [0, 4294967295]; 0 disables the fanout trees");
  mapping.post_trees = in.text("fanout_trees", "mapper", "mapper|post", [](auto& v) { return one_of(v, {"mapper", "post"}); }) == "post";
  in.flag("virtual_data", "false", mapping.virtual_data);
  in.flag("fanout_cap_only", "false", mapping.post_cap_only);
  in.flag("input_trees", "false", mapping.input_trees);
  in.number("icg_fanout", "8", mapping.icg_fanout, "synth.clock.icg_fanout: auto, 0 (no clock fanout tree) or an integer in [2, 4294967295]",
            [](uint32_t v) { return v != 1; });
  if (var.get_stage("icg_input_min", "off") != "off") {
    in.number("icg_input_min", "off", mapping.input_clock_min.emplace(), "synth.clock.icg_input_min: off or an integer in [0, 4294967295]");
  }
  in.flag("port_bypass", "false", mapping.port_bypass);
  in.flag("drop_init", "false", mapping.drop_init);
  in.flag("derived_clock", "true", mapping.derived_clock);
}

void read_state(Reader& in, const Eprp_var& var, Tmap_options& mapping) {
  livehd::synth::State_options state;
  in.flag("state_sweep", "false", state.state_sweep);
  in.flag("merge_registers", "false", state.merge_registers);
  in.flag("flat_sweep", "false", state.flat_sweep);
  in.flag("clock_gate", "false", state.clock_gate);
  const auto positive = [](uint32_t v) { return v != 0; };
  in.number("clock_gate_min_bits", "4", state.clock_gate_min_bits, "a positive 32-bit whole number", positive);
  in.number("clock_gate_depth", "1", state.clock_gate_depth, "a positive 32-bit whole number", positive);
  state.clock_data_input = var.get_stage("clock_data_input", "");
  // Lowered array ports no longer identify the top input that a data-only trial protects.
  if (state.clock_gate && state.clock_data_input.empty()) {
    mapping.memory_gate_min_bits = state.clock_gate_min_bits;
    mapping.memory_gate_depth = state.clock_gate_depth;
  }
  mapping.seed_state = std::make_shared<livehd::synth::State_options>(std::move(state));
  in.flag("boundary_bits", "true", mapping.seed_boundary_bits);
  in.flag("unroll_carry", "true", mapping.seed_unroll);
  in.flag("specialize", "true", mapping.seed_specialize);
  mapping.memory = in.text("memory", "false", "false|true|auto|sram", [](auto& v) { return livehd::synth::parse_memory_fold(v).has_value(); });
  in.number("memory_max_bits", "1024", mapping.memory_max_bits, "a non-negative integer; 0 = no limit");
}

void read_cover(Reader& in, const Eprp_var& var, Options& options) {
  auto& mapping = options.mapping;
  mapping.backsynth_seed = in.text("seed", "balanced", "balanced|clean|native", [](auto& v) { return one_of(v, {"balanced", "clean", "native"}); });
  mapping.backsynth_topology
      = in.text("topology", livehd::synth::kDefaultBsynTopology.data(), "rewritten|mixed|xag",
                [](auto& v) { return one_of(v, {"rewritten", "mixed", "xag"}); });
  in.flag("prefix", "true", mapping.seed_prefix);
  in.flag("prove", "false", mapping.prove_seed);
  in.flag("peephole", "true", mapping.peephole);
  in.number("cut_limit", "12", mapping.cut_limit, "an integer in [1, 64]", [](uint32_t v) { return v >= 1 && v <= 64; });
  in.number("sharing_fanout", "16", mapping.sharing_fanout, "0 or an integer in [2, 4096]", [](uint32_t v) { return !v || (v >= 2 && v <= 4096); });
  in.number("wire_cost", "0", mapping.wire_cost, "an integer in [0, 100]", [](uint32_t v) { return v <= 100; });
  in.number("color_wire", "0", mapping.color_wire, "a non-negative capacitance in fF per square root of area");
  in.number("depth_max", "0", mapping.depth_max, "a non-negative gate count");
  in.flag("depth_protect", "false", mapping.depth_protect);
  in.flag("depth_adaptive", "false", mapping.adaptive_cuts);
  mapping.depth_protect |= mapping.adaptive_cuts;
  // Pick a carry network for narrow sums too when there is a delay to meet: an eight-bit ripple carry limits counters.
  mapping.seed_sum_min_width = mapping.depth_max ? 4 : mapping.delay_ps > 0 ? 8 : 16;
  double window = -1;
  in.number("cover_timing_window", "-1", window, "-1 or a percentage in [0, 100]", [](double v) { return v == -1 || (v >= 0 && v <= 100); });
  if (window >= 0) {
    mapping.timing_window_percent = window;
  }
  in.flag("record_wires", "false", options.record_wires);
  if (const auto text = var.get_stage("region_opts", ""); !text.empty() && in.ok()) {
    auto parsed = livehd::synth::parse_region_opts(text, "synth.region_opts");
    in.check("region_opts", text, "per-color options as JSON", parsed.has_value());
    if (parsed) {
      mapping.seed_regions = std::move(*parsed);
    }
  }
}

void read_ware(Reader& in, const Eprp_var& var, Tmap_options& mapping) {
  in.flag("ware_direct", "false", mapping.ware_direct);
  in.flag("ware_over_adder", "false", mapping.ware_over_adder);
  in.flag("ware_over_multiplier", "false", mapping.ware_over_multiplier);
  mapping.ware_plan = var.get_stage("ware_plan", "");
  try {
    static_cast<void>(livehd::ware::Plan(mapping.ware_plan));
  } catch (const std::invalid_argument& error) {
    in.check("ware_plan", mapping.ware_plan, error.what(), false);
  }
  auto& env = mapping.ware_env;
  env.wire = var.ware_wire;
  env.budget_ps = mapping.delay_ps;
  env.fanout = mapping.max_fanout;
  in.number("ware_cap", "0", env.cap_ff_um, "a non-negative capacitance in fF per micron");
  in.number("ware_res", "0", env.res_ohm_um, "a non-negative resistance in ohms per micron");
  in.number("ware_scale", "1", env.area_scale, "a positive area scale", [](double v) { return v > 0; });
  if (!mapping.ware_direct || !in.ok()) {
    return;
  }
  std::vector<std::string> lefs;
  for (std::string_view rest = var.get_stage("lef", ""); !rest.empty();) {
    const auto comma = rest.find(',');
    lefs.emplace_back(rest.substr(0, comma));
    rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
  }
  if (!lefs.empty()) {
    for (const auto& [name, cell] : livehd::physical::read_lef(lefs).macros) {
      if (cell.width > 0 && cell.height > 0) {
        env.masters.emplace(name, std::pair{cell.width, cell.height});
      }
    }
  }
}

bool read_options(const Eprp_var& var, Options& options) {
  Reader in(var);
  auto& mapping = options.mapping;
  mapping.library = var.get_stage("library", "");
  if (mapping.library.empty()) {
    livehd::diag::err("pass.bsyn", "no-library", "syntax").msg("pass.bsyn needs a Liberty").hint("name it with --set synth.liberty=cells.lib").emit();
    return false;
  }
  in.number("delay", "0", mapping.delay_ps, "a non-negative budget in ps; 0 = none");
  mapping.reg_margin_percent = var.get_stage("reg_margin_percent", "auto");
  if (mapping.reg_margin_percent != "auto") {
    auto& text = mapping.reg_margin_percent;
    if (text.ends_with('%')) {
      text.pop_back();
    }
    double margin = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), margin);
    in.check("reg_margin_percent", text, "auto or a nonnegative percentage of the delay budget",
             error == std::errc{} && end == text.data() + text.size() && std::isfinite(margin) && margin >= 0);
  }
  using Flatten = livehd::partition::Flatten_mode;
  const auto flatten = in.text("flatten", "auto", "auto|true|false", [](auto& v) { return one_of(v, {"auto", "true", "false"}); });
  mapping.seed_flatten = flatten == "auto" ? Flatten::automatic : flatten == "true" ? Flatten::on : Flatten::off;
  read_arithmetic(in, var, mapping);
  read_fanout_and_clocks(in, var, mapping);
  read_state(in, var, mapping);
  read_cover(in, var, options);
  read_ware(in, var, mapping);
  options.cache_dir = var.get_stage("cache_dir", "");
  if (!options.cache_dir.empty()) {
    mapping.cache_directory = (fs::path(options.cache_dir) / "tmap").string();
  }
  return in.ok();
}

void write_file(const fs::path& path, std::string_view contents) {
  const auto temporary = fs::path(path.string() + ".tmp");
  std::ofstream file(temporary);
  file << contents << '\n';
  file.close();
  if (!file) {
    std::error_code ec;
    fs::remove(temporary, ec);
    livehd::diag::err("pass.bsyn", "report-write", "io").msg("cannot write {}", path.string()).fatal();
  }
  fs::rename(temporary, path);
}

// kind:"technology-map": the report shape pass.abc writes too, over definitions (each is mapped once).
std::string mapping_report(const livehd::synth::Mapped_design& design, const Tmap_options& options) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  const auto text = [&](const char* key, std::string_view value) {
    w.Key(key);
    w.String(value.data(), static_cast<rapidjson::SizeType>(value.size()));
  };
  const auto number = [&](const char* key, uint64_t value) {
    w.Key(key);
    w.Uint64(value);
  };
  const auto real = [&](const char* key, double value) {
    w.Key(key);
    w.Double(value);
  };
  const auto flag = [&](const char* key, bool value) {
    w.Key(key);
    w.Bool(value);
  };
  w.StartObject();
  number("schema_version", 2);
  text("kind", "technology-map");
  text("mapper", "bsyn");
  text("top", design.top->get_name());
  text("library", options.library);
  text("seed", options.backsynth_seed);
  text("topology", options.backsynth_topology);
  number("sharing_fanout", options.sharing_fanout);
  real("delay_target_ps", options.delay_ps);
  text("delay_unit", design.delay_ps ? "ps" : "logic-levels");
  w.Key("physical");
  w.StartObject();
  number("max_fanout", options.max_fanout);
  text("fanout_trees", options.max_fanout == 0 ? "disabled" : options.post_trees ? "post" : "mapper");
  number("icg_fanout", options.icg_fanout);
  flag("port_bypass", options.port_bypass);
  flag("drop_init", options.drop_init);
  flag("derived_clock", options.derived_clock);
  text("memory", options.memory);
  text("reg_margin_percent", options.reg_margin_percent);
  number("cut_limit", options.cut_limit);
  number("wire_cost", options.wire_cost);
  w.EndObject();
  text("scope", "definition-regions");
  uint64_t hits = 0, misses = 0, generated = 0, gates = 0;
  double hit_ms = 0, miss_ms = 0, area = 0, worst = -1;
  std::string_view critical;
  for (const auto& row : design.regions) {
    if (row.direct_ware) {
      ++generated;  // built without looking up a mapped region
    } else if (!row.resynth) {
      ++hits;
      hit_ms += row.ms;
    } else if (design.cache_enabled) {  // a disabled cache maps without a lookup: no misses
      ++misses;
      miss_ms += row.ms;
    }
    gates += static_cast<uint64_t>(row.gates);
    area += row.area;
    if (design.delay_ps && row.delay > worst) {
      worst = row.delay;
      critical = row.module;
    }
  }
  w.Key("incremental");
  w.StartObject();
  flag("enabled", design.cache_enabled);
  number("hits", hits);
  number("misses", misses);
  number("generated", generated);
  number("regions", design.regions.size());
  number("invalid", design.cache_invalid);
  number("store_failed", design.cache_store_failed);
  real("hit_ms", hit_ms);
  real("miss_ms", miss_ms);
  w.EndObject();
  w.Key("total");
  w.StartObject();
  number("regions", design.regions.size());
  number("gates", gates);
  real("area", area);
  if (worst >= 0) {
    real("max_delay", worst);
    text("critical_region", critical);
  }
  w.EndObject();
  w.Key("regions");
  w.StartArray();
  for (const auto& row : design.regions) {
    w.StartObject();
    text("module", row.module);
    text("cache", !design.cache_enabled ? std::string_view{"disabled"} : row.direct_ware ? std::string_view{"generated"} : std::string_view{row.cache});
    number("gates", static_cast<uint64_t>(row.gates));
    real("budget", row.budget);
    real("area", row.area);
    w.Key("delay");  // an untimed delay is logic levels, never ps
    if (design.delay_ps && row.delay >= 0) {
      w.Double(row.delay);
    } else {
      w.Null();
    }
    w.Key("logic_depth");
    w.Int(row.logic_depth);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  return buffer.GetString();
}

// The covers of the mapping go to the workdir physical record: a placement of this design measures at those roots.
void record_cover(const livehd::synth::Mapped_design& mapped, const Options& options) {
  if (options.cache_dir.empty()) {
    return;
  }
  // An unreadable record was not loaded for the mapping and starts again here: it is advice, never an input a result needs.
  auto record = options.record ? *options.record : livehd::synth::Physical_record{};
  bool changed = false;
  int wired = 0;
  for (const auto& q : mapped.regions) {
    wired += q.wired;
    if (!q.structure.empty()) {
      changed |= record.mapped(q.module, q.structure, q.cover);
    }
  }
  if (wired > 0) {
    std::print("pass.bsyn: {} cell(s) mapped with the wire the workdir physical record measured\n", wired);
  }
  if (!changed) {
    return;
  }
  try {
    record.save(options.cache_dir);
  } catch (const std::runtime_error& error) {
    livehd::diag::warn("pass.bsyn", "physical-record", "io").msg("{}", error.what()).emit();
  }
}

// The process passed its RAM ceiling: seen by the admission of a region, or a failed allocation.
std::string memory_reason() {
  const uint64_t budget = livehd::cost::configured_budget_bytes();
  const auto note = livehd::cost::host_budget_note();
  return std::format(
      "{}: pass.bsyn ran out of memory under {}{}", livehd::lec::outcome_word(livehd::lec::Outcome::Timeout_memory),
      budget == 0 ? std::string{"the host's memory (no process memory budget could be computed)"}
                  : std::format("the process RAM ceiling of {:.4g} GiB (lhd.ram_max_gb, auto = 80% of physical RAM)", static_cast<double>(budget) / 0x1p30),
      note.empty() ? std::string{} : "; " + note);
}
constexpr std::string_view kMemoryHint = "color into smaller regions and synthesize those, or synthesize on a host with more memory";
}  // namespace

void Pass_bsyn::setup() {
  Eprp_method m("pass.bsyn", "BSYN: AND/XOR restructuring and native technology mapping of every region", &Pass_bsyn::work);
  m.add_label_optional("seed",
                       "how a region is restructured before the cover: balanced (associative balance and prefix chains), clean (also SAT sweep, rewriting "
                       "and resubstitution) or native (the graph as blasted)",
                       "balanced");
  m.add_label_optional("topology",
                       "rewritten: every cone also offers its rewritten AND-only form to the cover, and a region may use that form alone. mixed: a weaker "
                       "optimizer builds that form, and it is never used alone. xag: the AND/XOR graph alone",
                       livehd::synth::kDefaultBsynTopology);
  m.add_label_optional("prefix",
                       "a chain of one operation read at every stage (a fixed-priority grant) gets one prefix network of the adder "
                       "architecture. false keeps the chain as written",
                       "true");
  m.add_label_optional("prove", "SAT check every mapped region against its blast, on shared inputs and register outputs", "false");
  m.add_label_optional("cut_limit", "priority cuts retained per node (1..64)", "12");
  m.add_label_optional("sharing_fanout", "readers from which a shared cone is mapped as its own boundary: 0 disables, otherwise 2..4096", "16");
  m.add_label_optional("peephole", "after the cover, replace small mapped cones and absorb inverters where area drops", "true");
  m.add_label_optional("wire_cost", "price of a live net in percent of the inverter area (0..100)", "0");
  m.add_label_optional("color_wire", "wire C of a net in fF per square root of the area of a mean cell, 0 for none", "0");
  m.add_label_optional("depth_max", "logic depth goal in gates (0 off)", "0");
  m.add_label_optional("depth_protect", "protect per-output required times during area recovery", "false");
  m.add_label_optional("depth_adaptive", "widen priority cuts near the timing or depth limit", "false");
  m.add_label_optional("adder", "auto (Brent-Kung wide sums, comparisons and multiplier carry), rca, cska, cla, prefix, brent or sklansky", "auto");
  m.add_label_optional("block_size", "CSKA/CLA group width (0: derive from operating width)", "0");
  m.add_label_optional("multiplier", "partial-product summation: auto (dadda), csa, tree, array, dadda or tdm", "auto");
  m.add_label_optional("barrel", "auto|log|reverse shared barrel architecture", "auto");
  m.add_label_optional("region_opts", "Per-color targeted synthesis options JSON", "");
  m.add_label_optional("flatten",
                       "internal, set from synth.flatten_debug_only: auto inlines the hierarchy each color spans (dotted instance names), "
                       "so a `pass.color flat` coloring becomes one region; true (debug/benchmark only) inlines the whole hierarchy first",
                       "auto");
  m.add_label_optional("unroll_carry",
                       "true|false: expand carry-dependent compact loops per ordinal before synthesis (default true, as "
                       "pass.abc). False maps one generic body and stitches the carry afterwards: the body keeps its "
                       "ordinal-dependent logic, which replicates once per iteration",
                       "true");
  m.add_label_optional("specialize",
                       "true|false: run pass.specialize (constant instance inputs folded into state-free callees) on the "
                       "private copy after pass.color (default true; the synth.specialize spelling)",
                       "true");
  m.add_label_optional("state_sweep",
                       "true|false: delete the registers and cells that no output, memory or body-less cell can observe, and "
                       "narrow each register to its highest observed bit, on the private copy (default false; the "
                       "synth.state_sweep spelling)",
                       "false");
  m.add_label_optional("merge_registers",
                       "true|false: merge registers that are the same machine on the private copy (default false; the "
                       "synth.merge_registers spelling)",
                       "false");
  m.add_label_optional("flat_sweep",
                       "true|false: flatten the private copy and fold state that is constant across instance boundaries "
                       "(default false; the synth.flat_sweep spelling)",
                       "false");
  m.add_label_optional("boundary_bits",
                       "no constant, no second copy of a signal and no unread bit crosses a color, and a word select's index arithmetic is "
                       "copied into the color that reads it (the synth.boundary_bits spelling)",
                       "true");
  m.add_label_optional("clock_gate",
                       "true|false: infer clock gates and collapse existing ones on the private copy (default false; the "
                       "synth.clock.gate spelling; pass/synth/clock_gate.hpp)",
                       "false");
  m.add_label_optional("clock_gate_min_bits", "minimum total register bits sharing an inferred clock gate (synth.clock.gate_min_bits)", "4");
  m.add_label_optional("clock_gate_depth", "how many clock gates may be chained (default 1)", "1");
  m.add_label_optional("clock_data_input", "keep terms driven by this top input on the data enable during gate inference", "");
  m.add_label_optional("delay", "timing budget in ps (0: none), minus reg_margin_percent for regions with registers. Untimed mapping reports logic levels, not ps",
                       "0");
  m.add_label_optional("reg_margin_percent",
                       "register overhead subtracted from delay for a flop-bearing region: auto = mapped DFF clk->Q + "
                       "setup, a number = percent of the region delay budget, 0 = none",
                       "auto");
  m.add_label_optional("max_fanout", "readers a net may have before it gets a buffer tree (0 disables)", "16");
  m.add_label_optional("fanout_trees",
                       "who builds the max_fanout buffer trees: `mapper` = in each region; `post` = synthesis, "
                       "after mapping (balanced, smallest buffer, the structure placement assumes for a virtual buffer node)",
                       "mapper");
  m.add_label_optional("virtual_data", "INTERNAL: data trees are timed on the assembled hierarchy", "false");
  m.add_label_optional("fanout_cap_only", "INTERNAL with fanout_trees=post: a placement realizes the trees, synthesis only bounds the nets past max_fanout",
                       "false");
  m.add_label_optional("input_trees",
                       "INTERNAL with fanout_trees=post: also tree the loads of the design's primary inputs (lhd synth sets it in a "
                       "synthesis-only run unless synth.place.virtual_data_buffers.realize=false); otherwise their fanout stays a virtual buffer tree",
                       "false");
  m.add_label_optional("icg_fanout",
                       "register clock pins of a derived clock net past which it is dealt out through minimum buffers (0: one net, for a clock tree)", "8");
  m.add_label_optional("icg_input_min", "register bits past which the primary clock gets the icg_fanout tree too: off, or a count", "off");
  m.add_label_optional("port_bypass", "true|false: a region output reads the root of its buffer chain", "false");
  m.add_label_optional("drop_init", "true|false: map a resetless register with a power-on `initial` value to a plain DFF cell, dropping the value", "false");
  m.add_label_optional("derived_clock", "true|false: map a register clocked by logic that is no recognized clock gate to a plain DFF cell", "true");
  m.add_label_optional("memory",
                       "INTERNAL, from synth.memory: false keeps every memory native, true lowers all to registers, auto lowers those within "
                       "memory_max_bits, sram|sram_fit builds generated macros",
                       "false");
  m.add_label_optional("memory_max_bits", "INTERNAL, from synth.memory.max_bits: storage up to which memory=auto lowers a memory (0: no limit)", "1024");
  m.add_label_optional("record_wires", "load every mapped root with the wire the workdir physical record measured for it", "false");
  m.add_label_optional("cover_timing_window", "INTERNAL, from synth.timing: use recorded timing within this percentage of the worst path (-1 off)", "-1");
  m.add_label_optional("ware_direct", "INTERNAL, from synth.ware.direct: build arithmetic and memories from generated cell netlists", "false");
  m.add_label_optional("ware_plan", "INTERNAL recipe of each generated operation", "");
  m.add_label_optional("ware_over_adder", "INTERNAL: generate adders although a cover named their kind", "false");
  m.add_label_optional("ware_over_multiplier", "INTERNAL: generate multipliers although a cover named their kind", "false");
  m.add_label_optional("ware_cap", "INTERNAL wire capacitance in fF per micron", "0");
  m.add_label_optional("ware_res", "INTERNAL wire resistance in ohms per micron", "0");
  m.add_label_optional("ware_scale", "INTERNAL area of a placed cell relative to its Liberty area", "1");
  m.add_label_optional("lef", "INTERNAL technology and cell LEFs from synth.lef", "");
  m.add_label_optional("library", "INTERNAL Liberty from synth.liberty", "");
  m.add_label_optional("out", "Output graph-library directory", "");
  m.add_label_optional("qor", "Output report path", "");
  m.add_label_optional("cache_dir", "INTERNAL mapped-region cache root; controlled by workdir and lhd.incremental", "");
  register_pass(m);
}

void Pass_bsyn::work(Eprp_var& var) {
  try {
    map(var);
  } catch (const std::bad_alloc&) {
    livehd::diag::err("pass.bsyn", "memory-exhausted", "unsupported").msg("{} (an allocation failed)", memory_reason()).hint(kMemoryHint).fatal();
  }
}

void Pass_bsyn::map(Eprp_var& var) {
  for (const auto& graph : var.graphs) {
    if (graph) {
      livehd::graph_util::require_sized_design(*graph, "pass.bsyn");
    }
  }
  Options options;
  if (!read_options(var, options)) {
    return;
  }
  auto& mapping = options.mapping;
  const auto requested_top = var.get("top", "");
  const auto found = std::ranges::find_if(var.graphs, [&](const auto& g) { return g && (requested_top.empty() || g->get_name() == requested_top); });
  if (found == var.graphs.end()) {
    livehd::diag::err("pass.bsyn", "no-top", "unsupported").msg("source top '{}' not found", requested_top).emit();
    return;
  }
  const auto top = *found;
  const auto output = std::string{var.get("out", "")};
  if (!output.empty()) {
    const auto* destination = &livehd::Hhds_graph_library::instance(output);
    if (std::ranges::any_of(var.graphs, [&](const auto& g) { return g && g->get_io()->get_library() == destination; })) {
      livehd::diag::err("pass.bsyn", "output-is-input", "io").msg("the output library must differ from the source library").fatal();
    }
  }
  uint64_t job_units = 0;
  for ([[maybe_unused]] const auto node : top->body().nodes()) {
    ++job_units;
  }
  auto& jobs = livehd::Job_manager::global();
  // One of several covers mapped at once holds a slot through fanout repair and sizing, and the group fills lhd.jobs.
  const bool in_group = jobs.owns_slot();
  auto slot = var.cover_refusal && in_group ? livehd::Job_slot{} : jobs.acquire(livehd::Job_class::bsyn_region, job_units);
  // A single-module output is a contract of whole-design flattening: no shared-cone hint may cut it again.
  if (livehd::partition::flatten_is_single_module(top.get(), mapping.seed_flatten)) {
    mapping.sharing_fanout = 0;
  }
  if (!options.cache_dir.empty()) {
    try {
      auto record = livehd::synth::Physical_record::load(options.cache_dir);
      if (!record.regions.empty()) {
        options.record = std::make_shared<const livehd::synth::Physical_record>(std::move(record));
      }
    } catch (const std::runtime_error&) {  // an unreadable record is no record
    }
  }
  if (options.record_wires || mapping.timing_window_percent) {
    // The baseline overwrites its cover below. Keep the previous placement
    // for the other trials, whose private caches only describe their mappings.
    if (!var.cover_refusal) {
      var.cover_feedback = options.record;
    }
    mapping.physical = var.cover_feedback;
  }
  if (mapping.ware_direct) {
    mapping.ware_env.placement = options.record;
  }
  mapping.feedback = var.depth_feedback;
  mapping.cone_plan = var.cone_plan;
  mapping.preparation = var.preparation;
  mapping.threads = in_group ? 1 : std::max(1u, jobs.ceiling());
  const std::string top_name(top->get_name());  // the state options keep a view of it
  {
    auto state = *mapping.seed_state;
    state.top = top_name;
    mapping.seed_state = std::make_shared<livehd::synth::State_options>(std::move(state));
  }
  bool over_memory = false;
  mapping.admission = [&](std::string_view) {
    const auto limit = livehd::cost::configured_budget_bytes();
    over_memory |= limit && livehd::cost::process_footprint_bytes() > limit;
    return !over_memory;
  };
  const auto start = std::chrono::steady_clock::now();
  auto result = livehd::tmap::map_design(top, mapping);
  if (!result.design) {
    if (over_memory) {
      result.reason = memory_reason() + "; " + result.reason;
    } else if (result.memory) {
      over_memory = true;
      result.reason = std::format("{}: {}", livehd::lec::outcome_word(livehd::lec::Outcome::Timeout_memory), result.reason);
    }
    if (var.cover_refusal && result.status == livehd::synth::Tmap_status::refused) {
      *var.cover_refusal = result.reason.empty() ? "mapping refused" : std::move(result.reason);
      return;
    }
    // Preserve the mapper's specific error (and source span) in the result.
    if (!over_memory && livehd::diag::sink().has_halting_errors()) {
      return;
    }
    auto error = livehd::diag::err("pass.bsyn", over_memory ? "memory-exhausted" : "mapping-refused", "unsupported");
    error.msg("technology mapping failed: {}", result.reason);
    if (over_memory) {
      error.hint(kMemoryHint);
    }
    error.emit();
    return;
  }
  const auto& mapped = *result.design;
  record_cover(mapped, options);
  var.backsynth_seeds = mapped.backsynth_seeds;
  if (const auto report = std::string{var.get("qor", "")}; !report.empty()) {
    fs::create_directories(fs::absolute(report).parent_path());
    write_file(report, mapping_report(mapped, mapping));
  }
  if (!output.empty()) {
    auto& destination = livehd::Hhds_graph_library::instance(output);
    for (const auto gid : destination.all_gids()) {
      destination.delete_graphio(destination.find_io(gid));
    }
    if (!livehd::copy_with_callees(destination, result.design->library, top_name)) {
      livehd::diag::err("pass.bsyn", "publish-failed", "internal").msg("could not publish the mapped design").fatal();
    }
  }
  livehd::diag::stat("pass.bsyn", "cover", "progress")
      .msg("{} seed, {} regions in {:.2f} ms", mapping.backsynth_seed, mapped.regions.size(),
           std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count())
      .emit();
}
