// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "lhd.hpp"
#include "lhd_formal_lean.hpp"
#include "query.hpp"

namespace lhd {

// One unit run on every implementation of its meaning that LiveHD has, from the
// same inputs. `lhd formal verify` proves goals with the solver's encoding
// (livehd::lec). The same unit, lowered for Lean (lower_lean_goals), is run by:
//
//   model   the Lean model the goals are stated over (`<Unit>_comb`/`<Unit>_next`
//           of `<Unit>_Lgraph.lean`, the `legacy` export), stepped by `lean --run`
//   ir vc fp
//           LiveHD's Lean simulators on the certificate of the same graph
//           (`<Unit>.dcert`, the `verified_compiler` export), through cert_run;
//           each is proved to follow the certificate's semantics
//   sim     `lhd sim` on the same graph, saved as an lg: library
//
// Every route reports the outputs of each cycle before the edge, which is the
// cycle `out i s n` of the goals reads.
struct Replay_stim {
  std::vector<std::map<std::string, std::string>> cycles;  // input -> decimal value; an input left out is 0
  // The start contents of each array (index into Formal_replay::start_mems()):
  // address -> decimal value, every entry that is not 0. An array left out starts at 0.
  std::map<size_t, std::map<uint64_t, std::string>> images;
};

struct Replay_run {
  std::string route;
  std::string error;                                      // why the route did not run; empty when it ran
  std::vector<std::map<std::string, std::string>> steps;  // output -> decimal value, per cycle
};

class Formal_replay {
public:
  // `goals` is a lowering of its own (the replay changes it for a broken
  // encoding); `dir` is a scratch folder the replay owns. `routes` lists what
  // to run; `broken` names a copy of the unit (model, cert or sim) whose goal
  // outputs are inverted (a test of the check itself: `formal.replay_break`).
  Formal_replay(Options& opts, Result& res, Lean_goals goals, std::string unit, std::string dir, std::vector<std::string> routes, std::string broken);

  [[nodiscard]] std::vector<Replay_run> run(const Replay_stim& stim, const std::string& tag);
  // Every stimulus on every route, each Lean route in one process for all of
  // them (loading the Lean build is most of a route's time). Index: stimulus, route.
  [[nodiscard]] std::vector<std::vector<Replay_run>> run_all(const std::vector<Replay_stim>& stims, const std::string& tag);

  [[nodiscard]] const std::vector<std::pair<std::string, int>>& inputs() const { return inputs_; }  // name, bits; no clock
  [[nodiscard]] const std::vector<std::string>& outputs() const { return outputs_; }
  [[nodiscard]] const Lean_goals& goals() const { return goals_; }
  // Each register of the unit, read through an input that gives its start value
  // in cycle 0 (`lhd_replay_start` high): its names as the solver keys them,
  // whether a reset sets it, and the input.
  struct Start_reg {
    std::string name;
    std::vector<std::string> keys;  // canon_flop_name of its node and pin names
    std::string port;
    int bits = 1;
    bool no_reset = false;
  };
  static constexpr std::string_view k_start = "lhd_replay_start";
  [[nodiscard]] const std::vector<Start_reg>& start_regs() const { return start_regs_; }
  // The arrays (memories) of the unit. Every route starts one that holds state
  // and no reset sets from a stimulus's image (`loaded`): the replay's copy
  // reads its power-on contents from a file (`std.readmemh`), which lhd sim
  // reads at power-on, cert_run gets as `load:<file>:mem<k>` and the model
  // route writes into the state before cycle 0.
  struct Start_mem {
    std::string name;  // node name, as the solver's trace names it
    int size = 0;
    int bits = 0;
    bool loaded = false;  // its start comes from the image
    bool reset = false;   // a reset sets it: its start does not matter
    std::string why;      // when neither: why its start stays open
    std::string image;    // the file the copy for lhd sim reads at power-on
    int cert_mem = -1;    // its index in the certificate (`_io.json` memories)
    std::string model_field;
    int aw = 1;  // address and data widths of the certificate's memory
    int dw = 1;
  };
  [[nodiscard]] const std::vector<Start_mem>& start_mems() const { return start_mems_; }
  // Registers no reset sets whose start the replay cannot give (a fluid flop,
  // a register of several stages): they start at 0.
  [[nodiscard]] const std::vector<std::string>& unstarted() const { return unstarted_; }
  // A route that cannot run here, and why.
  [[nodiscard]] const std::map<std::string, std::string>& unavailable() const { return unavailable_; }
  [[nodiscard]] const std::vector<std::string>& routes() const { return routes_; }

private:
  std::vector<Replay_run> run_model_all(const std::vector<Replay_stim>& stims, const std::string& tag);
  std::vector<std::vector<Replay_run>> run_cert_all(const std::vector<std::string>& routes, const std::vector<Replay_stim>& stims, const std::string& tag);
  Replay_run run_sim(const Replay_stim& stim, const std::string& tag);
  [[nodiscard]] int lean(const std::string& args, const std::string& log) const;

  Options& opts_;
  Result& res_;
  Lean_goals goals_;
  std::string unit_;
  std::string base_;
  std::string dir_;
  std::vector<std::string> routes_;
  std::string broken_;
  std::vector<std::pair<std::string, int>> inputs_;
  std::vector<std::string> outputs_;
  std::vector<Start_reg> start_regs_;
  std::vector<Start_mem> start_mems_;
  std::vector<std::string> unstarted_;
  std::map<std::string, std::string> unavailable_;
  std::map<std::string, std::string> model_inputs_;   // port -> field of `<Unit>_in`
  std::map<std::string, std::string> model_outputs_;  // port -> field of `<Unit>_out`
  std::map<std::string, std::string> model_state_fields_;  // RTL name -> field of `<Unit>_state`
  std::string model_init_ = "default";                     // the model's start state
  bool model_state_ = false;
  std::string lean_path_;
  std::string toolchain_dir_;
  std::string cert_run_;
  std::string lean_ = "lean";  // formal.replay_lean
  std::string graph_name_;
};

// The replay of one refuted goal's counterexample.
struct Goal_replay {
  const livehd::lec::Prop_result* prop = nullptr;
  std::string goal;                           // its output port in the lowered unit
  std::string verdict;                        // agree | disagree | inconclusive | skipped
  std::string detail;                         // one line, for the result
  std::map<std::string, std::string> routes;  // route -> what it saw
};

// Replays every refuted goal that carries a trace on the routes of `replay`:
// the goal must fail at the refuted cycle and hold at every checked cycle
// before it, every `assume_nocheck` must hold up to it, and every route must
// give the same outputs from the end of reset on. Prints one line per goal.
[[nodiscard]] std::vector<Goal_replay> replay_refuted(Formal_replay& replay, const livehd::lec::Verify_result& r);

// The sign-off's consistency check: `traces` random input sequences of `cycles`
// cycles each (after `reset` cycles of reset), from `seed`, on every route;
// returns each difference between routes, and what was run in `summary`.
[[nodiscard]] std::vector<std::string> replay_consistency(Formal_replay& replay, int traces, int cycles, int reset, uint64_t seed, std::string& summary);

// JSON object for a goal's replay, for formal_report.json.
[[nodiscard]] std::string goal_replay_json(const Goal_replay& g);

}  // namespace lhd
