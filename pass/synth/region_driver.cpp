// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// The region driver (region_driver.hpp): options, caching, translation,
// read-back, parallel lanes and ware trials around a mapping backend. Lifted
// from pass.abc's former Mapper, which is now this driver plus the ABC backend.
#include "region_driver.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <numeric>
#include <print>
#include <ranges>
#include <thread>

#include "debug_env.hpp"
#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

#include "absl/container/btree_map.h"
#include "arith_choice.hpp"
#include "cell.hpp"
#include "coloring_info.hpp"
#include "diag.hpp"
#include "fanout_budget.hpp"
#include "fanout_trees.hpp"
#include "file_name.hpp"
#include "hash_util.hpp"
#include "hhds/attrs/name.hpp"
#include "hhds/attrs/srcid.hpp"
#include "host_mem.hpp"
#include "input_support.hpp"
#include "lnet_blif.hpp"
#include "node_util.hpp"
#include "predict_abc_size.hpp"
#include "rapidjson/document.h"
#include "region_cache.hpp"
#include "semdiff.hpp"
#include "synthesis_cost.hpp"
#include "ware_module.hpp"
#include "worker_pool.hpp"

namespace livehd::synth {
namespace gu = livehd::graph_util;

namespace {
// The logic of a region as its first mapping gets it, for a benchmark of the optimizers that run in front of a mapper.
void save_logic(const std::filesystem::path& dir, const std::string& name, const Lnet& net) {
  if (const auto path = dir / (unit_file_stem(name) + ".blif"); !std::filesystem::exists(path)) {
    std::ofstream out(path);
    write_blif(net, name, out);
  }
}

// Distribution hint only. Follow hierarchy wrappers around the latch/AND
// spelling emitted by expand_plain_clock_cells. Mapping eligibility is still
// decided by analyze_clock_gates in the producing region.
bool latched_clock_source(hhds::Pin_class pin) {
  for (int depth = 0; depth < 8 && !pin.is_invalid() && !pin.is_const() && !gu::is_graph_input_pin(pin); ++depth) {
    if (gu::real_width(pin) != 1) {
      return false;
    }
    const auto node = pin.get_master_node();
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::And) {
      for (auto sink : node.inp_sorted_pins()) {
        const auto drv = sink.get_driver_pin();
        if (!drv.is_invalid() && !drv.is_const() && !gu::is_graph_input_pin(drv) && gu::type_op_of(drv.get_master_node()) == Ntype_op::Latch) {
          return true;
        }
      }
      return false;
    }
    if (op != Ntype_op::Sub) {
      return op == Ntype_op::Clock_cell;
    }
    const auto child = node.get_subnode_graph();
    if (!child) {
      return false;
    }
    const auto out = child->get_output_pin(pin.get_pin_name());
    if (out.is_invalid()) {
      return false;
    }
    pin = out.get_driver_pin();
  }
  return false;
}

// A graph input, or pure wiring from one, has no internal driver to buffer. Follow an
// instance output into its definition and resume at the parent when reaching an input.
// With `driven_roots`, an input of a design root (a graph in neither `instantiated`) is a
// primary input with a real driver (Driver_options::primary_input_trees): its loads are treed.
absl::flat_hash_set<hhds::Pin_class> primary_fanout_pins(const partition::Region_body& rb, const std::set<std::pair<hhds::Gid, std::string>>& derived_ports,
                                                         const absl::flat_hash_set<hhds::Gid>* driven_roots_except, std::string* recipe, bool numeric_ports) {
  std::vector<hhds::Node_class> stack;
  const auto primary_driver = [&](auto&& self, const hhds::Pin_class& pin, int depth) -> bool {
    if (pin.is_invalid() || depth <= 0) {
      return false;
    }
    if (pin.is_const()) {
      return true;
    }
    if (gu::is_graph_input_pin(pin)) {
      if (stack.empty()) {
        if (driven_roots_except != nullptr && !driven_roots_except->contains(rb.src->get_gid())) {
          return false;  // a primary input with a real driver
        }
        return !derived_ports.contains({rb.src->get_gid(), std::string{pin.get_pin_name()}});
      }
      const auto instance = stack.back();
      stack.pop_back();
      bool ok = false;
      if (const auto sink = gu::find_sink_pin(instance, pin.get_pin_name()); !sink.is_invalid()) {
        for (auto drv : sink.get_driver_pins()) {
          ok = self(self, drv, depth - 1);
          if (!ok) {
            break;
          }
        }
      }
      stack.push_back(instance);
      return ok;
    }
    const auto node = pin.get_master_node();
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Sub) {
      const auto child = node.get_subnode_graph();
      if (child == nullptr) {
        return false;
      }
      const auto out = child->get_output_pin(pin.get_pin_name());
      if (out.is_invalid()) {
        return false;
      }
      bool ok = false;
      stack.push_back(node);
      for (auto drv : out.get_driver_pins()) {
        ok = self(self, drv, depth - 1);
        if (!ok) {
          break;
        }
      }
      stack.pop_back();
      return ok;
    }
    // A select by a constant position (Get_mask, SRA, Sext) is a wire; a variable position is logic.
    if (op == Ntype_op::Get_mask || op == Ntype_op::Sext || op == Ntype_op::SRA) {
      const auto value_pin = gu::find_sink_pin(node, "a");
      if (value_pin.is_invalid()) {
        return false;
      }
      for (auto sink : node.inp_sorted_pins()) {
        for (auto drv : sink.get_driver_pins()) {
          if (sink != value_pin && !drv.is_const()) {
            return false;
          }
        }
      }
      const auto values = value_pin.get_driver_pins();
      return values.size() == 1 && self(self, values.front(), depth - 1);
    }
    if (op != Ntype_op::Concat) {
      return false;
    }
    bool any_driver = false;
    for (auto sink : node.inp_sorted_pins()) {
      for (auto drv : sink.get_driver_pins()) {
        if (!self(self, drv, depth - 1)) {
          return false;
        }
        any_driver = true;
      }
    }
    return any_driver;
  };
  absl::flat_hash_set<hhds::Pin_class> primary;
  for (const auto& port : rb.inputs) {
    if (primary_driver(primary_driver, port.src_driver, 8)) {
      primary.insert(port.src_driver);
      if (recipe) {
        *recipe += numeric_ports ? std::format("|primary-id={}", rb.pre_body->get_input_pin(port.name).get_port_id()) : std::format("|primary={}", port.name);
      }
    }
  }
  // A kept instance or native wiring node can also introduce mapper inputs. Bind
  // the exemption to the particular output in the cache key, including its instance.
  for (const auto& node : rb.nodes) {
    const auto op = gu::type_op_of(node);
    if (op != Ntype_op::Sub && op != Ntype_op::Concat && op != Ntype_op::Get_mask && op != Ntype_op::Sext && op != Ntype_op::SRA) {
      continue;
    }
    for (const auto& pin : node.out_sorted_pins()) {
      if (primary_driver(primary_driver, pin, 8)) {
        primary.insert(pin);
        if (recipe) {
          const auto name = node.attr(hhds::attrs::name);
          *recipe += std::format("|primary-pin={}/{}/{}", name.has() ? std::string_view{name.get()} : std::string_view{}, node.get_class_index().value,
                                 pin.get_port_id());
        }
      }
    }
  }
  return primary;
}
}  // namespace

float ware_delay_target(std::string_view value) {
  const std::string text{value};
  char* end = nullptr;
  const float target = std::strtof(text.c_str(), &end);
  return end != text.c_str() && *end == '\0' && std::isfinite(target) && target > 0 ? target : 0.0f;
}

bool ware_qor_better(const Ware_qor& baseline, const Ware_qor& candidate, bool timing) {
  if (!std::isfinite(baseline.area) || !std::isfinite(candidate.area) || candidate.area < 0.0) {
    return false;
  }
  if (timing) {
    if (baseline.delays.empty() || baseline.delays.size() != candidate.delays.size()) {
      return false;
    }
    for (size_t i = 0; i < baseline.delays.size(); ++i) {
      if (!std::isfinite(baseline.delays[i]) || !std::isfinite(candidate.delays[i])) {
        return false;
      }
    }
    for (size_t i = 0; i < baseline.delays.size(); ++i) {
      // A delay change below 0.1% of the path is estimation noise, not a
      // reason to trade area (dino: a larger barrel shifter was kept for a negligible delay gain).
      const float tolerance = std::max(0.001f, 0.001f * std::abs(baseline.delays[i]));
      if (std::abs(candidate.delays[i] - baseline.delays[i]) > tolerance) {
        return candidate.delays[i] < baseline.delays[i];
      }
    }
  }
  return candidate.area < baseline.area - 1e-6;
}

Region_driver::Region_driver(const Driver_options& options, std::unique_ptr<Region_backend> backend)
    : backend_(std::move(backend)), startup_opts_(options), opts_(options) {}

// Workers first: their sessions are theirs to release.
Region_driver::~Region_driver() {
  parallel_drivers_.clear();
  backend_->stop();
}

// Releases only THIS driver's session. It must not cascade into the lanes:
// map_regions calls stop() to drop a serial session before a batch, and
// tearing the lanes' sessions down there would restart each once per batch.
// finish_parallel() (and, as a backstop, the destructor) owns the lanes.
void Region_driver::stop() { backend_->stop(); }

void Region_driver::finish_parallel() {
  for (auto& worker : parallel_drivers_) {
    worker->stop();
  }
}

bool Region_driver::backend_started() const { return backend_->started() || lanes_started_; }

double Region_driver::reg_margin_ps(double target_ps) const {
  if (opts_.reg_margin_percent == "auto") {
    // The cell the netlist's registers become. Without one (register=false, or
    // a library with no plain DFF) the flops stay native and are mapped later
    // by whoever consumes the netlist -- their overhead is unknown here, so
    // none is assumed rather than a guess that would silently move every
    // region's budget.
    return dff_.has_value() ? dff_->clk_to_q_ps + dff_->setup_ps : 0.0;
  }
  char* end = nullptr;
  const double v = std::strtod(opts_.reg_margin_percent.c_str(), &end);
  return (end != opts_.reg_margin_percent.c_str() && *end == '\0' && v > 0.0) ? target_ps * (v / 100) : 0.0;
}

float Region_driver::region_budget(float target, bool has_flops) const {
  if (target <= 0.0f) {
    return target;
  }
  if (!has_flops) {
    return target;
  }
  return std::max(1.0f, target - static_cast<float>(reg_margin_ps(target)));
}

bool Region_driver::timing_requested() const {
  // A backend sets its timing model up ONCE, when its session starts, before
  // any later region maps: a delay target anywhere in the run-level options or
  // the region_opts must be visible here, not just `opts_.delay` for the
  // current region.
  if (!startup_opts_.delay.empty() || !opts_.delay.empty()) {
    return true;
  }
  const auto timed = [](const Region_opts_map& map) {
    return std::any_of(map.begin(), map.end(), [](const auto& kv) { return kv.second.delay.has_value() && !kv.second.delay->empty(); });
  };
  if (timed(region_opts_cli_)) {
    return true;
  }
  return std::any_of(graph_region_opts_.begin(), graph_region_opts_.end(), [&](const auto& kv) { return timed(kv.second); });
}

void Region_driver::ensure_dff_cells() {
  // Register mapping target: scan the Liberty for a plain posedge D-flop (ABC's
  // read_lib already dropped it, so this is a separate text scan). A missing DFF
  // cell is not fatal — the read-back keeps flops native (the same shape as
  // register=false) so the netlist stays correct, just not fully cell-mapped.
  if (!startup_opts_.map_register || dff_preset_) {
    return;
  }
  auto sel = liberty::resolve_dff_cells(startup_opts_.library, startup_opts_.dff_cell);
  dff_ = sel.base;
  dff_ladder_ = sel.ladder;
  startup_ = sel.startup;
  areset_ladder_[0] = sel.areset_ladder[0];
  areset_ladder_[1] = sel.areset_ladder[1];
  icg_ladder_ = sel.icg_ladder;
  copy_latch_ladders(sel);
  if (dff_.has_value() && dff_ladder_.empty()) {
    dff_ladder_.push_back(*dff_);  // a ladder always has its base rung
  }
  dff_preset_ = true;  // resolved once; the pick is constant for the run
}

void Region_driver::report_register_cell() const {
  if (startup_opts_.map_register) {
    if (dff_.has_value() && startup_opts_.verbose) {
      std::string rungs;
      for (const auto& c : dff_ladder_) {
        rungs += std::format("{}{} ({:.4f})", rungs.empty() ? "" : ", ", c.name, c.area);
      }
      std::print(
          "[pass.abc] register cell: {} (d={}, clk={}, {}={}{}); drive ladder: {}; overhead clk->Q {:.1f} + setup {:.1f} ps "
          "(reg_margin_percent={} -> {:.1f} ps)\n",
          dff_->name, dff_->d_pin, dff_->clk_pin, dff_->q_inverted ? "qn" : "q", dff_->q_pin, dff_->q_inverted ? ", output inverted" : "", rungs,
          dff_->clk_to_q_ps, dff_->setup_ps, startup_opts_.reg_margin_percent, reg_margin_ps(ware_delay_target(startup_opts_.delay)), opts_.reverse_barrel);
    }
    if (!dff_.has_value()) {
      livehd::diag::warn("pass.abc", "no-dff-cell", "unsupported")
          .msg("pass.abc register=true: no {} in '{}' — keeping flops native (no DFF-cell mapping)",
               startup_opts_.dff_cell.empty() ? "plain posedge D-flop cell" : std::format("cell '{}'", startup_opts_.dff_cell), startup_opts_.library)
          .emit();
    }
  }
}

namespace {

// One override entry {"flow":…,"delay":…,"load":…,"adder":…,"block_size":…,
// "multiplier":…} -> Region_opts. Unknown keys / bad values are hard errors:
// a mistyped agent hint must never silently no-op.
bool parse_region_opts_entry(const rapidjson::Value& v, Region_opts& ro, std::string_view where, std::string_view color_key) {
  auto bad = [&](std::string_view what) {
    livehd::diag::err("pass.abc", "region-opts", "io").msg("{}: region_opts[\"{}\"]: {}", where, color_key, what).fatal();
    return false;
  };
  if (!v.IsObject()) {
    return bad("entry must be an object of per-region options");
  }
  for (const auto& mem : v.GetObject()) {
    const std::string_view key{mem.name.GetString(), mem.name.GetStringLength()};
    const auto& val = mem.value;
    if (key == "fanout.max") {
      if (!val.IsUint() || val.GetUint() < 2) {
        return bad("'fanout.max' must be an unsigned integer of at least 2");
      }
      ro.fanout_max = val.GetUint();
    } else if (key == "ware") {
      if (!val.IsBool()) {
        return bad("'ware' must be true or false");
      }
      ro.ware = val.GetBool();
    } else if (key == "pre") {
      if (!val.IsString() || !livehd::synth_attr::valid_abc_pre({val.GetString(), val.GetStringLength()})) {
        return bad("'pre' must be a string of allow-listed ABC optimization steps separated by ';'");
      }
      ro.pre = std::string{val.GetString(), val.GetStringLength()};
    } else if (key == "flow" || key == "delay" || key == "load") {
      if (!val.IsString()) {
        return bad(std::format("'{}' must be a string", key));
      }
      std::string s{val.GetString(), val.GetStringLength()};
      if (key == "flow") {
        ro.flow = std::move(s);
      } else if (key == "delay") {
        ro.delay = std::move(s);
      } else {
        ro.load = std::move(s);
      }
    } else if (key == "adder") {
      if (!val.IsString()) {
        return bad("'adder' must be a string (rca|cska|cla|prefix|brent|sklansky)");
      }
      auto a = arith::parse_adder_kind({val.GetString(), val.GetStringLength()});
      if (!a.has_value()) {
        return bad(std::format("unknown adder '{}' (use rca|cska|cla|prefix|brent|sklansky)", val.GetString()));
      }
      ro.adder = a.value();
    } else if (key == "barrel") {
      if (!val.IsString() || (std::string_view(val.GetString()) != "log" && std::string_view(val.GetString()) != "reverse")) {
        return bad("barrel must be log|reverse");
      }
      ro.reverse_barrel = std::string_view(val.GetString()) == "reverse";
    } else if (key == "multiplier") {
      if (!val.IsString()) {
        return bad("'multiplier' must be a string (array|tree|csa|tdm|dadda)");
      }
      auto m = arith::parse_mult_kind({val.GetString(), val.GetStringLength()});
      if (!m.has_value()) {
        // No `auto` here, unlike the pass option: a region override IS the
        // explicit pick (leaving the key out is what keeps the search on), and
        // parse_mult_kind rejects the spelling -- advertising it made the
        // message name a value this very call refuses.
        return bad(std::format("unknown multiplier '{}' (use array|tree|csa|tdm|dadda)", val.GetString()));
      }
      ro.multiplier = m.value();
    } else if (key == "block_size") {
      if (!val.IsInt() || val.GetInt() < 0) {
        return bad("'block_size' must be a non-negative integer");
      }
      ro.block_size = val.GetInt();
    } else {
      return bad(std::format("unknown option '{}' (use flow|delay|load|adder|block_size|multiplier|barrel|ware)", key));
    }
  }
  return true;
}

bool parse_region_opts_object(const rapidjson::Value& obj, Region_opts_map& out, std::string_view where) {
  if (!obj.IsObject()) {
    livehd::diag::err("pass.abc", "region-opts", "io").msg("{}: region_opts must be a JSON object keyed by color id", where).fatal();
    return false;
  }
  for (const auto& mem : obj.GetObject()) {
    const std::string_view key{mem.name.GetString(), mem.name.GetStringLength()};
    int color = 0;
    const auto* b = key.data();
    const auto* e = key.data() + key.size();
    auto [p, ec] = std::from_chars(b, e, color);
    if (ec != std::errc{} || p != e || color < 0) {
      livehd::diag::err("pass.abc", "region-opts", "io").msg("{}: region_opts key '{}' is not a color id (non-negative integer)", where, key).fatal();
      return false;
    }
    Region_opts ro;
    if (!parse_region_opts_entry(mem.value, ro, where, key)) {
      return false;
    }
    out[color] = std::move(ro);
  }
  return true;
}

}  // namespace

