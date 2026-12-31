// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The steps of `lhd synth`: one table of stable step names, the manifests a run writes
// under <workdir>/steps/, the entry checkpoints a restart reads, and the option-to-step rule that decides which
// options a restart may change. The kernel owns the flow; this file owns the bookkeeping and the validation.
//
// A run with lhd.steps=light|full writes, for every step of the table:
//   <workdir>/steps/<NNN>-<name>/manifest.json   status done|skipped|failed, the options the step depends on, the binary,
//                                                 deterministic counters, statistics (seconds; never hashed or compared)
//   <workdir>/steps/<NNN>-<name>/entry/          only for a step with an entry checkpoint: the state at the step's entry
//                                                 (entry.json lists its files, owned or referenced, with their hashes)
//   <workdir>/steps/index.json                   ordered list of the manifests, rewritten atomically
// A restart (--from S, --only S) loads S's entry after checking that (1) every semantic option read before S has the
// value the entry was written with, (2) every file of the entry still has its hash, (3) no earlier step ran again after
// the entry was written (generations), and (4) under --strict-binary, the binary is the same.

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lhd::steps {

struct Step_def {
  std::string_view name;     // the stable key: CLI, manifests, directory names
  uint16_t         ordinal;  // sort order (and an accepted CLI spelling); never a key
  // The result.json phase whose end marks the step done; empty: the kernel marks it (mark_done).
  std::string_view phase;
  bool             entry;  // an entry checkpoint exists: --from/--only accept the step
  std::string_view summary;
  // --from reruns the flow from its start: the steps before this one are cheap through their own caches (compile,
  // abc_cache), and the run-start snapshot of the IO store (the 010 entry) makes the rerun repeat the recorded run.
  bool             rerun = false;
};
std::span<const Step_def> table();
// The step a retired step name became (the names before the category grouping), "" for any other name.
std::string_view retired_step(std::string_view name);
// By name or by ordinal ("170"); nullptr when unknown.
const Step_def*           find(std::string_view name_or_ordinal);
// "final_plan.clock_tree (170), signoff.timing (240)": the steps --from/--only accept, for error hints.
std::string               restartable_names();
// Where `--from step` starts: the step itself when it has an entry checkpoint (or reruns), else the nearest such step
// before it (the steps in between run again, from that state). nullptr when none.
const Step_def*           restart_point(std::string_view name_or_ordinal);

// What a restart does with an output of the recorded command: write it again, keep it as it is still right, or leave it behind with
// the netlist of an earlier mapping.
enum class Output { write, keep, stale };
// `mapped`: a lg: or verilog: output that a stop at the mapping wrote. It holds the synthesis netlist, as every synth-lg: does. Only a
// run that maps again changes that netlist, and only one that stops there again writes it to `mapped`: a longer run ends with another.
Output restart_output(std::string_view kind, bool mapped, std::string_view from, std::string_view until);

enum class Option_class { semantic, step_local, nonsemantic };
struct Option_reader {
  std::string_view first_reader;  // a step name of the table
  Option_class     cls;
};
// The first step that reads an option key (prefix rules; an unlisted key is semantic and read by the first step).
Option_reader option_reader(std::string_view key);

// Options that are on by default only in a run that has something for them, with the value that turns each one off. A record
// leaves out that value, not the registered default, which was off too when the first records were written. So it tells what the
// run does, whatever the defaults of the build are.
std::span<const std::pair<std::string_view, std::string_view>> off_values();

// The value that turns `key` off; empty for an option that is not one of them.
std::string_view off_value(std::string_view key);

enum class Mode { off, light, full };
std::optional<Mode> parse_mode(std::string_view text);
std::string_view    mode_name(Mode);

struct Run_plan {
  std::string        from;                   // canonical step name, or empty
  std::string        until;                  // canonical step name, or empty
  bool               only          = false;  // --only S: from == until == S
  bool               list          = false;  // --list-steps
  bool               strict_binary = false;  // a different binary is an error, not a warning
  std::string        rerun;      // --from a rerun step (compile, pass.color, pass.abc): a full run from the start
  std::string        asked;      // the --from step as given, when it starts at an earlier restart point
  [[nodiscard]] bool any() const { return list || only || !from.empty() || !until.empty() || !rerun.empty(); }
};

// The error classes of a refused restart: "usage" (unknown step, a step that cannot restart), "checkpoint" (missing,
// stale or mismatched checkpoint: the options, a file, the binary), "step_retry" (the step asked for an earlier one).
struct Step_error : std::runtime_error {
  std::string cls, hint;
  Step_error(std::string c, const std::string& msg, std::string h)
      : std::runtime_error(msg), cls(std::move(c)), hint(std::move(h)) {}
};

// Thrown by the kernel after the --until step: the run stops with every output so far written.
struct Stop_after {
  std::string step;
};

using Option_list = std::vector<std::pair<std::string, std::string>>;  // sorted key -> effective value

// The option list a step depends on: the semantic options whose first reader is before `ordinal` (or at it, when
// `inclusive`). Input: the effective options of the run (every given key, last value wins, with file contents hashed
// into the value; defaults and off_values() dropped by the caller).
Option_list options_before(const Option_list& effective, uint16_t ordinal, bool inclusive);
uint64_t    hash_options(const Option_list& options);

uint64_t    hash_bytes(std::string_view bytes, uint64_t seed = 1021);
// A file's content; a directory's files (relative path and content, sorted). 0 when the path does not exist.
uint64_t    hash_path(const std::filesystem::path& path, uint64_t* bytes = nullptr);
std::string hex(uint64_t value);
// woothash of the running executable, computed once per process.
uint64_t    binary_hash();

struct File_entry {
  std::filesystem::path path;  // owned paths are relative to the entry, references are used as recorded
  bool                  ref = false;
};

struct Loaded {
  std::filesystem::path dir;  // the entry directory
  std::string state;          // entry state.json (the kernel's own metadata), verbatim
  bool binary_differs = false;
  std::vector<File_entry> files;

  // Resolve a path recorded in the state to the file checked by load_entry.
  [[nodiscard]] std::filesystem::path checked_file(const std::filesystem::path& recorded) const;
};

// One per `lhd synth` process (area retries re-enter the flow with the next attempt number).
class Workdir_steps {
public:
  Workdir_steps(std::filesystem::path workdir, Mode mode, Run_plan plan, Option_list effective, std::string salts);

  [[nodiscard]] Mode            mode() const { return mode_; }
  [[nodiscard]] const Run_plan& plan() const { return plan_; }
  [[nodiscard]] uint64_t        generation() const { return generation_; }
  // Flow control.
  [[nodiscard]] bool            restarting() const { return !plan_.from.empty(); }
  [[nodiscard]] bool            resumes_at(std::string_view step) const { return plan_.from == step; }
  // True when `step` comes before the --from step: the kernel restores it, it does not run it.
  [[nodiscard]] bool            before_from(std::string_view step) const;
  // Throws Stop_after when `step` is the --until step (or the --until step lies between it and the next step).
  void                          stop_after(std::string_view step);
  void                          set_attempt(unsigned attempt) {
    attempt_ = attempt;
    written_.clear();  // an area retry runs the steps again
  }

  [[nodiscard]] std::filesystem::path dir(std::string_view step) const;
  [[nodiscard]] std::filesystem::path entry_dir(std::string_view step) const { return dir(step) / "entry"; }
  // A result phase ended: a step whose marker phase it is gets its manifest (the first time per attempt).
  void                                note_phase(std::string_view phase, double ms);
  // The kernel marks a step whose end is not a single phase.
  void                 mark_done(std::string_view step, double ms = 0, const std::map<std::string, double>& counters = {});
  void                                mark_failed(std::string_view step);
  // A result phase unwound (an exception left it): the step whose marker phase it is, not yet recorded in this attempt,
  // is recorded failed. Ignored after the --until stop (its unwinding is not a failure).
  void                                note_phase_failed(std::string_view phase);
  // Step_scope left by an exception: `step` is recorded failed (same rules as note_phase_failed).
  void                                note_step_unwound(std::string_view step);
  // The result.json "steps" member: mode, generation, the plan, stopped_after (a partial run) and each step's status.
  [[nodiscard]] std::string           summary_json(std::string_view stopped_after) const;
  // Entry checkpoint of `step`: the caller wrote its owned files under entry_dir(step) first.
  void                 save_entry(std::string_view step, const std::vector<File_entry>& files, std::string_view state_json);
  // Validated entry of the --from step (throws Step_error).
  [[nodiscard]] Loaded load_entry(std::string_view step) const;
  // At the end of a run: the steps of the table that did not run in this attempt (and are after --from) are skipped
  // when the run completed, and the index is rewritten.
  void                 close(bool completed);

  // `--list-steps`: the table of a workdir (no flow runs).
  static std::string list(const std::filesystem::path& workdir);

private:
  struct Record {
    std::string status;
    uint64_t    generation = 0;
  };
  void write_manifest(const Step_def& step, std::string_view status, double ms, const std::map<std::string, double>& counters);
  void write_index() const;

  std::filesystem::path                      workdir_, root_;
  Mode                                       mode_;
  Run_plan                                   plan_;
  Option_list                                effective_;
  std::string                                salts_;
  unsigned                                   attempt_    = 0;
  uint64_t                                   generation_ = 0;
  std::map<std::string, Record, std::less<>> written_;  // steps recorded by this process (this attempt)
  std::string                                stopped_;  // the --until step once reached
};

// The process's Workdir_steps (nullptr: lhd.steps=off, or not an `lhd synth` run).
Workdir_steps* current();
void           set_current(Workdir_steps*);

// RAII for a step the kernel marks itself (an empty marker in the table): done() records it done with its counters;
// leaving the scope by an exception records it failed (not after the --until stop). A no-op without current().
class Step_scope {
public:
  explicit Step_scope(std::string_view step);
  ~Step_scope();
  Step_scope(const Step_scope&)            = delete;
  Step_scope& operator=(const Step_scope&) = delete;
  void        done(const std::map<std::string, double>& counters = {});

private:
  std::string step_;
  int         exceptions_;
  bool        closed_ = false;
  double      t0_ms_;
};

}  // namespace lhd::steps
