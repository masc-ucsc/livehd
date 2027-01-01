// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "place_internal.hpp"
#include "release_pair.hpp"

// The staged placement driver: fp_plan, macro_plan (with its arrangement search) and final_plan.
namespace livehd::placement {
static int freeze_macro_frame(ph::Floorplan& frame, const ph::Technology& tech, std::map<std::string, Status>* prior_pins = nullptr) {
  int fixed = 0;
  for (auto& c : frame.components) {
    const auto master = tech.macros.find(c.macro);
    if (master == tech.macros.end() || ph::hard_macro(master->second)) {
      c.place.status = Status::FIXED;
      ++fixed;
    }
  }
  for (auto& pin : frame.terminals) {
    if (prior_pins) {
      prior_pins->emplace(pin.name, pin.status);
    }
    pin.status = Status::FIXED;
  }
  return fixed;
}
static void drop_provisional_cells(ph::Floorplan& frame) {
  std::erase_if(frame.components, [](const auto& cell) { return cell.place.status != Status::FIXED && cell.place.status != Status::LOCKED; });
  frame.nets.clear();
}

static Result place_single(hhds::Graph& source, hhds::GraphLibrary& library, const Options& options, const std::function<void()>& release_source = {}) {
  bool notify_after_stage = false;
  auto result = place_single_frame(source, library, options, release_source, notify_after_stage);
  // Solver arrays, endpoint indices and reporting temporaries are no longer
  // live while the persisted RC text is allocated. Consumers and stage
  // callbacks still receive the same fully annotated graph.
  // A pre-placement timing seed is an in-memory intermediate; color-only analysis has no
  // electrical snapshot. Neither should acquire a persisted RC attribute.
  if (result.parasitics && !options.timing_seed && options.persist_parasitics) {
    result.graph->get_input_node().attr(attrs::placement_rc).set(ph::serialize_parasitics(*result.parasitics));
  } else if (!options.persist_parasitics || !result.parasitics) {
    // A copied input may carry an obsolete annotation. The fused optimizer
    // uses the current in-memory RC and persists only its accepted final state.
    result.graph->get_input_node().attr(attrs::placement_rc).del();
  }
  if (options.macro_handoff_evaluate && options.completed_stage == Placement_stage::macro && !options.timing_seed && !options.retain_placement) {
    if (!result.parasitics) {
      throw std::runtime_error("macro handoff timing needs placement RC");
    }
    const auto summary = options.macro_handoff_evaluate(result);
    std::ofstream report(options.output_dir + "/macro_handoff.json");
    if (!(report << summary << '\n')) {
      throw std::runtime_error("cannot write macro handoff timing");
    }
  }
  if (notify_after_stage && options.after_stage && !options.timing_seed && options.after_stage(options.completed_stage, result)) {
    throw Placement_restart(result.floorplan, options.completed_stage);
  }
  return result;
}
Result place(hhds::Graph& source, hhds::GraphLibrary& library, const Options& requested) { return place(source, library, requested, {}); }
void place_impl::isolate_trial(Options& o) {
  if (o.placement_session) {
    o.placement_session = std::make_shared<Placement_session>();
  }
  if (o.growth_budget) {
    o.growth_budget = std::make_shared<Growth_budget>(*o.growth_budget);
  }
  if (o.pcrs_depth) {
    o.pcrs_depth = std::make_shared<pcrs::Depth_state>(*o.pcrs_depth);
  }
  o.gp_observer = {};
  o.after_stage = {};
  o.cache_dir.clear();
  o.legroute_options.memo.reset();
  o.legroute_plan.history_file.clear();
  o.legroute_plan.save_history = false;
  o.chunk_seed_cache = "off";
  o.growth_remap = {};
  o.learn.reset();
  o.difficulties.reset();
  if (o.calibration) {
    o.calibration = std::make_shared<Calibration>(*o.calibration);
  }
  if (o.repair_trials) {
    o.repair_trials = std::make_shared<Options::Repair_trials>(*o.repair_trials);
  }
}
void place_impl::promote_arrangement(const std::string& dir, const std::string& candidate, const std::string& backup) {
  fs::create_directories(backup);
  for (const auto& entry : fs::directory_iterator(dir)) {
    if (entry.is_regular_file()) {
      fs::rename(entry.path(), fs::path(backup) / entry.path().filename());
    }
  }
  for (const auto& entry : fs::directory_iterator(candidate)) {
    if (entry.is_regular_file()) {
      fs::copy_file(entry.path(), fs::path(dir) / entry.path().filename(), fs::copy_options::overwrite_existing);
    }
  }
}
// synth.place.macro.arrangement_search=auto tries the other arrangements only when the wires of the free macro plan end more than this many
// times as long as they were at their shortest. Its solve starts with all macros on one pile and pushes them out through the cells. In a full
// core that doubles the wires at most, and other arrangements hardly ever have shorter ones. Much more means that it tore the netlist apart.
static constexpr double kTornWires = 3;
// synth.place.macro.arrangement_search: with two or more hard macros the macro plan tries the built-in arrangements beside its own
// (free) result and hands the best one to the final cell placer, together with the cells its own GP spread around it
// (the final pass starts from them). A generator fixes its arrangement, derives the IO from it and runs the macro-stage
// GP on the cells (cell_iterations, 0: the macro stage's own budget). Candidates are compared on their handoff (metric
// hpwl, smaller by more than margin_pct; or wns, larger by more than margin_ps), or, when eval_iterations lists GP
// lengths, on a final-cell GP of that length from each handoff (the last listed). Every exploration run has its own
// placement session and budgets: with free selected the flow continues exactly as without exploration.
static void search_macro_arrangements(hhds::Graph& source, const Options& options, const Options& macro_options, const Final_input& final_input, Result& macro,
                                      std::unique_ptr<hhds::GraphLibrary>& macro_library) {
  if (options.arrangement_search == "false" || !options.arrangement_search_evaluate || options.gui || options.macro_seed != "free" || options.macro_replay_poses
      || !options.macro_seed_state.empty() || !options.chunk_manifest.empty() || options.output_dir.empty() || options.arrangement_search_candidates.empty()) {
    return;
  }
  const auto design = source.get_name();
  if (options.metadata
      && (!options.metadata->select("livehd.placement.hints", design).empty() || !options.metadata->select("livehd.placement.state", design).empty())) {
    return;  // the user's own arrangement guidance wins
  }
  const auto& tech = options.technology().lef;
  const auto hard = std::ranges::count_if(macro.floorplan.components, [&](const auto& c) {
    const auto m = tech.macros.find(c.macro);
    return m != tech.macros.end() && ph::hard_macro(m->second) && c.place.status != Status::FIXED && c.place.status != Status::LOCKED;
  });
  if (hard < (options.arrangement_search == "true" ? 1 : 2)) {
    return;
  }
  rapidjson::Document solve;
  solve.Parse(macro.qor.c_str());
  if (options.arrangement_search != "true" && solve.IsObject() && solve.HasMember("gp_wire_growth") && solve["gp_wire_growth"].GetDouble() <= kTornWires) {
    return;
  }
  // the shared evaluation budget comes back when the exploration ends, also on an early return or a throw
  Explore_scope explore_scope(options);
  const flow_trace::Step search_step("arrangement_search");
  const flow_trace::Stages candidate_stages(false);
  struct Slack {
    double wns_ps = 0, tns_ps = 0, critical_path_ps = 0;
  };
  struct Score {
    unsigned iterations = 0;
    std::optional<Slack> slack;
    double hpwl_um = 0, seconds = 0;
  };
  const auto timing = [&](const Result& r) -> std::optional<Slack> {
    if (!r.parasitics) {
      return std::nullopt;
    }
    const auto t = options.arrangement_search_evaluate(r);
    if (!t.wns || !std::isfinite(*t.wns * t.time_unit_ps)) {
      return std::nullopt;
    }
    return Slack{*t.wns * t.time_unit_ps, t.tns && std::isfinite(*t.tns) ? *t.tns * t.time_unit_ps : 0., t.critical_path_ps()};
  };
  const auto clock = [] { return std::chrono::steady_clock::now(); };
  const auto since = [&](auto t0) { return std::chrono::duration<double>(clock() - t0).count(); };
  const auto score = [&](const Result& candidate, const std::string& mdir, const std::string& out) {
    std::vector<Score> scores;
    for (const auto iterations : options.arrangement_search_eval_iterations) {
      const auto t0 = clock();
      Result m = candidate;
      int fixed = 0;
      auto o = final_input(m, mdir, fixed);
      isolate_trial(o);
      Score s;
      s.iterations = iterations ? iterations : unsigned(o.iterations);
      o.iterations = int(s.iterations);
      o.output_dir = std::format("{}/final-{}", out, s.iterations);
      fs::create_directories(o.output_dir);
      hhds::GraphLibrary scratch;
      const auto r = place_single((m.fp_resized_cells || m.fp_repair_edits) ? *m.graph : source, scratch, o);
      s.slack = timing(r);
      rapidjson::Document q;
      q.Parse(r.qor.c_str());
      if (q.IsObject() && q.HasMember("hpwl_um") && q["hpwl_um"].IsNumber()) {
        s.hpwl_um = q["hpwl_um"].GetDouble();
      }
      s.seconds = since(t0);
      scores.push_back(s);
    }
    return scores;
  };
  const auto hpwl_of = [](const Result& r) {
    rapidjson::Document q;
    q.Parse(r.qor.c_str());
    return q.IsObject() && q.HasMember("hpwl_um") && q["hpwl_um"].IsNumber() ? q["hpwl_um"].GetDouble() : 0.;
  };
  struct Trial {
    std::string name, error;
    std::optional<Slack> handoff;
    double handoff_hpwl_um = 0;
    std::vector<Score> scores;
    double seconds = 0;
    [[nodiscard]] std::optional<Slack> slack() const { return scores.empty() ? handoff : scores.back().slack; }
    [[nodiscard]] double hpwl() const { return scores.empty() ? handoff_hpwl_um : scores.back().hpwl_um; }
  };
  const bool by_hpwl = options.arrangement_search_metric == "hpwl";
  // true when b is better than a by more than the margin
  const auto better = [&](const Trial& a, const Trial& b) {
    if (by_hpwl) {
      return a.hpwl() > 0 && b.hpwl() > 0 && b.hpwl() < a.hpwl() * (1 - options.arrangement_search_margin_pct / 100);
    }
    return a.slack() && b.slack() && b.slack()->wns_ps > a.slack()->wns_ps + options.arrangement_search_margin.ps(a.slack()->critical_path_ps);
  };
  const auto root = macro_options.output_dir + "/explore";
  std::vector<Trial> trials;
  {
    Trial t{"free"};
    const auto t0 = clock();
    try {
      t.handoff_hpwl_um = hpwl_of(macro);  // before timing: a timing failure leaves the hpwl comparison intact
      t.handoff = timing(macro);
      t.scores = score(macro, macro_options.output_dir, root + "/free");
      if (!t.slack() && !by_hpwl) {
        t.error = "no constrained setup slack";
      }
    } catch (const std::exception& error) {
      t.error = error.what();
    }
    t.seconds = since(t0);
    trials.push_back(std::move(t));
  }
  const bool control = by_hpwl ? trials.front().hpwl() > 0 : trials.front().slack().has_value();
  size_t best = 0;
  std::optional<Result> winner;
  std::unique_ptr<hhds::GraphLibrary> winner_library;
  std::string selected = "free";
  for (const auto& name : options.arrangement_search_candidates) {
    if (!control) {
      break;  // nothing to compare against: the flow's own plan stands
    }
    Trial t{name};
    const flow_trace::Step candidate_step("arrangement_search." + name);
    const auto t0 = clock();
    const auto dir = root + "/" + name;
    auto o = macro_options;
    isolate_trial(o);
    o.output_dir = dir;
    o.macro_seed = name;
    if (options.arrangement_search_cell_iterations) {
      o.iterations = int(options.arrangement_search_cell_iterations);
    }
    try {
      auto library = std::make_unique<hhds::GraphLibrary>();
      auto r = place_single(source, *library, o);
      if (!fs::is_regular_file(dir + "/macro_seed.json")) {
        t.error = "no movable hard macro";
      } else {
        t.handoff_hpwl_um = hpwl_of(r);
        t.handoff = timing(r);
        t.scores = score(r, dir, dir);
        if (!by_hpwl && !t.slack()) {
          t.error = "no constrained setup slack";
        } else if (better(trials.front(), t) && (best == 0 || (by_hpwl ? t.hpwl() < trials[best].hpwl() : t.slack()->wns_ps > trials[best].slack()->wns_ps))) {
          // beats free by the margin and every earlier generator outright
          best = trials.size();
          selected = name;
          winner = std::move(r);
          winner_library = std::move(library);
        }
      }
    } catch (const std::exception& error) {
      t.error = error.what();
    }
    t.seconds = since(t0);
    trials.push_back(std::move(t));
  }
  if (winner) {
    // The winner's stage reports replace the free plan's; the free plan's move beside the other candidates.
    promote_arrangement(macro_options.output_dir, root + "/" + selected, root + "/free");
    macro = std::move(*winner);
    macro_library = std::move(winner_library);
  }
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  const auto slack = [&](const char* wns, const char* tns, const std::optional<Slack>& s) {
    w.Key(wns);
    s ? w.Double(s->wns_ps) : w.Null();
    w.Key(tns);
    s ? w.Double(s->tns_ps) : w.Null();
  };
  w.StartObject();
  w.Key("schema_version");
  w.Int(1);
  w.Key("selected");
  w.String(selected.c_str());
  w.Key("hard_macros");
  w.Int64(hard);
  w.Key("cell_iterations");
  w.Uint(options.arrangement_search_cell_iterations);
  w.Key("metric");
  w.String(options.arrangement_search_metric.c_str());
  w.Key("margin_ps");
  w.Double(options.arrangement_search_margin.ps(trials.front().slack().value_or(Slack{}).critical_path_ps));
  w.Key("margin_pct");
  w.Double(options.arrangement_search_margin_pct);
  w.Key("candidates");
  w.StartArray();
  for (const auto& t : trials) {
    w.StartObject();
    w.Key("name");
    w.String(t.name.c_str());
    slack("wns_ps", "tns_ps", t.slack());
    slack("handoff_wns_ps", "handoff_tns_ps", t.handoff);
    w.Key("handoff_hpwl_um");
    w.Double(t.handoff_hpwl_um);
    w.Key("scores");
    w.StartArray();
    for (const auto& s : t.scores) {
      w.StartObject();
      w.Key("iterations");
      w.Uint(s.iterations);
      slack("wns_ps", "tns_ps", s.slack);
      w.Key("hpwl_um");
      w.Double(s.hpwl_um);
      w.Key("seconds");
      w.Double(s.seconds);
      w.EndObject();
    }
    w.EndArray();
    w.Key("seconds");
    w.Double(t.seconds);
    if (!t.error.empty()) {
      w.Key("error");
      w.String(t.error.c_str());
    }
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  std::ofstream report(macro_options.output_dir + "/explore.json");
  if (!(report << buffer.GetString() << '\n')) {
    throw std::runtime_error("cannot write macro explore report");
  }
  std::string line;
  for (const auto& t : trials) {
    const auto s = t.slack();
    line += t.error.empty() ? std::format(" {} hpwl {:.4g} um wns {} ps ({:.0f} s)", t.name, t.hpwl(), s ? std::format("{:.1f}", s->wns_ps) : "-", t.seconds)
                            : std::format(" {} -- ({})", t.name, t.error);
  }
  livehd::diag::stat("pass.place", "macro-explore", "progress").msg("macro plan explore: selected {};{}", selected, line).emit();
}
// The hard macros of a design, by occurrence and not by definition body, and those that its floorplan has fixed.
struct Macro_count {
  size_t all = 0, fixed = 0;
};
static Macro_count count_macros(hhds::Graph& source, const Options& options) {
  const auto& tech = options.technology().lef;
  auto policy = [&](const hhds::Instance_site& site) {
    return tech.macros.contains(std::string(site.target_io().get_name())) ? hhds::Instance_action::opaque : hhds::Instance_action::descend;
  };
  Macro_count count;
  const auto hierarchy = source.grouped_hierarchy(hhds::Hierarchy_policy{policy});
  for (const auto& occurrence : hierarchy.nodes()) {
    const auto node = occurrence.base_node();
    if (auto io = node.get_subnode_io()) {
      const auto m = tech.macros.find(std::string(io->get_name()));
      count.all += m != tech.macros.end() && ph::hard_macro(m->second);
    } else if (gu::type_op_of(node) == Ntype_op::Memory) {
      ++count.all;
    }
  }
  if (count.all && !options.floorplan.empty() && !options.own_frame) {
    for (const auto& c : ph::read_def(options.floorplan).components) {
      const auto m = tech.macros.find(c.macro);
      count.fixed += (c.place.status == Status::FIXED || c.place.status == Status::LOCKED) && m != tech.macros.end() && ph::hard_macro(m->second);
    }
  }
  return count;
}
static Result place_requested(hhds::Graph& source, hhds::GraphLibrary& library, const Options& requested, const std::function<void()>& release_source) {
  if (area_fit_applies(requested)) {  // place.area=auto: the smallest routable region of the imported core
    return place_area_fit(source, library, requested, release_source);
  }
  if ((requested.legroute_plan.route_model != "legacy" && requested.legroute_plan.route_model != "coarse") || !requested.legroute_plan.route_interval
      || !requested.legroute_plan.route_net_pops) {
    throw std::invalid_argument("legroute.plan route_model must be legacy or coarse with positive route budgets");
  }
  if (release_source && source.get_io() && source.get_io()->get_library() == &library) {
    throw std::invalid_argument("releasing placement input requires a separate destination library");
  }
  if (!std::isfinite(requested.rc_pessimism) || requested.rc_pessimism < 1) {
    throw std::invalid_argument("rc_pessimism must be finite and at least 1");
  }
  if (!std::isfinite(requested.vanished_memory_initial_scale) || requested.vanished_memory_initial_scale < 0 || requested.vanished_memory_initial_scale > 1
      || requested.vanished_memory_growth_iterations < 1 || requested.vanished_memory_growth_iterations > 1000000 || requested.vanished_memory_start < 0
      || requested.vanished_memory_start > 1000000
      || (!requested.vanished_memory
          && (requested.vanished_memory_initial_scale != .6 || requested.vanished_memory_growth_iterations != 25 || requested.vanished_memory_start != 70))) {
    throw std::invalid_argument(
        "vanished_memory initial scale must be in [0,1], growth iterations in [1,1000000], start in [0,1000000]; nondefaults "
        "require vanished_memory");
  }
  if (!std::isfinite(requested.vanished_memory_local_floor) || requested.vanished_memory_local_floor < 0
      || requested.vanished_memory_local_floor > requested.local_density_weight || (requested.vanished_memory_local_floor != 0 && !requested.vanished_memory)) {
    throw std::invalid_argument("vanished_memory_local_floor requires vanished_memory and a value from zero to local_density_weight");
  }
  validate_region_options(requested.region);
  validate_boundary_pin_options(requested.boundarypins);
  if (requested.macro_anchor.enabled) {
    validate_macro_anchor_options(requested.macro_anchor);
    if (requested.macro_magnet.enabled) {
      throw std::invalid_argument("macro.anchor cannot be combined with macro.magnet");
    }
  }
  requested.macro_magnet.validate();
  if (requested.macro_magnet.enabled
      && (!requested.full || requested.macro_mode != "none" || requested.timing_seed || requested.retain_placement || requested.analyze_colors_only
          || requested.previous)) {
    throw std::invalid_argument("macro magnet requires native full macro placement with movable macros");
  }
  validate_cell_halo(requested);
  if (requested.cell_halo && !requested.full && !requested.timing_seed && !requested.retain_placement) {
    throw std::invalid_argument("cell halo requires full placement with a final cell stage");
  }
  (void)requested.technology();
  std::optional<Options> resolved_options;
  if (requested.cell_halo || requested.boundarypins.align) {
    if (!resolved_options) {
      resolved_options = requested;
    }
    if (requested.boundarypins.align) {
      resolved_options->boundarypins.enabled = true;
    }
  }
  // the staged final-cell pass imports the macro pass's frame: whether the core may grow is decided here
  if (requested.allow_increase_area && requested.legroute) {
    if (!resolved_options) {
      resolved_options = requested;
    }
    // (the staged final pass calls place() again with the macro frame: keep the outer decision)
    resolved_options->generated_core
        = requested.generated_core
          || (requested.floorplan.empty() && requested.die.empty() && requested.core.empty() && !requested.previous && !requested.timing_seed);
  }
  if (requested.legroute && !requested.placement_session) {
    if (!resolved_options) {
      resolved_options = requested;
    }
    resolved_options->placement_session = std::make_shared<Placement_session>();
  }
  const auto& options = resolved_options ? *resolved_options : requested;
  if (options.final_iterations < 0) {
    throw std::invalid_argument("invalid final cell iteration budget");
  }
  bool blocks = false, soft = false;
  if (options.full && !options.cell_stage && !options.timing_seed && !options.lefs.empty()) {
    const auto& technology = options.technology().lef;
    for (const auto& graph : source.definitions().graphs()) {
      for (auto node : graph->body().nodes()) {
        blocks |= gu::type_op_of(node) == Ntype_op::Memory;
        if (auto io = node.get_subnode_io()) {
          if (const auto found = technology.macros.find(std::string(io->get_name())); found != technology.macros.end()) {
            blocks |= !found->second.klass.starts_with("CORE");
            soft |= ph::soft_block(found->second);
          }
        }
      }
    }
  }
  const bool stage_macros = blocks && !options.fp_place && !options.cell_stage;
  if (options.cell_halo && !options.cell_stage && !options.fp_place && !stage_macros && !options.timing_seed && !options.retain_placement) {
    *resolved_options = final_cell_options(options);  // CORE-only solve has no macro-spacing ambiguity.
  }
  const bool screen = options.macro_handoff_evaluate && !options.final_cells && (stage_macros || options.fp_place) && options.full && !options.timing_seed
                      && !options.retain_placement && !options.previous && !options.cell_stage;
  if (options.cell_halo && !options.cell_stage && stage_macros && !options.final_cells && !screen && !options.timing_seed && !options.retain_placement) {
    throw std::invalid_argument("cell halo with movable macros requires the final cell stage");
  }
  if (options.cell_halo && !options.cell_stage && stage_macros && options.previous && !options.timing_seed && !options.retain_placement) {
    throw std::invalid_argument("cell halo with a previous macro frame requires explicit final_cell_options context");
  }
  if (!options.chunk_manifest.empty()) {
    return place_single(source, library, options, release_source);
  }
  if ((stage_macros || options.fp_place) && options.full && !options.final_cells && !options.timing_seed && !options.retain_placement && !options.previous
      && !options.cell_stage && !screen) {
    auto macro_options = options;
    macro_options.completed_stage = Placement_stage::macro;
    if (options.after_stage) {
      macro_options.after_stage = std::ref(options.after_stage);
    }
    auto result = place_single(source, library, macro_options, release_source);
    if (options.fp_chunks && options.chunk_adaptive_aspect && !options.output_dir.empty() && !options.learning_probe) {
      // A macro-only stop has the same handoff as the next cell round.
      // Keep provisional cells in out.def and avoid copying signal nets.
      auto nets = std::move(result.floorplan.nets);
      auto frame = result.floorplan;
      result.floorplan.nets = std::move(nets);
      freeze_macro_frame(frame, options.technology().lef);
      drop_provisional_cells(frame);
      ph::write_def(frame, options.output_dir + "/fixed.def");
    }
    return result;
  }
  // One memory needs a legal location, but no relative macro arrangement. Macros that the floorplan has fixed need neither.
  Macro_count macros;
  if (stage_macros && options.learn && !options.learn->started && !options.previous) {
    macros = count_macros(source, options);
  }
  const bool singleton = macros.all == 1 && !soft;
  const bool fixed_frame = macros.all > 1 && macros.fixed == macros.all && !soft;
  if ((!stage_macros || singleton) && !options.fp_place && options.learn && !options.learn->started) {
    auto chosen = options;
    if (singleton && chosen.final_iterations) {
      chosen.iterations = chosen.final_iterations;
    }
    if (learn_start(source, chosen)) {
      chosen.completed_stage = Placement_stage::final;
      return place_single(source, library, chosen, release_source);
    }
  }
  if ((!options.fp_place && !stage_macros) || (!options.final_cells && !screen) || !options.full || options.timing_seed || options.previous) {
    return place_single(source, library, options, release_source);
  }
  // Keep the macro frame in a separate library: the returned final graph must
  // belong to the caller's library, and the original synthesis graph stays intact.
  auto macro_options = options;
  macro_options.final_cells = false;
  macro_options.completed_stage = Placement_stage::macro;
  if (soft) {
    // Soft blocks cannot be row-legalized: macro planning defers its cell legalization/detail, and the
    // final cell pass re-places every cell and soft block from the macro-stage GP seed anyway.
    macro_options.macro_legalize_cells = false;
    macro_options.macro_detailed_place = false;
  }
  macro_options.cache_dir.clear();
  if (screen) {
    return place_single(source, library, macro_options, release_source);
  }
  macro_options.output_dir += "/macro";
  const auto start = std::chrono::steady_clock::now();
  const auto& tech = options.technology().lef;
  if (options.keep_floorplan && options.restart_seed && options.macro_seed == "free" && !options.macro_replay_poses && !options.fp_place && !options.gui) {
    std::vector<Macro_pose> poses;
    for (const auto& c : options.restart_seed->components) {
      if (const auto master = tech.macros.find(c.macro); master != tech.macros.end() && ph::hard_macro(master->second)) {
        poses.push_back({c.name, c.macro, ph::orientation_name(c.place.orientation), double(c.place.x) / tech.dbu, double(c.place.y) / tech.dbu});
      }
    }
    if (!poses.empty()) {
      macro_options.macro_replay_poses = std::make_shared<const std::vector<Macro_pose>>(std::move(poses));
      macro_options.macro_seed_optional = macro_options.macro_replay_last = true;
    }
  }
  // The final-cell options for a macro-stage result: fixes its hard macros and pins and writes its frame to mdir.
  // A deferred-legalization handoff drops its movable cells from m: copy m first to use it again.
  const auto final_input = [&](Result& m, const std::string& mdir, int& fixed) {
    const auto staged = resolve_macro_halo(options, tech.sites.at(m.floorplan.rows.front().site).height);
    std::map<std::string, Status> pin_status;
    fixed = freeze_macro_frame(m.floorplan, tech, &pin_status);
    // Macro planning has already spread the cells around the chosen macro/IO
    // frame. Retain that geometry as a movable initial guess, including when
    // cell legalization/detail were deferred. Importing fixed.def alone drops
    // all non-fixed poses and needlessly starts final GP from scratch.
    const auto cell_seed = std::make_shared<physical::Floorplan>(m.floorplan);
    if (!macro_options.macro_detailed_place || !macro_options.macro_legalize_cells) {
      // Final placement rebuilds movable cells/connectivity from source and
      // imports only fixed poses. Pass the actual handoff, not provisional cells.
      drop_provisional_cells(m.floorplan);
    }
    const auto frame = mdir + "/fixed.def";
    ph::write_def(m.floorplan, frame);
    auto cell_options = final_cell_options(staged);
    cell_options.metadata_finalized = true;
    cell_options.accepted_chunk_plan = m.accepted_chunk_plan;
    if ((options.metadata || options.fp_chunks) && fs::is_regular_file(mdir + "/metadata.json")) {
      cell_options.metadata = std::make_shared<const metadata::Bundle>(metadata::Bundle::read(mdir + "/metadata.json"));
    }
    cell_options.stage_pin_status = std::move(pin_status);
    if (!options.final_independent_timing) {
      cell_options.net_weights = m.net_weights;
    }
    cell_options.fp_place = false;
    cell_options.fp_auto = false;
    // FP centroids and macro pulls end at the fixed-macro handoff.
    cell_options.macro_anchor.enabled = false;
    cell_options.macro_filler_fraction = 0;
    cell_options.macro_fill_cell_space = false;
    cell_options.macro_magnet.enabled = false;
    cell_options.completed_stage = Placement_stage::final;
    cell_options.restart_seed = cell_seed;
    cell_options.keep_floorplan = false;
    cell_options.quadratic_seed_handoff = options.quadratic_seed_macro == "final" || options.quadratic_seed_macro == "both";
    // Only this completed macro-plan handoff may replace fixed macro poses in
    // the retained cell optimizer. Ordinary rebinds keep fixed bodies immutable.
    cell_options.placement_macro_replan = options.placement_area_resume;
    rapidjson::Document macro_seed_qor;
    macro_seed_qor.Parse(m.qor.c_str());
    if (macro_seed_qor.HasMember("gp_converged") && macro_seed_qor["gp_converged"].GetBool()) {
      cell_options.density_weight_seed = m.gp_density_weight;
    }
    cell_options.fp_pin_adjust = false;
    cell_options.macro_pin_adjust = false;
    cell_options.final_cells = false;
    cell_options.macro_mode = "none";
    cell_options.macro_snap = false;
    cell_options.macro_align_weight = 0;
    cell_options.macro_cell_density_weight = 0;
    cell_options.macro_density_pull_weight = 0;
    cell_options.floorplan = frame;
    cell_options.iterations = options.final_iterations ? options.final_iterations : options.iterations;
    return cell_options;
  };
  Macro_stage stage;
  stage.solve = [&](hhds::GraphLibrary& result, const Options& settings) { return place_single(source, result, settings); };
  // Probe in scratch before the production solve of movable macros. Only the
  // selected sparse seed crosses this boundary. Production keeps its full GP
  // budget. With fixed macros the stage is itself the start of the cells.
  const bool learned = fixed_frame ? learn_start(source, macro_options, &stage) : learn_macros(source, macro_options, final_input);
  if (!stage.placed) {
    stage.library = std::make_unique<hhds::GraphLibrary>();
    stage.placed = stage.solve(*stage.library, macro_options);
  }
  auto& macro = *stage.placed;
  auto& macro_library = stage.library;
  if (!macro.kept_macros && !learned) {
    search_macro_arrangements(source, options, macro_options, final_input, macro, macro_library);
  }
  const auto macro_end = std::chrono::steady_clock::now();
  const auto staged_halo = resolved_macro_halo(options, tech.sites.at(macro.floorplan.rows.front().site).height);
  Channel_refinement channels;
  if (options.channel_refine) {
    rapidjson::Document report;
    report.Parse(macro.qor.c_str());
    const bool pdn = report.IsObject() && report.HasMember("macro_pdn") && report["macro_pdn"].HasMember("active") && report["macro_pdn"]["active"].GetBool();
    const bool authored = options.metadata
                          && (!options.metadata->select("livehd.placement.state", source.get_name()).empty()
                              || !options.metadata->select("livehd.placement.hints", source.get_name()).empty()
                              || !options.metadata->select("livehd.placement.chunk_guidance", source.get_name()).empty()
                              || !options.metadata->select("livehd.placement.chunk_plan", source.get_name()).empty());
    // A single automatically generated home spans the core. Multiple homes
    // can constrain macro origins independently of the row bounds.
    bool fenced = false;
    if (macro.accepted_chunk_plan) {
      rapidjson::Document plan;
      plan.Parse(macro.accepted_chunk_plan->c_str());
      fenced = !plan.IsObject() || !plan.HasMember("chunks") || !plan["chunks"].IsArray() || plan["chunks"].Size() != 1;
    }
    channels = refine_channels(tech, macro.floorplan, options, !pdn && !authored && !fenced && !macro_options.macro_legalize_cells && !macro.kept_macros);
    if (channels.moved) {
      // Keep the GP snapshot (and its QoR) available for comparison. The
      // published macro DEF must match the frame handed to the cell solve.
      const auto path = macro_options.output_dir + "/out.def";
      fs::rename(path, macro_options.output_dir + "/before_channels.def");
      ph::write_def(macro.floorplan, path);
      const auto state_path = macro_options.output_dir + "/metadata.json";
      auto state = metadata::Bundle::read(state_path);
      set_macro_state(state, std::string(source.get_name()), tech, macro.floorplan);
      state.write(state_path);
    }
  }
  int fixed_macros = 0;
  auto cell_options = final_input(macro, macro_options.output_dir, fixed_macros);
  if (learned && fixed_frame) {
    after_quick_solve(cell_options);
  }
  if (channels.cell_halo) {
    cell_options.cell_halo = channels.cell_halo;
    cell_options.legroute_options.macro_halos = channels.macro_halos;
    cell_options = final_cell_options(cell_options);
  }
  if (fixed_macros && options.on_macro_handoff) {
    options.on_macro_handoff(cell_options);
  }
  flow_trace::stage("final_plan");
  auto result = place_single((macro.fp_resized_cells || macro.fp_repair_edits) ? *macro.graph : source, library, cell_options, release_source);
  result.channel_halo = channels.cell_halo;
  result.macro_halos = channels.macro_halos;
  result.fp_resized_cells = macro.fp_resized_cells;
  result.fp_repair_edits = macro.fp_repair_edits;
  result.kept_macros = macro.kept_macros;
  {
    // macro.pdn is decided by the macro plan (the final pass only reads the level off the fixed frame): report the
    // plan's request, level and attempts.
    rapidjson::Document macro_qor, final_qor;
    macro_qor.Parse(macro.qor.c_str());
    final_qor.Parse(result.qor.c_str());
    if (macro_qor.IsObject() && final_qor.IsObject() && macro_qor.HasMember("macro_pdn")) {
      auto& allocator = final_qor.GetAllocator();
      final_qor.RemoveMember("macro_pdn");
      final_qor.AddMember("macro_pdn", rapidjson::Value(macro_qor["macro_pdn"], allocator), allocator);
      rapidjson::StringBuffer buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      final_qor.Accept(writer);
      result.qor = buffer.GetString();
      if (!options.output_dir.empty()) {
        std::ofstream qor(options.output_dir + "/qor.json");
        if (!(qor << result.qor << '\n')) {
          throw std::runtime_error("cannot write staged macro.pdn QoR");
        }
      }
    }
  }
  if (options.macro_magnet.enabled) {
    for (const auto* artifact : {"magnet.json", "macro_animation.html"}) {
      fs::copy_file(macro_options.output_dir + "/" + artifact, options.output_dir + "/" + artifact, fs::copy_options::overwrite_existing);
    }
    rapidjson::Document macro_qor, final_qor;
    macro_qor.Parse(macro.qor.c_str());
    final_qor.Parse(result.qor.c_str());
    if (macro_qor.HasMember("macro_magnet")) {
      auto& allocator = final_qor.GetAllocator();
      final_qor.AddMember("macro_magnet", rapidjson::Value(macro_qor["macro_magnet"], allocator), allocator);
      rapidjson::StringBuffer buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      final_qor.Accept(writer);
      result.qor = buffer.GetString();
      std::ofstream qor(options.output_dir + "/qor.json");
      if (!(qor << result.qor << '\n')) {
        throw std::runtime_error("cannot write staged magnet QoR");
      }
    }
  }
  const auto end = std::chrono::steady_clock::now();
  const auto seconds = [](auto a, auto b) { return std::chrono::duration<double>(b - a).count(); };
  auto text = std::format(
      R"({{"schema_version":1,"mode":"{}","centroid_snap":{},"macro_snap":{},"macro_detailed":{},"macro_legalize_cells":{},"final_independent_timing":{},"final_centroid_anchors":false,"fixed_macros":{},"macro_source_hpwl_um":{},"final_hpwl_um":{},"macro_source_seconds":{},"final_cells_seconds":{}}})",
      options.fp_place ? "floorplan-macro-cells" : "macro-cells", options.fp_snap_enabled, options.macro_snap, macro_options.macro_detailed_place,
      macro_options.macro_legalize_cells, options.final_independent_timing, fixed_macros,
      [&] {
        rapidjson::Document q;
        q.Parse(macro.qor.c_str());
        return q["hpwl_um"].GetDouble();
      }(),
      [&] {
        rapidjson::Document q;
        q.Parse(result.qor.c_str());
        return q["hpwl_um"].GetDouble();
      }(),
      seconds(start, macro_end), seconds(macro_end, end));
  if (options.channel_refine) {
    text.pop_back();
    text += std::format(R"(,"channel_moves":{},"channel_displacement_dbu":{}}})", channels.moved, channels.displacement_dbu);
    if (!channels.macro_halos.empty()) {
      rapidjson::StringBuffer buffer;
      rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
      w.StartObject();
      for (const auto& [name, h] : channels.macro_halos) {
        w.Key(name.c_str());
        w.StartObject();
        w.Key("halo_dbu");
        w.StartArray();
        for (auto side : {h.left, h.bottom, h.right, h.top}) {
          w.Int64(side);
        }
        w.EndArray();
        w.Key("bypass_nets");
        w.StartArray();
        for (auto n : channels.bypass_nets.at(name)) {
          w.Uint(n);
        }
        w.EndArray();
        w.EndObject();
      }
      w.EndObject();
      text.pop_back();
      text += std::format(R"(,"macro_halos":{}}})", buffer.GetString());
    }
  }
  if (cell_options.cell_halo) {
    text.pop_back();
    text += std::format(R"(,"macro_halo_um":[{},{}],"cell_halo_um":[{},{}]}})", staged_halo.first, staged_halo.second, cell_options.cell_halo->first,
                        cell_options.cell_halo->second);
  }
  std::ofstream out(options.output_dir + "/flow.json");
  if (!(out << text << '\n')) {
    throw std::runtime_error("cannot write staged placement report");
  }
  return result;
}
// synth.place.fp=auto: the floorplan stage runs only for a design whose
// flop+memory area is dominated by repeated hierarchy (fp_repetition.hpp).
// Fresh full placement decides; ECO/seed/placed-context and h2d calls never
// start a floorplan, so auto resolves to off there without detection. The
// native GP pin-timing experiment rejects a floorplan stage, so auto is off
// there as well.
static Result place_fp_auto(hhds::Graph& source, hhds::GraphLibrary& library, const Options& requested, const std::function<void()>& release_source) {
  if (requested.fp_chunks && requested.fp_auto && !requested.fp_place) {
    auto resolved = requested;
    resolved.fp_auto = false;
    return place_requested(source, library, resolved, release_source);
  }
  if (!requested.fp_auto) {
    return place_requested(source, library, requested, release_source);
  }
  if (requested.fp_place) {  // an explicit floorplan request overrides the auto default
    auto forced = requested;
    forced.fp_auto = false;
    return place_requested(source, library, forced, release_source);
  }
  auto resolved = requested;
  resolved.fp_auto = false;
  std::string report;
  if (requested.full && !requested.previous && !requested.timing_seed && !requested.retain_placement && !requested.cell_stage && requested.macro_mode == "none"
      && !requested.native_gp_timing && !requested.lefs.empty()) {
    auto auto_options = requested.fp_auto_options;
    auto_options.fp_min_macros = requested.fp_min_macros;  // what candidate discovery will accept
    auto_options.fp_min_copies = requested.fp_min_copies;
    const auto& tech = requested.technology().lef;
    const auto decision = detect_fp_repetition(fp_repetition_design(source, tech, requested.liberty), auto_options);
    resolved.fp_place = decision.enabled;
    resolved.fp_partition_optional = decision.enabled;
    report = fp_rep_json(decision, auto_options);
    livehd::diag::stat("pass.place", "fp-auto", "progress")
        .msg("synth.place.fp=auto: floorplan {} (repeated flop+memory share {:.1f}%, as floorplan candidates {:.1f}%)", decision.enabled ? "on" : "off",
             100 * decision.share, 100 * decision.candidate_share)
        .emit();
    if (!requested.output_dir.empty()) {
      fs::create_directories(requested.output_dir);
      std::ofstream out(requested.output_dir + "/fp_auto.json");
      if (!(out << report << '\n')) {
        throw std::runtime_error("cannot write fp_auto.json");
      }
    }
  }
  auto result = place_requested(source, library, resolved, release_source);
  if (!report.empty()) {
    result.fp_auto = report;
    rapidjson::Document qor, detail;
    qor.Parse(result.qor.c_str());
    detail.Parse(report.c_str());
    if (qor.IsObject() && detail.IsObject()) {
      qor.AddMember("fp_auto", rapidjson::Value(detail, qor.GetAllocator()), qor.GetAllocator());
      rapidjson::StringBuffer buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      qor.Accept(writer);
      result.qor = buffer.GetString();
      if (!requested.output_dir.empty()) {
        std::ofstream out(requested.output_dir + "/qor.json");
        if (!(out << result.qor << '\n')) {
          throw std::runtime_error("cannot write placement QoR");
        }
      }
    }
  }
  return result;
}
std::string released_ports(const hhds::Graph& top) {
  std::string names;
  for (const auto& pair : livehd::graph_util::release_pairs(top)) {
    names += std::format("{}{} `{}`", names.empty() ? "" : ", ", pair.input ? "tested input" : pair.pad.empty() ? "output" : "inout", pair.value);
  }
  return names;
}

Result place(hhds::Graph& source, hhds::GraphLibrary& library, const Options& requested, const std::function<void()>& release_source) {
  if (const auto ports = released_ports(source); !ports.empty()) {
    throw std::invalid_argument("no cell drives or tests high impedance: " + ports);
  }
  auto result = place_fp_auto(source, library, requested, release_source);
  if (requested.gui) {
    // The session ends on the placement the flow produced (cells by name; the IO pads are already where the frames left them).
    std::vector<std::tuple<std::string, double, double>> placed;
    placed.reserve(result.floorplan.components.size());
    for (const auto& c : result.floorplan.components) {
      placed.emplace_back(c.name, double(c.place.x), double(c.place.y));
    }
    requested.gui->set_result(placed);
  }
  return result;
}
}  // namespace livehd::placement