Region_opts_map graph_region_options(const hhds::Graph& graph) {
  Region_opts_map options;
  const auto doc = coloring_info::read(graph);
  if (const auto* value = coloring_info::member(doc, "region_opts")) {
    parse_region_opts_object(*value, options, "coloring_info");
  }
  return options;
}

std::optional<Region_opts_map> parse_region_opts(std::string_view json, std::string_view where) {
  rapidjson::Document d;
  d.Parse(json.data(), json.size());
  if (d.HasParseError()) {
    livehd::diag::err("pass.abc", "region-opts", "io").msg("{}: region_opts is not valid JSON (offset {})", where, d.GetErrorOffset()).fatal();
    return std::nullopt;
  }
  Region_opts_map m;
  if (!parse_region_opts_object(d, m, where)) {
    return std::nullopt;
  }
  return m;
}

void Region_driver::prepare_region_opts(const std::vector<std::shared_ptr<hhds::Graph>>& graphs) {
  // Register bits of every graph including its instantiated children, once per
  // definition: the largest is the design's total (the primary clock's fanout).
  absl::flat_hash_map<hhds::Gid, uint64_t> total;
  std::function<uint64_t(const std::shared_ptr<hhds::Graph>&, int)> count = [&](const std::shared_ptr<hhds::Graph>& g, int depth) {
    if (auto it = total.find(g->get_gid()); it != total.end()) {
      return it->second;
    }
    uint64_t bits = 0;
    for (auto n : g->body().nodes()) {
      if (livehd::graph_util::is_type_register(n)) {
        bits += static_cast<uint64_t>(std::max<int32_t>(1, livehd::graph_util::bits_of(n.get_driver_pin(0))));
      } else if (depth < 64 && livehd::graph_util::is_type_sub(n)) {
        if (auto child = n.get_subnode_graph(); child != nullptr) {
          bits += count(child, depth + 1);
        }
      }
    }
    return total[g->get_gid()] = bits;
  };
  for (const auto& g : graphs) {
    if (g) {
      design_state_bits_ = std::max(design_state_bits_, count(g, 0));
    }
  }
  // Propagate the provenance of module inputs through wiring. Data fanout needs to know if any
  // instance is driven by logic. An early gated tree needs every instance to be driven by a gate.
  absl::flat_hash_map<std::pair<hhds::Gid, std::string>, std::vector<std::pair<hhds::Gid, std::string>>> feeds;
  std::vector<std::pair<hhds::Gid, std::string>> work, gated;
  std::vector<std::string> sources;  // the graph inputs behind one driver, when it is wiring alone
  const auto wiring_inputs = [&](auto&& self, const hhds::Pin_class& pin, int depth) -> bool {
    if (pin.is_invalid() || depth <= 0) {
      return false;
    }
    if (pin.is_const()) {
      return true;
    }
    if (gu::is_graph_input_pin(pin)) {
      sources.emplace_back(pin.get_pin_name());
      return true;
    }
    const auto node = pin.get_master_node();
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Get_mask || op == Ntype_op::Sext || op == Ntype_op::SRA) {
      // A select by a constant position is a wire; a variable position is logic.
      const auto value_pin = gu::find_sink_pin(node, "a");
      if (value_pin.is_invalid()) {
        return false;
      }
      for (auto sink : node.inp_sorted_pins()) {
        for (auto drv : sink.get_driver_pins()) {
          if (sink != value_pin && !drv.is_const()) {
            return false;
          }
        }
      }
      const auto values = value_pin.get_driver_pins();
      return values.size() == 1 && self(self, values.front(), depth - 1);
    }
    if (op != Ntype_op::Concat) {
      return false;
    }
    bool any_driver = false;
    for (auto sink : node.inp_sorted_pins()) {
      for (auto drv : sink.get_driver_pins()) {
        if (!self(self, drv, depth - 1)) {
          return false;
        }
        any_driver = true;
      }
    }
    return any_driver;
  };
  for (const auto& g : graphs) {
    if (!g) {
      continue;
    }
    for (auto n : g->body().nodes()) {
      if (!livehd::graph_util::is_type_sub(n)) {
        continue;
      }
      const auto child = n.get_subnode_graph();
      if (child == nullptr) {
        continue;
      }
      instantiated_.insert(child->get_gid());
      instances_[child->get_gid()].push_back(n);
      for (auto sink : n.inp_sorted_pins()) {
        const std::pair<hhds::Gid, std::string> port{child->get_gid(), std::string{sink.get_pin_name()}};
        for (const auto& drv : sink.get_driver_pins()) {
          if (drv.is_invalid() || drv.is_const()) {
            continue;
          }
          // A slice or a concatenation of the parent's own inputs is wiring: the port is derived only when one of
          // those inputs is.
          sources.clear();
          if (wiring_inputs(wiring_inputs, drv, 8)) {
            for (auto& name : sources) {
              feeds[{g->get_gid(), std::move(name)}].push_back(port);
            }
          } else if (opts_.icg_fanout && latched_clock_source(drv)) {
            gated.push_back(port);
          } else {
            work.push_back(port);
          }
        }
      }
    }
  }
  const auto propagate = [&](auto& pending, auto visit) {
    while (!pending.empty()) {
      auto port = std::move(pending.back());
      pending.pop_back();
      if (!visit(port)) {
        continue;
      }
      if (auto it = feeds.find(port); it != feeds.end()) {
        pending.insert(pending.end(), it->second.begin(), it->second.end());
      }
    }
  };
  if (!gated.empty()) {
    propagate(gated, [&](const auto& port) { return gated_ports_.insert(port).second; });
    derived_ports_ = gated_ports_;
    // A shared definition can see the primary clock in one call and an ICG in another. Only build a local
    // gated tree if every source is gated. The design-wide pass sees each occurrence separately.
    decltype(work) mixed;
    const auto check = [&](const auto& port) {
      if (gated_ports_.contains(port)) {
        mixed.push_back(port);
      }
    };
    std::ranges::for_each(work, check);
    for (const auto& [source, destinations] : feeds) {
      if (!gated_ports_.contains(source)) {
        std::ranges::for_each(destinations, check);
      }
    }
    propagate(mixed, [&](const auto& port) { return gated_ports_.erase(port) != 0; });
  }
  propagate(work, [&](const auto& port) { return derived_ports_.insert(port).second; });
  for (const auto& g : graphs) {
    if (!g || graph_region_opts_.contains(g.get())) {
      continue;
    }
    graph_region_opts_.emplace(g.get(), graph_region_options(*g));
  }
}

bool Region_driver::apply_region_overrides(const livehd::partition::Region_body& rb, Backend_overrides& overrides) {
  bool flow_overridden = false;
  auto apply = [&](const Region_opts& ro, std::string_view src) {
    if (ro.ware.has_value()) {
      opts_.ware = *ro.ware;
    }
    if (ro.flow.has_value()) {
      overrides.flow = *ro.flow;
      flow_overridden = !ro.flow->empty();
    }
    if (ro.delay.has_value()) {
      opts_.delay = *ro.delay;
    }
    if (ro.load.has_value()) {
      overrides.load = *ro.load;
    }
    if (ro.pre.has_value()) {
      overrides.pre = *ro.pre;
    }
    if (src == "--set region_opts") {
      if (ro.adder) {
        opts_.source_adder = false;
      }
      if (ro.multiplier) {
        opts_.source_multiplier = false;
      }
      if (ro.reverse_barrel) {
        opts_.source_barrel = false;
      }
      if (ro.block_size) {
        opts_.source_block = false;
      }
    }
    if (ro.adder.has_value()) {
      opts_.adder = *ro.adder;
      opts_.auto_adder = false;
    }
    if (ro.block_size.has_value()) {
      opts_.block_size = *ro.block_size;
      opts_.auto_adder = false;
    }
    if (ro.reverse_barrel.has_value()) {
      opts_.reverse_barrel = *ro.reverse_barrel;
      opts_.auto_barrel = false;
    }
    if (ro.multiplier.has_value()) {
      opts_.multiplier = *ro.multiplier;
      opts_.auto_multiplier = false;
      // Direct XAG uses independent width-based carries even with a pinned product.
      if (!opts_.sum_min_width) {
        opts_.auto_adder = false;
      }
    }
    std::print("[pass.abc] region '{}': color {} options override applied ({})\n", rb.module_name, rb.color, src);
  };

  // Non-arithmetic source options affect this region. Arithmetic choices stay
  // on individual nodes, so mixed architectures never force a partition cut.
  //
  // A region is ONE ABC invocation: whichever cells carry them, `delay`, `ware`,
  // `abc` and `abc_pre` are options of the region, not of a cell. Two different
  // explicit values among the cells of one color are therefore an error whatever
  // their source precedence (a module default plus a block pin would otherwise
  // silently change the whole region). Cells without the key inherit the value.
  livehd::synth_attr::Policy source;
  absl::flat_hash_map<std::string, absl::flat_hash_map<std::string, size_t>> seen;  // key -> value -> cells
  for (const auto& node : rb.nodes) {
    if (auto a = node.attr(livehd::attrs::synth_policy); a.has()) {
      for (const auto& [key, h] : livehd::synth_attr::read(a.get())) {
        if (key == "delay" || key == "ware" || key == "abc" || key == "abc_pre" || key == "fanout.max") {
          ++seen[key][h.value];
          auto it = source.find(key);
          if (it == source.end() || it->second.rank <= h.rank) {
            source[key] = h;
          }
        }
      }
    }
  }
  for (const auto& [key, values] : seen) {
    if (values.size() > 1) {
      std::string list;
      for (const auto& [value, cells] : values) {
        list += std::format("{}{}={} ({} cells)", list.empty() ? "" : "; ", key, value, cells);
      }
      livehd::diag::err("pass.abc", "synth-region-conflict", "syntax")
          .msg("region '{}' (color {}) has conflicting synth.{} values: {}", rb.module_name, rb.color, key, list)
          .hint("one color is one ABC run: give the scopes the same value, or separate them with distinct synth.color groups")
          .fatal();
    }
  }
  if (source.contains("delay")) {
    opts_.delay = livehd::synth_attr::get(source, "delay") == "0" ? "" : livehd::synth_attr::get(source, "delay");
  }
  if (source.contains("ware")) {
    opts_.ware = livehd::synth_attr::get(source, "ware") == "true";
  }
  if (source.contains("abc")) {
    overrides.flow = livehd::synth_attr::get(source, "abc");
    flow_overridden = true;
  }
  if (source.contains("abc_pre")) {
    overrides.pre = livehd::synth_attr::get(source, "abc_pre");
    if (source.contains("abc")) {
      livehd::diag::outcome("pass.abc", "synth-abc-pre-ignored", "unsupported")
          .msg("region '{}': synth.abc_pre is ignored because synth.abc supplies the whole flow", rb.module_name)
          .emit();
    }
  }
  // Graph-embedded overrides first (the block-attribute channel writes a
  // "region_opts" member into coloring_info), CLI second so --set wins.
  auto git = graph_region_opts_.find(rb.src);
  if (git == graph_region_opts_.end()) {
    git = graph_region_opts_.emplace(rb.src, graph_region_options(*rb.src)).first;
  }
  if (auto it = git->second.find(rb.color); it != git->second.end()) {
    apply(it->second, "coloring_info");
  }
  if (auto it = region_opts_cli_.find(rb.color); it != region_opts_cli_.end()) {
    apply(it->second, "--set region_opts");
  }
  const auto pinned = static_cast<uint32_t>(std::stoul(synth_attr::get(source, "fanout.max", "0")));
  opts_.region_fanout = region_fanout(rb.color, git->second, region_opts_cli_, pinned);
  if (pinned) {
    for (const auto& node : rb.nodes) {
      if (auto attr = node.attr(attrs::synth_policy); attr.has()) {
        const auto origin = synth_attr::get(synth_attr::read(attr.get()), "_fanout_origin");
        if (origin == "graph" || origin == "cli") {
          opts_.region_fanout.origin = origin == "graph" ? "graph" : "cli";
          break;
        }
      }
    }
  }
  opts_.post_fanout = opts_.region_fanout.limit(opts_.post_fanout);
  for (const auto& n : rb.nodes) {
    auto a = n.attr(attrs::synth_policy);
    if (!a.has()) {
      continue;
    }
    const auto p = synth_attr::read(a.get());
    if (opts_.source_adder && !opts_.auto_adder && synth_attr::get(p, "adder") == "auto") {
      opts_.inherited_adder = opts_.adder;
      opts_.adder = arith::Adder_kind::rca;
      opts_.auto_adder = true;
    }
    if (opts_.source_multiplier && !opts_.auto_multiplier && synth_attr::get(p, "multiplier") == "auto") {
      opts_.inherited_multiplier = opts_.multiplier;
      // Direct XAG seeds start an automatic product from Dadda, as at the top.
      opts_.multiplier = opts_.sum_min_width ? arith::Mult_kind::dadda : arith::Mult_kind::array;
      opts_.auto_multiplier = true;
    }
    if (opts_.source_barrel && !opts_.auto_barrel && synth_attr::get(p, "barrel") == "auto") {
      opts_.inherited_barrel = opts_.reverse_barrel;
      opts_.reverse_barrel = false;
      opts_.auto_barrel = true;
    }
  }
  // An `auto` adder starts from ripple carry in an untimed region and from Brent-Kung under a delay budget: a ripple
  // carry chain is a linear-depth path the technology mapper cannot restructure, and across the lhdsuite cores the
  // log-depth Brent-Kung tree recovered most of the timing gap to Yosys+ABC for a few percent of area (Kogge-Stone
  // `prefix` was faster only on the widest adders and larger everywhere). Decided per region, after its own delay.
  if (opts_.auto_adder) {
    char* end = nullptr;
    const double ps = opts_.delay.empty() ? 0.0 : std::strtod(opts_.delay.c_str(), &end);
    const bool timed = !opts_.delay.empty() && end != opts_.delay.c_str() && std::isfinite(ps) && ps > 0.0;
    opts_.adder = timed ? arith::Adder_kind::brent : arith::Adder_kind::rca;
  }
  return flow_overridden;
}

namespace {
// Resolve the original source "file:line" of region output `po` into q.crit_*
//. Best-effort: a missing srcid or an unresolvable span just
// leaves crit_src empty — the QoR row is still useful without provenance.
void qor_src_of_output(const livehd::partition::Region_body& rb, size_t po, Region_qor& q) {
  q.crit_output = rb.outputs[po].name;
  auto drv = rb.outputs[po].src_driver;
  if (drv.is_invalid()) {
    return;
  }
  auto onode = drv.get_master_node();
  if (onode.is_invalid()) {
    return;
  }
  auto span = node_span(rb, onode);
  if (!span.file.empty() && span.start_line.has_value()) {
    q.crit_src = span.file + ":" + std::to_string(*span.start_line);
  }
}

}  // namespace

