// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>
#include <format>
#include <stdexcept>

#include "core/json_util.hpp"
#include "core/worker_pool.hpp"
#include "graph_library_singleton.hpp"
#include "timer.hpp"

namespace livehd::ssyn {
namespace {
using Graphs = hhds::GraphLibrary;
// One replacement, on every window it applies to.
struct Edit {
  std::vector<Window> windows;
  Plan plan;
  std::string stage;
  std::optional<Score> rank;  // absent: only a full bind can time it
};
std::string summary(const Score& s) {
  return std::format(R"({{"area":{},"virtual_buffers":{},"wns_ps":{},"tns_ps":{},"endpoints":{},"violations":{},"over":{},"unresolved":{},"unsupported":{}}})",
                     s.area, s.buffer_count, std::isfinite(s.worst) ? std::to_string(s.worst) : "null",
                     std::isfinite(s.total) ? std::to_string(s.total) : "null", s.endpoints.size(), s.violations, s.over, s.unresolved, s.unsupported);
}
void append(std::string& list, std::string_view text) {
  if (!list.empty()) {
    list += ',';
  }
  list += text;
}
std::vector<Change> changes_of(const std::vector<const Window*>& windows, const Plan& plan) {
  std::vector<Change> changes;
  for (const auto* w : windows) {
    changes.emplace_back(w, &plan);
  }
  return changes;
}
}  // namespace

// Every epoch binds the design once. Trials that pay stay in the timing
// engine, so the next windows see their effect without another bind. One full
// bind of the edited hierarchy then checks and publishes the whole epoch.
Result optimize(Graphs& library, const std::string& top, const fast::Report_inputs& in, const tmap::Match_library& cells, const Options& options) {
  // Fixed sizes give every window the same turn at any job count.
  constexpr unsigned kBatch = 4, kConeBatch = 16, kEpochEdits = 64, kChecks = 4;
  Result result;
  Library lib(cells);
  std::unique_ptr<Graphs> owner;
  auto* current = &library;
  auto timer = std::make_unique<Timer>(*current->find_io(top)->get_graph(), in, cells, options);
  const auto seed = timer->initial;
  const double period = timer->period;
  const auto failing = static_cast<double>(std::ranges::count_if(seed.endpoints, [](const auto& e) { return e.second.setup < 0; }));
  const unsigned reserve = std::min(kChecks, options.calls / 2);
  const auto trials_left = [&] { return options.calls - reserve > result.calls ? options.calls - reserve - result.calls : 0; };
  std::string details, accepted, checks;
  Covered covered;
  unsigned full = 0, revision = 0, skip = 0;
  bool exhausted = false;

  // Install a prefix of the edits on a private copy, bind it and compare.
  struct Bound {
    std::unique_ptr<Graphs> graphs;
    std::unique_ptr<Timer> timer;
    Covered inserted;
  };
  const auto check = [&](std::span<const Edit> edits, const Score* rank) -> std::optional<Bound> {
    Bound next;
    next.graphs = std::make_unique<Graphs>();
    if (!copy_with_callees(*next.graphs, *current, top)) {
      throw std::runtime_error("SSyn failed to copy the mapped hierarchy");
    }
    Instances instances;
    for (const auto& edit : edits) {
      for (const auto& w : edit.windows) {
        if (!install(*next.graphs, lib, w, edit.plan, ++revision, next.inserted, instances)) {
          return {};
        }
      }
    }
    ++full;
    ++result.calls;
    next.timer = std::make_unique<Timer>(*next.graphs->find_io(top)->get_graph(), in, cells, options);
    const auto& score = next.timer->initial;
    const bool legal = next.timer->period == period && admissible(score, seed) && admissible(score, timer->initial);
    const bool keep = legal && better(score, timer->initial, period, failing);
    std::string stages, masters;
    if (edits.size() == 1) {
      for (const auto& step : edits.front().plan.steps) {
        masters += lib.types.at(step.type).name + " ";
      }
    }
    append(checks, std::format(R"({{"stage":"{}","edits":{},"types":"{}","legal":{},"kept":{},"rank":{},"full":{}}})", edits.back().stage, edits.size(),
                               json_util::escape(masters), legal, keep, rank ? summary(*rank) : "null", summary(score)));
    if (!keep) {
      return {};
    }
    return next;
  };

  while (!exhausted && result.windows < options.windows && trials_left()) {
    Selector selector(timer->timing, lib, options, covered);
    std::vector<Edit> edits;
    std::vector<Score> states;  // after each kept edit
    std::optional<Edit> direct;
    auto live = timer->initial;
    live.endpoints.clear();
    // Without cones a later call can select edited cells again: end there.
    while (result.windows < options.windows && trials_left() && edits.size() < kEpochEdits && (options.cones || edits.empty())) {
      auto round = options;
      round.windows = std::min(options.cones ? kConeBatch : kBatch, options.windows - result.windows);
      const auto windows = selector.next(round, skip);
      if (windows.size() < round.windows) {
        exhausted = true;
      }
      if (windows.empty()) {
        break;
      }
      std::vector<Options> effort(windows.size(), round);
      if (options.cones) {
        for (unsigned i = 0; i < windows.size(); ++i) {
          const auto& w = windows[i];
          for (const auto& name : w.names) {
            covered.emplace(w.module, name);
          }
          auto& budget = effort[i];
          // Leave space for replication and an output driver. Spend most
          // conflicts near the critical path, less on area-only windows.
          budget.slots = std::min<unsigned>(budget.slots, w.names.size() + 2);
          if (w.sharing_limit < 4) {
            budget.conflicts = std::max(1u, budget.conflicts / (w.sharing_limit == 3 ? 2 : 4));
          }
        }
      }
      std::vector<Search> runs(windows.size());
      parallel_for_each(windows.size(), std::min<size_t>(in.threads, windows.size()),
                        [&] { return [&](size_t i) { runs[i] = solve(windows[i], lib, effort[i]); }; });
      std::vector<bool> edited(windows.size());
      const auto kept_before = edits.size();
      for (unsigned i = 0; i < windows.size(); ++i) {
        const auto& w = windows[i];
        auto& run = runs[i];
        const unsigned before = result.calls;
        ++result.windows;
        // Equal output functions on disjoint windows allow one joint trial.
        std::vector<const Window*> tied{&w};
        if (!w.truth.empty()) {
          for (unsigned j = i + 1; j < windows.size(); ++j) {
            if (!edited[j] && windows[j].count() == w.count() && windows[j].truth == w.truth) {
              tied.push_back(&windows[j]);
            }
          }
        }
        // Share the calls among all windows still to come.
        const unsigned share = exhausted ? windows.size() - i : options.windows - result.windows + 1;
        const unsigned quota = edited[i] ? 0 : (trials_left() + share - 1) / share;
        unsigned limit = run.encoder ? quota - quota / 5 : quota;
        std::optional<Score> local;
        Plan best_plan;
        std::optional<Edit> best;
        const auto evaluate = [&](const Plan& plan, const Candidate& candidate, const std::vector<const Window*>& group) {
          if (result.calls - before >= limit) {
            return;
          }
          const auto copies = [&] {
            std::vector<Window> all;
            for (const auto* x : group) {
              all.push_back(*x);
            }
            return all;
          };
          // Constants have no driving pin in the incremental engine. Reserve
          // a full rebind for one such structure without inventing a rank.
          const auto constant = [&](unsigned src) { return src >= w.count() && src < w.net(0); };
          if (std::ranges::any_of(plan.outputs, constant)
              || std::ranges::any_of(plan.steps, [&](const auto& step) { return std::ranges::any_of(step.pins, constant); })) {
            if (!direct || plan.steps.size() < direct->plan.steps.size()) {
              direct = Edit{copies(), plan, candidate.stage, {}};
            }
            return;
          }
          ++result.calls;
          const auto score = trial(*timer, lib, changes_of(group, plan));
          if (!score || !std::isfinite(score->worst) || !std::isfinite(score->total) || !std::isfinite(score->area)) {
            return;
          }
          if (!local || ranks_before(*score, *local, period, failing)) {
            local = *score;
            best_plan = candidate.plan;
          }
          if (score->legal && better(*score, best ? *best->rank : live, period, failing)) {
            best = Edit{copies(), plan, candidate.stage, *score};
          }
        };
        const auto consider = [&](const Candidate& candidate) {
          const auto sized = size_plan(w, lib, timer->timing.bound().netlist->types(), candidate.plan);
          if (tied.size() > 1) {
            evaluate(sized, candidate, tied);
          }
          evaluate(sized, candidate, {&w});
          if (sized != candidate.plan) {
            evaluate(candidate.plan, candidate, {&w});
          }
        };
        const auto count = run.candidates.size();
        size_t next = 0;
        while (next < count && result.calls - before < limit) {
          consider(run.candidates[next++]);
        }
        if (local && run.encoder) {
          refine(run, w, lib, best_plan, local->path);
        }
        run.encoder.reset();
        limit = quota;
        for (size_t k = count; k < run.candidates.size() && result.calls - before < limit; ++k) {
          consider(run.candidates[k]);
        }
        while (next < count && result.calls - before < limit) {
          consider(run.candidates[next++]);
        }
        if (best) {
          // The same trial again, this time left in place.
          std::vector<const Window*> group;
          for (const auto& x : best->windows) {
            group.push_back(&x);
          }
          if (const auto now = trial(*timer, lib, changes_of(group, best->plan), true)) {
            live.worst = now->worst;
            live.total = now->total;
            live.area = now->area;
            for (unsigned j = i; j < windows.size(); ++j) {
              edited[j] = edited[j]
                          || std::ranges::any_of(best->windows, [&](const auto& x) { return x.module == windows[j].module && x.names == windows[j].names; });
            }
            states.push_back(live);
            edits.push_back(std::move(*best));
          }
        }
        std::string extra;
        if (options.cones) {
          std::string names;
          for (const auto& name : w.names) {
            append(names, std::format(R"("{}")", json_util::escape(name)));
          }
          extra
              = std::format(R"("root":"{}","slack_ps":{},"sharing_limit":{},"shared":{},"slots":{},"conflicts":{},"members":[{}],)", json_util::escape(w.root),
                            std::isfinite(w.slack) ? std::to_string(w.slack) : "null", w.sharing_limit, w.shared, effort[i].slots, effort[i].conflicts, names);
        }
        std::string counts;
        for (auto n : run.models_by_depth) {
          append(counts, std::to_string(n));
        }
        append(
            details,
            std::format(
                R"({{{}"module":"{}","inputs":{},"outputs":{},"cells":{},"instances":{},"depth":{},"logic_depth":{},"repair_depth":{},"first_depth":{},"models_by_depth":[{}],"bindings":{},"proposal_limit":{},"solves":{},"free_solves":{},"rows":{},"rejected":{},"limited":{},"no_cover":{},"bounded_unsat":{},"models":{},"timed":{},"edited":{},"first_ms":{},"sat_ms":{},"search_ms":{}}})",
                extra, json_util::escape(w.module), w.count(), w.outputs.size(), w.names.size(), w.occurrences.size(), w.depth, w.logic_depth, w.repair_depth,
                run.first_depth, counts, run.bindings, options.proposals && run.bindings == options.proposals, run.solves, run.free_calls, run.rows,
                run.rejected, run.limited, run.no_cover, run.infeasible, run.candidates.size(), result.calls - before, bool(edited[i]), run.first_ms,
                run.sat_ms, run.elapsed_ms));
      }
      if (edits.size() == kept_before && !options.cones) {
        if (direct) {
          break;
        }
        skip += windows.size();
      }
      if (exhausted) {
        break;
      }
    }
    // Setup trials decide what enters the epoch. Only a legal full bind leaves
    // it. If the whole set fails, look for a shorter prefix that holds.
    std::optional<Bound> bound;
    size_t held = 0;
    if (direct && result.calls < options.calls
        && std::ranges::none_of(
            edits,
            [&](const auto& e) {
              return std::ranges::any_of(e.windows, [&](const auto& x) {
                return std::ranges::any_of(direct->windows, [&](const auto& y) { return x.module == y.module && x.names == y.names; });
              });
            })) {
      auto with = edits;
      with.push_back(*direct);
      bound = check(with, nullptr);
      held = bound ? with.size() : 0;
      if (bound) {
        append(accepted, std::format(R"("{}")", direct->stage));
      }
    }
    auto size = edits.size();
    for (unsigned attempt = 0; !bound && size && attempt < kChecks && result.calls < options.calls; ++attempt, size /= 2) {
      bound = check(std::span(edits).first(size), &states[size - 1]);
      held = bound ? size : 0;
    }
    if (!bound) {
      if (edits.empty() && !direct) {
        break;
      }
      // Go on from the published design with the windows not tried yet.
      timer->undo();
      if (!options.cones) {
        skip += kBatch;
      }
      continue;
    }
    for (size_t i = 0; i < std::min(held, edits.size()); ++i) {
      append(accepted, std::format(R"("{}")", edits[i].stage));
    }
    result.commits += held;
    // A rewrite changes instance names. Retire the replacements too,
    // except on failing designs where another depth sweep can close timing.
    if (options.cones && bound->timer->initial.worst >= 0) {
      covered.merge(bound->inserted);
    }
    skip = 0;
    exhausted = false;
    timer = std::move(bound->timer);
    owner = std::move(bound->graphs);
    current = owner.get();
  }
  result.json = std::format(
      R"({{"windows":{},"calls":{},"full_trials":{},"commits":{},"timer_limit":{},"window_limit":{},"before":{},"after":{},"stages":[{}],"search":[{}],"trials":[{}]}})",
      result.windows, result.calls, full, result.commits, !trials_left(), result.windows >= options.windows, summary(seed), summary(timer->initial), accepted,
      details, checks);
  timer.reset();
  if (owner) {
    const auto gids = library.all_gids();
    for (auto gid : gids) {
      library.delete_graphio(library.find_io(gid));
    }
    if (!copy_with_callees(library, *owner, top)) {
      throw std::runtime_error("SSyn cannot publish optimized hierarchy");
    }
  }
  return result;
}
}  // namespace livehd::ssyn