// Memory admission. MEASURED, never predicted: a static
// op/width model cannot see the phase that actually blows up (the peak is inside
// Cmd_CommandExecute's strash/&dch/&nf, which hold several network forms at
// once), so the gate reads this process's own footprint at every stage and
// refuses only once it crosses lhd.ram_max_gb (configured_budget_bytes) or comes
// within a margin of the RLIMIT_AS backstop. lhd.ram_budget_gb is a sizing
// target elsewhere, never a refusal here.
bool Region_driver::over_budget(std::string_view region, uint64_t rss_before, size_t blasted, size_t total, uint64_t pending_bytes) {
  if (blasted == 0) {
    return false;
  }
  // phys_footprint, not resident_size: the metric macOS jetsam charges (it
  // counts compressed/paged pages resident_size drops under pressure). It is
  // sticky after free(), which is why the allocator-pressure relief at a color
  // boundary is part of the guarantee.
  const uint64_t sampled = cost::process_footprint_bytes();
  if (sampled == 0) {
    return false;
  }
  const uint64_t rss = sampled + pending_bytes;
  uint64_t total_ceiling = cost::configured_budget_bytes();
  if (coordinator_ && coordinator_->parallel_stats_.memory_limit != 0) {
    total_ceiling = total_ceiling ? std::min(total_ceiling, coordinator_->parallel_stats_.memory_limit) : coordinator_->parallel_stats_.memory_limit;
  }
  const bool over_total = total_ceiling != 0 && rss > total_ceiling;
  // The backstop itself: RLIMIT_AS caps VIRTUAL address space, which is always
  // above the footprint (malloc arenas, stacks, reservations), and ABC does not
  // null-check its mallocs, so an allocation the backstop denies is a bare
  // SIGSEGV. Refuse while a margin is still left below the cap.
  const uint64_t as_cap = cost::address_space_limit_bytes();
  const uint64_t as_used = as_cap != 0 ? cost::process_virtual_bytes() : 0;
  const uint64_t as_margin = std::max<uint64_t>(uint64_t{256} << 20, cost::configured_budget_bytes() / 8);
  const bool over_va = as_cap != 0 && as_used != 0 && gu::sat_add(gu::sat_add(as_used, pending_bytes), as_margin) > as_cap;
  if (!over_total && !over_va) {
    return false;
  }

  const auto mib = [](uint64_t b) { return b >> 20; };
  const std::string budget_desc
      = over_va && !over_total
            ? std::format(
                  "process address space {} MiB{} is within {} MiB of the RLIMIT_AS memory backstop {} MiB (virtual "
                  "memory, above the footprint: malloc arenas, stacks, reservations) -- a further allocation there "
                  "would crash the mapper instead of failing cleanly",
                  mib(as_used), pending_bytes ? std::format(" (+{} MiB pending)", mib(pending_bytes)) : std::string{}, mib(as_margin), mib(as_cap))
        : coordinator_ ? std::format(
                             "parallel process RAM ceiling {:.4g} GiB (half of physical RAM or lhd.ram_max_gb, whichever "
                             "is smaller)",
                             static_cast<double>(total_ceiling) / 0x1p30)
                       : std::format("process RAM ceiling {:.4g} GiB (lhd.ram_max_gb){}", static_cast<double>(total_ceiling) / 0x1p30, [] {
                           const auto note = cost::host_budget_note();  // the host-wide budget: who else holds it
                           return note.empty() ? std::string{} : "; " + note;
                         }());
  // Once earlier colors exist to blame, say so: their retained memory is the
  // cost, and the stock hint to split the region is then the wrong advice.
  const std::string cause
      = coordinator_ || qor_.empty() ? std::string{} : std::format(" (after {} completed color(s), whose retained memory is the cost)", qor_.size());
  refusal_ = std::format(
      "region '{}' does not fit in memory: {} of {} node(s) translated ({:.0f}%), RSS {} MiB{} (was {} MiB at "
      "entry), {}{}",
      region, blasted, total, 100.0 * static_cast<double>(blasted) / static_cast<double>(total), mib(rss),
      pending_bytes ? std::format(" (incl. {} MiB estimated for the ABC netlist not yet built)", mib(pending_bytes)) : std::string{}, mib(rss_before),
      budget_desc, cause);
  return true;
}

namespace {
// A worker over this gives its region up.
uint64_t parallel_memory_limit() {
  const auto half = cost::physical_ram_bytes() / 2;
  const auto configured = cost::configured_budget_bytes();
  return configured && half ? std::min(half, configured) : half;
}
}  // namespace

void Region_driver::map_regions(std::span<const livehd::partition::Region_body> regions) {
  if (!refusal_.empty()) {
    return;
  }
  const unsigned limit = synthesis_thread_limit(opts_.threads, std::thread::hardware_concurrency());
  {
    absl::flat_hash_map<Region_cache*, std::vector<const livehd::partition::Region_body*>> of;
    for (const auto& rb : regions) {
      if (auto* cache = incr_of_ ? incr_of_(rb.module_name) : incr_; cache && rb.reuse_eligible) {
        of[cache].push_back(&rb);
      }
    }
    opened_.clear();
    for (auto& [cache, bodies] : of) {
      cache->follow(bodies);
      if (limit == 1 || bodies.size() < 2 || opts_.force_remap) {
        continue;
      }
      // Most regions of an edited design come from the cache, and what takes time there is to compare their logic.
      std::mutex opened;
      cache->prove_ahead(bodies, opts_.cache_numeric_ports, limit, [&](const livehd::partition::Region_body& rb, const Region_cache::Row& row) {
        if (const auto bytes = opts_.evidence_open && !row.stored_this_run ? cache->read_evidence(row) : nullptr) {
          auto evidence = opts_.evidence_open(*bytes);
          const std::lock_guard guard(opened);
          opened_.insert_or_assign(rb.module_name, Opened{row.evidence_hash, std::move(evidence)});
        }
      });
    }
  }
  const auto ware_begin = ware_regions_.size();
  parallel_stats_.limit = limit;
  parallel_stats_.memory_limit = parallel_memory_limit();
  parallel_stats_.memory_target = std::min(parallel_stats_.memory_limit, cost::parallel_ram_bytes());
  if (limit == 1 || regions.size() < 2 || parallel_stats_.memory_limit == 0) {
    for (const auto& rb : regions) {
      map_region(rb);
    }
    return;
  }

  if (!opts_.virtual_data && opts_.post_fanout >= 2) {
    for (const auto& rb : regions) {
      for (const auto* ports : {&rb.inputs, &rb.outputs}) {
        for (const auto& port : *ports) {
          if (!port.src_driver.is_invalid() && !port.src_driver.is_const()) {
            fanout_shares_.of(rb.src, port.src_driver, instances_);
          }
        }
      }
    }
  }

  // The partitioner owns every span/pre-body until this synchronous batch
  // returns. Workers share graph storage only while holding graph_mutex_.
  backend_->stop();  // release THIS driver's serial session; the lanes keep theirs
  const uint64_t baseline = cost::process_footprint_bytes();
  std::vector<uint64_t> projections;
  for (const auto& rb : regions) {
    uint64_t aig = 0;
    for (const auto& node : rb.nodes) {
      aig = gu::sat_add(aig, gu::predict_abc_size(node));
    }
    projections.push_back(backend_->projected_memory(aig));
  }
  const uint32_t first_id = next_region_id_;
  next_region_id_ += static_cast<uint32_t>(regions.size());
  struct Lane {
    Region_driver* driver = nullptr;
    // NOT std::async/std::thread: Darwin gives a secondary thread 512 KiB and
    // both ABC's recursive DFS/mapping helpers and the HHDS read-back walk
    // overflow that in -c dbg (see core/worker_pool.hpp kWorkerStackBytes).
    livehd::Async_worker result;
    size_t job = 0;
    uint64_t projection = 0;
  };
  std::vector<Lane> lanes(std::min<size_t>(limit, regions.size()));
  for (size_t i = 0; i < lanes.size() && i < parallel_drivers_.size(); ++i) {
    lanes[i].driver = parallel_drivers_[i].get();
  }
  std::vector<std::optional<Region_qor>> results(regions.size());
  // Start the large regions first: one launched last would leave the other lanes idle until the batch ends.
  std::vector<size_t> order_of(regions.size());
  std::iota(order_of.begin(), order_of.end(), size_t{0});
  std::ranges::stable_sort(order_of, std::greater{}, [&](size_t job) { return projections[job]; });
  // Regions with one structure take turns: the first maps, and the others find its result in the cache. Side by side
  // they would all map, and which of them reuses which result would depend on the timing of the lanes.
  std::vector<size_t> after(regions.size(), regions.size());  // the region that has to finish first
  if (incr_ || incr_of_) {
    absl::flat_hash_map<std::pair<uint64_t, size_t>, size_t> sizes;
    const auto size_of = [&](size_t job) { return std::pair{projections[job], regions[job].nodes.size()}; };
    for (size_t job = 0; job < regions.size(); ++job) {
      ++sizes[size_of(job)];
    }
    absl::flat_hash_map<std::pair<uint64_t, uint64_t>, size_t> last;
    for (const auto job : order_of) {
      const auto& rb = regions[job];
      if (!rb.reuse_eligible || rb.pre_body == nullptr || sizes.at(size_of(job)) < 2) {
        continue;
      }
      if (const auto digest = livehd::semdiff::canonical_digest(rb.pre_body, {}, livehd::semdiff::Sub_fold::interface, /*matching_io_names=*/false);
          digest.valid) {
        const auto [at, first] = last.try_emplace(std::pair{digest.h0, digest.h1}, job);
        if (!first) {
          after[job] = std::exchange(at->second, job);
        }
      }
    }
  }
  std::vector<uint8_t> finished(regions.size() + 1, 0);
  finished.back() = 1;  // no region to wait for
  // The first region left that waits for no other.
  const auto ready = [&] { return std::ranges::find_if(order_of, [&](size_t job) { return finished[after[job]] != 0; }); };
  std::exception_ptr failure;
  unsigned active = 0;
  uint64_t reserved = 0;
  std::mutex done_mutex;
  std::condition_variable done;
  // A refusal is a ROOT CAUSE, so the one the run reports must be the FIRST
  // region's in partition order -- not whichever lane happened to finish first.
  size_t refusal_job = regions.size();
  std::string first_refusal;
  auto note_refusal = [&](size_t job, const std::string& refusal) {
    if (refusal.empty() || job >= refusal_job) {
      return;
    }
    refusal_job = job;
    first_refusal = refusal;
  };
  // Even a failed thread creation must join existing jobs before their captured
  // result buffers, condition variable and region views are destroyed.
  struct Drain {
    std::vector<Lane>& lanes;
    ~Drain() {
      for (auto& lane : lanes) {
        lane.result.join();
      }
    }
  } drain{lanes};

  auto harvest = [&] {
    for (auto& lane : lanes) {
      if (!lane.result.ready()) {
        continue;
      }
      try {
        lane.result.get();
      } catch (...) {
        if (!failure) {
          failure = std::current_exception();
        }
      }
      --active;
      finished[lane.job] = 1;
      reserved -= lane.projection;
      note_refusal(lane.job, lane.driver->refusal_);
    }
  };

  // Nothing is running and no worker fits: there is no allocation to wait for,
  // so map this region on the caller's thread under the existing per-color and
  // process memory limits instead of spinning on the admission gate.
  auto map_serially = [&](size_t job) {
    const auto saved_id = next_region_id_;
    next_region_id_ = first_id + static_cast<uint32_t>(job);
    const auto n = qor_.size();
    map_region(regions[job]);
    if (qor_.size() != n) {
      results[job] = std::move(qor_.back());
      qor_.pop_back();
    }
    next_region_id_ = saved_id;
    finished[job] = 1;
    note_refusal(job, refusal_);
  };

  while (!order_of.empty() || active != 0) {
    harvest();
    if (failure || refusal_job != regions.size()) {
      order_of.clear();  // drain running work without launching more
    }
    bool launched = false;
    if (const auto next = ready(); next != order_of.end()) {
      const auto job_next = *next;
      for (auto& lane : lanes) {
        if (lane.result.valid()) {
          continue;
        }
        const uint64_t actual = cost::process_footprint_bytes();
        const auto projection = projections[job_next];
        if (!admit_abc_worker(parallel_stats_.memory_target, actual, baseline, reserved, projection)) {
          ++parallel_stats_.memory_waits;
          if (active == 0) {
            order_of.erase(next);
            map_serially(job_next);
            launched = true;
          }
          break;
        }
        if (!lane.driver) {
          std::lock_guard lock(graph_mutex_);
          auto worker = std::make_unique<Region_driver>(startup_opts_, backend_->lane());
          worker->coordinator_ = this;
          worker->outlib_ = outlib_;
          worker->flat_ = flat_;
          worker->incr_ = incr_;
          worker->incr_of_ = incr_of_;
          worker->region_opts_cli_ = region_opts_cli_;
          worker->graph_region_opts_ = graph_region_opts_;
          worker->design_state_bits_ = design_state_bits_;
          worker->derived_ports_ = derived_ports_;
          worker->gated_ports_ = gated_ports_;
          worker->instantiated_ = instantiated_;
          worker->instances_ = instances_;
          worker->dff_ = dff_;
          worker->dff_ladder_ = dff_ladder_;
          worker->startup_ = startup_;
          worker->areset_ladder_[0] = areset_ladder_[0];
          worker->areset_ladder_[1] = areset_ladder_[1];
          worker->icg_ladder_ = icg_ladder_;
          for (int low = 0; low < 2; ++low) {
            for (int kind = 0; kind < 3; ++kind) {
              worker->latch_ladder_[low][kind] = latch_ladder_[low][kind];
            }
          }
          worker->dff_preset_ = dff_preset_;
          lane.driver = worker.get();
          parallel_drivers_.push_back(std::move(worker));
        }
        // Creating the worker's graph state may have waited for translation
        // under graph_mutex_. Recheck actual memory immediately before launch.
        if (!admit_abc_worker(parallel_stats_.memory_target, cost::process_footprint_bytes(), baseline, reserved, projection)) {
          ++parallel_stats_.memory_waits;
          if (active == 0) {
            order_of.erase(next);
            map_serially(job_next);
            launched = true;
          }
          break;
        }
        // Nothing is committed until the thread actually starts: a failed
        // pthread_create must not leave a phantom reservation behind.
        lane.job = job_next;
        lane.projection = projection;
        lane.driver->next_region_id_ = first_id + static_cast<uint32_t>(lane.job);
        lane.result.start([&, worker = lane.driver, job = lane.job] {
          struct Notify {
            std::mutex& mu;
            std::condition_variable& cv;
            ~Notify() {
              {
                const std::lock_guard lock(mu);  // close the lost-wakeup window
              }
              cv.notify_one();
            }
          } notify{done_mutex, done};
          worker->map_region(regions[job]);
          if (!worker->qor_.empty()) {
            results[job] = std::move(worker->qor_.back());
            worker->qor_.clear();
          }
        });
        order_of.erase(next);
        reserved += projection;
        ++active;
        parallel_stats_.peak_workers = std::max(parallel_stats_.peak_workers, active);
        launched = true;
        break;  // resample actual memory before each additional admission
      }
    }
    if (!launched && active != 0) {
      std::unique_lock lock(done_mutex);
      done.wait_for(lock, std::chrono::milliseconds(20));
    }
  }

  // All workers are joined: publish in partition order, independent of timing.
  // No ABC-owned pointer crosses sessions. Boundary refinement gets its own
  // session; only graph snapshots, options and plain QoR values are merged.
  for (auto& lane : lanes) {
    if (!lane.driver) {
      continue;
    }
    auto& worker = *lane.driver;
    lanes_started_ |= worker.backend_->started();
    region_delay_targets_.insert(worker.region_delay_targets_.begin(), worker.region_delay_targets_.end());
    worker.region_delay_targets_.clear();
  }
  if (refusal_job != regions.size()) {
    refusal_ = first_refusal;  // the lowest-index region's, whoever mapped it
  }
  for (auto& row : results) {
    if (row) {
      qor_.push_back(std::move(*row));
    }
  }
  const auto order = [&](std::string_view module) {
    return std::find_if(regions.begin(), regions.end(), [&](const auto& rb) { return rb.module_name == module; }) - regions.begin();
  };
  std::stable_sort(ware_regions_.begin() + static_cast<std::ptrdiff_t>(ware_begin), ware_regions_.end(),
                   [&](const auto& a, const auto& b) { return order(a.rb.module_name) < order(b.rb.module_name); });
  if (failure) {
    std::rethrow_exception(failure);
  }
}

namespace {
std::string tune_options(const Driver_options& o) { return arith_choice_json(o); }
std::string applied_operations(std::span<const hhds::Node_class> nodes, const Driver_options& options, std::string_view origin) {
  std::string rows = "[";
  rapidjson::Document defaults;
  const auto encoded = tune_options(options);
  defaults.Parse(encoded.c_str());
  for (const auto& node : nodes) {
    const auto op = gu::type_op_of(node);
    const bool add = op == Ntype_op::Sum || op == Ntype_op::Popcount || op == Ntype_op::LT || op == Ntype_op::GT, mult = op == Ntype_op::Mult,
               shift = op == Ntype_op::SHL || op == Ntype_op::SRA;
    if (!add && !mult && !shift) {
      continue;
    }
    auto a = node.attr(attrs::synth_policy);
    const auto policy = a.has() ? synth_attr::read(a.get()) : synth_attr::Policy{};
    if (rows.size() > 1) {
      rows += ",";
    }
    rows += std::format("{{\"node\":{},\"source_id\":{},\"operation\":\"{}\",\"choices\":{{", node.get_debug_nid(),
                        node.attr(hhds::attrs::srcid).has() ? node.attr(hhds::attrs::srcid).get() : 0,
                        mult    ? "multiplier"
                        : shift ? "barrel"
                                : "adder");
    bool first = true;
    for (const auto* key : {"adder", "multiplier", "barrel", "block_size"}) {
      if ((std::string_view(key) == "adder" && !add && !mult) || (std::string_view(key) == "multiplier" && !mult)
          || (std::string_view(key) == "barrel" && !shift) || (std::string_view(key) == "block_size" && shift)) {
        continue;
      }
      const bool source = std::string_view(key) == "adder"        ? options.source_adder
                          : std::string_view(key) == "multiplier" ? options.source_multiplier
                          : std::string_view(key) == "barrel"     ? options.source_barrel
                                                                  : options.source_block;
      auto it = policy.find(key);
      const bool pinned = source && it != policy.end() && synth_attr::text(it->second.value) != "auto";
      auto value = pinned ? it->second.value : synth_attr::json(defaults[key]);
      if (!pinned && (it == policy.end() || synth_attr::text(it->second.value) != "auto")) {
        auto fixed = options;
        if (options.inherited_adder) {
          fixed.adder = *options.inherited_adder;
        }
        if (options.inherited_multiplier) {
          fixed.multiplier = *options.inherited_multiplier;
        }
        if (options.inherited_barrel) {
          fixed.reverse_barrel = *options.inherited_barrel;
        }
        rapidjson::Document inherited;
        const auto data = tune_options(fixed);
        inherited.Parse(data.c_str());
        value = synth_attr::json(inherited[key]);
      }
      const auto provenance = pinned    ? (it->second.rank == 4   ? "variable"
                                           : it->second.rank == 3 ? "call"
                                           : it->second.rank == 2 ? "block"
                                                                  : "module")
                              : !source ? "cli"
                                        : origin;
      if (!first) {
        rows += ",";
      }
      first = false;
      rows += synth_attr::quote(key) + ":{\"value\":" + value + ",\"origin\":" + synth_attr::quote(provenance) + "}";
    }
    rows += "}}";
  }
  return rows + "]";
}
std::string tune_key(const partition::Region_body& rb, const Driver_options& options, std::string_view flow, std::string_view load, uint64_t salt) {
  if (!rb.pre_body) {
    return {};
  }
  const auto digest = semdiff::canonical_digest(rb.pre_body, {}, semdiff::Sub_fold::interface, false);
  if (!digest.valid) {
    return {};
  }
  std::vector<std::string> hints;
  for (const auto& node : rb.nodes) {
    if (auto a = node.attr(attrs::synth_policy); a.has()) {
      hints.emplace_back(a.get());
    }
  }
  std::sort(hints.begin(), hints.end());
  std::string recipe = tune_options(options) + options.delay + options.backend_recipe
                       + std::format("|inherited={}/{}/{}", options.inherited_adder ? static_cast<int>(*options.inherited_adder) : -1,
                                     options.inherited_multiplier ? static_cast<int>(*options.inherited_multiplier) : -1,
                                     options.inherited_barrel ? static_cast<int>(*options.inherited_barrel) : -1);
  recipe += std::format("|source={}/{}/{}/{}|auto={}/{}/{}", options.source_adder, options.source_multiplier, options.source_barrel, options.source_block,
                        options.auto_adder, options.auto_multiplier, options.auto_barrel);
  // Equal arithmetic cones can belong to differently constrained regions.
  // The ID alone is not semantic, but ware/flow/load are part of the policy:
  // a selected implementation must never leak into a disabled sibling.
  recipe += std::format("|ware={}|flow={}|load={}", options.ware, flow, load);
  for (const auto& hint : hints) {
    recipe += hint;
  }
  return std::format("{:016x}{:016x}-{:016x}-{:016x}", digest.h0, digest.h1, salt, hash_util::fnv1a64(recipe));
}
void replay_tune(Driver_options& o, std::string_view row) {
  rapidjson::Document d;
  d.Parse(row.data(), row.size());
  if (!d.IsObject() || !d.HasMember("options")) {
    return;
  }
  const auto& p = d["options"];
  if (o.auto_adder) {
    o.adder = *arith::parse_adder_kind(p["adder"].GetString());
  }
  if (o.auto_multiplier) {
    o.multiplier = *arith::parse_mult_kind(p["multiplier"].GetString());
  }
  if (o.auto_barrel) {
    o.reverse_barrel = std::string_view(p["barrel"].GetString()) == "reverse";
  }
}

// The choices between forms that map_region gives a region. None for one whose request names a form by the flags.
std::string offered_forms(const Driver_options& o) {
  const bool any = o.rewritten_forms || o.compact_form || o.ripple_form || o.reverse_form || o.clean_form || o.adder_forms || o.barrel_forms;
  if (!any || o.clean_seed || o.split_late || o.word_seed) {
    return {};
  }
  std::string out;
  for (const bool offer : {!o.spare_outputs.empty(), o.rewritten_forms, o.compact_form, o.ripple_form, o.reverse_form, o.clean_form, o.adder_forms, o.barrel_forms}) {
    out += offer ? '1' : '0';
  }
  out += std::format("/{}/{}", o.form_price, o.late_target);
  if (o.settled_form) {
    out += std::format("/{}", *o.settled_form);
  }
  return out;
}

// Whether two sizes of a region are within a tenth: then an edit did not make another region of it.
bool about(uint64_t was, uint64_t now) { return std::max(was, now) - std::min(was, now) <= was / 10; }
}  // namespace

void Region_driver::map_region(const livehd::partition::Region_body& rb) {
  std::unique_lock graph_lock(coordinator_ ? coordinator_->graph_mutex_ : graph_mutex_);
  if (!coordinator_) {
    parallel_stats_.limit = synthesis_thread_limit(opts_.threads, std::thread::hardware_concurrency());
    parallel_stats_.memory_limit = parallel_memory_limit();
    parallel_stats_.memory_target = std::min(parallel_stats_.memory_limit, cost::parallel_ram_bytes());
  }
  if (incr_of_) {
    incr_ = incr_of_(rb.module_name);
  }
  const auto backend_scope = backend_->region_scope();  // whatever the backend enters, it leaves
  // A refusal already happened: work() will make it fatal once the backend is
  // torn down, so translating the remaining regions can only burn time and
  // overwrite the FIRST refusal -- the one that is the actual root cause.
  if (!refusal_.empty()) {
    return;
  }

  if (opts_.admission && !opts_.admission("region-entry")) {
    refusal_ = std::format("region '{}': caller refused mapping admission", rb.module_name);
    return;
  }

  // Source excerpts for this region's diagnostics. The srcids stamped on the
  // region's nodes resolve through the SOURCE graph's locator (which chains to
  // the library's shared srcmap), so every refusal below can print the original
  // Pyrope/Verilog line, not just a node id. Restored on scope exit.
  livehd::diag::Locator_scope diag_scope(rb.src != nullptr ? &rb.src->source_locator() : nullptr);

  // Per-region wall time: the only way to tell a cache that hits a lot from a
  // cache that saves time. A hit on a 200ms region and a miss on a 200s one
  // count the same in hits/misses and nothing alike in the total.
  const auto t_start = std::chrono::steady_clock::now();
  const auto since = [&t_start] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_start).count(); };
  const uint64_t process_peak_before = cost::process_peak_rss_bytes();
  uint64_t sampled_peak_rss = cost::process_footprint_bytes();
  // The ACCOUNTING baseline for color_peak_rss_kb: this region's footprint on
  // entry, captured unconditionally. Deliberately not the admission baseline
  // `rss_before` below, which is pinned to 0 when no admission sampling runs --
  // reusing it made every color report the whole sticky process peak as its
  // own growth, exactly in the large-design mode the per-color number exists
  // to explain.
  const uint64_t rss_entry = sampled_peak_rss;
  const auto trace_stage = [&](std::string_view stage) {
    sampled_peak_rss = std::max(sampled_peak_rss, cost::process_footprint_bytes());
    if (!opts_.verbose) {
      return;
    }
    std::print("[pass.abc] region '{}': stage {} at {:.0f} ms\n", rb.module_name, stage, since());
    std::fflush(stdout);
  };

  // Reporting metadata belongs to the freshly emitted mapped library, not to
  // the persistent cache row. Stamp it once on the graph input on every exit
  // path (including a cache hit and the native-wiring fast path), after
  // reuse_hit may have replaced the complete body. Do not duplicate the region
  // string on every mapped cell; physical flattening propagates the compact id
  // only into its transient scratch nodes for OpenTimer.
  bool resynthesized = incr_ == nullptr;
  const uint32_t region_id = next_region_id_++;
  struct Region_report_stamp {
    const livehd::partition::Region_body* rb;
    uint32_t region_id;
    const bool* resynthesized;
    int32_t owner;
    Region_fanout fanout{};
    ~Region_report_stamp() {
      auto input = rb->body->get_input_node();
      input.attr(livehd::attrs::synth_region).set(rb->module_name);
      if (fanout.requested) {
        auto attr = input.attr(attrs::synth_policy);
        auto policy = attr.has() ? synth_attr::read(attr.get()) : synth_attr::Policy{};
        policy["fanout.max"] = {std::to_string(fanout.requested), 3};
        policy["_fanout_origin"] = {synth_attr::quote(fanout.origin), 3};
        attr.set(synth_attr::write(policy));
      }
      input.attr(livehd::attrs::synth_region_id).set(region_id);
      input.attr(livehd::attrs::color).set(owner);
      if (rb->color > 0) {
        // One group for the whole region: its text is stored once, each node holds the id.
        gu::Color_group::Writer groups(rb->body);
        const auto group = groups.id(rb->module_name + ":color:" + std::to_string(rb->color));
        for (auto node : rb->body->body().nodes()) {
          if (!gu::is_builtin_node(node)) {
            groups.set(node, group);
          }
        }
        groups.flush();
      }
      if (*resynthesized) {
        input.attr(livehd::attrs::resynth).set({});
      } else {
        input.attr(livehd::attrs::resynth).del();
      }
    }
  } report_stamp{&rb, region_id, &resynthesized, rb.color > 0 || !rb.src ? rb.color : gu::color_of(rb.src->get_input_node())};

  // Per-region options are temporary (every helper below reads opts_) and are
  // restored on every exit path.
  const Driver_options saved_opts = opts_;
  struct Opts_restore {
    Driver_options* dst;
    const Driver_options* src;
    ~Opts_restore() { *dst = *src; }
  } opts_restore{&opts_, &saved_opts};
  // Structural input size belongs in every QoR row, including cache hits. It
  // makes recipe/runtime changes explainable without relying on module names:
  // mapped gates are only known after ABC and can move with the very recipe
  // being compared, while these two values describe the invariant input cone.
  const uint64_t input_nodes = rb.nodes.size();
  uint64_t input_ge = 0;
  uint64_t pred_aig = 0;
  for (const auto& node : rb.nodes) {
    input_ge += gu::synthesis_ge_weight(node);
    pred_aig = gu::sat_add(pred_aig, gu::predict_abc_size(node));
  }

  uint64_t register_bits = 0;
  for (const auto& node : rb.nodes) {
    if (!gu::is_type_flop(node)) {
      continue;
    }
    const int bits = gu::bits_of(node.create_driver_pin(0));
    register_bits += static_cast<uint64_t>(std::max(bits, 1)) * pipeline_depth(node);
  }

  // The backend's own command-string overrides of this region (region_opts
  // `flow`/`load`); a ware trial reuses the ones recorded with the region.
  Backend_overrides overrides = ware_trial_ ? trial_overrides_ : Backend_overrides{};
  if (!ware_trial_) {
    (void)apply_region_overrides(rb, overrides);
    if (opts_.configure_region) {
      opts_.configure_region(rb, opts_);
    }
  }
  report_stamp.fanout = opts_.region_fanout;
  if (!ware_trial_ && opts_.tune_store) {
    auto key = tune_key(rb, opts_, overrides.flow.value_or(""), overrides.load.value_or("") + "|pre=" + overrides.pre.value_or(""), opts_.tune_salt);
    auto* owner = coordinator_ ? coordinator_ : this;
    owner->tune_keys_[rb.module_name] = key;
    bool replay = false;
    if (opts_.tune_profile == "auto" && !key.empty()) {  // `on` explores afresh from the defaults; `off` ignores the store
      const auto stored = opts_.tune_store->find(key);
      if (!stored.empty()) {
        replay_tune(opts_, stored);
        replay = true;
      }
    }
    opts_.tune_store->applied(rb.module_name,
                              std::format("{{\"key\":{},\"options\":{},\"origin\":\"{}\",\"operations\":{}}}", synth_attr::quote(key), tune_options(opts_),
                                          replay ? "stored" : "source/default", applied_operations(rb.nodes, opts_, replay ? "stored" : "global")));
  }
  region_delay_targets_[rb.module_name] = ware_delay_target(opts_.delay);
  // The region's delay BUDGET: the target minus the register margin when the
  // region holds flops (mapped or native -- a native flop is mapped to the
  // same cell by whoever times the netlist, so its overhead is on the path
  // either way). Spelled into `{B}` before ANY flow string of this region is
  // resolved: the built-in tails' `dnsize`/`upsize` take it as `-D`, and the
  // recipe below therefore carries it verbatim. ABC's `-D` is an integer
  // (atoi), so the budget is floored to whole picoseconds and the ladder below
  // compares against the same value it sized to.
  float delay_target = 0.0f;
  {
    char* end = nullptr;
    const float t = std::strtof(opts_.delay.c_str(), &end);
    if (!opts_.delay.empty() && end != opts_.delay.c_str() && *end == '\0' && t > 0.0f) {
      delay_target = t;
    }
  }
  ensure_dff_cells();  // the auto margin needs the DFF pick (the backend starts lazily, below the cache lookup)
  const float budget = delay_target > 0.0f ? std::floor(region_budget(delay_target, register_bits > 0)) : -1.0f;

  Region_ctx ctx{rb, opts_};
  ctx.flow = overrides.flow;
  ctx.load = overrides.load;
  ctx.pre = overrides.pre;
  ctx.ware_trial = ware_trial_;
  ctx.timing_requested = timing_requested();
  ctx.input_ge = input_ge;
  ctx.budget = budget;
  ctx.margin_ps = reg_margin_ps(delay_target);
  ctx.launch_ps = dff_ ? std::min(ctx.margin_ps, dff_->clk_to_q_ps) : ctx.margin_ps;
  ctx.rss_entry = rss_entry;
  ctx.trace_stage = trace_stage;
  ctx.elapsed_ms = since;
  const auto plan = backend_->plan(ctx);
  if (opts_.io_feedback) {
    opts_.io_feedback->mapping(rb.module_name, {plan.resolved_flow, ctx.budget, plan.custom_flow});
  }
  if (opts_.verbose) {
    uint64_t input_bits = 0;
    uint64_t output_bits = 0;
    for (const auto& port : rb.inputs) {
      input_bits += static_cast<uint64_t>(std::max(port.bits, 1));
    }
    for (const auto& port : rb.outputs) {
      output_bits += static_cast<uint64_t>(std::max(port.bits, 1));
    }
    std::print("[pass.abc] mapping region '{}': {} nodes, {} GE, {} register bits\n", rb.module_name, input_nodes, input_ge, register_bits);
    std::print("[pass.abc] region '{}': {} input port(s)/{} bits, {} output port(s)/{} bits\n", rb.module_name, rb.inputs.size(), input_bits, rb.outputs.size(),
               output_bits);
    std::fflush(stdout);
  }

  // Incremental reuse, lgraph-compare edition: the PARTITIONER
  // rebuilt the region's pre-ABC logic into a throwaway lib (rb.pre_body, via the
  // SAME build_module construction the classic path uses -- a byte-stable
  // compare artifact, unlike a hand re-derivation which drifts). Structurally
  // compare it (plus the resolved recipe) against the cache, and on a match
  // REPLACE this region's body with the cached mapped netlist IN PLACE -- ABC
  // never starts. `recipe`/`pre_g` live to the store site below (a miss
  // snapshots them). Null when reuse-ineligible or flattening (uncacheable).
  // The effective per-region state mode is part of the cache recipe. The comb
  // and seq command strings can be identical, but their read-back semantics are
  // not: one carries flops through ABC and the other preserves native state.
  if (!ware_trial_) {
    // One ware list per run: a worker records into the coordinator (still under
    // graph_lock, so the appends stay serialized) with ITS region's options.
    (coordinator_ ? *coordinator_ : *this).remember_ware(rb, opts_, overrides);
  }
  // satopt's per-bit mux facts are already applied to rb.src as an LGraph
  // rewrite (optimize_muxes, before partitioning), so the region body itself
  // carries them: nothing fact-specific reaches the blaster or the cache key.
  // The backend's recipe for this region, and the hook's, verbatim in the
  // cache key.
  std::string recipe = opts_.backend_recipe.empty() ? plan.recipe : std::format("{}|backend={}", plan.recipe, opts_.backend_recipe);
  recipe += std::format("|inherited={}/{}/{}", opts_.inherited_adder ? static_cast<int>(*opts_.inherited_adder) : -1,
                        opts_.inherited_multiplier ? static_cast<int>(*opts_.inherited_multiplier) : -1,
                        opts_.inherited_barrel ? static_cast<int>(*opts_.inherited_barrel) : -1);
  if (opts_.sum_min_width) {
    recipe += std::format("|direct={}/{}/{}/{}/{}", opts_.auto_adder, static_cast<int>(opts_.adder), static_cast<int>(opts_.multiplier),
                          opts_.block_size, opts_.reverse_barrel);
  }
  recipe += std::format("|source={}/{}/{}/{}", opts_.source_adder, opts_.source_multiplier, opts_.source_barrel, opts_.source_block);
  // The clock tree is written after mapping and cached with the body.
  recipe += std::format("|clktree={}/{}", opts_.icg_fanout, opts_.input_clock_min && design_state_bits_ >= *opts_.input_clock_min ? 1 : 0);
  if (opts_.missing_icg_lef) {
    recipe += "|missing-icg-lef";
  }
  for (const auto& name : opts_.lef_clock_buffers) {
    recipe += std::format("|clkbuf={}:{}", name.size(), name);
  }
  absl::flat_hash_set<hhds::Pin_class> primary;
  // The root cap of each port whose net other regions read too (fanout_budget.hpp), 0 = the whole cap.
  std::vector<uint32_t> input_share, output_share;
  std::vector<bool> broadcast;
  bool shared_net = false;
  if (opts_.virtual_data) {
    recipe += std::format("|virtual_data={}", opts_.post_fanout);
  } else if (opts_.post_fanout >= 2) {
    recipe += std::format("|ftree={}{}", opts_.post_cap_only ? "cap" : "load", opts_.post_fanout);
    if (opts_.primary_input_trees) {
      recipe += std::format("|pitree={}", instantiated_.contains(rb.src->get_gid()) ? 0 : 1);
    }
    primary = primary_fanout_pins(rb, derived_ports_, opts_.primary_input_trees ? &instantiated_ : nullptr, incr_ && rb.pre_body ? &recipe : nullptr,
                                  opts_.cache_numeric_ports);
    const auto share_of = [&](const hhds::Pin_class& driver) -> Fanout_share {
      if (driver.is_invalid() || driver.is_const() || primary.contains(driver)) {
        return {};  // a primary input keeps the whole cap: each region is one load of its virtual tree
      }
      auto share = (coordinator_ ? *coordinator_ : *this).fanout_shares_.of(rb.src, driver, instances_);
      share.cap = fanout_water_level(share.asks, opts_.post_fanout);
      return share;
    };
    std::string shares, used;  // all of them for the trace, and the ones that shape a tree here for the cache key
    input_share.resize(rb.inputs.size(), 0);
    broadcast.resize(rb.inputs.size());
    for (size_t i = 0; i < rb.inputs.size(); ++i) {
      const auto share = share_of(rb.inputs[i].src_driver);
      // One receiving color presents one load. Broadcast inputs keep normal cells:
      // only the integrated driver can distribute the actual mapped pin loads.
      broadcast[i] = share.receivers > 1;
      input_share[i] = share.receivers == 1 ? 1 : share.cap;
      if (broadcast[i]) {
        recipe += std::format("|broadcast={}", i);
      }
      if (input_share[i] != 0) {
        const auto text = std::format("i{}:{},", i, input_share[i]);
        shares += text;
        used += broadcast[i] ? "" : text;  // an edit of another reader moves a share that no tree here looks at
      }
    }
    output_share.resize(rb.outputs.size(), 0);
    for (size_t o = 0; o < rb.outputs.size(); ++o) {
      const auto share = share_of(rb.outputs[o].src_driver);
      // Reserve one root slot for the boundary in addition to local loads.
      output_share[o] = share.receivers ? opts_.post_fanout - 1 : share.cap;
      if (output_share[o] != 0) {
        const auto text = std::format("o{}:{},", o, output_share[o]);
        shares += text;
        used += text;
      }
    }
    if (!used.empty()) {
      recipe += "|fshare=" + used;
    }
    if (!shares.empty()) {
      shared_net = true;
      if (diag::enabled("synth.fanout", "fanout-share")) {
        diag::info("synth.fanout", "fanout-share", "progress")
            .msg("region '{}': ports whose net other regions read too keep this share of max_fanout {} (i=input, o=output): {}", rb.module_name,
                 opts_.post_fanout, shares)
            .emit();
      }
    }
  }
  if (opts_.derived_clock) {
    recipe += "|dclk=1";
  }
  std::vector<bool> gated_inputs;
  for (size_t i = 0; i < rb.inputs.size(); ++i) {
    const auto& port = rb.inputs[i];
    if (port.src_driver.is_invalid() || port.src_driver.is_const()) {
      continue;
    }
    const bool input = gu::is_graph_input_pin(port.src_driver);
    ctx.crossing_inputs |= !input;
    const auto key = [&] { return std::pair{rb.src->get_gid(), std::string{port.src_driver.get_pin_name()}}; };
    if (input && derived_ports_.contains(key())) {
      recipe += opts_.cache_numeric_ports && rb.pre_body ? std::format("|derived-id={}", rb.pre_body->get_input_pin(port.name).get_port_id())
                                                         : "|derived=" + port.name;
    }
    if (opts_.icg_fanout && !icg_ladder_.empty() && (input ? gated_ports_.contains(key()) : latched_clock_source(port.src_driver))) {
      if (gated_inputs.empty()) {
        gated_inputs.resize(rb.inputs.size());
      }
      gated_inputs[i] = true;
      recipe += opts_.cache_numeric_ports && rb.pre_body ? std::format("|gated-id={}", rb.pre_body->get_input_pin(port.name).get_port_id())
                                                         : "|gated=" + port.name;
    }
  }
  if (opts_.virtual_data && ctx.crossing_inputs) {
    recipe += "|crossing-inputs";
  }
  std::vector<std::string> local_hints;
  for (const auto& node : rb.nodes) {
    if (auto a = node.attr(attrs::synth_policy); a.has()) {
      local_hints.emplace_back(a.get());
    }
  }
  std::sort(local_hints.begin(), local_hints.end());
  for (const auto& hint : local_hints) {
    recipe += "|source=" + hint;
  }
  hhds::Graph* pre_g = (incr_ != nullptr && rb.reuse_eligible) ? rb.pre_body : nullptr;
  // EXPERIMENTAL (LHD_ABC_INCR_COMPARE_ONLY): exercise compare/store with NO ABC -- a
  // fast diagnostic for why a region misses on a comment edit.
  if (incr_ != nullptr && livehd::debug::env<"LHD_ABC_INCR_COMPARE_ONLY">() != nullptr) {
    bool hit = false;
    if (pre_g != nullptr) {
      hit = incr_->lookup_compare(rb, pre_g, recipe, opts_.cache_numeric_ports).hit;
      incr_->store_pre(rb, *rb.pre_lib, rb.pre_name, recipe);
    }
    std::print("COMPARE {} {}\n", rb.module_name, !rb.reuse_eligible ? "INELIGIBLE" : (pre_g == nullptr ? "REBUILD-FAIL" : (hit ? "HIT" : "MISS")));
    Region_qor q;
    q.module = rb.module_name;
    q.color = rb.color;
    q.input_nodes = input_nodes;
    q.input_ge = input_ge;
    q.pred_aig = pred_aig;
    q.cache = hit ? "hit" : "miss";
    q.resynth = !hit;
    qor_.push_back(std::move(q));
    report_completion(qor_.back());
    return;
  }
  const auto offers = offered_forms(opts_);
  std::optional<Form_search> known;  // set: the region keeps the form of that search
  if (incr_ != nullptr && rb.reuse_eligible) {
    if (const auto* last = offers.empty() ? nullptr : incr_->last_search(rb.module_name, offers); last && about(last->size, pred_aig)) {
      known = *last;
    }
    if (pre_g != nullptr && !opts_.force_remap) {
      auto res = incr_->lookup_compare(rb, pre_g, recipe, opts_.cache_numeric_ports);
      std::shared_ptr<const void> evidence;
      if (res.hit && opts_.evidence_open) {
        auto& opened = (coordinator_ ? *coordinator_ : *this).opened_;
        if (const auto at = opened.find(rb.module_name); at != opened.end() && res.row->module == rb.module_name && at->second.hash == res.row->evidence_hash) {
          evidence = std::move(at->second.evidence);
          opened.erase(at);
        } else if (const auto bytes = incr_->read_evidence(*res.row)) {
          evidence = opts_.evidence_open(*bytes);
        }
        res.hit = evidence != nullptr;
      }
      const bool incr_dbg = livehd::debug::env<"LHD_ABC_INCR_DEBUG">() != nullptr;
      if (incr_dbg && res.row != nullptr && !res.hit) {
        std::print("[abc-incr] MISS {} -- its evidence is missing or damaged\n", rb.module_name);
      }
      const bool reused = res.hit && incr_->reuse_hit(rb, res, outlib_);
      if (incr_dbg && res.hit && !reused) {
        std::print("[abc-incr] MISS {} -- reuse_hit refused the cached body\n", rb.module_name);
      }
      if (reused) {
        if (opts_.evidence_replay && evidence) {
          opts_.evidence_replay(rb.module_name, std::move(evidence));
        }
        Region_qor q;
        q.module = rb.module_name;
        q.color = rb.color;
        q.input_nodes = input_nodes;
        q.input_ge = input_ge;
        q.pred_aig = pred_aig;
        q.gates = res.row->gates;
        q.area = res.row->area;
        q.delay = res.row->delay;
        q.delay_ps = res.row->delay_ps;
        q.logic_depth = res.row->logic_depth;
        q.crit_src = res.row->crit_src;
        q.crit_output = res.crit_output;
        q.structure = res.row->structure;
        q.cover = res.row->cover;
        q.div_blackbox = res.row->div_blackbox;
        q.cache = "hit";
        q.resynth = false;
        q.ms = since();
        if (opts_.io_feedback && q.delay_ps && q.delay > ctx.budget && ctx.budget > 0 && !q.div_blackbox) {
          opts_.io_feedback->failed_target(rb.module_name, mapped_identity(*rb.body), ctx.budget);
        }
        qor_.push_back(std::move(q));
        report_completion(qor_.back());
        return;
      }
    }
    if (pre_g == nullptr && livehd::debug::env<"LHD_ABC_INCR_DEBUG">() != nullptr) {
      std::print("[abc-incr] MISS {} -- no pre-abc body\n", rb.module_name);
    }
    incr_->note_miss();
  } else if (incr_ != nullptr && livehd::debug::env<"LHD_ABC_INCR_DEBUG">() != nullptr) {
    std::print("[abc-incr] MISS {} -- reuse-ineligible region\n", rb.module_name);
  }

  resynthesized = true;
  if (opts_.io_feedback) {
    opts_.io_feedback->invalidate(rb.module_name);
  }

  // Do not pay the backend's start (an ABC session parses the Liberty) for an
  // all-hit rebuild. The cache salt has already folded the Liberty content and
  // run-level mapping modes, while the exact pre-body comparison authorized
  // the reused result. Only a real miss needs the backend session.
  // Session initialization touches only this lane's backend: let it overlap
  // too; large timing libraries dominate small colors.
  if (coordinator_) {
    graph_lock.unlock();
  }
  auto started = Region_backend::Start::failed;
  try {
    started = backend_->start(ctx);
  } catch (...) {
    if (!graph_lock.owns_lock()) {
      graph_lock.lock();
    }
    throw;
  }
  if (!graph_lock.owns_lock()) {
    graph_lock.lock();
  }
  if (started == Region_backend::Start::failed) {
    return;  // diagnostic already emitted
  }
  if (started == Region_backend::Start::started) {
    report_register_cell();
  }

  if (rewrite_single_shift(rb)) {
    Region_qor q;
    q.module = rb.module_name;
    q.color = rb.color;
    q.input_nodes = input_nodes;
    q.input_ge = input_ge;
    q.pred_aig = pred_aig;
    q.gates = 0;
    q.area = 0;
    q.delay = 0;
    q.cache = "miss";
    q.resynth = true;
    q.ms = since();
    qor_.push_back(std::move(q));
    // The rewritten wiring is a pure function of the region: cache it like a mapped body. Without
    // this the region re-ran, and counted as a miss, on every otherwise fully warm run.
    if (incr_ != nullptr && pre_g != nullptr) {
      incr_->store(rb, *rb.pre_lib, rb.pre_name, qor_.back(), recipe, outlib_);
    }
    report_completion(qor_.back());
    return;
  }

  // The region's logic, translated onto a backend-neutral RAW Lnet.
  Blast_options blast_options;
  blast_options.capture_state = opts_.capture_state;
  blast_options.source_adder = opts_.source_adder;
  blast_options.source_multiplier = opts_.source_multiplier;
  blast_options.source_barrel = opts_.source_barrel;
  blast_options.source_block = opts_.source_block;
  blast_options.inherited_adder = opts_.inherited_adder;
  blast_options.inherited_multiplier = opts_.inherited_multiplier;
  blast_options.inherited_barrel = opts_.inherited_barrel;
  blast_options.adder = opts_.adder;
  if (opts_.auto_adder && opts_.sum_min_width) {
    automatic_carries(blast_options, *opts_.sum_min_width);
  }
  blast_options.block_size = opts_.block_size;
  blast_options.multiplier = opts_.multiplier;
  blast_options.auto_product_test = opts_.sum_min_width && opts_.auto_multiplier && opts_.auto_adder;
  blast_options.reverse_barrel = opts_.reverse_barrel;
  if (known && opts_.spare_outputs.empty()) {
    opts_.settled_form = known->form;
  }
  if (opts_.settled_form) {
    const auto form = opts_.form = *opts_.settled_form;
    opts_.word_seed = (form & Region_form::word) != 0;
    opts_.clean_seed = (form & Region_form::clean) != 0;
    opts_.split_late = (form & Region_form::split_late) != 0;
    blast_options.reverse_barrel ^= (form & Region_form::reverse_barrel) != 0;
    blast_options.decoded_muxes = (form & Region_form::decoded) != 0;
    if ((form & (Region_form::prefix | Region_form::sklansky | Region_form::ripple)) != 0) {
      const auto kind = (form & Region_form::prefix) != 0   ? arith::Adder_kind::prefix
                        : (form & Region_form::ripple) != 0 ? arith::Adder_kind::rca
                                                            : arith::Adder_kind::sklansky;
      blast_options.sum_adder = blast_options.comparator_adder = blast_options.multiplier_adder = kind;
    }
  }
  blast_options.map_register = opts_.map_register;
  // A QN-only DFF cell under a flow that keeps every latch: the latch carries
  // ~next_state and the mapper folds the inversion into its phase assignment
  // (Seq_flop::d_inverted).
  blast_options.qn_encode = dff_.has_value() && dff_->q_inverted && plan.preserves_latches;
  // Asynchronous-reset registers cross as latches only under a flow that keeps
  // every latch as crossed: the read-back attributes each cell's reset pin to
  // its source register by latch position (Seq_flop::async_reset).
  for (int v = 0; v < 2; ++v) {
    blast_options.areset_cell[v] = dff_.has_value() && plan.preserves_latches && !areset_ladder_[v].empty()
                                       ? static_cast<int8_t>(areset_ladder_[v].front().q_inverted ? 1 : 0)
                                       : static_cast<int8_t>(-1);
    blast_options.areset_low[v] = !areset_ladder_[v].empty() && areset_ladder_[v].front().reset_low(v != 0);
  }
  blast_options.areset_flow_ok = plan.preserves_latches;
  // Registers on a latch+AND clock gate cross as latches clocked by an
  // integrated clock-gate cell -- under a latch-preserving flow, for the same
  // per-latch attribution reason as the async cells.
  blast_options.icg = dff_.has_value() && plan.preserves_latches && !icg_ladder_.empty();
  blast_options.icg_flow_ok = plan.preserves_latches;
  blast_options.missing_icg_lef = opts_.missing_icg_lef;
  // synth.clock.derived: a register on any other derived clock maps to a DFF cell too (needs a DFF cell
  // and the same latch-preserving flow as the ICG/async cells).
  blast_options.derived_clock = opts_.derived_clock && dff_.has_value() && plan.preserves_latches;
  // Level-sensitive latches never cross ABC (they stay boundaries), so any
  // flow may map them onto the Liberty's latch cells.
  for (int low = 0; low < 2; ++low) {
    for (int kind = 0; kind < 3; ++kind) {
      const auto& l = latch_ladder_[low][kind];
      blast_options.latch_cell[low][kind] = l.empty() ? static_cast<int8_t>(-1) : static_cast<int8_t>(l.front().q_inverted ? 1 : 0);
      blast_options.latch_reset_low[low][kind] = !l.empty() && kind != 0 && l.front().reset_low(kind == 2);
    }
  }
  blast_options.verbose = opts_.verbose;
  Blast_hooks hooks;
  hooks.stage = trace_stage;
  hooks.elapsed_ms = since;
  hooks.over_budget = [&](uint64_t rss_before, size_t blasted, size_t total, size_t net_nodes) {
    // The Lnet is small; the backend network built from it is what costs
    // memory, so count it as already allocated (measured 250-300 bytes per
    // node or output for an ABC netlist: a node, a net, their fanin/fanout
    // arrays and id slots).
    constexpr uint64_t kBytesPerNetNode = 288;
    return over_budget(rb.module_name, rss_before, blasted, total, net_nodes * kBytesPerNetNode);
  };
  hooks.rewrite_rems = [&] {
    auto& rewritten = coordinator_ ? coordinator_->rems_rewritten_graphs_ : rems_rewritten_graphs_;
    if (rewritten.insert(rb.src).second) {
      rewrite_trivial_rems(rb.src);
    }
  };
  auto blast = blast_region(rb, blast_options, hooks);
  if (blast.status != Region_blast::Status::blasted) {
    return;  // refused (diagnosed) or over budget: work() raises refusal_ after stop()
  }
  if (const auto* dir = livehd::debug::env<"LHD_SYNTH_LOGIC_DIR">(); dir != nullptr) {
    save_logic(dir, rb.module_name, blast.lnet);  // the graph lock is held: one lane at a time
  }

  // Only the backend's private objects are touched while the graph lock is
  // paused. HHDS graph reads, mutation, cache operations and result
  // publication stay under graph_lock.
  struct Graph_pause {
    std::unique_lock<std::mutex>& lock;
    Region_driver* owner;
    bool paused = false;
    void pause() {
      if (owner && !paused) {
        const auto active = owner->active_backend_.fetch_add(1) + 1;
        owner->parallel_stats_.peak_abc = std::max(owner->parallel_stats_.peak_abc, active);
        paused = true;
        lock.unlock();
      }
    }
    void resume() {
      if (paused) {
        owner->active_backend_.fetch_sub(1);
        lock.lock();
        paused = false;
      }
    }
    ~Graph_pause() { resume(); }
  } graph_pause{graph_lock, coordinator_};
  ctx.fits = [&](uint64_t rss_before, size_t done, size_t total) { return !over_budget(rb.module_name, rss_before, done, total); };
  ctx.admission = [&](std::string_view stage) {
    if (opts_.admission && !opts_.admission(stage)) {
      refusal_ = std::format("region '{}': caller refused mapping at {}", rb.module_name, stage);
      return false;
    }
    return !over_budget(rb.module_name, blast.rss_before, blast.blast_total, blast.blast_total);
  };
  ctx.refuse_memory = [&](std::string why) { refusal_ = std::format("region '{}': {}", rb.module_name, why); };
  ctx.pause_graph = [&] { graph_pause.pause(); };
  ctx.resume_graph = [&] { graph_pause.resume(); };
  ctx.critical_output = [&](size_t po, Region_qor& q) { qor_src_of_output(rb, po, q); };

  Region_qor q;
  q.module = rb.module_name;
  q.color = rb.color;
  q.input_nodes = input_nodes;
  q.input_ge = input_ge;
  q.pred_aig = pred_aig;
  for (const auto& bb : blast.bboxes) {
    if (bb.op == Ntype_op::Div || bb.op == Ntype_op::Rem) {
      // Div/Rem are bit-blasted; only one caught in a comb-cycle remainder
      // stays native (unmapped), so the region score is partial.
      ++q.div_blackbox;
    }
  }
  const auto identity = q;
  auto cells = backend_->map(ctx, blast, q);
  graph_pause.resume();
  if (!cells) {
    return;  // refused (recorded; work() raises it after stop()) or failed (diagnosed)
  }
  // The other forms of a region, one knob after the other from the best so far: the small ones when it has time left, then
  // those that may be better in both. All of them see the same arrivals and required times, so they compare here and only the
  // best one costs a timing of the design.
  opts_.limits = std::exchange(q.limits, {});
  const bool settled = opts_.settled_form.has_value(), may_wait = !opts_.limits.empty(), priced = opts_.form_price > 0;
  const bool time_left = may_wait || (!settled && (priced ? q.miss <= 0 : ctx.budget > 0 && q.delay <= ctx.budget));
  const bool try_word = q.word_saved > 0;
  bool too_slow = false;  // a smaller form
  bool later = false;     // the best one is mapped with later required times
  uint32_t best_form = opts_.form;
  if (time_left || (!settled && (try_word || opts_.rewritten_forms || priced))) {
    const auto cost = [&](const Region_qor& r) {
      if (priced && !may_wait) {
        return r.area + double{opts_.form_price} * (r.miss + r.mean_miss);
      }
      // No price yet. A form that misses the budget of the region pays for its delay as the flow does elsewhere.
      const double allowed = std::max(ctx.budget, 1e-6F), over = may_wait ? 1 + r.miss / allowed : std::max(1.0, r.delay / allowed);
      return r.area * over * over;
    };
    auto best_blast = blast_options;
    bool best_clean = opts_.clean_seed, best_split = opts_.split_late;
    std::string form = "base";
    const auto with = [&](uint32_t knob) {
      constexpr auto carries = Region_form::prefix | Region_form::sklansky | Region_form::ripple;
      constexpr auto seeds = Region_form::compact | Region_form::clean;
      const auto replaced = (knob & carries) != 0 ? carries : (knob & seeds) != 0 ? seeds : 0;
      return knob == Region_form::reverse_barrel ? best_form ^ knob : (best_form & ~replaced) | knob;
    };
    const auto attempt_form = [&](std::string_view name, uint32_t next_form, const Blast_options& next, bool clean, bool split) {
      if (!cells) {
        return;
      }
      const bool same_logic = &next == &best_blast;
      std::optional<Region_blast> other;
      if (!same_logic) {
        other.emplace(blast_region(rb, next, hooks));
        if (other->status != Region_blast::Status::blasted) {
          return;
        }
      }
      auto& logic = other ? *other : blast;
      opts_.clean_seed = clean;
      opts_.split_late = split;
      opts_.form = next_form;
      opts_.known_structure = next_form != best_form ? q.structure : std::string{};
      auto trial = identity;
      auto mapped = backend_->map(ctx, logic, trial);
      graph_pause.resume();
      const bool better = mapped && cost(trial) < cost(q) * (1 - 1e-6);
      if (mapped && livehd::diag::stat_enabled("pass.tmap", "region-forms")) {  // else it is the same logic as before
        livehd::diag::stat("pass.tmap", "region-forms", "progress")
            .msg("region {} {} area {:.3f} miss {:.2f}/{:.2f} against {} area {:.3f} miss {:.2f}/{:.2f}: {}", rb.module_name, name, trial.area, trial.miss,
                 trial.mean_miss, form, q.area, q.miss, q.mean_miss, better ? "kept" : "dropped")
            .emit();
      }
      if (!better) {
        too_slow |= mapped && trial.area < 0.998 * q.area;
        opts_.clean_seed = best_clean;
        opts_.split_late = best_split;
        return;
      }
      cells = std::move(mapped);
      q = std::move(trial);
      if (other) {
        blast = std::move(*other);
        best_blast = next;
      }
      best_clean = clean;
      best_form = next_form;
      best_split = split;
      form = name;
      later = may_wait;
    };
    const auto attempt = [&](std::string_view name, uint32_t knob, const Blast_options& next, bool clean, bool split) {
      attempt_form(name, with(knob), next, clean, split);
    };
    const auto carry = [&](std::string_view name, uint32_t knob, arith::Adder_kind kind) {
      auto next = best_blast;
      next.sum_adder = next.comparator_adder = next.multiplier_adder = kind;
      attempt(name, knob, next, best_clean, best_split);
    };
    const auto reverse = [&] {
      auto next = best_blast;
      next.reverse_barrel = !next.reverse_barrel;
      attempt("reverse", Region_form::reverse_barrel, next, best_clean, best_split);
    };
    if (known && may_wait) {
      if (known->later) {
        auto next = best_blast;
        const auto other = known->form ^ best_form;
        if ((other & Region_form::ripple) != 0) {
          next.sum_adder = next.comparator_adder = next.multiplier_adder = arith::Adder_kind::rca;
        }
        next.reverse_barrel ^= (other & Region_form::reverse_barrel) != 0;
        const bool same = (other & (Region_form::ripple | Region_form::reverse_barrel)) == 0;
        attempt_form("known", known->form, same ? best_blast : next, best_clean && (other & Region_form::compact) == 0, best_split);
      }
    } else if (time_left) {
      if (may_wait) {
        attempt("slower", 0, best_blast, best_clean, best_split);
      }
      if (opts_.ripple_form && (best_form & Region_form::ripple) == 0) {
        carry("ripple", Region_form::ripple, arith::Adder_kind::rca);
      }
      if (opts_.reverse_form) {
        reverse();
      }
      if (opts_.compact_form && (best_form & Region_form::compact) == 0) {
        attempt("compact", Region_form::compact, best_blast, false, best_split);
      }
    }
    if (!settled) {
      if (blast.word_select) {
        auto next = best_blast;
        next.decoded_muxes = true;
        attempt("decoded", Region_form::decoded, next, best_clean, best_split);
      }
      if (try_word) {
        opts_.word_seed = true;
        attempt("word", Region_form::word, best_blast, best_clean, best_split);
        opts_.word_seed = form == "word";
      }
      // Most of the others buy delay with area, which pays only while an output is late.
      const auto late = [&] { return priced && (q.miss > 0 || q.mean_miss > 0); };
      if (opts_.rewritten_forms) {
        attempt("ands", Region_form::ands, best_blast, best_clean, best_split);
        if (late()) {
          attempt("shallow", Region_form::shallow, best_blast, best_clean, best_split);
        }
      }
      if (opts_.clean_form && (time_left || late())) {
        attempt("clean", Region_form::clean, best_blast, true, best_split);
      }
      if (opts_.adder_forms && late()) {
        carry("prefix", Region_form::prefix, arith::Adder_kind::prefix);
        carry("sklansky", Region_form::sklansky, arith::Adder_kind::sklansky);
      }
      if (opts_.barrel_forms && !(time_left && opts_.reverse_form)) {
        reverse();
      }
      if (late() && std::ranges::any_of(opts_.late_inputs, [](const auto& in) { return in.second != 0; })) {
        attempt("split_late", Region_form::split_late, best_blast, best_clean, true);
      }
    }
  }
  q.tight = known ? known->tight : too_slow || may_wait || priced || ctx.budget <= 0 || q.delay > 0.9F * ctx.budget;
  if (known) {
    q.search = std::move(*known);
  } else if (!offers.empty()) {
    q.search = {offers, best_form, later, q.tight, pred_aig};
  }
  if (q.publish) {
    std::exchange(q.publish, {})(q);
  }
  {
    // A register ends a combinational path: what one drives or reads is no part of a loop.
    const auto state = [&](size_t box) { return blast.bboxes[box].op == Ntype_op::Flop; };
    std::vector<uint8_t> after_state(blast.all_pi_order.size()), into_state(cells->outputs.size());
    for (size_t i = 0; i < blast.all_pi_order.size(); ++i) {
      const auto origin = blast.all_pi_order[i];
      after_state[i] = origin.kind == Pi_kind::bbox_output && state(static_cast<size_t>(std::get<0>(blast.bbox_pi[origin.index])));
    }
    for (size_t k = 0; k < blast.bbox_po.size() && blast.po_order.size() + k < into_state.size(); ++k) {
      into_state[blast.po_order.size() + k] = std::ranges::all_of(blast.bbox_po[k], [&](const auto& to) { return state(static_cast<size_t>(to.bx)); });
    }
    const auto support = restore_input_support(blast.lnet, backend_->cells(), *cells, Cell_indices::keep, after_state, into_state);
    q.gates += static_cast<int>(support.added) - static_cast<int>(support.removed);
    q.area += support.area;
    if (support.outputs != 0 && livehd::diag::stat_enabled("pass.synth", "input-support")) {
      livehd::diag::stat("pass.synth", "input-support", "progress")
          .msg(
              "region {}: {} of {} outputs had a path from an input that their logic does not read ({} pairs): {} cells added, {} removed, area {:+.3f} of "
              "{:.3f}, {} left",
              rb.module_name, support.outputs, cells->outputs.size(), support.pairs, support.added, support.removed, support.area, q.area, support.unrepaired)
          .emit();
    }
  }
  if (!opts_.virtual_data && opts_.post_fanout >= 2) {
    std::vector<uint8_t> exempt(cells->sources.size());
    for (size_t i = 0; i < cells->sources.size() && i < blast.all_pi_order.size(); ++i) {
      const auto origin = blast.all_pi_order[i];
      if (origin.kind == Pi_kind::region_input) {
        const auto port = blast.pi_order[origin.index].first;
        exempt[i] = broadcast[port] || primary.contains(rb.inputs[port].src_driver);
      } else if (origin.kind == Pi_kind::bbox_output) {
        const auto [box, output, bit] = blast.bbox_pi[origin.index];
        exempt[i] = primary.contains(blast.bboxes[box].outs[output].src_pin);
      }
    }
    // A net other regions read too: its root here takes only this region's share of the cap.
    std::vector<uint32_t> root_caps;
    if (shared_net) {
      root_caps.assign(cells->signals.size(), 0);
      const auto lower = [&](uint32_t signal, uint32_t cap) {
        if (cap != 0 && signal != Cell_netlist::kNone && signal < root_caps.size()) {
          root_caps[signal] = root_caps[signal] == 0 ? cap : std::min(root_caps[signal], cap);
        }
      };
      for (size_t i = 0; i < cells->sources.size() && i < blast.all_pi_order.size(); ++i) {
        if (const auto origin = blast.all_pi_order[i]; origin.kind == Pi_kind::region_input) {
          lower(cells->sources[i], input_share[blast.pi_order[origin.index].first]);
        }
      }
      for (size_t k = 0; k < cells->outputs.size() && k < blast.po_order.size(); ++k) {
        lower(cells->outputs[k], output_share[blast.po_order[k].first]);
      }
    }
    auto context = opts_.trees;
    backend_->boundary_times(context);
    if (dff_) {
      context.register_slope = backend_->register_slope(*dff_);
      context.register_area = dff_->area;
    }
    realize_fanout_trees(*cells, backend_->cells(), opts_.post_fanout, exempt, opts_.post_cap_only, root_caps, context);
  }
  qor_.push_back(std::move(q));

  // --- read back: the mapped cells -> the region body ---
  Region_writer::Counts counts{qor_.back().gates, qor_.back().area, qor_.back().bypassed};
  Region_writer::Registers registers{opts_.map_register,
                                     &dff_,
                                     &dff_ladder_,
                                     &areset_ladder_[0],
                                     &areset_ladder_[1],
                                     &icg_ladder_,
                                     &latch_ladder_,
                                     opts_.icg_fanout,
                                     opts_.input_clock_min && design_state_bits_ >= *opts_.input_clock_min};
  registers.gated_inputs = std::move(gated_inputs);
  registers.drop_init = opts_.drop_init;
  registers.startup = &startup_;
  registers.port_bypass = opts_.port_bypass;
  writer_.set_outlib(outlib_);
  writer_.set_flat(flat_);
  if (!writer_.write(rb, blast, *cells, backend_->cells(), registers, counts, trace_stage)) {
    return;
  }
  qor_.back().gates = counts.gates;
  qor_.back().area = counts.area;
  qor_.back().bypassed = counts.bypassed;
  if (opts_.io_feedback && qor_.back().delay_ps && qor_.back().delay > ctx.budget && ctx.budget > 0 && !qor_.back().div_blackbox) {
    opts_.io_feedback->failed_target(rb.module_name, mapped_identity(*rb.body), ctx.budget);
  }

  // rb.body now holds the complete mapped netlist: snapshot it (and the pre-abc
  // body built above) into the cache so the next run's identical region is a
  // whole-module copy, not an ABC run. A region whose pre-body could not be
  // rebuilt (pre_g == nullptr) is uncacheable and simply re-maps next time.
  if (incr_ != nullptr && pre_g != nullptr) {
    incr_->store(rb, *rb.pre_lib, rb.pre_name, qor_.back(), recipe, outlib_);
  }
  qor_.back().cache = "miss";
  qor_.back().ms = since();
  const uint64_t process_peak = cost::process_peak_rss_bytes();
  qor_.back().peak_rss_kb = process_peak >> 10;
  // A process HWM is sticky across colors. Charge this color the new HWM only
  // when it advanced; otherwise use the largest live-RSS stage sample. This
  // avoids attributing an early large color's retained HWM to every later tiny
  // color while still capturing peaks at the end of ABC's blocking flow.
  const uint64_t color_peak = process_peak > process_peak_before ? process_peak : sampled_peak_rss;
  qor_.back().color_peak_rss_kb = coordinator_ == nullptr && color_peak > rss_entry ? (color_peak - rss_entry) >> 10 : 0;
  backend_->end_region();  // release the region's workspace, keep the session
  // Publish the completed color before allocator housekeeping: a pressure scan
  // can itself take time, and the heartbeat should identify the finished work
  // immediately rather than making that pause look like part of ABC mapping.
  report_completion(qor_.back());
#if defined(__GLIBC__)
  // Hundreds of ROB colors showed the glibc heap RSS growing monotonically
  // even though the ABC networks above were deleted. Return completely free
  // heap pages at the color boundary so the next color's 16-GiB admission
  // check measures live state, not reusable pages retained by malloc arenas.
  // QoR's peak sample is intentionally taken before this trim.
  //
  // Rate-limited like the Darwin path below: malloc_trim(0) walks the WHOLE
  // heap, so trimming after every color costs colors x heap. A design that
  // mapped thousands of colors under a ~9 GB live heap spent hours in madvise.
  // Trim every 64 colors, or whenever the process is near its memory ceiling.
  {
    constexpr uint64_t kTrimInterval = 64;
    const uint64_t ceiling = cost::configured_budget_bytes();
    const bool due = !pressure_relief_done_ || completed_regions_ - last_pressure_relief_region_ >= kTrimInterval;
    const bool tight = ceiling != 0 && cost::process_footprint_bytes() > ceiling - ceiling / 4;
    if (due || tight) {
      (void)malloc_trim(0);
      last_pressure_relief_region_ = completed_regions_;
      pressure_relief_done_ = true;
    }
  }
#elif defined(__APPLE__)
  // Darwin's allocator has the same retained-page behavior, exposed more
  // directly by TASK_VM_INFO.phys_footprint. Do not scan every malloc zone
  // after each tiny color: thousands of needless maximal-relief calls fragment
  // Darwin's allocator address space and can make a later allocation fail even
  // while the physical footprint is safe. Once the process is genuinely under
  // pressure, periodically ask all zones to return a bounded amount of
  // reclaimable pages. The mapped HHDS body remains live and is untouched.
  // QoR's peak sample is intentionally taken first.
  //
  // Backend has more than 3,000 colors. Once it crossed the pressure threshold,
  // calling maximal all-zone relief after every color performed more than 2,000
  // complete zone scans and eventually made a later allocation fail while
  // physical footprint was still about 10 GiB below the process ceiling. Even
  // rate-limited maximal all-zone scans reproduced the failure at a different
  // color. The Darwin API documents a nonzero goal as best-effort bounded
  // release, so combine a 2-GiB goal with one all-zone scan per 64 completed
  // colors. A default-zone-only scan still let Backend's other zones cross the
  // physical ceiling at color 3,240. The nonzero goal bounds virtual-address
  // churn, and host_mem's Darwin VA allowance leaves room for the holes, while
  // retaining ample physical headroom between scans.
  const uint64_t pressure_ceiling = cost::configured_budget_bytes();
  constexpr uint64_t kPressureReliefInterval = 64;
  constexpr size_t kPressureReliefGoal = size_t{2} << 30;
  const bool relief_due = !pressure_relief_done_ || completed_regions_ - last_pressure_relief_region_ >= kPressureReliefInterval;
  if (pressure_ceiling != 0 && relief_due && cost::process_footprint_bytes() > pressure_ceiling - pressure_ceiling / 4) {
    (void)malloc_zone_pressure_relief(nullptr, kPressureReliefGoal);
    last_pressure_relief_region_ = completed_regions_;
    pressure_relief_done_ = true;
  }
#endif
}

void Region_driver::report_completion(const Region_qor& q) {
  if (coordinator_) {
    // The run-level heartbeat is the coordinator's, but the Darwin pressure-scan
    // rate limiter in map_region reads THIS driver's counter -- leaving it at 0
    // pinned `relief_due` false after the worker's very first color.
    ++completed_regions_;
    coordinator_->report_completion(q);
    return;
  }

  ++completed_regions_;
  const std::string_view cache = q.cache == nullptr || q.cache[0] == '\0' ? "none" : q.cache;
  std::string line = std::format("PROGRESS pass.abc completed={} region='{}' color={} resynth={} cache={} ge={} gates={} ms={:.1f}", completed_regions_,
                                 q.module, q.color, q.resynth ? 1 : 0, cache, q.input_ge, q.gates, q.ms);
  std::print("{}\n", line);  // captured in the pass's complete internal step log
  std::fflush(stdout);
  // The live heartbeat on stderr is a `-d pass.abc` log; the step log above always has every region.
  if (livehd::diag::enabled("pass.abc")) {
    livehd::diag::sink().progress("pass.abc", line,
                                  {
                                      {"completed", std::to_string(completed_regions_)},
                                      {"region", q.module},
                                      {"color", std::to_string(q.color)},
                                      {"resynth", q.resynth ? "1" : "0"},
                                      {"cache", std::string{cache}},
                                      {"input_nodes", std::to_string(q.input_nodes)},
                                      {"input_ge", std::to_string(q.input_ge)},
                                      {"gates", std::to_string(q.gates)},
                                      {"bypassed", std::to_string(q.bypassed)},
                                      {"area", std::format("{:.2f}", q.area)},
                                      {"delay", std::format("{:.2f}", q.delay)},
                                      {"ms", std::format("{:.1f}", q.ms)},
                                      {"color_peak_rss_kb", std::to_string(q.color_peak_rss_kb)},
                                      {"process_peak_rss_kb", std::to_string(q.peak_rss_kb)},
                                      {"critical_output", q.crit_output},
                                      {"critical_src", q.crit_src},
    });
  }
}

// `options` are the REGION's resolved options (map_region's per-region overlay),
// which is not this driver's opts_ when a parallel worker records into the
// coordinator -- pass them explicitly rather than swapping a shared member.
void Region_driver::remember_ware(const livehd::partition::Region_body& rb, const Driver_options& options, const Backend_overrides& overrides) {
  if (!options.ware_trials || !options.ware || rb.nodes.empty()) {
    return;
  }
  Ware_region w;
  uint64_t ge = 0;
  for (auto n : rb.nodes) {
    ge += gu::synthesis_ge_weight(n);
    auto op = gu::type_op_of(n);
    auto a = n.attr(attrs::synth_policy);
    auto hints = a.has() ? synth_attr::read(a.get()) : synth_attr::Policy{};
    const auto pinned = [&](std::string_view key) {
      const auto v = synth_attr::get(hints, key);
      return !v.empty() && v != "auto";
    };
    w.add |= options.auto_adder && !pinned("adder") && (op == Ntype_op::Sum || op == Ntype_op::Popcount || op == Ntype_op::LT || op == Ntype_op::GT);
    w.mult |= options.auto_multiplier && !pinned("multiplier") && op == Ntype_op::Mult;
    w.barrel |= options.auto_barrel && !pinned("barrel") && (op == Ntype_op::SHL || op == Ntype_op::SRA);
  }
  if ((!w.add && !w.mult && !w.barrel) || (options.large_ge && ge >= options.large_ge)) {
    return;
  }
  w.rb = rb;
  // These are callback-lifetime views, not owned snapshots.
  w.rb.pre_body = nullptr;
  w.rb.pre_lib = nullptr;
  w.rb.pre_name.clear();
  w.nodes.assign(rb.nodes.begin(), rb.nodes.end());
  w.source = rb.src->get_io()->get_graph();
  // A whole-design flat source may be a temporary in the OUTPUT library,
  // deleted by the partitioner on return. Preserve only that exceptional case.
  if (rb.src->get_io()->get_library() == outlib_) {
    const std::string name{rb.src->get_name()};
    if (!ware_sources_.find_io(name) && !ware_sources_.copy_from(*outlib_, name)) {
      return;
    }
    w.source = ware_sources_.find_io(name)->get_graph();
    for (auto& n : w.nodes) {
      n = w.source->get_node(n.get_class_index());
    }
    for (auto& p : w.rb.inputs) {
      p.src_driver = w.source->get_pin(p.src_driver.get_class_index());
    }
    for (auto& p : w.rb.outputs) {
      p.src_driver = w.source->get_pin(p.src_driver.get_class_index());
    }
    w.rb.src = w.source.get();
  }
  // A retained pre-map snapshot lets the trial candidates hit their per-key
  // caches. Small extracted primitives always keep one. Inlined regions keep
  // one too, within a per-region and a total node bound: without it every
  // warm run (even an unchanged one) re-mapped all ware trials of the design's
  // datapath region -- picorv32's comment-only rerun spent 5.5 s of an 8.1 s
  // cold map on them, failing lhdsuite's synth_incremental gate.
  constexpr uint64_t kTrialPreRegionNodes = 200000;
  constexpr uint64_t kTrialPreTotalNodes = 2000000;
  const bool primitive = rb.src->get_input_node().attr(attrs::ware_module).has();
  const uint64_t region_nodes = rb.nodes.size();
  const bool keep_pre = primitive || (region_nodes <= kTrialPreRegionNodes && ware_pre_inlined_nodes_ + region_nodes <= kTrialPreTotalNodes);
  if (keep_pre && rb.pre_body && rb.pre_lib && ware_pre_.copy_from(*rb.pre_lib, rb.pre_name)) {
    w.rb.pre_name = rb.pre_name;
    w.rb.pre_lib = &ware_pre_;
    w.rb.pre_body = ware_pre_.find_io(rb.pre_name)->get_graph().get();
    if (!primitive) {
      ware_pre_inlined_nodes_ += region_nodes;
    }
  }
  w.options = options;
  w.overrides = overrides;
  if (!ware_shells_.copy_from(*outlib_, rb.module_name)) {
    return;
  }
  // The partitioner stamps preservation metadata after its callback returns.
  // Trials restore this earlier shell, so carry the marker into it explicitly.
  if (auto a = rb.src->get_input_node().attr(attrs::ware_module); a.has()) {
    ware_shells_.find_io(rb.module_name)->get_graph()->get_input_node().attr(attrs::ware_module).set(a.get());
  }
  ware_regions_.push_back(std::move(w));
}

void Region_driver::validate_tuning(const std::function<bool(hhds::Graph*, hhds::Graph*, std::string_view)>& proof) {
  if (!startup_opts_.tune_store) {
    return;
  }
  for (const auto& w : ware_regions_) {
    auto io = outlib_->find_io(w.rb.module_name);
    const bool proven = w.rb.pre_body && io && proof(w.rb.pre_body, io->get_graph().get(), w.rb.module_name);
    startup_opts_.tune_store->authorize(tune_keys_[w.rb.module_name], proven);
  }
  startup_opts_.tune_store->save();
}

void Region_driver::optimize_ware(hhds::GraphLibrary& outlib, std::string_view top) {
  if (ware_regions_.empty()) {
    return;
  }
  if (startup_opts_.ware_max_cells > 0) {
    uint64_t cells = 0;
    for (const auto& q : qor_) {
      cells += static_cast<uint64_t>(std::max(q.gates, 0));
    }
    if (cells > startup_opts_.ware_max_cells) {
      // Every trial below re-imports and re-times the WHOLE stitched design, so
      // the loop costs trials x design: minion (~600k cells, ~1000 trials)
      // spent over an hour here against a 5-minute baseline map.
      std::print("[pass.abc] ware: {} mapped cells exceed ware_max_cells={}; skipping {} ware trial region(s)\n", cells, startup_opts_.ware_max_cells,
                 ware_regions_.size());
      return;
    }
  }
  const float global_target = ware_delay_target(startup_opts_.delay);
  auto score = score_ware(outlib, top);
  if (!score.valid) {
    std::print("[pass.abc] ware: stitched QoR unavailable; retaining baseline implementations\n");
    return;
  }
  std::sort(ware_regions_.begin(), ware_regions_.end(), [](const auto& a, const auto& b) { return a.rb.module_name < b.rb.module_name; });
  auto saved_options = opts_;
  auto* saved_cache = incr_;
  incr_ = nullptr;  // trials must never overwrite an independent baseline cache
  ware_trial_ = true;
  struct Restore {
    Region_driver& m;
    Driver_options options;
    Region_cache* cache;
    ~Restore() {
      m.opts_ = std::move(options);
      m.incr_ = cache;
      m.ware_trial_ = false;
      m.trial_overrides_ = {};
    }
  } restore{*this, saved_options, saved_cache};
  absl::flat_hash_set<std::string> visited;
  // Explore the regions that can move the result first: with a timing target a
  // region's weight is its stitched path delay over the worst path; with an area
  // objective it is its share of the mapped gates. A region under the area
  // share floor is not worth a trial (each trial re-times the whole design).
  double total_gates = 0;
  for (const auto& q : qor_) {
    total_gates += std::max(q.gates, 0);
  }
  const auto gates_of = [&](std::string_view module) {
    for (const auto& q : qor_) {
      if (q.module == module) {
        return static_cast<double>(std::max(q.gates, 0));
      }
    }
    return 0.0;
  };
  size_t explored = 0, skipped_share = 0, stopped_patience = 0, trials_total = 0;
  while (true) {
    auto next = ware_regions_.end();
    double best_rank = -1.0;
    for (auto it = ware_regions_.begin(); it != ware_regions_.end(); ++it) {
      const auto& cand = *it;
      if (visited.contains(cand.rb.module_name)) {
        continue;
      }
      const float target = ware_delay_target(cand.options.delay);
      double rank = 0.0;
      if (target > 0) {
        const auto pd = score.region_path_delay.find(cand.rb.module_name);
        if (pd == score.region_path_delay.end() || score.delays.empty() || pd->second < std::min(target, score.delays.front()) - 0.001f) {
          continue;  // off the critical path: nothing to gain
        }
        rank = static_cast<double>(pd->second) / std::max(1e-9, static_cast<double>(score.delays.front()));
      } else {
        const double share = total_gates > 0 ? gates_of(cand.rb.module_name) / total_gates : 1.0;
        if (startup_opts_.tune_min_share > 0 && share < startup_opts_.tune_min_share) {
          visited.insert(cand.rb.module_name);  // counted once, never revisited
          ++skipped_share;
          std::print("[pass.abc] ware region='{}' skipped: {:.2f}% of mapped area < min_share {:.2f}%\n", cand.rb.module_name, 100.0 * share,
                     100.0 * startup_opts_.tune_min_share);
          continue;
        }
        rank = share;
      }
      if (rank > best_rank + 1e-12 || (std::abs(rank - best_rank) <= 1e-12 && next != ware_regions_.end() && cand.rb.module_name < next->rb.module_name)) {
        best_rank = rank;
        next = it;
      }
    }
    if (next == ware_regions_.end()) {
      break;
    }
    ++explored;
    auto& w = *next;
    const auto& name = w.rb.module_name;
    const float target = ware_delay_target(w.options.delay);
    const bool timing = target > 0;
    visited.insert(name);
    auto row_it = std::find_if(qor_.begin(), qor_.end(), [&](const auto& q) { return q.module == name; });
    if (row_it == qor_.end()) {
      continue;
    }
    const size_t row = static_cast<size_t>(row_it - qor_.begin());
    struct Candidate {
      Driver_options options;
      std::string label;
    };
    // Enumerate the small local selector product (at most 3 * 2 * 2).
    // Otherwise a later barrel/multiplier trial could discard a faster adder,
    // or miss a combination that only pays off with a different adder.
    std::vector<Candidate> candidates{
        {w.options, ""}
    };
    if (w.add || (w.mult && w.options.auto_adder)) {
      for (auto kind : kAdderKinds) {
        auto o = w.options;
        o.adder = kind;
        candidates.push_back({o, "adder=" + synth_attr::text(synth_attr::quote(adder_name(kind)))});
      }
    }
    const auto append = [](std::string label, std::string_view selector) {
      if (!label.empty()) {
        label += ",";
      }
      label += selector;
      return label;
    };
    if (w.mult) {
      const auto count = candidates.size();
      for (size_t i = 0; i < count; ++i) {
        for (auto kind : kMultiplierKinds) {
          auto o = candidates[i].options;
          o.multiplier = kind;
          candidates.push_back({o, append(candidates[i].label, "multiplier=" + std::string(multiplier_name(kind)))});
        }
      }
    }
    if (w.barrel) {
      const auto count = candidates.size();
      for (size_t i = 0; i < count; ++i) {
        auto o = candidates[i].options;
        o.reverse_barrel = !o.reverse_barrel;
        candidates.push_back({o, append(candidates[i].label, o.reverse_barrel ? "barrel=reverse" : "barrel=log")});
      }
    }
    candidates.erase(candidates.begin());  // baseline already measured
    // Try alternate multipliers before multiplying a wide array by every
    // adder choice. A single slow array trial can consume the soft time budget.
    if (w.mult) {
      std::stable_sort(candidates.begin(), candidates.end(), [&](const auto& a, const auto& b) {
        const auto rank = [](arith::Mult_kind m) {
          return std::find(std::begin(kMultiplierKinds), std::end(kMultiplierKinds), m);
        };
        const bool a_changes_adder = a.options.adder != w.options.adder;
        const bool b_changes_adder = b.options.adder != w.options.adder;
        if (a_changes_adder != b_changes_adder) {
          return !a_changes_adder;
        }
        return rank(a.options.multiplier) < rank(b.options.multiplier);
      });
    }
    const auto baseline = tune_options(w.options);
    std::erase_if(candidates, [&](const auto& c) { return tune_options(c.options) == baseline; });
    auto selected = w.options;
    // Bounded by counts only (attempts, patience): a wall-clock cap made the kept candidate depend on machine load
    // (synth.tune.time_ms, retired 2026-12-02).
    uint32_t attempts = 0;
    uint32_t rejects = 0;  // consecutive non-improving candidates
    for (const auto& candidate : candidates) {
      if (startup_opts_.tune_patience != 0 && rejects >= startup_opts_.tune_patience) {
        ++stopped_patience;
        std::print("[pass.abc] ware region='{}' stopped: {} consecutive candidates did not improve\n", name, rejects);
        break;
      }
      if (attempts++ >= startup_opts_.tune_attempts) {
        break;
      }
      hhds::GraphLibrary backup;
      if (!backup.copy_from(outlib, name)) {
        break;
      }
      auto previous = qor_[row];
      auto* shell = ware_shells_.find_io(name)->get_graph().get();
      // Preserve primary-input/constant passthroughs installed by the
      // partitioner AFTER the original callback returned.
      auto old_body = outlib.find_io(name)->get_graph();
      for (const auto& od : old_body->get_io()->get_output_pin_decls()) {
        if (std::any_of(w.rb.outputs.begin(), w.rb.outputs.end(), [&](const auto& p) { return p.name == od.name; })) {
          continue;
        }
        auto out = shell->get_output_pin(od.name);
        if (out.has_driver()) {
          continue;
        }
        // Both are graph output pins, i.e. SINKS: one driver each, not a set.
        if (const auto drv = old_body->get_output_pin(od.name).get_driver_pin(); !drv.is_invalid()) {
          if (drv.is_const()) {
            auto c = gu::create_const(*shell, gu::const_of(drv));
            c.connect_sink(out);
          } else if (gu::is_graph_input_pin(drv)) {
            shell->get_input_pin(gu::pin_name_of(drv)).connect_sink(out);
          }
        }
      }
      if (!outlib.replace_body_from(name, *shell)) {
        break;
      }
      opts_ = candidate.options;
      trial_overrides_ = w.overrides;
      w.rb.nodes = w.nodes;
      const size_t count = qor_.size();
      incr_ = nullptr;
      std::unique_ptr<Region_cache> candidate_cache;
      if (saved_cache && w.rb.pre_body) {
        const auto& o = candidate.options;
        const auto key = std::format("a{}_b{}_m{}_s{}", static_cast<int>(o.adder), o.block_size, static_cast<int>(o.multiplier), o.reverse_barrel);
        candidate_cache = std::make_unique<Region_cache>(saved_cache->dir() + "/ware/" + name + "/" + key, saved_cache->salt(), true);
        incr_ = candidate_cache.get();
      }
      map_region(w.rb);
      // Persist the independent mapped candidate before selection/rollback.
      // Criticality is re-scored against the current assembled design on every
      // run; the cache never stores the context-dependent winning decision.
      if (incr_) {
        incr_->save();
      }
      const bool mapped = qor_.size() == count + 1 && refusal_.empty();
      auto trial_q = mapped ? qor_.back() : previous;
      if (qor_.size() > count) {
        qor_.resize(count);
      }
      auto trial_score = mapped ? score_ware(outlib, top) : Ware_score{};
      const bool keep = trial_score.valid
                        && ware_qor_better(score, trial_score, timing)
                        // Area-only sections must not degrade another section's
                        // constrained stitched paths.
                        && (timing || score.delays.empty() || !ware_qor_better(trial_score, score, true));
      trial_q.ware_trials = previous.ware_trials + 1;
      const bool candidate_hit = mapped && !trial_q.resynth;
      const double trial_ms = mapped ? trial_q.ms : 0.0;
      trial_q.ms += previous.ms;
      if (keep) {
        trial_q.ware_selected = candidate.label;
        qor_[row] = std::move(trial_q);
      } else {
        (void)outlib.replace_body_from(name, *backup.find_io(name)->get_graph());
        qor_[row] = previous;
        ++qor_[row].ware_trials;
        qor_[row].ms += trial_ms;
      }
      std::print("[pass.abc] ware region='{}' {} objective={} delay_ps={:.3f}->{:.3f} area={:.6f}->{:.6f} {}\n", name, candidate.label,
                 timing ? "timing" : "area", score.delays.empty() ? 0.0f : score.delays.front(),
                 trial_score.delays.empty() ? -1.0f : trial_score.delays.front(), score.area, trial_score.valid ? trial_score.area : -1.0,
                 keep ? "keep" : "reject");
      if (incr_) {
        std::print("[pass.abc] ware candidate cache {}\n", candidate_hit ? "hit" : "miss");
      }
      if (startup_opts_.tune_store) {
        startup_opts_.tune_store->history(
            std::format("{{\"region\":{},\"candidate\":{},\"kept\":{},\"cells\":{},\"delay_ps\":{},\"time_ms\":{},\"validation\":"
                        "\"structural\"}}",
                        synth_attr::quote(name), tune_options(candidate.options), keep, trial_q.gates, trial_q.delay, trial_ms));
      }
      ++trials_total;
      rejects = keep ? 0 : rejects + 1;
      if (keep) {
        selected = candidate.options;
        score = std::move(trial_score);
      }
      incr_ = nullptr;  // candidate_cache releases its libraries at the end of this iteration
      if (!refusal_.empty()) {
        std::print("[pass.abc] ware: trial budget reached; retained previous module: {}\n", refusal_);
        refusal_.clear();
        break;
      }
    }
    if (startup_opts_.tune_store && !tune_keys_[name].empty()) {
      const auto record = std::format("{{\"options\":{},\"validation\":\"structural\",\"cells\":{},\"delay_ps\":{},\"region\":{}}}", tune_options(selected),
                                      qor_[row].gates, qor_[row].delay, synth_attr::quote(name));
      startup_opts_.tune_store->put(tune_keys_[name], record);
      auto applied = record;
      applied.pop_back();
      applied += ",\"operations\":" + applied_operations(w.rb.nodes, selected, "explored") + "}";
      startup_opts_.tune_store->applied(name, applied);
      {
        // The exact attribute that freezes this decision, at the source line(s)
        // the region came from: profile once, then paste the pin.
        std::string kind = name.starts_with("__ware_") ? name.substr(7, name.find('_', 7) - 7) : std::string{};
        std::string pin;
        if (kind == "sum" || kind == "lt" || kind == "gt") {
          pin = std::format("synth.adder=\"{}\"", adder_name(selected.adder));
          if (selected.block_size != 0) {
            pin += std::format(", synth.block_size={}", selected.block_size);
          }
        } else if (kind == "mult") {
          pin = std::format("synth.multiplier=\"{}\", synth.adder=\"{}\"", multiplier_name(selected.multiplier), adder_name(selected.adder));
        } else if (kind == "shl" || kind == "sra") {
          pin = std::format("synth.barrel=\"{}\"", barrel_name(selected.reverse_barrel));
        }
        if (!pin.empty()) {
          for (const auto& site : ware_sites(name)) {
            livehd::diag::stat("pass.abc", "synth-tune-pin", "unsupported")
                .at(site)
                .msg("exploration chose this for the {} here ({} cells, {} ps); pin it with ::[{}]", kind, qor_[row].gates, qor_[row].delay, pin)
                .emit();
          }
        }
      }
      std::print(
          "[synth.tune] region={} selected={} validation=structural; source pin hint: ::[synth.adder=\"{}\", "
          "synth.multiplier=\"{}\", synth.barrel=\"{}\"]\n",
          name, tune_options(selected),
          adder_name(selected.adder), multiplier_name(selected.multiplier),
          selected.reverse_barrel ? "reverse" : "log");
    }
  }
  std::print("[pass.abc] ware explore: {} region(s) ranked, {} explored, {} below min_share, {} stopped by patience, {} trial(s)\n", ware_regions_.size(),
             explored, skipped_share, stopped_patience, trials_total);
  if (startup_opts_.tune_store) {
    startup_opts_.tune_store->save();
  }
  if (global_target > 0 && !score.delays.empty()) {
    std::print("[pass.abc] ware: selected stitched delay={:.3f} ps target={:.3f} ps {}\n", score.delays.front(), global_target,
               score.delays.front() <= global_target ? "met" : "missed (fastest measured retained)");
  }
  if (global_target <= 0) {
    for (const auto& w : ware_regions_) {
      const float target = ware_delay_target(w.options.delay);
      const auto it = score.region_path_delay.find(w.rb.module_name);
      if (target > 0 && it != score.region_path_delay.end()) {
        std::print("[pass.abc] ware region='{}': selected stitched path={:.3f} ps target={:.3f} ps {}\n", w.rb.module_name, it->second, target,
                   it->second <= target ? "met" : "missed (fastest measured retained)");
      }
    }
  }
}
Design_ctx Region_driver::design_ctx() {
  std::vector<std::string> latch_names;
  for (const auto& pol : latch_ladder_) {
    for (const auto& l : pol) {
      for (const auto& c : l) {
        latch_names.push_back(c.name);
      }
    }
  }
  return Design_ctx{qor_,
                    incr_,
                    region_delay_targets_,
                    dff_,
                    dff_ladder_,
                    areset_ladder_[0],
                    areset_ladder_[1],
                    [this](float target, bool has_flops) { return region_budget(target, has_flops); },
                    timing_requested(),
                    std::move(latch_names)};
}

uint64_t Region_driver::refine_boundaries(hhds::GraphLibrary& outlib, std::string_view top) {
  const auto changed = backend_->refine(outlib, top, design_ctx());
  if (changed && opts_.io_feedback) {
    for (const auto& [module, row] : opts_.io_feedback->rows) {
      if (row.failed_budget_ps <= 0 && row.requested_period_ps <= 0) {
        continue;
      }
      if (const auto io = outlib.find_io(module); io && io->get_graph()) {
        opts_.io_feedback->refined(module, mapped_identity(*io->get_graph()));
      }
    }
  }
  return changed;
}

Ware_score Region_driver::score_ware(hhds::GraphLibrary& outlib, std::string_view top) { return backend_->score(outlib, top, design_ctx()); }

void report_stats(const std::vector<std::shared_ptr<hhds::Graph>>& graphs, std::string_view top, const Driver_options& opts) {
  std::print("pass.abc stats: top='{}' library='{}' register={} memory={}\n", top, opts.library, opts.map_register, memory_fold_name(opts.memory_fold));
  struct Op_stats {
    uint64_t nodes = 0;
    uint64_t ge = 0;
    uint64_t max_ge = 0;
  };
  struct Region_stats {
    uint64_t nodes = 0;
    uint64_t ge = 0;
    uint64_t register_bits = 0;
    absl::btree_map<std::string, uint64_t> op_ge;
  };
  absl::btree_map<std::string, Op_stats> by_op;
  absl::btree_map<std::pair<std::string, int>, Region_stats> by_region;
  uint64_t total_nodes = 0;
  uint64_t total_ge = 0;
  for (const auto& graph : graphs) {
    for (const auto& node : graph->body().nodes()) {
      if (gu::is_builtin_node(node)) {
        continue;
      }
      const auto ge = gu::synthesis_ge_weight(node);
      const auto op_name = std::string{Ntype::get_name(gu::type_op_of(node))};
      auto& s = by_op[op_name];
      ++s.nodes;
      s.ge += ge;
      s.max_ge = std::max(s.max_ge, ge);
      ++total_nodes;
      total_ge += ge;
      // pass.partition treats an uncolored node as color zero, so the read-only
      // report must do the same. Newly extracted pattern definitions are
      // intentionally uncolored until the next color pass; omitting them here
      // hid exactly the shared body an optimization run needed to inspect.
      const int color = gu::has_color(node) ? gu::color_of(node) : 0;
      auto& rs = by_region[{std::string{graph->get_name()}, color}];
      ++rs.nodes;
      rs.ge += ge;
      rs.op_ge[op_name] += ge;
      if (gu::is_type_flop(node)) {
        rs.register_bits += static_cast<uint64_t>(std::max(gu::bits_of(node.create_driver_pin(0)), 1)) * pipeline_depth(node);
      }
    }
  }
  std::vector<std::pair<std::string_view, const Op_stats*>> ranked;
  ranked.reserve(by_op.size());
  for (const auto& [name, stats] : by_op) {
    ranked.emplace_back(name, &stats);
  }
  std::ranges::sort(ranked, [](const auto& lhs, const auto& rhs) { return lhs.second->ge > rhs.second->ge; });
  std::print("  operation GE: {} nodes, {} total synthesis GE across {} def(s)\n", total_nodes, total_ge, graphs.size());
  for (const auto& [name, stats] : ranked) {
    std::print("    {:<12} nodes {:>8}  GE {:>12}  max/node {:>10}\n", name, stats->nodes, stats->ge, stats->max_ge);
  }
  if (opts.verbose) {
    std::print("  regions (definition color: nodes, GE, register bits, leading operation GE):\n");
    for (const auto& [key, stats] : by_region) {
      std::vector<std::pair<std::string_view, uint64_t>> ops;
      ops.reserve(stats.op_ge.size());
      for (const auto& [name, ge] : stats.op_ge) {
        ops.emplace_back(name, ge);
      }
      std::ranges::sort(ops, [](const auto& lhs, const auto& rhs) { return lhs.second != rhs.second ? lhs.second > rhs.second : lhs.first < rhs.first; });
      std::string leaders;
      for (size_t i = 0; i < std::min<size_t>(ops.size(), 6); ++i) {
        leaders += std::format("{}{}={}", i == 0 ? "" : ",", ops[i].first, ops[i].second);
      }
      std::print("    {} c{}: nodes {}  GE {}  reg_bits {}  {}\n", key.first, key.second, stats.nodes, stats.ge, stats.register_bits, leaders);
    }
  }
  std::print("  (run with --emit-dir lg:DIR to produce the mapped netlist library)\n");
}

}  // namespace livehd::synth
