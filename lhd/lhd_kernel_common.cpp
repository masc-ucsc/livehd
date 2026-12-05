//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Common kernel plumbing: diagnostics, pass execution, typed I/O, and emits.

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "bitwidth.hpp"
#include "cgen_verilog.hpp"
#include "color_common.hpp"
#include "core/debug_env.hpp"
#include "core/metadata.hpp"
#include "diag.hpp"
#include "fflop.hpp"
#include "file_name.hpp"  // livehd::unit_file_stem — the shared long-name policy
#include "file_output.hpp"
#include "file_utils.hpp"
#include "fold_engine.hpp"
#include "fork_race.hpp"  // kChildExitBadAlloc: a forked solver child's out-of-memory exit status
#include "graph_library_singleton.hpp"
#include "hhds/graph.hpp"
#include "hhds/tree.hpp"
#include "host_mem.hpp"
#include "job_manager.hpp"
#include "lhd_compile_cache.hpp"
#include "lhd_kernel_internal.hpp"
#include "lhd_sim_options.hpp"
#include "liberty_dff.hpp"
#include "liberty_merge.hpp"
#include "liberty_slim.hpp"
#include "liberty_text.hpp"
#include "lnast.hpp"
#include "lnast_sim.hpp"
#include "log.hpp"
#include "node_util.hpp"
#include "option_text.hpp"
#include "pass.hpp"
#include "pass/place/sdc_subset.hpp"
#include "pass/timing/sdc.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "satopt_stages.hpp"
#include "str_tools.hpp"
#include "synth_policy.hpp"
#include "tb_llvm.hpp"
#include "width_validation.hpp"
#include "woothash.hpp"

namespace lhd {

Entity_canonicalizer::Entity_canonicalizer(const Eprp_var& var) {
  for (const auto& graph : var.graphs) {
    if (graph) {
      ++counts_[str_tools::canonical_entity_name(graph->get_name())];
    }
  }
}

std::string Entity_canonicalizer::operator()(std::string_view full_name) const {
  auto entity = str_tools::canonical_entity_name(full_name);
  auto it     = counts_.find(entity);
  if (it != counts_.end() && it->second == 1) {
    return entity;  // NRVO/move — the ternary form copied on the common path
  }
  return std::string{full_name};
}

int step_counter = 0;  // per-process step sequence for log naming

std::string join_csv(const std::vector<std::string>& v) {
  std::string out;
  for (const auto& e : v) {
    if (!out.empty()) {
      out += ',';
    }
    out += e;
  }
  return out;
}

std::string_view top_entity_of(std::string_view name) {
  auto d = name.rfind('.');
  return d == std::string_view::npos ? name : name.substr(d + 1);
}

std::string resolve_top_name(const std::vector<std::string>& names, std::string_view want, std::string_view diag_pass) {
  for (const auto& n : names) {
    if (n == want) {
      return std::string{want};
    }
  }
  // Entity fallback (lec's long-standing rule): internal names are the
  // hierarchical `file.entity`, but Verilog/flat-name tooling names the module
  // by its flat entity (`counter`, not `mod_counter.counter`), and a v2prp-style
  // LEC pairs `x.counter` against a regenerated `plain.counter`. Match on the
  // entity of BOTH sides — accepted only when exactly one name matches, and
  // always announced by the warning below.
  //
  // The entity is compared with its Pyrope escape-backticks PEELED. A special-
  // character identifier keeps its backticks in the internal name by design
  // (prp2lnast's canonical_escaped_ident only unquotes plain alnum inner text),
  // so a Verilog escaped module `\s\m` elaborates as ``file.`s\m` `` while every
  // flat-name tool — the Verilog spelling, the emitted `.prp` FILE name, a test
  // header's `:pyrope_top:` — calls it `s\m`. Backticks are escape SYNTAX, not
  // part of the name, so `--top s\m` must find it without the caller having to
  // know LiveHD's internal spelling.
  auto peel
      = [](std::string_view s) { return (s.size() >= 2 && s.front() == '`' && s.back() == '`') ? s.substr(1, s.size() - 2) : s; };
  const std::string_view want_entity = peel(top_entity_of(want));
  std::string            hit;
  int                    n_hits = 0;
  for (const auto& n : names) {
    if (peel(top_entity_of(n)) == want_entity) {
      hit = n;
      ++n_hits;
    }
  }
  if (n_hits != 1) {
    return {};
  }
  if (!diag_pass.empty()) {
    // An EMPTY diag_pass means "resolve quietly": the caller is asking an
    // internal "which unit would the top be" question, not selecting the top on
    // the user's behalf, so the fallback must not be announced. Routing such a
    // probe through this warning reported a false "top 'X' not found" for every
    // design that merely contained a generic template.
    livehd::diag::warn(diag_pass, "top-entity-fallback", "name")
        .msg("top '{}' not found; using '{}' (the unique entity-name match)", want, hit)
        .emit();
  }
  return hit;
}

// "pass --top" is only actionable if the reader is told WHICH name to pass, and
// on a real design the answer is almost always unique: the module no other
// module instantiates. Walk the Sub instances once and name the roots (capped,
// so a flat 172-module library cannot turn one error line into a wall of text).
// Best effort by construction -- this builds an error message, so a graph that
// refuses to load must not replace the real error with a second one.
namespace {
std::string top_candidates_hint(const Eprp_var& v, std::string_view flag) {
  absl::flat_hash_set<std::string> instantiated;
  std::vector<std::string>         names;
  try {
    for (const auto& g : v.graphs) {
      if (!g) {
        continue;
      }
      names.emplace_back(g->get_name());
      for (auto n : g->body().nodes()) {
        if (livehd::graph_util::type_op_of(n) != Ntype_op::Sub) {
          continue;
        }
        if (auto cio = n.get_subnode_io(); cio != nullptr) {
          instantiated.emplace(cio->get_name());
        } else if (auto child = n.get_subnode_graph(); child != nullptr) {
          instantiated.emplace(child->get_name());
        }
      }
    }
  } catch (...) {
    return std::format("{} NAME names the design's root module", flag);
  }
  std::vector<std::string> roots;
  for (auto& n : names) {
    if (!instantiated.contains(n)) {
      roots.emplace_back(n);
    }
  }
  std::sort(roots.begin(), roots.end());
  if (roots.empty()) {
    return std::format("{} NAME names the design's root module", flag);
  }
  constexpr size_t kMaxShown = 8;
  const size_t     shown     = std::min(roots.size(), kMaxShown);
  std::string      list      = join_csv(std::vector<std::string>(roots.begin(), roots.begin() + static_cast<ptrdiff_t>(shown)));
  if (roots.size() > shown) {
    list += std::format(", ... ({} more)", roots.size() - shown);
  }
  if (roots.size() == 1) {
    return std::format("nothing instantiates '{}' -- that is the root: {} {}", roots.front(), flag, roots.front());
  }
  return std::format("{} module(s) are instantiated by nothing: {}", roots.size(), list);
}
}  // namespace

std::shared_ptr<hhds::Graph> pick_top_graph(const Eprp_var& v, const std::string& side_top, const std::string& shared_top,
                                            std::string_view side, std::string_view cmd, std::string_view diag_pass) {
  const std::string& t = !side_top.empty() ? side_top : shared_top;
  if (!t.empty()) {
    std::vector<std::string> names;
    names.reserve(v.graphs.size());
    for (const auto& g : v.graphs) {
      if (g) {
        names.emplace_back(g->get_name());
      }
    }
    if (const std::string resolved = resolve_top_name(names, t, diag_pass); !resolved.empty()) {
      for (const auto& g : v.graphs) {
        if (g && g->get_name() == resolved) {
          return g;
        }
      }
    }
    if (side.empty()) {
      throw Lhd_error{"config", std::format("{}: top '{}' not found", cmd, t), ""};
    }
    throw Lhd_error{"config", std::format("{}: {} top '{}' not found", cmd, side, t), ""};
  }
  if (v.graphs.size() == 1) {
    return v.graphs.front();
  }
  if (side.empty()) {
    throw Lhd_error{"usage",
                    std::format("{}: design has {} modules; pass --top", cmd, v.graphs.size()),
                    top_candidates_hint(v, "--top")};
  }
  throw Lhd_error{"usage",
                  std::format("{}: {} has {} modules; pass --{}-top or --top", cmd, side, v.graphs.size(), side),
                  top_candidates_hint(v, std::format("--{}-top", side))};
}

void ensure_dir(const std::string& path) {
  std::error_code ec;
  fs::create_directories(path, ec);
  if (ec) {
    throw Lhd_error{"config", std::format("could not create directory {}: {}", path, ec.message()), ""};
  }
}

void check_inputs_exist(const std::vector<std::string>& files) {
  for (const auto& f : files) {
    if (::access(f.c_str(), R_OK) != 0) {
      throw Lhd_error{"missing_file",
                      std::format("file not found: {}", f),
                      "a source file the frontend cannot find within its declared inputs is an error (hermetic kernel)"};
    }
  }
}

// An lg: input is a GraphLibrary directory whose manifest is library.txt.
// GraphLibrary::load_merge() asserts ifs.good() when that file is missing, so a
// non-directory or an empty/incomplete dir would abort the process. Validate up
// front so the linker import paths (compile prp/ln + lg:) reject it cleanly,
// mirroring the lg-only path's is_directory guard.
// hhds writes a 12-byte header (magic, version, endian) at the front of every
// graph_*/tree_* body.bin. The format identity magic is stable ("HHGB"/"HHTB").
// Validate the on-disk body.bin magic before handing a dir to the hhds loader.
// hhds::Graph/Tree::load_body() check the magic only with assert(), compiled
// out under NDEBUG — where the loader then reads garbage counts and corrupts
// the heap (SIGABRT). A truncated/garbage body.bin is reachable via the
// documented lg:/ln: inputs (e.g. an interrupted write), so reject a bad magic
// with a clean diagnostic. Only the stable identity magic is checked here (not
// the version), so a normal hhds version bump still flows through to hhds.
void check_ir_body_magic(std::string_view dir, std::string_view subdir_prefix, uint32_t magic, std::string_view kind) {
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (!entry.is_directory()) {
      continue;
    }
    const auto name = entry.path().filename().string();
    if (name.rfind(subdir_prefix, 0) != 0) {  // e.g. "graph_" / "tree_"
      continue;
    }
    const auto body = entry.path() / "body.bin";
    if (!fs::is_regular_file(body)) {
      continue;
    }
    std::ifstream ifs(body, std::ios::binary);
    uint32_t      m = 0;
    ifs.read(reinterpret_cast<char*>(&m), sizeof(m));
    if (!ifs.good() || m != magic) {
      throw Lhd_error{"config",
                      std::format("{} input {} is corrupt ({}/body.bin has a bad or truncated header)", kind, dir, name),
                      "the directory was not produced by a matching lhd version, or a write was truncated"};
    }
  }
}

void check_lg_input_dir(std::string_view d) {
  if (!fs::is_directory(d)) {
    throw Lhd_error{"missing_file", std::format("lg: input not found: {}", d), "an lg: input is a GraphLibrary directory"};
  }
  if (!fs::is_regular_file(fs::path(d) / "library.txt")) {
    throw Lhd_error{"config",
                    std::format("lg: input {} is not a GraphLibrary (no library.txt)", d),
                    "produce one with `lhd compile ... --emit-dir lg:DIR/`"};
  }
  check_ir_body_magic(d, "graph_", kHhdsGraphBodyMagic, "lg:");
}

const Typed_path* find_slot(const std::vector<Typed_path>& slots, std::string_view kind) {
  for (const auto& s : slots) {
    if (s.kind == kind) {
      return &s;
    }
  }
  return nullptr;
}

// ---- --dump (screen debug observables) ---------------------------------------
// Dumps print to stderr: stdout stays protocol-clean (the result envelope),
// and run_step captures pass stdout into the step logs regardless.

bool wants_dump(const Options& opts, std::string_view what) {
  return std::find(opts.dumps.begin(), opts.dumps.end(), what) != opts.dumps.end();
}

void screen_dump_lnasts(const std::vector<std::shared_ptr<Lnast>>& units, std::string_view stage) {
  auto sorted = units;
  std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
    return a->get_top_module_name() < b->get_top_module_name();
  });
  for (const auto& ln : sorted) {
    std::ostringstream oss;
    oss << std::format("//---- lnast {} ({})\n", ln->get_top_module_name(), stage);
    ln->dump(oss);
    auto s = oss.str();
    std::fwrite(s.data(), 1, s.size(), stderr);
  }
}

// One LGraph as a plain-text node/edge listing — the lgshell-era lgraph.dump
// debug observable, reborn for --dump lg. Traversal mirrors
// Graphviz::populate_lg_data (fast_class + IO decls; const edges are only
// visible from the sink side because CONST_NODE is a builtin singleton).
void dump_graph_text(std::ostream& os, hhds::Graph* g) {
  namespace gu = livehd::graph_util;

  auto end_name = [](const hhds::Pin_class& pin) -> std::string {
    if (gu::is_graph_input_pin(pin) || gu::is_graph_output_pin(pin)) {
      return std::format("${}", pin.get_pin_name());
    }
    auto node = pin.get_master_node();
    auto pn   = gu::pin_name_of(pin);
    if (pn.empty()) {
      return std::format("{}.p{}", gu::debug_name(node), pin.get_port_id());
    }
    return std::format("{}.{}", gu::debug_name(node), pn);
  };
  auto edge_line = [&](const auto& e) {
    os << std::format("    {} -> {}  ({}b)\n", end_name(e.driver), end_name(e.sink), gu::bits_of(e.driver));
  };
  // Takes the SINK PIN. PLURAL driver read so the dump stays one line per
  // EDGE: a compact loop's carry-in sink holds two drivers
  // (pass/legalize/legalize.cpp:301).
  auto const_edge_line = [&](const auto& sink) {
    for (const auto& drv : sink.get_driver_pins()) {
      if (!drv.is_const()) {
        continue;
      }
      os << std::format("    const {} -> {}  ({}b)\n", gu::const_of(drv).to_pyrope(), end_name(sink), gu::bits_of(drv));
    }
  };

  os << std::format("module {}\n", g->get_name());
  auto gio = g->get_io();
  if (gio) {
    for (const auto& decl : gio->get_input_pin_decls()) {
      auto pin = g->get_input_pin(decl.name);
      os << std::format("  input  ${}  ({}b)\n", decl.name, gu::bits_of(pin, *gio, decl.name));
      for (const auto& out : pin.out_edges()) {
        edge_line(out);
      }
    }
    for (const auto& decl : gio->get_output_pin_decls()) {
      auto pin = g->get_output_pin(decl.name);
      os << std::format("  output ${}  ({}b)\n", decl.name, gu::bits_of(pin, *gio, decl.name));
      for (const auto& out : pin.out_edges()) {  // outputs reread as drivers
        edge_line(out);
      }
      const_edge_line(pin);  // a graph output pin is a sink; the lambda filters
    }
  }
  for (auto node : g->body().nodes()) {
    if (!node.has_inp_edges() && !node.has_out_edges()) {  // fast: don't materialize the edge vectors
      continue;
    }
    os << std::format("  {}\n", gu::debug_name(node));
    for (const auto& dpin : node.out_sorted_pins()) {
      for (const auto& out : dpin.out_edges()) {
        edge_line(out);
      }
    }
    for (auto inp : node.inp_sorted_pins()) {
      const_edge_line(inp);  // the lambda filters to const drivers
    }
  }
}

void screen_dump_graphs(const Eprp_var& var, std::string_view stage) {
  if (var.graphs.empty()) {
    std::fputs("//---- lg dump: no LGraphs (e.g. a pure-comptime program has no module IO)\n", stderr);
    return;
  }
  auto sorted = var.graphs;
  std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a->get_name() < b->get_name(); });
  for (const auto& g : sorted) {
    std::ostringstream oss;
    oss << std::format("//---- lg {} ({})\n", g->get_name(), stage);
    dump_graph_text(oss, g.get());
    auto s = oss.str();
    std::fwrite(s.data(), 1, s.size(), stderr);
  }
}

// RAII: route fd 1 (stdout) into a log file while a pass runs so raw pass
// output never lands on the protocol stream (future_cli.md "Clean stdout").
Stdout_to_log::Stdout_to_log(const std::string& log_path) {
  std::fflush(stdout);
  std::cout.flush();
  saved_fd_ = ::dup(1);
  int fd    = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (fd >= 0) {
    ::dup2(fd, 1);
    ::close(fd);
  }
}

Stdout_to_log::~Stdout_to_log() {
  if (saved_fd_ >= 0) {
    std::fflush(stdout);
    std::cout.flush();
    ::dup2(saved_fd_, 1);
    ::close(saved_fd_);
  }
}

std::string& workdir(Options& opts) {
  if (opts.workdir.empty()) {
    // Ephemeral scratch. The path never leaks into a declared artifact, so
    // the kernel's determinism invariant holds over output bytes.
    auto        tmpl = (fs::temp_directory_path() / "lhd_work_XXXXXX").string();
    std::string buf{tmpl};
    if (::mkdtemp(buf.data()) == nullptr) {
      throw Lhd_error{"config", std::format("could not create scratch workdir under {}", tmpl), "pass --workdir DIR"};
    }
    opts.workdir         = buf;
    opts.workdir_scratch = true;
  }
  ensure_dir(opts.workdir + "/logs");
  return opts.workdir;
}

std::string next_log_path(Options& opts, std::string_view method) {
  if (auto* steps = lhd::steps::current()) {  // a step marked by its log (lhd/flow_steps.hpp, "log:" markers)
    steps->note_phase(std::string("log:") + std::string(method), 0);
  }
  std::string name{method};
  std::replace(name.begin(), name.end(), '.', '_');
  if (const auto* steps = lhd::steps::current(); steps && steps->restarting()) {
    // a restart keeps the recorded run's numbered logs: its own carry its generation
    return std::format("{}/logs/g{}_{:03d}_lhd_{}.log", workdir(opts), steps->generation(), ++step_counter, name);
  }
  return std::format("{}/logs/{:03d}_lhd_{}.log", workdir(opts), ++step_counter, name);
}

void mirror_log_to_stderr(const std::string& log_path) {
  std::ifstream ifs(log_path);
  if (!ifs.is_open()) {
    return;
  }
  std::string line;
  while (std::getline(ifs, line)) {
    std::fputs(line.c_str(), stderr);
    std::fputc('\n', stderr);
  }
}

std::string map_diag_category(std::string_view cat) {
  // A source-level design error: a timing mistake (`time`: a combinational
  // loop, a cycle mix, a landing-cycle mismatch) is the user's, like a type one.
  if (cat == "syntax" || cat == "name" || cat == "type" || cat == "bitwidth" || cat == "time") {
    return "syntax";
  }
  if (cat == "missing_file" || cat == "usage" || cat == "config" || cat == "unsupported") {
    return std::string{cat};
  }
  return "internal";
}

std::string step_desc(std::string_view method, const Eprp_var::Eprp_dict& labels) {
  std::vector<std::string> kv;
  kv.reserve(labels.size());
  for (const auto& [k, v] : labels) {
    kv.emplace_back(std::format("{}:{}", k, v));
  }
  std::sort(kv.begin(), kv.end());  // Eprp_dict iteration order is unstable
  std::string out{method};
  for (const auto& e : kv) {
    out += ' ';
    out += e;
  }
  return out;
}

void setup_diag(const Options& opts, std::string_view step) {
  auto& sink = livehd::diag::sink();
  sink.clear();
  sink.set_human_stderr(!opts.quiet);
  sink.set_stderr_jsonl(opts.diag_fmt == Diag_fmt::jsonl);
  livehd::diag::set_debug(opts.debug);
  livehd::diag::set_stats(opts.stats);
  const auto* d = find_slot(opts.emits, "diagnostics");
  sink.set_jsonl_path(d ? std::string_view{d->path} : std::string_view{"off"});
  sink.set_step(step);
}

// ── Crash reporting ───────────────────────────────────────────────────────────
//
// ABC, yosys and the solvers do not null-check their allocations, so a bad
// library or an oversized design can take the process down with SIGSEGV. Nothing
// unwinds: no diagnostic, no result envelope, no exit-code class. Worse, the
// installed handler (iassert's) renders its backtrace only under glibc -- on
// macOS it prints NOTHING and exits 1, so a crashed `lhd synth` looked exactly
// like a run that quietly produced no output.
//
// Say which step died and where its log is. A signal handler may only touch
// async-signal-safe machinery, so the strings live in fixed buffers filled ahead
// of time by run_step and are pushed out with write(2) -- no allocation, no
// std::format, no locking. The exit status stays EXIT_FAILURE, matching what the
// handler this replaces produced.
//
// OUT OF MEMORY is not a bug. lhd_main arms RLIMIT_AS (the memory backstop),
// and ABC / the solvers do not null-check malloc, so an allocation the backstop
// denies lands here as a SIGSEGV. When the process address space is at its cap
// the handler says TIMEOUT-memory (owner ruling 2026-10-14) instead of "a
// livehd bug": the main process exits 7 (class unsupported, like pass.abc's
// `memory-exhausted` error), and a forked solver child exits
// kChildExitBadAlloc so its parent decodes "out of memory" (TIMEOUT-memory).
// Every other SIGSEGV keeps the previous behavior: iassert's backtrace handler
// on glibc, the report below elsewhere.
namespace {

constexpr size_t kCrashCtxMax = 1024;

char crash_step_[kCrashCtxMax] = {0};
char crash_log_[kCrashCtxMax]  = {0};

void copy_crash_ctx(char (&dst)[kCrashCtxMax], std::string_view src) {
  const size_t n = std::min(src.size(), kCrashCtxMax - 1);
  std::memcpy(dst, src.data(), n);
  dst[n] = '\0';
}

struct sigaction crash_prev_segv_{};  // the handler this one replaced (iassert's on glibc)
bool             crash_prev_set_ = false;
pid_t            crash_main_pid_ = 0;  // a different getpid() is a forked solver child

void crash_write(const char* s) {
  if (s == nullptr || *s == '\0') {
    return;
  }
  const size_t n = std::strlen(s);
  ssize_t      w = ::write(STDERR_FILENO, s, n);
  (void)w;  // a failed report cannot itself be reported
}

// Decimal MiB of `bytes`, async-signal-safe (no snprintf).
void crash_write_mib(uint64_t bytes) {
  char     buf[32];
  size_t   i = sizeof(buf) - 1;
  uint64_t v = bytes >> 20;
  buf[i]     = '\0';
  do {
    buf[--i]  = static_cast<char>('0' + v % 10);
    v        /= 10;
  } while (v != 0 && i > 0);
  crash_write(buf + i);
  crash_write(" MiB");
}

// The address space is at its RLIMIT_AS cap: within max(256 MiB, 1/16 of the
// cap) of it, the size of the allocation a dying ABC/solver malloc asked for.
bool crash_at_memory_cap(uint64_t& used, uint64_t& cap) {
  cap  = livehd::cost::address_space_limit_bytes();
  used = cap != 0 ? livehd::cost::process_virtual_bytes() : 0;
  if (cap == 0 || used == 0) {
    return false;
  }
  const uint64_t margin = std::max<uint64_t>(uint64_t{256} << 20, cap / 16);
  return used + margin >= cap;
}

// C language linkage (what sigaction wants) with internal linkage (the symbol is
// this file's business).
extern "C" {
static void crash_handler(int sig, siginfo_t* info, void* uctx) {
  uint64_t used = 0, cap = 0;
  if (crash_at_memory_cap(used, cap)) {
    crash_write("lhd: TIMEOUT-memory: out of memory at the memory backstop (address space ");
    crash_write_mib(used);
    crash_write(" of the ");
    crash_write_mib(cap);
    crash_write(
        " RLIMIT_AS cap); a library that does not check its allocations (ABC, a solver) crashed on the failed "
        "allocation -- not a livehd bug\n");
    if (crash_step_[0] != '\0') {
      crash_write("lhd: ran out of memory while running ");
      crash_write(crash_step_);
      crash_write("\n");
    }
    livehd::cost::write_host_budget_note(2);  // the host-wide budget: who else holds it (signal-safe)
    crash_write(
        "lhd: hint: run on a host with more memory or a larger --set lhd.ram_max_mb, lower it so admission "
        "refuses earlier, or color/decompose into smaller pieces\n");
    ::_exit(::getpid() != crash_main_pid_ ? livehd::lec::kChildExitBadAlloc : 7);
  }
#if defined(__GLIBC__)
  if (crash_prev_set_) {
    // Not a memory death: hand the signal to the handler this one replaced
    // (iassert's demangled backtrace).
    if ((crash_prev_segv_.sa_flags & SA_SIGINFO) != 0 && crash_prev_segv_.sa_sigaction != nullptr) {
      crash_prev_segv_.sa_sigaction(sig, info, uctx);
      ::_exit(EXIT_FAILURE);
    }
    if (crash_prev_segv_.sa_handler != SIG_DFL && crash_prev_segv_.sa_handler != SIG_IGN
        && crash_prev_segv_.sa_handler != nullptr) {
      crash_prev_segv_.sa_handler(sig);
      ::_exit(EXIT_FAILURE);
    }
  }
  // No previous handler to chain to: die by the signal, as before this handler
  // (unblock it first: a handler runs with its own signal blocked).
  ::signal(sig, SIG_DFL);
  sigset_t unblock;
  sigemptyset(&unblock);
  sigaddset(&unblock, sig);
  ::pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
  ::raise(sig);
  ::_exit(EXIT_FAILURE);
#else
  (void)sig;
  (void)info;
  (void)uctx;
  crash_write("lhd: FATAL signal SIGSEGV -- this is a livehd bug, not a bad input\n");
  if (crash_step_[0] != '\0') {
    crash_write("lhd: crashed while running ");
    crash_write(crash_step_);
    crash_write("\n");
  }
  if (crash_log_[0] != '\0') {
    crash_write("lhd: that step's output up to the crash is in ");
    crash_write(crash_log_);
    crash_write("\n");
  } else {
    crash_write("lhd: re-run with --workdir DIR to keep the per-pass logs\n");
  }
  ::_exit(EXIT_FAILURE);
#endif
}
}  // extern "C"

// A failing step's own output -- ABC's `Error:` lines, yosys's log, a solver's
// trace -- is captured to its per-step log, and the CLI error is the only place
// a user looks. Point the error at that log so the reason is one `cat` away.
//
// Only when the log actually has content (most steps write nothing, and naming
// an empty file is worse than saying nothing), and only when the user named a
// --workdir: without one the workdir is an unpredictable mkdtemp scratch, and
// its path must not leak into `error.hint`, which is part of the result envelope
// (the kernel's determinism invariant is over output bytes). Name the flag that
// would have kept the log instead.
void point_error_at_step_log(Lhd_error& e, const Options& opts, const std::string& log) {
  std::error_code ec;
  const auto      sz = fs::file_size(log, ec);
  if (ec || sz == 0) {
    return;
  }
  const std::string where
      = opts.workdir_scratch
            ? std::string{"re-run with --workdir DIR to keep the per-pass logs; this step's own output explains the failure"}
            : std::format("this step's own output is in {}", log);
  if (e.hint.empty()) {
    e.hint = where;
  } else {
    e.hint += " (";
    e.hint += where;
    e.hint += ')';
  }
}

// The exception a step threw, as the kernel's error type. Mirrors what main()
// does for an escaping exception, hoisted here so the step's log can be named
// in the hint while we still know which step it was.
Lhd_error step_failure(const std::exception_ptr& ep, std::string_view method) {
  try {
    std::rethrow_exception(ep);
  } catch (const Lhd_error& e) {
    return e;
  } catch (const std::exception& e) {
    // A diag `.fatal()` throws AFTER emitting: classify_engine_failure recovers
    // that record's own message and hint, which beats the exception text.
    return classify_engine_failure(e.what());
  } catch (...) {
    return Lhd_error{"internal", std::format("{} aborted with an unknown exception", method), ""};
  }
}

// A step failure whose diagnostic category folds to `internal` although the
// cause is the lg: library's STATE, not a livehd bug: a GraphIO whose declared
// ports drifted from its body (an lg: dir an add-only lowering or reader
// wrote), which pass.partition and the flattener refuse. Report it as the
// config error it is (exit 4). Keyed by pass and code, never by category:
// mapping `io` to config would reclassify every other io diagnostic. The
// message must be the record's own, so a failure raised another way keeps its
// class even when such a record precedes it.
void remap_library_state_failure(Lhd_error& e) {
  const auto& recs = livehd::diag::sink().records();
  for (auto it = recs.rbegin(); it != recs.rend(); ++it) {
    if (it->severity != livehd::diag::Severity::error) {
      continue;
    }
    if (it->pass == "pass.partition" && (it->code == "io-port-clash" || it->code == "io-pin-unnamed") && it->message == e.msg) {
      e.cls = "config";
    }
    return;
  }
}

}  // namespace

// Replace every Fflop cell of the graphs on `var` by its fflop.v
// decomposition (graph/fflop.hpp). Each graph is scanned once per process: a
// cell only appears through livehd::fflop::collapse_instances or an lg: input.
void expand_fflop_cells(Eprp_var& var) {
  static std::mutex                             mu;
  static absl::flat_hash_set<const hhds::Graph*> scanned;
  std::lock_guard                               lock(mu);
  for (const auto& g : var.graphs) {
    if (g && scanned.insert(g.get()).second && livehd::fflop::has_fflop(*g)) {
      const int n = livehd::fflop::expand(*g);
      livehd::diag::info("lhd", "fflop-expanded", "progress").msg("expanded {} fluid flop cell(s) in '{}'", n, g->get_name()).emit();
    }
  }
}

// Run one registered EPRP method synchronously, stdout captured to a log.
void run_step(std::string_view method, Eprp_var& var, const Eprp_var::Eprp_dict& labels, Options& opts, Result& res) {
  // A sim built with sim.debug=true keeps unproven memory addresses and checks
  // them at run time; any other build must prove them. Set for EVERY step: a
  // compile-cache hit skips pass.bitwidth, yet cgen's own bitwidth runs
  // (specialize) must still agree.
  Bitwidth::allow_unproven_mem_address = false;
  for (const auto& [k, v] : opts.sets) {
    if (k == "sim.debug") {
      Bitwidth::allow_unproven_mem_address = str_tools::parse_bool(v).value_or(false);
    }
  }
  auto               log = next_log_path(opts, method);
  std::exception_ptr failure;
  // Named BEFORE the step runs: if it dies on a signal there is no later
  // opportunity, and the log is where its own output already is.
  set_crash_context(method, opts.workdir_scratch ? std::string_view{} : std::string_view{log});
  {
    // The phase time is the pass body alone, under the BARE method name (the
    // recipe line below adds the label decorations; "phases" stays keyable).
    Phase_timer   phase(res, method);
    Stdout_to_log redirect(log);
    // Caught, not left to unwind: everything below (mirroring the log, naming
    // it in the hint) has to happen with fd 1 already restored, and the
    // redirect only lifts when this scope ends.
    try {
      // A fluid flop cell (graph/fflop.hpp) reaches a pass only as its fflop.v
      // decomposition: only semdiff models the cell itself.
      expand_fflop_cells(var);
      // Reject unresolved compiled IR before codegen, mapping or proof. This
      // also covers lg: inputs and cache restores which skip bitwidth.
      if (mapper_of_method(method) || method == "pass.formal" || method == "pass.lec"
          || method == "inou.cgen.verilog") {
        for (const auto& graph : var.graphs) {
          if (graph) {
            livehd::graph_util::require_sized_design(*graph, method);
          }
        }
      }
      if (const auto* mapper = mapper_of_method(method); mapper != nullptr && !mapper->report.empty()) {
        // A mapper with its own report archives its provenance: the lhd invocation record.
        auto contextual                  = labels;
        contextual["invocation_context"] = synth_invocation_context(opts, res, labels);
        Pass::eprp.run_method_now(method, var, contextual);
      } else {
        Pass::eprp.run_method_now(method, var, labels);
      }
    } catch (...) {
      failure = std::current_exception();
    }
  }
  if (opts.verbose) {
    mirror_log_to_stderr(log);  // a failing step's log is the one most worth mirroring
  }
  if (failure) {
    auto e = step_failure(failure, method);
    remap_library_state_failure(e);
    point_error_at_step_log(e, opts, log);
    throw e;
  }
  res.recipe_steps.emplace_back(step_desc(method, labels));
  // Halting errors abort the pipeline here; deferred errors (e.g. a refuted
  // formal property) are recorded and fail the build at the end, but let the
  // remaining passes / emits run so the design still compiles with its failing
  // check kept as a runtime check.
  if (livehd::diag::sink().has_halting_errors()) {
    auto e = classify_engine_failure(std::format("{} reported errors", method));
    remap_library_state_failure(e);
    point_error_at_step_log(e, opts, log);
    throw e;
  }
  set_crash_context({}, {});
}

void set_crash_context(std::string_view step, std::string_view log) {
  copy_crash_ctx(crash_step_, step);
  copy_crash_ctx(crash_log_, log);
}

void install_crash_reporter() {
  // On glibc iassert's handler still renders every non-memory crash (a
  // demangled backtrace, strictly more than the report here): this handler
  // chains to it. Everywhere else that handler is silent, so it is replaced and
  // the report here names the failure. Both name an out-of-memory death.
  crash_main_pid_ = ::getpid();
  struct sigaction sa{};
  sa.sa_sigaction = crash_handler;
  sa.sa_flags     = SA_RESTART | SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  crash_prev_set_ = ::sigaction(SIGSEGV, &sa, &crash_prev_segv_) == 0;
}

// The --set/--config pass-name vocabulary -> the EPRP method that consumes
// it. THE central mapping: the merge_sets call sites, --set/--config
// validation, and `lhd list options` / `lhd describe pass.flag` all derive
// from this table (the flags themselves are each method's registered EPRP
// labels — add_label_optional/required is the single registration point).
// The set-name is the command-path namespace the option is reached under
// (2h-set_path): standalone `lhd pass <sub>` commands take `pass.<sub>.*`,
// `lhd lec` (= `lhd formal lec`) roots at `formal.lec` (the shared knobs are
// `formal.*`; the old `lec.*` namespace is REMOVED, see kRenamedSetPasses), and the passes that
// only run inside `lhd compile` (upass/cprop/bitwidth/cgen/prp_writer — no
// bare command word of their own) live under the `compile.*` namespace so the
// option's owning command is always its leading segment. canonical_set_key()
// lets a user drop any leading segment the command words to the left already
// supply, so after `lhd compile` `--set compile.bitwidth.max_iterations` and
// `--set bitwidth.max_iterations` both resolve to `compile.bitwidth`, and
// after `lhd pass abc` `--set pass.abc.flow`,
// `--set abc.flow`, `--set flow` all resolve to `pass.abc` (a shared mapper
// label -- kSynthMapperLabels -- resolves to synth.<flag> instead).
std::string_view set_pass_method(std::string_view set_name) {
  for (const auto& sp : kSetPasses) {
    if (sp.set_name == set_name) {
      return sp.method;
    }
  }
  return {};
}

// Pass-base plumbing labels (Pass::register_inou stamps them onto every inou
// method). In lhd these belong to the kernel — odir comes from the typed
// --emit/--emit-dir slot, inputs are positional — so they are not listed as
// options and --set/--config rejects them.
bool is_kernel_label(std::string_view flag) { return flag == "files" || flag == "path" || flag == "odir"; }

// canonical `<pass>.flag=value` set entries for `pass_name` -> EPRP labels.
// Keys arrive canonicalized (canonical_set_key, at parse time), so the pass
// token may itself contain dots (e.g. `pass.abc`); split on the LAST dot so
// the final component is always the flag.
void merge_sets(const Options& opts, std::string_view pass_name, Eprp_var::Eprp_dict& labels) {
  for (const auto& [key, value] : opts.sets) {
    auto pos = key.rfind('.');
    if (pos == std::string::npos) {
      throw Lhd_error{"usage", std::format("--set expects pass.flag=value, got '{}={}'", key, value), ""};
    }
    auto pass = key.substr(0, pos);
    auto flag = key.substr(pos + 1);
    if (flag == "log") {
      continue;  // `<channel>.log` is a livehd::log channel (apply_log_settings), not a pass label
    }
    if (pass != pass_name) {
      continue;
    }
    labels[flag] = value;
  }
}

void merge_color_sets(const Options& opts, Eprp_var::Eprp_dict& labels) {
  // Disjoint by construction (check_known_set_passes gives every pass.color
  // option one spelling), so the order is immaterial.
  // The run-wide spelling of a cut-condition attribute (synth.stop_*) is the
  // lowest layer: an explicit pass.color.synth.stop_* below still wins.
  for (const auto key : {"stop_mux", "stop_arith", "stop_cmp", "stop_shift"}) {
    const auto full = std::string("synth.") + key;
    for (const auto& [k, v] : opts.sets) {
      if (k == full && !v.empty()) {
        labels[key] = v;
      }
    }
  }
  merge_sets(opts, "pass.color", labels);
  merge_sets(opts, "pass.color.synth", labels);
}

namespace {
// The clocks of an SDC file, read alone (no design: every port and pin it names is taken to exist) by the
// constraint reader the timers use, so variables, expressions, lists and control flow mean here what they mean
// there. Times are in the units of the file.
livehd::timing::fast::Sdc sdc_alone(const std::string& path) {
  std::ifstream     in(path);
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  return livehd::timing::fast::read_sdc(text);
}
}  // namespace

namespace {
// synth.liberty as given: one file, or a comma-separated list read in order (OpenROAD's repeated read_liberty).
std::string liberty_option_or_default(const Options& opts) {
  auto lib = synth_set(opts, "liberty", "");
  if (lib.empty()) {
    if (const char* tech = std::getenv("LHD_TECH_DIR"); tech != nullptr && *tech != '\0') {
      lib = (fs::path(tech) / std::string{kSynthDefaultLiberty}).string();
    }
  }
  return lib;
}

std::vector<std::string> comma_list(std::string_view value) {
  std::vector<std::string> items;
  for (const auto part : absl::StrSplit(value, ',')) {
    if (const auto item = absl::StripAsciiWhitespace(part); !item.empty()) {
      items.emplace_back(item);
    }
  }
  return items;
}

// A Liberty list as the files its readers take (pass/liberty/liberty_merge.hpp): one merged library group per
// inferred corner, and the files kept apart because their units differ.
struct Liberty_resolution {
  std::string              setup;     // the slowest corner: what every single-Liberty reader maps to and times with
  std::string              hold;      // the fastest corner when the list holds several, else empty
  std::vector<std::string> separate;  // read by the timers like synth.macro_liberty
  std::string              summary;
  std::vector<std::string> notes, warnings;
};

constexpr std::string_view kLibertyMergeVersion = "liberty-merge-2";

bool load_liberty_manifest(const fs::path& manifest, Liberty_resolution& out) {
  std::ifstream in(manifest);
  if (!in) {
    return false;
  }
  std::string line;
  if (!std::getline(in, line) || line != kLibertyMergeVersion) {
    return false;
  }
  bool complete = false;
  while (std::getline(in, line)) {
    const auto tab   = line.find('\t');
    const auto key   = line.substr(0, tab);
    const auto value = tab == std::string::npos ? std::string{} : line.substr(tab + 1);
    if (key == "setup") {
      out.setup = value;
    } else if (key == "hold") {
      out.hold = value;
    } else if (key == "separate") {
      out.separate.push_back(value);
    } else if (key == "summary") {
      out.summary = value;
    } else if (key == "note") {
      out.notes.push_back(value);
    } else if (key == "warning") {
      out.warnings.push_back(value);
    } else if (key == "end") {
      complete = true;
    }
  }
  std::error_code ec;
  return complete && fs::is_regular_file(out.setup, ec) && (out.hold.empty() || fs::is_regular_file(out.hold, ec));
}

void write_whole_file(const fs::path& path, std::string_view text) {
  // Another lhd process may write the same content-named file: publish it with a rename.
  const auto partial = fs::path(path.string() + std::format(".{}.tmp", ::getpid()));
  {
    std::ofstream out(partial, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.close();
    if (!out) {
      std::error_code ec;
      fs::remove(partial, ec);
      throw Lhd_error{"io", std::format("cannot write {}", partial.string()), ""};
    }
  }
  fs::rename(partial, path);
}

// Where the libraries made from synth.liberty are kept. Under a user workdir they are its artifacts; without one
// they are files of a per-user cache directory, so a rerun (or a worker process of this run) finds them instead of
// making them again.
fs::path liberty_artifact_dir(const Options& opts) {
  return !opts.workdir.empty() && !opts.workdir_scratch
             ? fs::path(opts.workdir) / "liberty"
             : fs::temp_directory_path() / std::format("lhd_liberty_{}", static_cast<unsigned long>(::getuid()));
}

// Below this every pass over a library costs a few milliseconds whatever it holds: it is read as it is.
constexpr uint64_t kLibertySlimMinBytes = uint64_t{16} << 20;
}  // namespace

std::string slim_liberty(const Options& opts, const std::string& path) {
  static std::mutex                         mutex;
  static std::map<std::string, std::string> resolved;
  std::error_code                           ec;
  const auto                                size = fs::file_size(path, ec);
  if (ec) {
    return path;  // the reader that needs it reports it
  }
  uint64_t least = kLibertySlimMinBytes;
  if (const char* text = livehd::debug::env<"LHD_LIBERTY_SLIM_MIN_BYTES">(); text != nullptr) {  // tests: a small library
    least = std::strtoull(text, nullptr, 10);
  } else if (path.ends_with(".gz")) {
    least /= 8;  // the text is several times the file
  }
  if (size < least) {
    return path;
  }
  const auto             dir = liberty_artifact_dir(opts);
  const std::scoped_lock lock(mutex);
  const auto             memo = path + "\n" + dir.string();
  if (const auto it = resolved.find(memo); it != resolved.end()) {
    return it->second;
  }
  // Named by what a run can learn without opening the library: a later run goes straight to the copy.
  std::error_code unresolved;
  const auto      canonical = fs::weakly_canonical(path, unresolved);
  const auto      written   = fs::last_write_time(path, ec).time_since_epoch().count();
  const auto      identity  = std::format("liberty-slim-{}|{}|{}|{}",
                                          livehd::liberty::kSlimVersion,
                                          unresolved ? path : canonical.string(),
                                          size,
                                          written);
  const auto      id        = std::format("{:016x}", lh::woothash64(identity.data(), identity.size(), 1021));
  const auto      slim      = dir / (id + ".slim.lib");
  const auto      whole     = dir / (id + ".whole");  // an earlier run found nothing worth leaving out
  auto&           result    = resolved.emplace(memo, path).first->second;
  if (fs::exists(whole, ec)) {
    return result;
  }
  if (fs::is_regular_file(slim, ec)) {
    result = slim.string();
    livehd::diag::outcome("synth.liberty", "liberty-slim", "progress")
        .msg("synth.liberty: {} is read from its slim copy {}", path, result)
        .emit();
    return result;
  }
  livehd::bench::Scope bench_phase;
  bench_phase.begin_phase("synth.liberty");
  fs::create_directories(dir, ec);
  // Another lhd process may make the same copy: publish it with a rename.
  const auto                   partial = slim.string() + std::format(".{}.tmp", ::getpid());
  std::string                  why     = "cannot write " + partial;
  livehd::liberty::Slim_stats  stats;
  bool                         made = false;
  if (std::FILE* out = std::fopen(partial.c_str(), "wb"); out != nullptr) {
    made = livehd::liberty::write_slim(path, out, &stats, &why);
    made = std::fclose(out) == 0 && made;
    if (made && stats.bytes_out > stats.bytes_in / 2) {
      // An NLDM library: the copy would be the library again. Remember that, and read the file.
      fs::remove(partial, ec);
      std::ofstream{whole};
      return result;
    }
    if (made) {
      fs::rename(partial, slim, ec);
      made = !ec;
    }
    if (!made) {
      fs::remove(partial, ec);
    }
  }
  if (!made) {  // every reader takes the library as it is
    livehd::diag::outcome("synth.liberty", "liberty-slim", "progress")
        .msg("synth.liberty: {} is read whole, no slim copy was made ({})", path, why)
        .emit();
    return result;
  }
  result = slim.string();
  livehd::diag::outcome("synth.liberty", "liberty-slim", "progress")
      .msg("synth.liberty: {} ({} MB) is read from its slim copy {} ({} MB): {} CCS, LVF and noise groups left out",
           path,
           stats.bytes_in >> 20U,
           result,
           stats.bytes_out >> 20U,
           stats.groups_dropped)
      .emit();
  return result;
}

namespace {
const Liberty_resolution& resolve_liberty_list(const Options& opts, const std::vector<std::string>& files) {
  static std::mutex                                mutex;
  static std::map<std::string, Liberty_resolution> resolved;
  const fs::path                                   dir = liberty_artifact_dir(opts);
  const std::scoped_lock lock(mutex);
  const auto             memo = absl::StrJoin(files, ",") + "\n" + dir.string();
  if (const auto it = resolved.find(memo); it != resolved.end()) {
    return it->second;
  }
  livehd::bench::Scope bench_phase;  // reading the list and, the first time, merging it
  bench_phase.begin_phase("synth.liberty");
  const std::string_view                       hint = "synth.liberty takes one Liberty file or a comma-separated list of them";
  std::vector<livehd::liberty::Liberty_source> sources;
  std::string                                  digest{kLibertyMergeVersion};
  for (const auto& path : files) {
    if (std::error_code ec; !fs::is_regular_file(path, ec)) {
      throw Lhd_error{"missing_file", std::format("Liberty cell library not found: {}", path), std::string(hint)};
    }
    auto text = livehd::liberty::read_liberty_file(slim_liberty(opts, path));  // a library of gigabytes: its slim copy
    if (!text) {
      throw Lhd_error{"io", std::format("cannot read the Liberty cell library {}", path), std::string(hint)};
    }
    digest += std::format("|{}:{:016x}", path, lh::woothash64(text->data(), text->size(), 1021));
    sources.push_back({path, std::move(*text)});
  }
  const auto         id       = std::format("{:016x}", lh::woothash64(digest.data(), digest.size(), 1021));
  const auto         manifest = dir / (id + ".txt");
  Liberty_resolution out;
  if (!load_liberty_manifest(manifest, out)) {
    out = {};
    livehd::liberty::Liberty_plan plan;
    try {
      plan = livehd::liberty::merge_liberty(sources);
    } catch (const std::invalid_argument& error) {
      throw Lhd_error{"config",
                      std::string("cannot read the synth.liberty list as one library: ") + error.what(),
                      "a library of other units that models cells of several corners needs its own merge; a hard macro "
                      "library can also go in synth.macro_liberty"};
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
      throw Lhd_error{"io", std::format("cannot create {}: {}", dir.string(), ec.message()), ""};
    }
    struct Corner {
      std::string path;
      double      fo4_ps = 0;
      double      volt   = 0;
    };
    std::vector<Corner> corners;
    bool                measured = true, volted = true;
    for (const auto& corner : plan.corners) {
      auto& c = corners.emplace_back();
      c.path  = corner.verbatim ? corner.files.front() : (dir / std::format("{}.{}.lib", id, corner.name)).string();
      if (!corner.verbatim) {
        write_whole_file(c.path, corner.text);
      }
      if (plan.corners.size() > 1) {  // rank the corners by the FO4 delay of their smallest inverter
        const auto proxy  = livehd::liberty::tech_proxy(c.path);
        c.fo4_ps          = proxy ? proxy->not_fo4_ps : 0;
        c.volt            = proxy && proxy->voltage ? *proxy->voltage : 0;
        measured         &= c.fo4_ps > 0;
        volted           &= c.volt > 0;
      }
    }
    // The slowest corner times setup (and is the one mapped to), the fastest hold. Without an inverter delay to
    // compare, the lower supply is the slower corner; without that either, the first listed is the setup corner.
    size_t           setup = 0, hold = corners.size() - 1;
    std::string_view ranked_by = "list order";
    if (corners.size() > 1 && (measured || volted)) {
      const auto slowness = [&](const Corner& c) { return measured ? c.fo4_ps : -c.volt; };
      for (size_t i = 0; i < corners.size(); ++i) {
        if (slowness(corners[i]) > slowness(corners[setup])) {
          setup = i;
        }
        if (slowness(corners[i]) < slowness(corners[hold])) {
          hold = i;
        }
      }
      ranked_by = measured ? "inverter FO4 delay" : "supply voltage";
    }
    out.setup    = corners[setup].path;
    out.hold     = corners.size() > 1 ? corners[hold].path : std::string{};
    out.separate = plan.separate;
    out.notes    = plan.notes;
    out.warnings = plan.warnings;
    if (corners.size() == 1) {
      out.summary = std::format("synth.liberty: {} files, one corner {} ({} cells) -> {}",
                                files.size(),
                                plan.corners[0].name,
                                plan.corners[0].cells,
                                out.setup);
    } else {
      out.summary = std::format("synth.liberty: {} files, {} corners (ranked by {}):", files.size(), corners.size(), ranked_by);
      for (size_t i = 0; i < corners.size(); ++i) {
        out.summary += std::format(
            "{} {}{} [{} cells{}; {}] -> {}",
            i ? ";" : "",
            plan.corners[i].name,
            i == setup  ? " = setup, mapping and sizing"
            : i == hold ? " = hold"
                        : " = not timed",
            plan.corners[i].cells,
            measured ? std::format(", FO4 {:.2f} ps", corners[i].fo4_ps) : "",
            absl::StrJoin(plan.corners[i].files,
                          ",",
                          [](std::string* text, const std::string& path) { text->append(fs::path(path).filename().string()); }),
            corners[i].path);
      }
    }
    std::string text{kLibertyMergeVersion};
    text += "\nsetup\t" + out.setup + "\n";
    if (!out.hold.empty()) {
      text += "hold\t" + out.hold + "\n";
    }
    for (const auto& path : out.separate) {
      text += "separate\t" + path + "\n";
    }
    text += "summary\t" + out.summary + "\n";
    for (const auto& note : out.notes) {
      text += "note\t" + note + "\n";
    }
    for (const auto& warning : out.warnings) {
      text += "warning\t" + warning + "\n";
    }
    write_whole_file(manifest, text + "end\n");
  }
  for (const auto& warning : out.warnings) {
    livehd::diag::warn("synth.liberty", "liberty-merge", "io").msg("{}", warning).emit();
  }
  for (const auto& note : out.notes) {
    livehd::diag::outcome("synth.liberty", "liberty-separate", "progress").msg("{}", note).emit();
  }
  livehd::diag::outcome("synth.liberty", "liberty-corners", "progress").msg("{}", out.summary).emit();
  return resolved.emplace(memo, std::move(out)).first->second;
}
}  // namespace

std::vector<std::string> liberty_option_files(const Options& opts) { return comma_list(liberty_option_or_default(opts)); }

std::string synth_liberty_or_default(const Options& opts) {
  auto lib = liberty_option_or_default(opts);
  if (lib.find(',') == std::string::npos) {
    return lib.empty() ? lib : slim_liberty(opts, lib);
  }
  try {
    return resolve_liberty_list(opts, comma_list(lib)).setup;
  } catch (const Lhd_error&) {
    return lib;  // no error here by contract: resolve_liberty reports it
  }
}

// Resolve THE Liberty: synth.liberty, else the sky130 default under
// $LHD_TECH_DIR. `synth.liberty` is the ONE spelling every Liberty reader
// shares -- `lhd synth` (pass.abc + pass.opentimer) and the standalone
// `lhd pass abc` / `lhd pass opentimer` all resolve through here, so no two
// of them can ever fall back to a different file. A missing library is a
// directed missing_file error. A comma-separated list resolves to the merged
// library of its setup corner (resolve_liberty_list).
std::string resolve_liberty(const Options& opts) {
  const auto files = liberty_option_files(opts);
  if (files.empty()) {
    throw Lhd_error{"missing_file",
                    "no Liberty cell library: neither --set synth.liberty nor $LHD_TECH_DIR is set",
                    "pass --set synth.liberty=cells.lib, or point LHD_TECH_DIR at a sky130 PDK (install one with `ciel`)"};
  }
  if (files.size() > 1) {
    return resolve_liberty_list(opts, files).setup;
  }
  if (!fs::is_regular_file(files.front())) {
    throw Lhd_error{"missing_file",
                    std::format("Liberty cell library not found: {}", files.front()),
                    "pass --set synth.liberty=cells.lib, or point LHD_TECH_DIR at a sky130 PDK (install one with `ciel`)"};
  }
  return slim_liberty(opts, files.front());
}

std::string resolve_liberty_hold(const Options& opts) {
  const auto files = liberty_option_files(opts);
  return files.size() > 1 ? resolve_liberty_list(opts, files).hold : std::string{};
}

std::string resolve_macro_liberty(const Options& opts) {
  auto       macros = synth_set(opts, "macro_liberty", "");
  const auto files  = liberty_option_files(opts);
  if (files.size() > 1) {
    try {
      for (const auto& path : resolve_liberty_list(opts, files).separate) {
        macros += (macros.empty() ? "" : ",") + path;
      }
    } catch (const Lhd_error&) {  // a flow that maps reports it through resolve_liberty
    }
  }
  return macros;
}

livehd::placement::late::Sdc_units liberty_sdc_units(const std::string& liberty_path) {
  livehd::placement::late::Sdc_units units;
  if (liberty_path.empty()) {
    return units;
  }
  // The head of the first library (a .gz one decompressed, like every
  // Liberty reader: the units are near the top).
  const std::string head = livehd::liberty::read_liberty_file(liberty_path, 1 << 16).value_or("");
  static const std::regex unit_re(R"(time_unit\s*:\s*"?\s*([0-9.]+)\s*(fs|ps|ns|us)\s*"?)");
  if (std::smatch m; std::regex_search(head, m, unit_re)) {
    const double scale = std::strtod(m[1].str().c_str(), nullptr);
    const auto   u     = m[2].str();
    units.time_ps      = scale * (u == "fs" ? 1e-3 : u == "ps" ? 1.0 : u == "ns" ? 1e3 : 1e6);
  }
  static const std::regex cap_re(R"(capacitive_load_unit\s*\(\s*([0-9.]+)\s*,\s*"?\s*(af|ff|pf|nf)\s*"?\s*\))");
  if (std::smatch m; std::regex_search(head, m, cap_re)) {
    const double scale   = std::strtod(m[1].str().c_str(), nullptr);
    const auto   u       = m[2].str();
    units.capacitance_ff = scale * (u == "af" ? 1e-3 : u == "ff" ? 1.0 : u == "pf" ? 1e3 : 1e6);
  }
  return units;
}

// The smallest `create_clock -period` of an SDC in picoseconds, or nullopt when no
// period can be resolved. Handles `set VAR number` and `$VAR` / `${VAR}` periods
// (the usual HighTide/ORFS spelling); a Tcl expression is not guessed. The SDC
// time unit is the Liberty time unit, read from the first `time_unit` attribute.
std::optional<double> sdc_min_clock_period_ps(const std::string& sdc_path, const std::string& liberty_path) {
  std::optional<double> best;
  for (const auto& clock : sdc_alone(sdc_path).clocks) {
    if (!clock.generated && clock.period_ps > 0 && (!best || clock.period_ps < *best)) {
      best = clock.period_ps;
    }
  }
  if (best) {
    *best *= liberty_sdc_units(liberty_path).time_ps;
  }
  return best;
}

bool domino_profile(const Eprp_var::Eprp_dict& usyn_labels) {
  const auto it = usyn_labels.find("physical");
  return it != usyn_labels.end() && it->second == "domino_provisional";
}

void domino_profile_labels(const Options& opts, const std::string& lefs, Eprp_var::Eprp_dict& labels) {
  labels["lef"]        = lefs;
  labels["row_access"] = "default";
  if (opts.metadata) {
    const auto records = opts.metadata->select("livehd.physical.row_access", opts.top);
    if (records.size() > 1) {
      throw Lhd_error{"config", "multiple row-access conventions match this design", "keep one convention per design"};
    }
    if (!records.empty()) {
      const auto& record = *records.front();
      if (!record.HasMember("convention") || !record["convention"].IsObject()) {
        throw Lhd_error{"config", "row-access metadata needs a convention object", ""};
      }
      labels["row_access"] = livehd::metadata::canonical(record["convention"]);
    }
  }
  if (labels.contains("domino_clock") && !labels["domino_clock"].empty()) {
    return;
  }
  // The one constrained domain: an SDC whose only clock is defined on one
  // port. Anything else leaves domino_clock unset, which pass.usyn refuses
  // with a hint to name it.
  const auto sdc = synth_set(opts, "sdc", "");
  if (sdc.empty()) {
    return;
  }
  if (const auto clock = sdc_single_clock(sdc)) {
    labels["domino_clock"] = clock->port;
  }
}

std::vector<Sdc_clock> sdc_clocks(const std::string& sdc_path) {
  std::vector<Sdc_clock> found;
  for (const auto& clock : sdc_alone(sdc_path).clocks) {
    auto& out  = found.emplace_back();
    out.name   = clock.name;
    out.period = clock.period_ps;
    // The clock is on a port when its one source is a port (a generated clock's -source is where it comes
    // from, not where it is).
    if (clock.sources.size() == 1 && clock.sources.front().kind == livehd::timing::fast::Sdc_object::Kind::port) {
      out.port          = clock.sources.front().name;
      out.port_resolved = true;
    }
    if (clock.waveform_given) {
      out.waveform = std::array<double, 2>{clock.rise_ps, clock.fall_ps};
    }
  }
  return found;
}

std::optional<Sdc_clock> sdc_single_clock(const std::string& sdc_path) {
  auto clocks = sdc_clocks(sdc_path);
  if (clocks.size() == 1 && clocks.front().port_resolved) {
    return std::move(clocks.front());
  }
  return std::nullopt;
}

std::string flatten_label(const Options& opts) {
  const auto v = synth_set(opts, "flatten", "false");
  return str_tools::parse_bool(v).value_or(false) ? "true" : "auto";
}

std::string resolve_io_load(const Options& opts, const std::string& liberty) {
  if (const auto v = synth_set(opts, "io_load", "auto"); v != "auto") {
    return v;  // validated by check_known_set_passes
  }
  // tech_proxy scans the whole Liberty: one scan per file per process.
  static std::mutex                         mutex;
  static std::map<std::string, std::string> cache;
  std::lock_guard                           lock(mutex);
  if (const auto it = cache.find(liberty); it != cache.end()) {
    return it->second;
  }
  std::string load = "-1";
  if (!liberty.empty()) {
    if (const auto proxy = livehd::liberty::tech_proxy(liberty); proxy && proxy->not_cin_ff > 0) {
      load = std::format("{:.6g}", 16 * proxy->not_cin_ff);
    }
  }
  cache.emplace(liberty, load);
  return load;
}

std::string effective_memory_mode(const Options& opts) {
  auto mode = synth_set(opts, "memory", "auto");
  if (mode == "auto") {
    // A placed netlist goes to a physical flow, where a memory left native is a virtual proxy block that no backend
    // can implement (cnn's FIFOs reached the OpenROAD handoff as `__livehd_memory_*`, ODB-0092). So `auto` decides
    // per memory the way a physical flow does (sram_fit): a memory in a shape a fakeram flow would generate --
    // more than 4096 bits (ORFS's SYNTH_MEMORY_MAX_BITS default), at least 32 entries, at most 2 ports -- becomes
    // a generated SRAM macro (Liberty + LEF, bsg_fakeram style; pass/synth/sram_macro.hpp); any other memory
    // (small, shallow, a many-ported register file, or one no macro can realize) folds to flops. It used to fold
    // EVERY memory, so a large array became millions of flops. Explicit macro instances (fakeram cells with a
    // Liberty view) are cells and stay macros either way.
    if (const auto place = synth_set(opts, "place", "false");
        !place.empty() && place != "false" && place != "0" && place != "off") {
      mode = "sram_fit";
    }
  }
  return mode;
}

uint64_t memory_max_bits(const Options& opts) {
  const auto value = synth_set(opts, "memory.max_bits", "auto");
  if (value == "auto") {
    const auto mode = effective_memory_mode(opts);
    return mode == "sram" ? 2048 : mode == "sram_fit" ? 4097 : 1024;
  }
  uint64_t bits = 0;
  const auto [p, ec] = std::from_chars(value.data(), value.data() + value.size(), bits);
  if (value.empty() || ec != std::errc{} || p != value.data() + value.size()) {
    throw Lhd_error{"usage", std::format("synth.memory.max_bits expects auto or a non-negative bit count, got '{}'", value), ""};
  }
  return bits;
}

void merge_mapper_sets(const Options& opts, std::string_view method, Eprp_var::Eprp_dict& labels) {
  // Concurrency is lhd.jobs alone (0 = the available CPUs): ABC's worker cap follows it; its RAM admission still
  // gates each worker.
  if (method == "pass.abc") {
    labels["threads"] = std::to_string(std::max(1u, livehd::Job_manager::global().ceiling()));
  }
  // synth.delay / synth.memory are the run-wide spellings of source attributes;
  // the pass's own namespace (merged below) wins over them.
  bool have_delay = false;
  for (const auto& [k, v] : opts.sets) {
    if (k == "synth.delay" && !v.empty()) {
      labels["delay"] = v;
      have_delay      = true;
    } else if (k == "synth.abc_pre" && method == "pass.abc" && !v.empty()) {
      labels["pre"] = v;
    }
  }
  // synth.memory.max_bits is the one memory size threshold of both mappers (auto: 1024, or 2048 under sram).
  if (method == "pass.abc" || method == "pass.usyn") {
    labels["memory_max_bits"] = std::to_string(memory_max_bits(opts));
  }
  // synth.memory is the one storage knob of both mappers (pass.abc.memory / pass.usyn.memory are retired):
  // flops = fold every memory, macro = keep every memory native, auto = fold within synth.memory.max_bits (or over
  // 3 ports), sram = generated macros (pass/synth/sram_macro.hpp), folding only a memory below the smallest macro or
  // one no macro can realize.
  if (method == "pass.abc" || method == "pass.usyn") {
    // effective_memory_mode: with placement, `auto` is `sram_fit` (generated macros for fakeram-shaped memories,
    // flops for the rest); synth.memory=macro still keeps a memory native on purpose.
    const auto memory = effective_memory_mode(opts);
    if (memory == "flops") {
      labels["memory"] = "true";
    } else if (memory == "macro") {
      labels["memory"] = "false";
    } else if (memory == "sram" || memory == "sram_fit") {
      labels["memory"] = memory;
    } else {
      labels["memory"] = "auto";
    }
  }
  // A placed netlist goes on to clock-tree synthesis (OpenROAD CTS after the DEF handoff), which owns every clock
  // net. The mapper's clock fanout tree (pass.abc.icg_fanout, past icg_input_min register bits even on the primary
  // clock) splits one clock into hundreds of pre-buffered 16-sink nets that CTS can only balance net by net: on
  // NVDLA partition_p it left 1 ns of skew and hold repair ran out of buffers (RSZ-0060). The native placement
  // timer treats clock networks as ideal, so the tree buys placement nothing. An explicit pass.abc.icg_fanout,
  // merged below, still wins.
  if (method == "pass.abc") {
    const auto place = synth_set(opts, "place", "false");
    if (!place.empty() && place != "false" && place != "0" && place != "off") {
      labels["icg_fanout"] = "0";
    }
  }
  // The shared clock fraction applies when an SDC actually defines a clock.
  // Explicit mapper budgets win; an explicit fraction without a clock is an
  // error, while an untimed/default invocation remains supported.
  if (!have_delay) {
    std::string frac              = "0.4", sdc, liberty;
    bool        explicit_fraction = false;
    for (const auto& [k, v] : opts.sets) {
      if (k == "synth.delay_frac") {
        frac              = v;
        explicit_fraction = true;
      } else if (k == "synth.sdc") {
        sdc = v;
      }
    }
    if (!frac.empty()) {
      char*        end = nullptr;
      const double f   = std::strtod(frac.c_str(), &end);
      if (end == frac.c_str() || *end != '\0' || !std::isfinite(f) || !(f > 0.0)) {
        throw Lhd_error{"usage", std::format("synth.delay_frac expects a positive number, got '{}'", frac), ""};
      }
      // The SDC time unit is the Liberty unit of the library the mapper reads: synth.liberty, else the
      // $LHD_TECH_DIR default (an empty path silently meant ps: a 1 ns sky130 clock became 1 ps and `&nf -D 0.400`).
      liberty           = synth_liberty_or_default(opts);
      const auto period = sdc.empty() ? std::nullopt : sdc_min_clock_period_ps(sdc, liberty);
      if (!period && explicit_fraction) {
        throw Lhd_error{"usage",
                        "synth.delay_frac needs a synth.sdc with a resolvable create_clock -period",
                        "set synth.sdc or use synth.delay"};
      }
      if (period) {
        labels["delay"] = std::format("{:.3f}", f * *period);
      }
    }
  }
  if (const auto* mapper = mapper_of_method(method); mapper != nullptr && mapper->inherits_abc) {
    // The mapper exposes ABC's whole mapping vocabulary, so the ABC namespace is
    // the shared spelling; the pass's own namespace is merged last and wins.
    merge_sets(opts, "pass.abc", labels);
  }
  // The shared synth.<key> spellings (kSynthMapperLabels). A label the caller already resolved (`lhd synth`
  // reads synth_set with its own defaults, and gates clock_gate on the Liberty's ICG cell) stays.
  for (const auto key : kSynthMapperLabels) {
    const auto full = std::string("synth.") + std::string(key);
    if (labels.contains(std::string(key))) {
      continue;
    }
    for (const auto& [k, v] : opts.sets) {
      if (k == full) {
        labels[std::string(key)] = v;
      }
    }
  }
  // synth.block_size=auto derives the block from the operand width (the mappers' 0); a literal 0 is refused.
  if (const auto it = labels.find("block_size"); it != labels.end()) {
    if (it->second == "auto") {
      labels.erase(it);
    } else if (it->second == "0") {
      throw Lhd_error{"usage", "synth.block_size=0 is no longer the automatic value", "use synth.block_size=auto"};
    }
  }
  if (!labels.contains("io_load")) {
    labels["io_load"] = resolve_io_load(opts, synth_liberty_or_default(opts));
  }
  // One default for both mappers where the passes used to differ (an explicit synth.<key> was forwarded above).
  for (const auto& [key, def] : {std::pair{"area_relax", "100"},
                                  std::pair{"boundary", "false"},
                                  std::pair{"derived_clock", "true"},
                                  std::pair{"flatten", "false"}}) {
    if (!labels.contains(key)) {
      labels[key] = synth_set(opts, key, def);
    }
  }
  // A color is always one flat graph: synth.flatten=false still re-inlines a coloring that spans modules (or is one
  // color), only true forces the whole design into one region. There is no never-flatten mode.
  labels["flatten"] = flatten_label(opts);
  merge_sets(opts, method, labels);
  const auto profile  = synth_set(opts, "tune.profile", "auto");
  const auto validate = synth_set(opts, "tune.validate", "structural");
  if (profile != "auto" && profile != "on" && profile != "off") {
    throw Lhd_error{"usage", "synth.tune.profile expects auto|on|off", ""};
  }
  if (validate != "structural" && validate != "region" && validate != "design") {
    throw Lhd_error{"usage", "synth.tune.validate expects structural|region|design", ""};
  }
  labels["tune_profile"]  = profile;
  labels["tune_validate"] = validate;
  labels["tune_metadata"] = opts.metadata ? opts.metadata->json() : "[]";
  labels["tune_design"]   = opts.top;
  labels["tune_export"]   = synth_set(opts, "tune.export", "");
  labels["tune_attempts"] = synth_set(opts, "tune.attempts", "24");
  labels["tune_patience"] = synth_set(opts, "tune.patience", "3");
  {
    const auto share = synth_set(opts, "tune.min_share", "0.02");
    char*      end   = nullptr;
    const auto v     = std::strtod(share.c_str(), &end);
    if (end == share.c_str() || *end != '\0' || v < 0.0 || v > 1.0) {
      throw Lhd_error{"usage", std::format("synth.tune.min_share expects a fraction in [0,1], got '{}'", share), ""};
    }
    labels["tune_min_share"] = share;
  }
  if (!opts.workdir.empty() && !opts.workdir_scratch) {
    labels["tune_dir"] = (fs::path(opts.workdir) / "synth_tune").string();
  }
  labels["tune_persist"] = opts.incremental ? "true" : "false";
  // No satopt labels: satopt runs only in the compile graph pipeline, and a
  // mapper maps what compile produced.
}

bool mapper_maps_cells(const Options& opts, std::string_view method) {
  if (method != "pass.usyn") {
    return true;
  }
  Eprp_var::Eprp_dict labels;
  merge_sets(opts, method, labels);
  const auto it   = labels.find("tmap");
  const auto mode = it == labels.end() ? std::string_view{"abc"} : std::string_view{it->second};
  if (mode != "none" && mode != "abc" && mode != "native") {
    throw Lhd_error{"usage", "pass.usyn.tmap expects none|abc|native", ""};
  }
  return mode != "none";
}

// Validate every --set/--config entry against the live registry: a typo'd
// pass OR flag must error, never silently no-op (merge_sets copies labels
// blind). Requires init_engine().

// Typo help for --set/--config: every LISTED option whose final component
// matches `flag` (e.g. `potato.vcd` -> "maybe you meant: sim.vcd"). The scan
// runs only on the error path, and list_set_options() self-initializes the
// engine, so this is safe wherever validation runs.
std::string leaf_match_hint(std::string_view flag) {
  std::string out;
  int         n = 0;
  for (const auto& o : list_set_options()) {
    auto pos = o.name.rfind('.');
    if (pos == std::string::npos || std::string_view{o.name}.substr(pos + 1) != flag) {
      continue;
    }
    if (++n > 6) {
      out += "\n  …";
      break;
    }
    // Render the candidates the way `lhd list options` would, INLINE -- the
    // reader should not have to run a second command we could have run for
    // them (one `name=default  # first-sentence` line per match).
    auto             cut   = o.help.find(". ");
    std::string      brief = cut == std::string::npos ? o.help : o.help.substr(0, cut);
    constexpr size_t kMax  = 96;
    if (brief.size() > kMax) {
      brief.resize(kMax);
      while (!brief.empty() && (static_cast<unsigned char>(brief.back()) & 0xC0) == 0x80) {
        brief.pop_back();  // never cut a UTF-8 sequence mid-byte
      }
      brief += "…";
    }
    out += std::format("\n  {}={}  # {}", o.name, o.default_value, brief);
  }
  if (out.empty()) {
    return {};
  }
  return "maybe you meant:" + out;
}

void check_known_set_passes(const Options& opts) {
  for (const auto& [key, value] : opts.sets) {
    if (key.starts_with("route.")) {
      if (opts.command != "route") {
        throw Lhd_error{"usage", key + " belongs to lhd route", ""};
      }
      continue;  // route_command validates the setting for the selected mode.
    }
    if (key == "formal.jobs" || key == "formal.lec.jobs" || key == "sim.jobs" || key == "synth.threads") {
      throw Lhd_error{"usage", std::format("--set/--config '{}' was renamed", key), "use --set lhd.jobs=" + value};
    }
    if (key == "pass.satopt") {
      if (!str_tools::parse_bool(value).has_value()) {
        throw Lhd_error{"usage", "--set pass.satopt expects true|false", ""};
      }
      continue;
    }
    if (key == "pass.satopt.stages") {
      // Validated eagerly: a typo must not wait for the pass to run (it may not).
      std::string error;
      if (!livehd::satopt::parse_stages(value, livehd::satopt::Profile::shared, &error)) {
        throw Lhd_error{"usage", std::format("--set pass.satopt.stages: {}", error), ""};
      }
    }
    if (key.starts_with("pass.satopt.")) {
      const auto knob = std::string_view{key}.substr(std::string_view{"pass.satopt."}.size());
      if (std::find(livehd::satopt::kBudgetKeys.begin(), livehd::satopt::kBudgetKeys.end(), knob)
          != livehd::satopt::kBudgetKeys.end()) {
        livehd::satopt::Budget budget;
        std::string            error;
        if (!livehd::satopt::set_budget(budget, knob, value, &error)) {
          throw Lhd_error{"usage", std::format("--set {}", error), ""};
        }
      }
    }
    auto pos = key.rfind('.');
    if (pos == std::string::npos) {
      throw Lhd_error{"usage", std::format("--set expects pass.flag=value, got '{}={}'", key, value), ""};
    }
    auto pass = key.substr(0, pos);
    auto flag = key.substr(pos + 1);
    if (flag == "log") {
      // `<channel>.log=<level>` enables developer logging (livehd::log), a
      // namespace orthogonal to the pass-flag registry: validate the channel
      // and the level here, then apply_log_settings() records it.
      if (!livehd::log::is_channel(pass)) {
        throw Lhd_error{"usage",
                        std::format("--set/--config references unknown log channel '{}'", pass),
                        "`lhd list log-channels` lists the channels you can enable"};
      }
      bool ok = false;
      (void)livehd::log::parse_level(value, ok);
      if (!ok) {
        throw Lhd_error{"usage",
                        std::format("--set/--config log level '{}={}' must be off|error|warn|info|debug|trace", key, value),
                        ""};
      }
      continue;
    }
    // The sim.* command namespace owns DOTTED flags (sim.tune.dirty): route every
    // `sim.`-prefixed key whole, never split at its last dot into a pass
    // `sim.tune` that does not exist.
    if (key.starts_with("synth.")) {
      pass = "synth";
      flag = key.substr(6);
    }
    if (key.starts_with("sim.")) {
      pass = "sim";
      flag = key.substr(4);
    }
    const auto option_method = pass == "sim"     ? std::string_view{"sim"}
                               : pass == "synth" ? std::string_view{"synth"}  // retired synth.* keys carry hints too
                                                 : set_pass_method(pass);
    if (const auto hint = retired_set_hint(option_method, flag); !hint.empty()) {
      throw Lhd_error{"usage", std::format("--set/--config '{}' is no longer a public option", key), std::string{hint}};
    }
    if (pass == "lhd") {
      // The `lhd.*` kernel namespace: shared, cross-pass settings folded into
      // Options by apply_lhd_settings (not consumed by any single pass). Keep
      // this list in sync with apply_lhd_settings / list_set_options.
      if (flag != "seed" && flag != "top" && flag != "stats" && flag != "incremental" && flag != "jobs" && flag != "ram_max_mb"
          && flag != "ram_budget_mb" && flag != "ram_host_share" && flag != "steps") {
        throw Lhd_error{"usage",
                        std::format("--set/--config references unknown kernel flag 'lhd.{}'", flag),
                        "the lhd.* namespace takes: seed, top, stats, incremental, jobs, ram_max_mb, ram_budget_mb, "
                        "ram_host_share, steps (`lhd list options lhd`)"};
      }
      if (flag == "steps" && value != "off" && value != "light" && value != "full") {
        throw Lhd_error{"usage", std::format("lhd.steps expects off|light|full, got '{}'", value), "see `lhd describe lhd.steps`"};
      }
      if (flag == "ram_max_mb" && value != "auto") {
        uint64_t mb             = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), mb);
        if (error != std::errc{} || end != value.data() + value.size() || mb == 0) {
          throw Lhd_error{"usage", "lhd.ram_max_mb expects auto or a positive number of MiB",
                          "auto = min(80% of the machine's RAM, 96 GiB)"};
        }
      }
      if (flag == "ram_budget_mb") {
        char*        end = nullptr;
        const double mb  = std::strtod(value.c_str(), &end);
        if (value.empty() || *end != '\0' || !std::isfinite(mb) || mb < 0 || mb * 1048576.0 >= 0x1p64) {
          throw Lhd_error{"usage", "lhd.ram_budget_mb expects a non-negative number of MiB", "0 = no split by memory"};
        }
      }
      if ((flag == "stats" || flag == "incremental" || flag == "ram_host_share") && !str_tools::parse_bool(value).has_value()) {
        throw Lhd_error{"usage", std::format("--set/--config lhd.{} expects true|false, got '{}'", flag, value), ""};
      }
      if (flag == "jobs") {
        unsigned jobs           = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), jobs);
        if (error != std::errc{} || end != value.data() + value.size() || jobs > 4096) {
          throw Lhd_error{"usage", "lhd.jobs expects an integer from 0 to 4096", "0 selects the available CPUs"};
        }
      }
      continue;
    }
    if (mapper_of_method(pass) != nullptr && (flag == "tune_file" || flag == "tune_metadata" || flag == "tune_design")) {
      throw Lhd_error{"usage",
                      std::format("--set/--config '{}.{}' is INTERNAL", pass, flag),
                      "pass class-tagged JSON metadata as a positional input"};
    }
    if (mapper_of_method(pass) != nullptr && flag == "library") {
      // ONE Liberty spelling for the whole CLI: `synth.liberty`. Two knobs for
      // the same file is how `lhd pass abc --set synth.liberty=asap7.lib`
      // tech-mapped against the DEFAULT sky130 library and still reported
      // success -- the typed flag named a real option, just not the one
      // pass.abc read. pass.abc now resolves synth.liberty like everyone else.
      throw Lhd_error{"usage",
                      std::format("--set/--config '{}.library' was removed", pass),
                      std::format("use --set synth.liberty={0} instead (the one Liberty every reader shares: pass.abc, "
                                  "pass.usyn, pass.opentimer and `lhd synth`)",
                                  value)};
    }
    if (pass == "pass.usyn"
        && (flag == "timing_files" || flag == "invocation_context" || flag == "cache_dir" || flag == "lef"
            || flag == "row_access")) {
      // INTERNAL kernel-plumbed labels (synth.liberty/sdc/spef, the lhd
      // invocation record, the persistent cache root, and synth.lef /
      // positional livehd.physical.row_access metadata for the domino profile). A user --set either
      // did nothing or bypassed the one lhd.incremental switch; refuse it and
      // name the real spelling.
      throw Lhd_error{"usage",
                      std::format("--set/--config 'pass.usyn.{}' is INTERNAL", flag),
                      flag == "timing_files" ? "the timing environment comes from --set synth.liberty / synth.sdc / synth.spef"
                      : flag == "cache_dir"
                          ? "the logical/tmap cache lives under a named --workdir and follows --set lhd.incremental=true|false"
                      : flag == "lef"        ? "the LEFs come from --set synth.lef"
                      : flag == "row_access" ? "the row-access convention comes from positional livehd.physical.row_access metadata"
                                             : "the invocation record is captured by the lhd kernel, not by a --set"};
    }
    if (pass == "compile.yosys" && flag == "liberty") {
      // The yosys front-end's Liberty tech-map knob was dead code (the label was
      // read into a commented-out variable, so setting it changed nothing) and a
      // second `*.liberty` spelling on top of that. Deleted: synth.liberty is
      // the one Liberty knob, and pass.abc is what maps to cells.
      throw Lhd_error{"usage",
                      "--set/--config 'compile.yosys.liberty' was removed",
                      std::format("it never reached yosys; tech-map with `lhd pass abc` / `lhd synth` and pick the cells "
                                  "with --set synth.liberty={}",
                                  value)};
    }
    if (pass == "compile.slang" && flag == "liberty") {
      throw Lhd_error{"usage",
                      "compile.slang.liberty is an internal label",
                      "select the SRAM interfaces and mapper cells with --set synth.liberty=" + value};
    }
    if (pass == "compile" && flag == "cache") {
      // The per-tier switch was folded into the one kernel knob: a directed
      // answer, not the generic unknown-flag guess.
      throw Lhd_error{
          "usage",
          "--set/--config 'compile.cache' was removed",
          std::format("use --set lhd.incremental={} instead (one switch for the compile, pass.abc and formal caches)", value)};
    }
    if (pass == "compile.upass" && (flag == "roll" || flag == "roll_arrays" || flag == "roll_cap" || flag == "unroll")) {
      throw Lhd_error{"usage",
                      std::format("--set/--config '{}' was removed", key),
                      "use --set compile.unroll=false (the default) to preserve loops, or compile.unroll=true for benchmarking; "
                      "there are no per-array or trip-count controls"};
    }
    if (pass == "compile" && flag == "unroll") {
      // Kernel gate seeded into pass.upass as `unroll` (compile_sources).
      if (!str_tools::parse_bool(value).has_value()) {
        throw Lhd_error{"usage", std::format("--set/--config compile.{} expects true|false, got '{}'", flag, value), ""};
      }
      continue;
    }
    if (pass == "compile"
        && (flag == "lnast_fmt" || flag == "verify_frozen" || flag == "specialize_modules" || flag == "flatten"
            || flag == "unknown_zero" || flag == "sweep")) {
      // Kernel gates (not pass options): whether the pass.lnastfmt LNAST
      // self-check runs / whether pass.legalize freezes and re-checks the graphs.
      // Folded into a kernel decision; merge_sets never copies them into a pass
      // (their `pass` matches none).
      if (!str_tools::parse_bool(value).has_value()) {
        throw Lhd_error{"usage", std::format("--set/--config compile.{} expects true|false, got '{}'", flag, value), ""};
      }
      continue;
    }
    if (pass == "synth") {
      // `synth.*` is the synth-command namespace (consumed by synth_command, not
      // a pass). Single source of truth = kSynthSetOptions.
      const Synth_set_option* opt = nullptr;
      for (const auto& s : kSynthSetOptions) {
        if (s.name == flag) {
          opt = &s;
          break;
        }
      }
      if (opt == nullptr) {
        std::string known;
        for (const auto& s : kSynthSetOptions) {
          if (std::string_view{s.help}.starts_with("DEPRECATED")) {
            continue;
          }
          known += known.empty() ? "" : ", ";
          known += s.name;
        }
        throw Lhd_error{"usage",
                        std::format("--set/--config references unknown synth flag 'synth.{}'", flag),
                        std::format("the synth.* namespace takes: {}; pass tuning rides the pass namespaces (abc.*, color.*, "
                                    "opentimer.*)",
                                    known)};
      }
      if (opt->kind == Synth_set_option::Kind::mapper && find_mapper(value) == nullptr) {
        throw Lhd_error{"usage",
                        std::format("synth.mapper expects abc|usyn, got '{}'", value),
                        value == "synth" ? "the unate-synthesis mapper was renamed: use --set synth.mapper=usyn" : ""};
      }
      if (opt->kind == Synth_set_option::Kind::source_only) {
        throw Lhd_error{
            "usage",
            std::format("synth.{} is a source attribute with no run-wide value", flag),
            std::format("write ::[synth.{}=...] on a module, block, call or declaration; `lhd describe synth.{}`", flag, flag)};
      }
      if (flag == "abc_pre" && !livehd::synth_attr::valid_abc_pre(value)) {
        throw Lhd_error{"usage",
                        std::format("synth.abc_pre '{}' is not a ';'-separated list of allow-listed ABC optimization steps", value),
                        "e.g. `dc2`, `fraig; dc2`, `resyn2`, `&dch -f`, `&synch2 -K 6 -C 500`"};
      }
      if (flag == "memory" && value != "auto" && value != "flops" && value != "macro" && value != "sram" && value != "sram_fit") {
        throw Lhd_error{"usage", std::format("synth.memory expects auto|flops|macro|sram|sram_fit, got '{}'", value), ""};
      }
      if (flag == "memory.max_bits") {
        Options probe;
        probe.sets.emplace_back("synth.memory.max_bits", value);
        (void)memory_max_bits(probe);  // throws the usage error
      }
      if (flag == "io_load" && value != "auto") {
        char*        end = nullptr;
        const double ff  = std::strtod(value.c_str(), &end);
        if (value.empty() || *end != '\0' || !std::isfinite(ff) || ff < 0) {
          throw Lhd_error{"usage", std::format("--set/--config synth.io_load expects auto or a non-negative load in fF, got '{}'", value), ""};
        }
      }
      if (flag == "delay" && !value.empty()) {
        char*        end = nullptr;
        const double ps  = std::strtod(value.c_str(), &end);
        if (end == value.c_str() || *end != '\0' || !std::isfinite(ps) || ps < 0) {
          throw Lhd_error{"usage", std::format("--set/--config synth.delay expects a non-negative number of ps, got '{}'", value), ""};
        }
      }
      if (flag == "partition" && value != "auto" && value != "fine" && value != "coarse") {
        throw Lhd_error{"usage",
                        std::format("synth.partition expects auto|fine|coarse, got '{}'", value),
                        "fine = the abc profile, coarse = the usyn profile; auto follows synth.mapper"};
      }
      if (opt->kind == Synth_set_option::Kind::integer) {
        unsigned parsed      = 0;
        const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
        if (ec != std::errc{} || end != value.data() + value.size()) {
          throw Lhd_error{"usage",
                          std::format("--set/--config synth.{} expects a non-negative integer, got '{}'", flag, value),
                          ""};
        }
      }
      if ((opt->kind == Synth_set_option::Kind::boolean || (flag == "place.pcrs.balance" && value != "verified"))
          && !str_tools::parse_bool(value).has_value()) {
        throw Lhd_error{"usage", std::format("--set/--config synth.{} expects {}, got '{}'", flag, flag == "place.pcrs.balance" ? "true|false|verified" : "true|false", value), ""};
      }
      continue;
    }
    if (pass == "sim") {
      // `sim.*` is the sim-command namespace (consumed by sim_command, not a pass).
      // Single source of truth = kSimSetOptions (also feeds list_set_options and
      // the `lhd sim --help` options block, so the three never drift).
      const Sim_set_option* opt = nullptr;
      for (const auto& s : kSimSetOptions) {
        if (s.name == flag) {
          opt = &s;
          break;
        }
      }
      if (opt == nullptr) {
        std::string known;
        for (const auto& s : kSimSetOptions) {
          if (std::string_view{s.help}.starts_with("DEPRECATED")) {
            continue;
          }
          known += known.empty() ? "" : ", ";
          known += s.name;
        }
        // A flag DELETED outright gets its own reason (same table as the pass
        // namespaces below), not the generic near-miss list.
        for (const auto& [oldf, why] : kRemovedFlags) {
          if (oldf == flag) {
            throw Lhd_error{"usage", std::format("--set/--config 'sim.{}' was removed", flag), std::string{why}};
          }
        }
        // An old spelling (sim.color_dirty, sim.fence_ratio, sim.live_words,
        // sim.backend, sim.vcdfakedelay): a directed, copy-pasteable rename.
        if (const auto rn = renamed_sim_set(flag, value)) {
          throw Lhd_error{"usage",
                          std::format("--set/--config 'sim.{}' was renamed", flag),
                          std::format("use --set {}={} instead", rn->first, rn->second)};
        }
        auto near = leaf_match_hint(std::string_view{flag}.substr(flag.rfind('.') + 1));
        throw Lhd_error{"usage",
                        std::format("--set/--config references unknown sim flag 'sim.{}'", flag),
                        near.empty() ? std::format("the sim.* namespace takes: {}", known)
                                     : std::format("{}\nthe sim.* namespace takes: {}", near, known)};
      }
      // The value grammar of every Sim_set_option::Kind (lhd_sim_options.cpp).
      if (auto [msg, hint] = sim_set_value_error(*opt, value); !msg.empty()) {
        throw Lhd_error{"usage", std::move(msg), std::move(hint)};
      }
      continue;
    }
    auto renamed_flag = [](std::string_view f) -> std::string_view {
      for (const auto& [oldf, newf] : kRenamedFlags) {
        if (oldf == f) {
          return newf;
        }
      }
      return f;
    };
    auto method = set_pass_method(pass);
    if (method.empty()) {
      // A REMOVED namespace gets a directed answer, not a guessing game: name
      // the exact canonical spelling for THIS flag.
      for (const auto& rn : kRenamedSetPasses) {
        // `compile.sim.tune.dirty` splits as pass `compile.sim.tune`: the sim
        // namespace owns dotted flags, so a prefix match carries the rest over.
        std::string flag_full{flag};
        if (rn.old_ns != pass) {
          if (rn.new_ns != "sim" || !pass.starts_with(std::string{rn.old_ns} + ".")) {
            continue;
          }
          flag_full = std::format("{}.{}", pass.substr(rn.old_ns.size() + 1), flag);
        }
        std::string_view f2  = renamed_flag(flag_full);
        std::string      ns2 = std::string{rn.new_ns};
        std::string      v2  = value;
        // An old sim.* spelling reached through the removed namespace goes
        // straight to its CURRENT name: `compile.sim.color_dirty=1` -> use
        // sim.tune.dirty=on, never the rejected sim.color_dirty (a two-step dead end).
        std::string      renamed_sim_flag;
        if (ns2 == "sim") {
          if (const auto r = renamed_sim_set(f2, value)) {
            renamed_sim_flag = r->first.substr(4);
            v2               = r->second;
            f2               = renamed_sim_flag;
          }
        }
        if (rn.formal_split) {
          bool common = false;
          for (const auto& cf : kFormalCommonFlags) {
            if (cf == f2) {
              common = true;
              break;
            }
          }
          if (!common) {
            ns2 = "formal.lec";
          }
        }
        // A leaf the new namespace does not register either gets the DELETED
        // flag's own reason, not a rewrite into a second rejected spelling
        // (`lec.cache` -> "use formal.lec.cache" -> "was removed": a two-step
        // dead end). Only a leaf positively ABSENT from the target counts;
        // `sim` has no eprp method, its vocabulary is kSimSetOptions.
        bool known = true;
        if (ns2 == "sim") {
          known = false;
          for (const auto& s : kSimSetOptions) {
            if (s.name == f2) {
              known = true;
              break;
            }
          }
        } else if (const auto* m2 = Pass::eprp.get_method(set_pass_method(ns2)); m2 != nullptr) {
          known = m2->has_label(f2);
        }
        if (!known) {
          for (const auto& [oldf, why] : kRemovedFlags) {
            if (oldf == f2) {
              throw Lhd_error{"usage", std::format("--set/--config '{}.{}' was removed", pass, flag), std::string{why}};
            }
          }
        }
        throw Lhd_error{
            "usage",
            std::format("--set/--config '{}.{}' was removed (the {}.* spelling no longer exists)", pass, flag, rn.old_ns),
            std::format("use --set {}.{}={} instead", ns2, f2, v2)};
      }
      std::string known;
      for (const auto& sp : kSetPasses) {
        if (sp.list == Set_pass::List::none) {
          continue;  // legacy alias spellings stay accepted but unadvertised
        }
        known += known.empty() ? "" : ", ";
        known += sp.set_name;
      }
      auto near = leaf_match_hint(flag);
      throw Lhd_error{"usage",
                      std::format("--set/--config references unknown pass '{}'", pass),
                      near.empty() ? std::format("known passes: {} (`lhd list options`)", known)
                                   : std::format("{}\nknown passes: {}", near, known)};
    }
    if (method == "pass.color") {
      // The synth coloring's own options live under pass.color.synth.* (and
      // `synth_alg` became `mode`, which that namespace already says). Both
      // namespaces reach the one pass.color method, so the split is enforced
      // here: every option has exactly ONE spelling, and any other one answers
      // with the copy-pasteable replacement instead of silently applying.
      std::string_view leaf = flag == "synth_alg" ? std::string_view{"mode"} : std::string_view{flag};
      for (const auto& [oldf, newf] : kRenamedFlags) {
        if (oldf == leaf) {
          leaf = newf;  // e.g. `min` -> `min_ge`, now also under pass.color.synth
          break;
        }
      }
      if (const auto* cm = Pass::eprp.get_method(method); cm != nullptr && cm->has_label(leaf)) {
        const std::string_view want = set_flag_is_common(method, leaf) ? "pass.color" : "pass.color.synth";
        if (pass != want || leaf != flag) {
          throw Lhd_error{"usage",
                          std::format("--set/--config '{}.{}' is {}spelled '{}.{}'",
                                      pass,
                                      flag,
                                      want == "pass.color" && leaf == flag ? "" : "now ",  // never lived there
                                      want,
                                      leaf),
                          std::format("use --set {}.{}={} instead (options only the synth coloring reads live under "
                                      "pass.color.synth.*; everything else stays pass.color.*)",
                                      want,
                                      leaf,
                                      value)};
        }
      }
    }
    if (pass == "compile.aegraph" && flag == "after_bitwidth") {
      // Kernel bookkeeping (which slot runs after pass.bitwidth), not a user knob.
      throw Lhd_error{"usage",
                      std::format("--set/--config '{}' is kernel-managed, not a pass option", key),
                      "the kernel sets it on the pass.aegraph slot that runs after pass.bitwidth"};
    }
    if ((pass == "compile.cprop" || pass == "compile.aegraph") && (flag == "low_lanes" || flag == "loop_hoist")) {
      throw Lhd_error{"usage",
                      std::format("--set/--config '{}' was removed", key),
                      "low-lane narrowing and the loop-invariant hoist always run in every pass.aegraph slot (before and after "
                      "pass.bitwidth); a design that needs one off is a bug to report"};
    }
    if ((pass == "compile.cprop" || pass == "compile.aegraph") && (flag == "engine" || flag == "engine_slots")) {
      throw Lhd_error{"usage",
                      std::format("--set/--config '{}' was removed", key),
                      "the e-graph engine (pass.aegraph) is the only constant-propagation engine; the classic cprop engine and "
                      "its selectors are gone"};
    }
    if ((pass == "formal.lec" || pass == "formal") && flag == "preflight_engine") {
      throw Lhd_error{"usage",
                      std::format("--set/--config '{}' was removed", key),
                      "the LEC preflight always folds with the e-graph engine (pass.aegraph)"};
    }
    if (pass == "compile.cprop" || pass == "compile.aegraph") {
      // Both namespaces reach the one pass.aegraph method: every option has exactly ONE spelling.
      if (const auto* am = Pass::eprp.get_method("pass.aegraph"); am != nullptr && am->has_label(flag)) {
        const std::string_view want = set_flag_is_common("pass.aegraph", flag) ? "compile.cprop" : "compile.aegraph";
        if (pass != want) {
          throw Lhd_error{"usage",
                          std::format("--set/--config '{}' has one spelling", key),
                          std::format("use --set {}.{}={} instead", want, flag, value)};
        }
      }
    }
    if (pass == "compile.aegraph" && flag == "cost") {
      if (value != "synth" && value != "sim" && value != "auto") {
        throw Lhd_error{
            "usage",
            std::format("--set/--config compile.aegraph.cost expects synth|sim|auto, got '{}'", value),
            "auto is the default: sim under `lhd sim`, synth for every other command; an explicit synth|sim overrides it"};
      }
    }
    if (is_kernel_label(flag)) {
      throw Lhd_error{"usage",
                      std::format("--set/--config flag '{}' is kernel-managed, not a pass option", key),
                      "outputs ride typed slots (--emit/--emit-dir) and inputs are positional; see `lhd help`"};
    }
    const auto* m = Pass::eprp.get_method(method);
    if (m == nullptr || !m->has_label(flag)) {
      if (auto f2 = renamed_flag(flag); m != nullptr && f2 != flag && m->has_label(f2)) {
        std::string replacement_pass{pass};
        for (const auto& common : kFormalCommonFlags) {
          if (pass == "formal.lec" && common == f2) {
            replacement_pass = "formal";
            break;
          }
        }
        std::string replacement_value{value};
        std::string extra;
        if (flag == "prpfail" && !str_tools::parse_bool(value).has_value()) {
          replacement_value = "true";
          extra             = "\nsimfail filenames are derived from the formal test or resolved LEC top";
        }
        throw Lhd_error{"usage",
                        std::format("--set/--config '{}.{}' was renamed", pass, flag),
                        std::format("use --set {}.{}={} instead{}", replacement_pass, f2, replacement_value, extra)};
      }
      // A flag DELETED outright (not renamed) gets its own reason: the generic
      // "unknown flag" below would send the user hunting for a near-miss spelling
      // that does not exist.
      for (const auto& [oldf, why] : kRemovedFlags) {
        if (oldf == flag) {
          throw Lhd_error{"usage", std::format("--set/--config '{}.{}' was removed", pass, flag), std::string{why}};
        }
      }
      auto near = leaf_match_hint(flag);
      throw Lhd_error{"usage",
                      std::format("--set/--config references unknown flag '{}' of pass '{}'", flag, pass),
                      near.empty() ? std::format("`lhd list options {}\\..*` shows what {} accepts", pass, pass)
                                   : std::format("{}\n`lhd list options {}\\..*` shows what {} accepts", near, pass, pass)};
    }
    if ((flag == "simfail" || flag == "simfail_run") && !str_tools::parse_bool(value).has_value()) {
      throw Lhd_error{"usage", std::format("--set/--config {}.{} expects true|false, got '{}'", pass, flag, value), ""};
    }
  }
}

// pass.lnastfmt is a compiler self-check: it walks the LNAST verifying the
// producer built a well-formed tree and ONLY ever emits internal
// `lnast-malformed` diagnostics (never anything a user can act on). On a correct
// build it is pure overhead, so default it ON in debug builds (catch producer
// bugs early) and OFF in release. `--set compile.lnast_fmt=true|false` (or the
// bare `lnast_fmt`) overrides either default; validated by check_known_set_passes.
// `compile.unroll` (default false): whether a comptime range loop is UNROLLED
// into one instance per iteration on the way to the LGraph. Off, an eligible
// loop is kept as ONE replicated instance (pass.upass `unroll=false`); the backends
// that cannot consume the compact form expand it themselves. Validated by
// check_known_set_passes; seeded into pass.upass by compile_sources.
void run_satopt_step(Eprp_var& var, Eprp_var::Eprp_dict labels, Options& opts, Result& res) {
  merge_sets(opts, "pass.satopt", labels);
  if (opts.incremental && !opts.workdir.empty() && !opts.workdir_scratch) {
    labels["cache_dir"] = opts.workdir + "/satopt_cache";
  }
  // Always harvested: workdir() makes the scratch one when none was named,
  // and only the report's content reaches the result.
  const auto      report = (fs::path(workdir(opts)) / "satopt_report.json").string();
  std::error_code ec;
  fs::remove(report, ec);  // never harvest a previous run's report
  labels["report"] = report;
  run_step("pass.satopt", var, labels, opts, res);
  std::ifstream in(report, std::ios::binary);
  std::string   text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  auto          current = livehd::satopt::Report::parse(text);
  if (!current) {
    return;
  }
  // Several runs in one command (`lhd lec` optimizes both sides): one report.
  if (auto previous = livehd::satopt::Report::parse(res.satopt_json)) {
    previous->merge(*current);
    current = previous;
  }
  res.satopt_json = current->json();
}

std::optional<bool> satopt_setting(const Options& opts) {
  std::optional<bool> value;
  for (const auto& [key, v] : opts.sets) {
    if (key == "pass.satopt") {
      value = str_tools::parse_bool(v).value_or(false);
    }
  }
  return value;
}

Options library_model_opts(const Options& opts) {
  auto model_opts = opts;
  model_opts.libs.clear();
  model_opts.top.clear();
  model_opts.impl_top.clear();
  model_opts.ref_top.clear();
  // Appended last, so it wins over a user pass.satopt (satopt_setting keeps the
  // LAST entry): with every top cleared, satopt's pick_top_graph would reject
  // the multi-cell library.
  model_opts.sets.emplace_back("pass.satopt", "false");
  return model_opts;
}

bool satopt_during_compile(const Options& opts) {
  // Proof-backed simplification is opt-in for every command and input kind.
  return satopt_setting(opts).value_or(false);
}

bool compile_unroll_requested(const Options& opts) {
  bool unroll = false;
  for (const auto& [key, value] : opts.sets) {
    if (key == "compile.unroll") {
      unroll = str_tools::parse_bool(value).value_or(false);
    }
  }
  return unroll;
}

namespace {
// A `compile.<flag>` boolean gate that defaults ON in debug builds and OFF in
// release; `--set compile.<flag>=...` (or the bare `<flag>`) overrides either.
bool debug_default_gate(const Options& opts, std::string_view wanted) {
#ifdef NDEBUG
  bool enabled = false;
#else
  bool enabled = true;
#endif
  for (const auto& [key, value] : opts.sets) {
    std::string_view k{key};
    auto             pos  = k.rfind('.');
    auto             flag = pos == std::string_view::npos ? k : k.substr(pos + 1);
    auto             pass = pos == std::string_view::npos ? std::string_view{} : k.substr(0, pos);
    if (flag == wanted && (pass.empty() || pass == "compile")) {
      enabled = str_tools::parse_bool(value).value_or(false);
    }
  }
  return enabled;
}
}  // namespace

bool verify_frozen_enabled(const Options& opts) { return debug_default_gate(opts, "verify_frozen"); }

bool lnastfmt_enabled(const Options& opts) {
#ifdef NDEBUG
  bool enabled = false;
#else
  bool enabled = true;
#endif
  for (const auto& [key, value] : opts.sets) {
    std::string_view k{key};
    auto             pos  = k.rfind('.');
    auto             flag = pos == std::string_view::npos ? k : k.substr(pos + 1);
    auto             pass = pos == std::string_view::npos ? std::string_view{} : k.substr(0, pos);
    if (flag == "lnast_fmt" && (pass.empty() || pass == "compile")) {
      enabled = str_tools::parse_bool(value).value_or(false);
    }
  }
  return enabled;
}

// The Pyrope compile cache follows the one shared `lhd.incremental` switch
// (apply_lhd_settings folds it into Options before any command runs).
bool compile_cache_enabled(const Options& opts) { return opts.incremental; }

// Apply every `--set <channel>.log=<level>` to the livehd::log registry (the
// channel and level were already validated by check_known_set_passes). In a
// release build LHD_LOG is compiled out, so this just records levels nothing
// reads — `--set ...log=...` stays accepted across build modes either way.
void apply_log_settings(const Options& opts) {
  for (const auto& [key, value] : opts.sets) {
    auto pos = key.rfind('.');
    if (pos == std::string::npos || key.substr(pos + 1) != "log") {
      continue;
    }
    bool ok  = false;
    auto lvl = livehd::log::parse_level(value, ok);
    if (ok) {
      livehd::log::configure(key.substr(0, pos), lvl);
    }
  }
}

// Fold the `lhd.*` kernel namespace (shared, cross-pass settings) into Options.
// `lhd.seed` is the one RNG seed shared by every pass that wants determinism;
// `lhd.top` is an alias for the `--top` flag (the dedicated flag wins when both
// are given). Validated by check_known_set_passes; the keys stay in opts.sets
// (so they still hash into run_id) and merge_sets never copies them into a
// pass (their `pass` is "lhd", which matches no pass name).
void apply_lhd_settings(Options& opts) {
  for (const auto& [key, value] : opts.sets) {
    if (key == "lhd.seed") {
      opts.seed          = value;
      opts.seed_explicit = true;
    } else if (key == "lhd.top" && opts.top.empty()) {
      opts.top = value;
    } else if (key == "lhd.stats") {
      // canonical form of --stats; the flag and the set spelling both turn it on
      opts.stats = value != "false" && value != "0" && value != "off";
    } else if (key == "lhd.jobs") {
      opts.jobs = static_cast<unsigned>(std::stoul(value));
    } else if (key == "lhd.incremental") {
      opts.incremental = value != "false" && value != "0" && value != "off";
    } else if (key == "lhd.ram_budget_mb") {
      opts.ram_budget_mb = std::stod(value);
    } else if (key == "lhd.ram_max_mb") {
      // The measured hard ceiling: every footprint check and the RLIMIT_AS backstop (armed at startup at the
      // default, re-armed here so a larger value loosens it as well).
      livehd::cost::set_ram_max_mb(value == "auto" ? 0 : std::stoull(value));
      (void)livehd::cost::install_memory_backstop(true);
    } else if (key == "lhd.ram_host_share") {
      livehd::cost::set_host_share(str_tools::parse_bool(value).value_or(false));
    }
  }
  auto& jobs = livehd::Job_manager::global(-1, opts.gui);
  if (opts.gui_worker_id.empty()) {
    jobs.configure(opts.jobs);
  }

  // The cost profile of every fold site outside the two compile slots (specialize refolds, the sim post-splice
  // fold, synthesis loop cleanup and memory modules, the satopt cleanup, the LEC preflight): ONE process-wide
  // setting, set here on every command so a previous in-process run never leaks its profile. The caches key
  // on it (livehd::fold_salt_mix and the compile-cache context descriptor).
  livehd::set_fold_default_cost(resolve_aegraph_cost(opts) == "sim" ? livehd::Fold_cost::sim : livehd::Fold_cost::synth);
  std::string rules_disable;
  for (const auto& [key, value] : opts.sets) {
    if (key == "compile.aegraph.rules_disable") {
      rules_disable = value;  // last wins, like every pass flag
    }
  }
  livehd::set_fold_rules_disable(std::move(rules_disable));
}

std::string resolve_aegraph_cost(const Options& opts) {
  std::string cost = "auto";  // unset: follow the command (sim under `lhd sim`, synth elsewhere); an explicit value wins
  for (const auto& [key, value] : opts.sets) {
    if (key == "compile.aegraph.cost") {
      cost = value;
    }
  }
  if (cost == "auto") {
    return opts.command == "sim" ? "sim" : "synth";
  }
  return cost;
}

std::string cprop_engine_descriptor(const Options& opts) { return std::format("aegraph:both:cost={}", resolve_aegraph_cost(opts)); }

// The standard compile pipeline, in (set-name, EPRP method) order. The two
// fold slots run pass.aegraph under the set name compile.cprop (the driver
// merges compile.aegraph into the step).
std::vector<std::pair<std::string, std::string>> compile_graph_passes(const Options& opts) {
  // Strip derived annotations immediately after graph lowering. Cprop must
  // preserve integer semantics without them; the normal bitwidth pass recovers
  // widths afterward. Bitfuzz itself performs no inference or repair.
  std::vector<std::pair<std::string, std::string>> steps;
  for (const auto& [key, value] : opts.sets) {
    if (key == "compile.bitfuzz.mode" && value != "off") {
      steps.emplace_back("compile.bitfuzz", "pass.bitfuzz");
      break;
    }
  }

  const auto cprop = [&](int) { steps.emplace_back("compile.cprop", "pass.aegraph"); };
  cprop(0);
  steps.emplace_back("compile.bitwidth", "pass.bitwidth");
  steps.emplace_back("compile.enableopt", "pass.enableopt");
  // Inference can resolve values that cprop could not know yet (notably
  // reads of procedurally built constant tables). Fold their consumers and
  // infer widths on the resulting graph before coloring or emission.
  cprop(1);
  steps.emplace_back("compile.bitwidth", "pass.bitwidth");
  return steps;
}

uint64_t hash_bytes(const std::string& bytes) { return lh::woothash64(bytes.data(), bytes.size(), 1021); }

// ---- typed-emit helpers -----------------------------------------------------

std::string json_escape_min(std::string_view s);  // defined with the scan command below

// One `pub` export in a unit's manifest entry. `url` only for
// lambda exports (`ln:<unit>.<name>`). Published constant leaves also ride in
// unit metadata so a compile-cache partial restore can register them without
// synthesizing a separate `<unit>.__pub` wrapper.
struct Manifest_pub {
  std::string name;
  std::string kind;  // value|comb|mod|pipe|fluid
  std::string url;
};

// One manifest unit entry. `unit_kind` distinguishes file-level units
// ("file"), extracted lambdas (their durable lambda kind — restored onto the
// Lnast on load, the in-memory member doesn't ride the forest save), and the
// synthesized pub wrapper ("pub"). Empty = omit (non-ln emit kinds).
struct Manifest_unit {
  std::string               name;
  uint64_t                  hash{0};
  std::string               unit_kind;
  bool                      verilog_origin{false};  // durable: a Verilog-read tree (open ports legal, etc.)
  std::vector<Manifest_pub> pubs;                   // file units only (the pub index)
  // For `ln:` units: the live Lnast, so write_manifest can persist the
  // post-upass io_meta/bw_meta side-channels (otherwise empty on adopt, see
  // lnast.hpp). A loaded import restores them and skips re-elaboration.
  const Lnast*              ln{nullptr};
};

// Persist the SSA io_meta side-channel as JSON. Each entry uses short keys to
// keep big manifests compact; defaults are omitted on read.
void write_io_entry(std::ofstream& ofs, const Lnast_io_entry& e) {
  ofs << "{\"n\":\"" << json_escape_min(e.name) << "\",\"b\":" << e.bits << ",\"s\":" << (e.is_signed ? 1 : 0)
      << ",\"r\":" << (e.is_ref ? 1 : 0) << ",\"v\":" << (e.is_varargs ? 1 : 0) << ",\"k\":" << static_cast<int>(e.kind)
      << ",\"sg\":" << static_cast<int>(e.sig) << ",\"smin\":" << e.stages_min << ",\"smax\":" << e.stages_max << ",\"t\":\""
      << json_escape_min(e.type_name) << "\",\"hr\":" << (e.has_range ? 1 : 0) << ",\"rmin\":" << e.range_min << ",\"rmax\":"
      << e.range_max
      // has_default and the array-port view (`a:[N]T`) are as load-bearing as
      // the width: lnast.tolg builds its element view from array_size alone, so
      // dropping these three here silently re-lowers `a[i]` against the raw
      // packed bus on any unit restored from an ln: manifest.
      << ",\"hd\":" << (e.has_default ? 1 : 0) << ",\"as\":" << e.array_size << ",\"eb\":" << e.elem_bits
      << ",\"es\":" << (e.elem_signed ? 1 : 0) << ",\"ebool\":" << (e.elem_bool ? 1 : 0);
  // The exact bounds of a port past an i64, the inner dims of a
  // multi-dimensional array port and a generic port's deferred bound texts: a
  // pre-elaborated import skips upass.ssa, so a caller reads them from here.
  if (e.wide_range_min && e.wide_range_max) {
    ofs << ",\"wmin\":\"" << json_escape_min(e.wide_range_min->to_pyrope()) << "\",\"wmax\":\""
        << json_escape_min(e.wide_range_max->to_pyrope()) << '"';
  }
  if (!e.inner_dims.empty()) {
    ofs << ",\"dims\":[";
    for (size_t i = 0; i < e.inner_dims.size(); ++i) {
      ofs << (i ? "," : "") << e.inner_dims[i];
    }
    ofs << ']';
  }
  if (e.has_deferred_bound()) {
    ofs << ",\"bmax\":\"" << json_escape_min(e.bound_max_text) << "\",\"bmin\":\"" << json_escape_min(e.bound_min_text) << '"';
  }
  ofs << "}";
}

void write_unit_meta(std::ofstream& ofs, const Lnast& ln) {
  // Deferred templates are still source bodies. Their generic signature and
  // template flag must survive independently of the tree, just as they do in
  // the compile cache; otherwise reload lowers an unspecialized body as hardware.
  ofs << ",\"template\":" << (ln.is_template() ? "true" : "false") << ",\"blackbox\":" << (ln.is_blackbox() ? "true" : "false")
      << ",\"skip_timecheck\":" << (ln.get_skip_timecheck() ? "true" : "false")
      << ",\"skip_validcheck\":" << (ln.get_skip_validcheck() ? "true" : "false")
      << ",\"fluid\":" << (ln.is_fluid() ? "true" : "false")
      << ",\"skip_fluidcheck\":" << (ln.get_skip_fluidcheck() ? "true" : "false") << ",\"lg_name\":\""
      << json_escape_min(ln.get_lg_name()) << "\"";
  const auto write_strings = [&](std::string_view key, const std::vector<std::string>& values) {
    ofs << ",\"" << key << "\":[";
    for (size_t i = 0; i < values.size(); ++i) {
      if (i) {
        ofs << ',';
      }
      ofs << '\"' << json_escape_min(values[i]) << '\"';
    }
    ofs << ']';
  };
  write_strings("generics", ln.get_generics());
  write_strings("generic_defaults", ln.get_generic_defaults());
  const auto& io = ln.io_meta();
  if (!io.empty()) {
    ofs << ",\"io_meta\":{\"in\":[";
    for (size_t i = 0; i < io.inputs.size(); ++i) {
      if (i) {
        ofs << ',';
      }
      write_io_entry(ofs, io.inputs[i]);
    }
    ofs << "],\"out\":[";
    for (size_t i = 0; i < io.outputs.size(); ++i) {
      if (i) {
        ofs << ',';
      }
      write_io_entry(ofs, io.outputs[i]);
    }
    ofs << "]}";
  }
  const auto& bw = ln.bw_meta();
  if (!bw.empty()) {
    ofs << ",\"bw_meta\":[";
    bool first = true;
    // Ordered copy: absl hash iteration is per-process randomized, which made the manifest (and its content_hash)
    // differ between identical compiles (the compile cache's tree.bin writer sorts the same way).
    const std::map<std::string, BitwidthEntry> ordered(bw.ranges.begin(), bw.ranges.end());
    for (const auto& [name, e] : ordered) {
      if (!first) {
        ofs << ',';
      }
      first = false;
      ofs << "{\"n\":\"" << json_escape_min(name) << "\",\"mn\":" << e.min << ",\"mx\":" << e.max
          << ",\"u\":" << (e.unbounded ? 1 : 0) << "}";
    }
    ofs << "]";
  }
  if (const auto& demoted = ln.get_ssa_demoted(); !demoted.empty()) {
    const std::map<std::string, std::string> ordered(demoted.begin(), demoted.end());  // deterministic manifest
    ofs << ",\"ssa_demoted\":[";
    bool first = true;
    for (const auto& [name, base] : ordered) {
      if (!first) {
        ofs << ',';
      }
      first = false;
      ofs << "{\"n\":\"" << json_escape_min(name) << "\",\"b\":\"" << json_escape_min(base) << "\"}";
    }
    ofs << "]";
  }
  const auto& pub_values = ln.get_pub_values();
  if (!pub_values.empty()) {
    ofs << ",\"pub_values\":[";
    for (size_t i = 0; i < pub_values.size(); ++i) {
      if (i) {
        ofs << ',';
      }
      ofs << "{\"n\":\"" << json_escape_min(pub_values[i].first) << "\",\"v\":\"" << json_escape_min(pub_values[i].second) << "\"}";
    }
    ofs << "]";
  }
}

// ---- manifest.json: one file for the unit index AND the rebuild metadata -----
//
// Every generated directory (`sim/`, `synth/`, an emit dir) keeps ONE
// manifest.json. Besides the unit index it carries named entries the commands
// need to rebuild incrementally: the recorded `invocation` (what to replay) and
// any command-owned result entry (e.g. `synth`). Entries are kept across
// rewrites: write_manifest preserves every top-level key it does not own, and
// manifest_put replaces exactly one.
namespace {
constexpr std::string_view kManifestOwnedKeys[] = {"schema_version", "kind", "units"};

bool manifest_owns(std::string_view key) {
  return std::ranges::find(kManifestOwnedKeys, key) != std::end(kManifestOwnedKeys);
}

std::optional<rapidjson::Document> manifest_read(const std::string& dir) {
  const auto text = livehd::file_utils::read_file(dir + "/manifest.json");
  if (!text) {
    return std::nullopt;
  }
  rapidjson::Document doc;
  doc.Parse(text->c_str());
  if (doc.HasParseError() || !doc.IsObject()) {
    return std::nullopt;
  }
  return doc;
}

void manifest_write(const std::string& dir, const rapidjson::Document& doc) {
  rapidjson::StringBuffer                    sb;
  rapidjson::Writer<rapidjson::StringBuffer> w(sb);
  doc.Accept(w);
  const auto json = std::string(sb.GetString(), sb.GetSize()) + '\n';
  if (const auto error = livehd::file_utils::write_file_atomic(dir + "/manifest.json", json); error) {
    throw Lhd_error{"config", std::format("could not write {}/manifest.json: {}", dir, error.message()), ""};
  }
}
}  // namespace

// Set (or replace) one named entry of DIR/manifest.json to the JSON text
// `json_value`, keeping every other entry (the unit index included).
void manifest_put(const std::string& dir, std::string_view key, std::string_view json_value) {
  auto doc = manifest_read(dir);
  if (!doc) {
    doc.emplace();
    doc->SetObject();
    doc->AddMember("schema_version", 1, doc->GetAllocator());
  }
  rapidjson::Document value;
  value.Parse(std::string(json_value).c_str());
  if (value.HasParseError()) {
    throw Lhd_error{"internal", std::format("manifest entry '{}' is not valid JSON", key), ""};
  }
  rapidjson::Value k(std::string(key).c_str(), doc->GetAllocator());
  doc->RemoveMember(std::string(key).c_str());
  rapidjson::Value v;
  v.CopyFrom(value, doc->GetAllocator());
  doc->AddMember(k, v, doc->GetAllocator());
  manifest_write(dir, *doc);
}

// The JSON text of one named entry, if DIR/manifest.json holds it.
std::optional<std::string> manifest_get(const std::string& dir, std::string_view key) {
  const auto doc = manifest_read(dir);
  if (!doc) {
    return std::nullopt;
  }
  const auto it = doc->FindMember(std::string(key).c_str());
  if (it == doc->MemberEnd()) {
    return std::nullopt;
  }
  rapidjson::StringBuffer                    sb;
  rapidjson::Writer<rapidjson::StringBuffer> w(sb);
  it->value.Accept(w);
  return std::string{sb.GetString(), sb.GetSize()};
}

void write_manifest(const std::string& dir, std::string_view kind, const std::vector<Manifest_unit>& units) {
  // Entries this writer does not own (the recorded invocation, command results)
  // survive the rewrite of the unit index.
  std::vector<std::pair<std::string, std::string>> kept;
  if (const auto old = manifest_read(dir)) {
    for (auto it = old->MemberBegin(); it != old->MemberEnd(); ++it) {
      if (manifest_owns(it->name.GetString())) {
        continue;
      }
      rapidjson::StringBuffer                    sb;
      rapidjson::Writer<rapidjson::StringBuffer> w(sb);
      it->value.Accept(w);
      kept.emplace_back(it->name.GetString(), std::string{sb.GetString(), sb.GetSize()});
    }
  }
  std::ofstream ofs(dir + "/manifest.json");
  if (!ofs.is_open()) {
    throw Lhd_error{"config", std::format("could not write {}/manifest.json", dir), ""};
  }
  // `ln:` units live inside the hhds::Forest save (no per-unit file); the
  // per-unit file kinds carry a "file" entry.
  std::string_view ext = kind == "pyrope" ? ".prp" : (kind == "verilog" ? ".v" : (kind == "lnast-dump" ? ".lnast" : ""));
  ofs << "{\"schema_version\":1,\"kind\":\"" << kind << "\",\"units\":[";
  bool first = true;
  for (const auto& u : units) {
    if (!first) {
      ofs << ',';
    }
    first = false;
    ofs << "{\"name\":\"" << json_escape_min(u.name) << "\"";
    if (u.ln && u.name != u.ln->get_top_module_name()) {
      ofs << ",\"module_name\":\"" << json_escape_min(u.ln->get_top_module_name()) << "\"";
    }
    if (!ext.empty()) {
      // Every per-unit writer runs the unit name through the ONE long-name
      // policy (livehd::unit_file_stem): directory separators are collapsed (a
      // path-qualified Pyrope import spells its graph `../lib/core.core`) and a
      // name past NAME_MAX is shortened to a readable prefix plus a SHA-256.
      // The manifest must name the file that actually landed on disk.
      const std::string fname = livehd::unit_file_stem(u.name);
      ofs << ",\"file\":\"" << json_escape_min(fname) << ext << "\"";
    }
    ofs << ",\"content_hash\":\"" << std::format("{:016x}", u.hash) << "\"";
    if (!u.unit_kind.empty()) {
      ofs << ",\"unit_kind\":\"" << json_escape_min(u.unit_kind) << "\"";
    }
    if (u.verilog_origin) {
      ofs << ",\"verilog_origin\":true";
    }
    if (!u.pubs.empty()) {
      ofs << ",\"pub\":[";
      bool pfirst = true;
      for (const auto& p : u.pubs) {
        if (!pfirst) {
          ofs << ',';
        }
        pfirst = false;
        ofs << "{\"name\":\"" << json_escape_min(p.name) << "\",\"kind\":\"" << json_escape_min(p.kind) << "\"";
        if (!p.url.empty()) {
          ofs << ",\"url\":\"" << json_escape_min(p.url) << "\"";
        }
        ofs << "}";
      }
      ofs << "]";
    }
    if (u.ln != nullptr) {
      write_unit_meta(ofs, *u.ln);  // persist post-upass io_meta/bw_meta (ln: units)
    }
    ofs << "}";
  }
  ofs << "]}\n";
  ofs.close();
  for (const auto& [key, json] : kept) {
    manifest_put(dir, key, json);
  }
}

// ---- recorded invocation -----------------------------------------------------
//
// A generated command directory (`<workdir>/sim`, `<workdir>/synth`) records the
// command line that produced it as the manifest's `invocation` entry. Running
// the same command with no sources from inside that directory replays it, so the
// original sources are re-read and the incremental machinery runs exactly as if
// the full command had been typed again. Arguments given on the replay are
// appended to the recorded ones, so they win.
void record_invocation(const Options& opts, std::string_view command, const std::string& workdir, const std::string& dir) {
  std::error_code ec;
  rapidjson::StringBuffer                    sb;
  rapidjson::Writer<rapidjson::StringBuffer> w(sb);
  w.StartObject();
  w.Key("command");
  w.String(std::string(command).c_str());
  w.Key("cwd");
  w.String(std::filesystem::current_path(ec).string().c_str());
  w.Key("workdir");
  w.String(std::filesystem::absolute(workdir, ec).string().c_str());
  w.Key("argv");
  w.StartArray();
  // Everything after argv[0] except the mode switches that are the replay's own
  // choice and the workdir (re-supplied on replay).
  const auto& argv = opts.invocation_argv;
  for (size_t i = 1; i < argv.size(); ++i) {
    const auto& a = argv[i];
    if (a == "--") {
      for (; i < argv.size(); ++i) {
        w.String(argv[i].c_str());
      }
      break;
    }
    if (a == "--setup-only" || a == "--run-only" || a == "--bench" || a == "--bench-hw" || a.starts_with("--bench=")) {
      continue;
    }
    if (a == "--workdir") {
      ++i;
      continue;
    }
    if (a.starts_with("--workdir=")) {
      continue;
    }
    w.String(a.c_str());
  }
  w.EndArray();
  w.EndObject();
  manifest_put(dir, "invocation", std::string_view{sb.GetString(), sb.GetSize()});
}

bool replay_recorded_invocation(Options& opts) {
  if ((opts.command != "sim" && opts.command != "synth") || !opts.files.empty() || !opts.ins.empty() || !opts.in_dirs.empty()) {
    return false;
  }
  std::error_code ec;
  // `lhd synth --workdir W --from/--only/--until/--list-steps` (and `lhd step`) with no sources: W's recorded run.
  const bool      steps
      = opts.command == "synth" && !opts.workdir.empty() && (opts.step_list || !opts.step_from.empty() || !opts.step_until.empty());
  const auto cwd
      = steps ? (std::filesystem::absolute(opts.workdir, ec) / "synth").string() : std::filesystem::current_path(ec).string();
  const auto record = manifest_get(cwd, "invocation");
  if (!record) {
    return false;
  }
  rapidjson::Document doc;
  doc.Parse(record->c_str());
  const auto bad = [&] {
    throw Lhd_error{"config",
                    std::format("{}/manifest.json holds an unreadable recorded invocation", cwd),
                    "rerun the original command"};
  };
  if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("command") || !doc["command"].IsString() || !doc.HasMember("cwd")
      || !doc["cwd"].IsString() || !doc.HasMember("workdir") || !doc["workdir"].IsString() || !doc.HasMember("argv")
      || !doc["argv"].IsArray()) {
    bad();
  }
  if (opts.command != doc["command"].GetString()) {
    return false;  // e.g. `lhd synth` inside a sim dir: nothing to replay
  }
  std::vector<std::string> args;
  args.emplace_back(opts.invocation_argv.empty() ? std::string{"lhd"} : opts.invocation_argv[0]);
  std::vector<std::string> raw_args;
  bool after_separator = false;
  // A step restart applies its own --set on top of the recorded ones: a key given again here replaces the recorded value
  // (parse_args refuses one key with two values); it never writes over the recorded run's result file.
  std::set<std::string>    overridden;
  if (steps) {
    for (size_t i = 1; i + 1 < opts.invocation_argv.size(); ++i) {
      if (opts.invocation_argv[i] == "--set") {
        const auto& kv = opts.invocation_argv[i + 1];
        overridden.insert(kv.substr(0, kv.find('=')));
      }
    }
  }
  const auto& recorded = doc["argv"].GetArray();
  for (rapidjson::SizeType i = 0; i < recorded.Size(); ++i) {
    if (!recorded[i].IsString()) {
      continue;
    }
    const std::string_view a{recorded[i].GetString()};
    after_separator = after_separator || a == "--";
    if (steps && !after_separator && (a == "--list-steps" || a == "--strict-binary")) {
      continue;  // the recorded run's own step flags (a fresh --until run) never steer the restart
    }
    if (steps && !after_separator && i + 1 < recorded.Size() && recorded[i + 1].IsString()) {
      const std::string_view value{recorded[i + 1].GetString()};
      if (a == "--result-json" || a == "--from" || a == "--until" || a == "--only"
          || (a == "--set" && overridden.contains(std::string(value.substr(0, value.find('=')))))) {
        ++i;
        continue;
      }
    }
    (after_separator ? raw_args : args).emplace_back(a);
  }
  args.emplace_back("--workdir");
  args.emplace_back(doc["workdir"].GetString());
  bool command_word_skipped = false;
  for (size_t i = 1; i < opts.invocation_argv.size(); ++i) {
    if (!command_word_skipped && opts.invocation_argv[i] == opts.command) {
      command_word_skipped = true;
      continue;
    }
    if (steps && (opts.invocation_argv[i] == "--workdir" || opts.invocation_argv[i] == "--result-json")
        && i + 1 < opts.invocation_argv.size()) {
      // the replay runs in the recorded cwd: a relative path typed here must keep meaning this directory
      args.push_back(opts.invocation_argv[i]);
      args.push_back(std::filesystem::absolute(opts.invocation_argv[++i], ec).string());
      continue;
    }
    args.push_back(opts.invocation_argv[i]);
  }
  // LiveHD overrides belong before the source-reader separator. In particular,
  // --workdir and --result-json must not become slang options on replay.
  args.insert(args.end(), raw_args.begin(), raw_args.end());
  // Sources were recorded as typed, so they resolve from the original cwd.
  std::filesystem::current_path(doc["cwd"].GetString(), ec);
  if (ec) {
    throw Lhd_error{"missing_file",
                    std::format("the recorded invocation ran in {}, which cannot be entered: {}", doc["cwd"].GetString(), ec.message()),
                    "rerun the original command"};
  }
  std::vector<char*> argv_ptrs;
  for (auto& a : args) {
    argv_ptrs.push_back(a.data());
  }
  opts          = parse_args(static_cast<int>(argv_ptrs.size()), argv_ptrs.data());
  opts.replayed = true;
  return true;
}

// Pair-form adapter for the per-unit-file emit kinds (pyrope/verilog/
// lnast-dump), which carry no unit_kind/pub metadata.
void write_manifest(const std::string& dir, std::string_view kind, const std::vector<std::pair<std::string, uint64_t>>& units) {
  std::vector<Manifest_unit> rich;
  rich.reserve(units.size());
  for (const auto& [name, hash] : units) {
    Manifest_unit mu;  // unit_kind/verilog_origin/pubs keep their defaults
    mu.name = name;
    mu.hash = hash;
    rich.push_back(std::move(mu));
  }
  write_manifest(dir, kind, rich);
}

// ---- ln: directories (hhds::Forest::save + manifest.json) -------------------

// Persist `units` as ONE hhds::Forest::save directory (the `ln:` interchange
// form): forest.txt + binary tree bodies (attrs included) + a manifest.json
// enumerating the unit names with content hashes.
void save_ln_dir(Options& opts, Result& res, const std::vector<std::shared_ptr<Lnast>>& units, const std::string& dir) {
  (void)opts;
  if (units.empty()) {
    throw Lhd_error{"config", "no LNAST units to emit as ln:", ""};
  }
  ensure_dir(dir);

  auto sorted = units;
  std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
    if (a->get_top_module_name() != b->get_top_module_name()) {
      return a->get_top_module_name() < b->get_top_module_name();
    }
    return a->is_template() && !b->is_template();
  });

  // Identity specializations deliberately retain the template's public name.
  // Both bodies are needed: existing callers use the concrete body, while new
  // callers can bind different generics. Give only this legal pair distinct
  // forest keys; every other duplicate remains a configuration error.
  absl::flat_hash_set<std::string> storage_names;
  for (const auto& ln : sorted) {
    storage_names.emplace(ln->get_top_module_name());
  }
  absl::flat_hash_map<const Lnast*, std::string> template_storage;
  for (size_t i = 0; i < sorted.size();) {
    size_t end = i + 1;
    while (end < sorted.size() && sorted[end]->get_top_module_name() == sorted[i]->get_top_module_name()) {
      ++end;
    }
    if (end - i > 1) {
      const auto& tmpl      = sorted[i];
      const bool  defaulted = !tmpl->get_generics().empty() && tmpl->get_generic_defaults().size() == tmpl->get_generics().size()
                              && std::none_of(tmpl->get_generic_defaults().begin(),
                                              tmpl->get_generic_defaults().end(),
                                              [](const auto& value) { return value.empty(); });
      if (end - i != 2 || !tmpl->is_template() || sorted[i + 1]->is_template() || !defaulted
          || tmpl->get_lambda_kind() != sorted[i + 1]->get_lambda_kind()) {
        throw Lhd_error{"config", std::format("duplicate LNAST unit name '{}'", tmpl->get_top_module_name()), ""};
      }
      auto key = std::format("{}.__ln_template", tmpl->get_top_module_name());
      if (!storage_names.emplace(key).second) {
        throw Lhd_error{"config", std::format("LNAST template storage name '{}' collides with another unit", key), ""};
      }
      template_storage.emplace(tmpl.get(), std::move(key));
    }
    i = end;
  }

  auto                       forest = hhds::Forest::create();
  std::vector<Manifest_unit> manifest;
  for (const auto& ln : sorted) {
    std::string name{ln->get_top_module_name()};
    if (const auto it = template_storage.find(ln.get()); it != template_storage.end()) {
      name = it->second;
    }
    ln->export_into(*forest, name);
    std::ostringstream oss;
    ln->dump(oss);  // hash the canonical text form (deterministic)
    oss << ln->get_simulation_init();
    Manifest_unit u;
    u.name           = name;
    u.hash           = hash_bytes(oss.str());
    u.verilog_origin = ln->is_verilog_origin();
    u.ln             = ln.get();  // persist io_meta/bw_meta for fast import reuse
    // Durable unit metadata: the lambda kind (an in-memory Lnast
    // member, lost across the forest save) and the file unit's pub index.
    if (name.size() > 6 && name.ends_with(".__pub")) {
      u.unit_kind = "pub";
    } else if (!ln->get_lambda_kind().empty()) {
      u.unit_kind = std::string(ln->get_lambda_kind());
    } else {
      u.unit_kind = "file";
    }
    for (const auto& p : ln->get_pub_list()) {
      Manifest_pub mp;
      mp.name = p.name;
      mp.kind = p.kind;
      if (p.kind != "value") {
        mp.url = std::format("ln:{}.{}", name, p.name);
      }
      u.pubs.push_back(std::move(mp));
    }
    manifest.push_back(std::move(u));
  }
  forest->save(dir);
  write_manifest(dir, "ln", manifest);
  res.outputs.push_back(dir);
}

// Restore the post-upass io_meta/bw_meta side-channels a unit entry carries
// (written by write_unit_meta). adopt() loads them empty; restoring them lets a
// pre-elaborated import skip re-elaboration (it already holds its final body).
void restore_unit_meta(const rapidjson::Value& u, Lnast& ln) {
  if (u.HasMember("template") && u["template"].IsBool()) {
    ln.set_template(u["template"].GetBool());
  }
  if (u.HasMember("blackbox") && u["blackbox"].IsBool()) {
    ln.set_blackbox(u["blackbox"].GetBool());
  }
  if (u.HasMember("skip_timecheck") && u["skip_timecheck"].IsBool()) {
    ln.set_skip_timecheck(u["skip_timecheck"].GetBool());
  }
  if (u.HasMember("skip_validcheck") && u["skip_validcheck"].IsBool()) {
    ln.set_skip_validcheck(u["skip_validcheck"].GetBool());
  }
  if (u.HasMember("fluid") && u["fluid"].IsBool()) {
    ln.set_fluid(u["fluid"].GetBool());  // 3f-fluid E
  }
  if (u.HasMember("skip_fluidcheck") && u["skip_fluidcheck"].IsBool()) {
    ln.set_skip_fluidcheck(u["skip_fluidcheck"].GetBool());  // 3f-fluid L
  }
  if (u.HasMember("lg_name") && u["lg_name"].IsString()) {
    ln.set_lg_name(u["lg_name"].GetString());
  }
  // Only OVERWRITE what the file actually carries: an `ln:` dir written before
  // these keys existed has no "generics"/"generic_defaults", and setting them
  // unconditionally would CLEAR whatever the loaded tree already established.
  const auto read_strings = [&](const char* key, auto&& setter) {
    if (!u.HasMember(key) || !u[key].IsArray()) {
      return;
    }
    std::vector<std::string> values;
    for (const auto& value : u[key].GetArray()) {
      if (value.IsString()) {
        values.emplace_back(value.GetString());
      }
    }
    setter(std::move(values));
  };
  read_strings("generics", [&](std::vector<std::string> v) { ln.set_generics(std::move(v)); });
  read_strings("generic_defaults", [&](std::vector<std::string> v) { ln.set_generic_defaults(std::move(v)); });
  auto read_entries = [](const rapidjson::Value& arr, std::vector<Lnast_io_entry>& out) {
    for (const auto& e : arr.GetArray()) {
      if (!e.IsObject() || !e.HasMember("n")) {
        continue;
      }
      Lnast_io_entry x;
      x.name        = e["n"].GetString();
      x.bits        = e.HasMember("b") ? e["b"].GetInt() : 0;
      x.is_signed   = !e.HasMember("s") || e["s"].GetInt() != 0;
      x.is_ref      = e.HasMember("r") && e["r"].GetInt() != 0;
      x.is_varargs  = e.HasMember("v") && e["v"].GetInt() != 0;
      x.kind        = e.HasMember("k") ? static_cast<Io_kind>(e["k"].GetInt()) : Io_kind::none;
      x.sig         = e.HasMember("sg") ? static_cast<Io_sig>(e["sg"].GetInt()) : Io_sig::none;
      x.stages_min  = e.HasMember("smin") ? e["smin"].GetInt() : 0;
      x.stages_max  = e.HasMember("smax") ? e["smax"].GetInt() : 0;
      x.type_name   = e.HasMember("t") ? e["t"].GetString() : "";
      x.has_range   = e.HasMember("hr") && e["hr"].GetInt() != 0;
      x.range_min   = e.HasMember("rmin") ? e["rmin"].GetInt64() : 0;
      x.range_max   = e.HasMember("rmax") ? e["rmax"].GetInt64() : 0;
      x.has_default = e.HasMember("hd") && e["hd"].GetInt() != 0;
      x.array_size  = e.HasMember("as") ? e["as"].GetInt64() : 0;
      x.elem_bits   = e.HasMember("eb") ? e["eb"].GetInt() : 0;
      x.elem_signed = e.HasMember("es") && e["es"].GetInt() != 0;
      x.elem_bool   = e.HasMember("ebool") && e["ebool"].GetInt() != 0;
      if (e.HasMember("wmin") && e["wmin"].IsString() && e.HasMember("wmax") && e["wmax"].IsString()) {
        const auto wmin = Dlop::from_pyrope(e["wmin"].GetString());
        const auto wmax = Dlop::from_pyrope(e["wmax"].GetString());
        if (wmin && wmax && wmin->is_integer() && wmax->is_integer()) {
          x.wide_range_min = *wmin;
          x.wide_range_max = *wmax;
        }
      }
      if (e.HasMember("dims") && e["dims"].IsArray()) {
        for (const auto& d : e["dims"].GetArray()) {
          if (d.IsInt64()) {
            x.inner_dims.push_back(d.GetInt64());
          }
        }
      }
      x.bound_max_text = e.HasMember("bmax") && e["bmax"].IsString() ? e["bmax"].GetString() : "";
      x.bound_min_text = e.HasMember("bmin") && e["bmin"].IsString() ? e["bmin"].GetString() : "";
      out.push_back(std::move(x));
    }
  };
  if (u.HasMember("io_meta") && u["io_meta"].IsObject()) {
    const auto& m = u["io_meta"];
    if (m.HasMember("in") && m["in"].IsArray()) {
      read_entries(m["in"], ln.io_meta().inputs);
    }
    if (m.HasMember("out") && m["out"].IsArray()) {
      read_entries(m["out"], ln.io_meta().outputs);
    }
    // Lnast_tree_io::find() memoizes a name -> position index; every mutation of
    // the port vectors must retire it or later lookups miss the loaded ports.
    ln.io_meta().invalidate_index();
  }
  if (u.HasMember("bw_meta") && u["bw_meta"].IsArray()) {
    for (const auto& e : u["bw_meta"].GetArray()) {
      if (!e.IsObject() || !e.HasMember("n")) {
        continue;
      }
      BitwidthEntry be;
      be.min       = e.HasMember("mn") ? e["mn"].GetInt64() : 0;
      be.max       = e.HasMember("mx") ? e["mx"].GetInt64() : 0;
      be.unbounded = !e.HasMember("u") || e["u"].GetInt() != 0;
      ln.bw_meta().ranges.emplace(e["n"].GetString(), be);
    }
  }
  if (u.HasMember("pub_values") && u["pub_values"].IsArray()) {
    std::vector<std::pair<std::string, std::string>> values;
    for (const auto& e : u["pub_values"].GetArray()) {
      if (e.IsObject() && e.HasMember("n") && e["n"].IsString() && e.HasMember("v") && e["v"].IsString()) {
        values.emplace_back(e["n"].GetString(), e["v"].GetString());
      }
    }
    ln.set_pub_values(std::move(values));
  }
  if (u.HasMember("ssa_demoted") && u["ssa_demoted"].IsArray()) {
    for (const auto& e : u["ssa_demoted"].GetArray()) {
      if (e.IsObject() && e.HasMember("n") && e["n"].IsString() && e.HasMember("b") && e["b"].IsString()) {
        ln.note_ssa_demoted(e["n"].GetString(), e["b"].GetString());
      }
    }
  }
}

// True when `ln` was read from Pyrope source: its root's location names a
// `.prp` file. Only the Verilog reader mints a verilog_origin unit.
static bool unit_source_is_pyrope(const Lnast& ln) {
  const auto root = ln.get_root();
  return !root.is_invalid() && ln.span_of(root).file.ends_with(".prp");
}

// Load every unit of an `ln:` directory. The units share the loaded forest.
std::vector<std::shared_ptr<Lnast>> load_ln_dir(const std::string& dir) {
  if (::access((dir + "/forest.txt").c_str(), R_OK) != 0) {
    throw Lhd_error{"missing_file",
                    std::format("ln: input is not a forest directory: {}", dir),
                    "expected a directory produced by --emit-dir ln:DIR/ (forest.txt + manifest.json)"};
  }
  const auto manifest_json = livehd::file_utils::read_file(dir + "/manifest.json");
  if (!manifest_json) {
    throw Lhd_error{"missing_file", std::format("missing {}/manifest.json", dir), ""};
  }
  rapidjson::Document doc;
  doc.Parse(manifest_json->c_str());
  if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("units") || !doc["units"].IsArray()) {
    throw Lhd_error{"config", std::format("malformed manifest.json in {}", dir), ""};
  }

  check_ir_body_magic(dir, "tree_", kHhdsTreeBodyMagic, "ln:");
  auto forest = hhds::Forest::create();
  forest->load(dir);

  std::vector<std::shared_ptr<Lnast>> out;
  for (const auto& u : doc["units"].GetArray()) {
    if (!u.IsObject() || !u.HasMember("name") || !u["name"].IsString()) {
      throw Lhd_error{"config", std::format("malformed unit entry in {}/manifest.json", dir), ""};
    }
    std::string_view module_name = u["name"].GetString();
    if (u.HasMember("module_name")) {
      if (!u["module_name"].IsString() || u["module_name"].GetStringLength() == 0) {
        throw Lhd_error{"config", std::format("malformed module name in {}/manifest.json", dir), ""};
      }
      module_name = u["module_name"].GetString();
    }
    auto ln = Lnast::adopt(forest, module_name, u["name"].GetString());
    if (!ln) {
      throw Lhd_error{"config", std::format("unit '{}' listed in manifest but missing from the forest", u["name"].GetString()), ""};
    }
    // Restore the durable unit metadata the forest save doesn't
    // carry: the lambda kind (inliner/tolg gate on it) and the pub index.
    if (u.HasMember("unit_kind") && u["unit_kind"].IsString()) {
      std::string_view uk = u["unit_kind"].GetString();
      if (uk != "file" && uk != "pub") {
        ln->set_lambda_kind(uk);
      }
    }
    // A Verilog-read tree keeps Verilog semantics across the ln: round-trip
    // (e.g. open output ports are legal — see the tolg undriven/unresolved
    // origin gate), so a reloaded forest stays lenient.
    const bool verilog_origin = u.HasMember("verilog_origin") && u["verilog_origin"].IsBool() && u["verilog_origin"].GetBool();
    if (verilog_origin && !unit_source_is_pyrope(*ln)) {
      ln->set_verilog_origin(true);
    }
    if (u.HasMember("pub") && u["pub"].IsArray()) {
      for (const auto& p : u["pub"].GetArray()) {
        if (p.IsObject() && p.HasMember("name") && p["name"].IsString() && p.HasMember("kind") && p["kind"].IsString()) {
          ln->add_pub(p["name"].GetString(), p["kind"].GetString());
        }
      }
    }
    restore_unit_meta(u, *ln);  // io_meta/bw_meta (empty on adopt) for import reuse
    if (verilog_origin && !ln->is_verilog_origin()) {
      // An older lhd also set verilog_origin on a hand-written
      // `::[timecheck=false]` Pyrope unit: before skip_timecheck split off, the
      // one flag was the timing opt-out too. Pyrope source is never Verilog, so
      // restore what the flag meant there, the timing opt-out, and none of the
      // Verilog semantics (raw-bit storage, the reader's explicit `~` widths, …).
      ln->set_skip_timecheck(true);
    }
    // Concrete stateful bodies are already elaborated, including SSA and
    // width narrowing. Rewalking them on the ln:-only path can reinterpret
    // their private temporaries. Templates still need call-site elaboration.
    const auto kind = ln->get_lambda_kind();
    if (!ln->is_template() && !ln->io_meta().empty() && (kind == "mod" || kind == "pipe")) {
      ln->set_pre_elaborated(true);
    }
    out.push_back(std::move(ln));
  }
  if (out.empty()) {
    throw Lhd_error{"config", std::format("ln: directory {} holds no units", dir), ""};
  }
  // The function registry resolves generics through the first body with a
  // public name. Keep templates ahead of their identity specializations.
  std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a->is_template() && !b->is_template(); });
  return out;
}

void emit_ln_outputs(const std::vector<std::shared_ptr<Lnast>>& units, Options& opts, Result& res) {
  for (const auto& e : opts.emit_dirs) {
    if (e.kind != "ln") {
      continue;
    }
    save_ln_dir(opts, res, units, e.path);
  }
}

// `--emit-dir lnast-dump:DIR/` — the round-trippable textual LNAST dump
// (Lnast::dump text form), one <unit>.lnast per unit. A debug/
// test observable: the binary interchange form stays `ln:`.
void emit_lnast_dump_outputs(const std::vector<std::shared_ptr<Lnast>>& units, Options& opts, Result& res) {
  for (const auto& e : opts.emit_dirs) {
    if (e.kind != "lnast-dump") {
      continue;
    }
    if (units.empty()) {
      throw Lhd_error{"config", "no LNAST units to emit as lnast-dump:", ""};
    }
    ensure_dir(e.path);

    auto sorted = units;
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
      return a->get_top_module_name() < b->get_top_module_name();
    });
    std::vector<std::pair<std::string, uint64_t>> manifest;
    for (const auto& ln : sorted) {
      std::string name{ln->get_top_module_name()};
      if (!manifest.empty() && manifest.back().first == name) {
        throw Lhd_error{"config", std::format("duplicate LNAST unit name '{}'", name), ""};
      }
      std::ostringstream oss;
      ln->dump(oss);
      const auto    stem = livehd::unit_file_stem(name);
      std::ofstream ofs(std::format("{}/{}.lnast", e.path, stem));
      if (!ofs.is_open()) {
        throw Lhd_error{"config", std::format("could not write {}/{}.lnast", e.path, stem), ""};
      }
      ofs << oss.str();
      manifest.emplace_back(name, hash_bytes(oss.str()));
    }
    write_manifest(e.path, "lnast-dump", manifest);
    res.outputs.push_back(e.path);
  }
}

// Generate per-module Verilog with inou.cgen.verilog into `odir`, returning
// the sorted module names. `default_srcmap` seeds cgen.srcmap before the user's
// --set is merged, so the directory emit path (where each `.map` lands adjacent
// to its `.v`) ships the source map by default while `--set cgen.srcmap=0` can
// still turn it off.
std::vector<std::string> cgen_into(Options& opts, Result& res, Eprp_var& input, const std::string& odir, bool default_srcmap,
                                   std::string_view top) {
  Eprp_var selected;
  if (!top.empty()) {
    const auto root = pick_top_graph(input, "", std::string(top), "", "compile", "inou.cgen.verilog");
    std::vector<std::shared_ptr<hhds::Graph>> pending{root};
    absl::flat_hash_set<const hhds::Graph*>   seen;
    while (!pending.empty()) {
      auto graph = std::move(pending.back());
      pending.pop_back();
      if (!graph || !seen.insert(graph.get()).second) {
        continue;
      }
      selected.add(graph);
      for (auto node : graph->body().nodes()) {
        if (livehd::graph_util::type_op_of(node) == Ntype_op::Sub) {
          if (auto child = node.get_subnode_graph()) {
            pending.push_back(std::move(child));
          }
        }
      }
    }
    // Reachability alone is not the design. A module this compile ELABORATED
    // FROM SOURCE belongs in the emit even when no Sub instance survives to
    // point at it: an empty sink module (`module obs(input d); endmodule`) has
    // its instance removed as dead once lowered, and pruning on reachability
    // then dropped a module the source declared -- silently, on a round trip
    // (//lhd/tests:slang_struct_net_wire_test section 8; the real case is a DPI
    // wrapper that is only empty under SYNTHESIS). An entry that arrived purely
    // as a pre-compiled `lg:` library input has no unit here, so it is still
    // pruned, which is what the --top filter is for.
    absl::flat_hash_set<std::string> own_units;
    for (const auto& ln : input.lnasts) {
      if (!ln) {
        continue;
      }
      const std::string name{ln->get_top_module_name()};
      own_units.insert(name);
      // A graph is named `<unit>.<entity>`; a unit-level lnast carries just the
      // file, so accept a graph whose file half matches too.
      if (const auto dot = name.rfind('.'); dot != std::string::npos) {
        own_units.insert(name.substr(0, dot));
      }
    }
    if (!own_units.empty()) {
      for (const auto& graph : input.graphs) {
        if (!graph || seen.contains(graph.get())) {
          continue;
        }
        const std::string gname{graph->get_name()};
        const auto        dot = gname.rfind('.');
        if (own_units.contains(gname) || (dot != std::string::npos && own_units.contains(gname.substr(0, dot)))) {
          seen.insert(graph.get());
          selected.add(graph);
        }
      }
    }
  }
  // --top selects the design and its callees, not unrelated library entries.
  // A library emission (no top) deliberately retains every supplied graph.
  auto& var = top.empty() ? input : selected;
  ensure_dir(odir);
  Eprp_var::Eprp_dict labels{
      {"odir", odir}
  };
  if (default_srcmap) {
    labels["srcmap"] = "1";
  }
  merge_sets(opts, "compile.cgen", labels);  // user --set compile.cgen.srcmap=... overrides the seeded default
  run_step("inou.cgen.verilog", var, labels, opts, res);

  std::vector<std::string> names;
  names.reserve(var.graphs.size());
  for (const auto& g : var.graphs) {
    names.emplace_back(g->get_name());
  }
  std::sort(names.begin(), names.end());
  for (const auto& n : names) {
    auto f = std::format("{}/{}.v", odir, livehd::unit_file_stem(n));
    if (::access(f.c_str(), R_OK) != 0) {
      throw Lhd_error{"internal", std::format("inou.cgen.verilog did not produce {}", f), "check the step log in --workdir"};
    }
  }
  return names;
}

void emit_verilog_outputs(Options& opts, Result& res, Eprp_var& var) {
  bool wants_verilog = find_slot(opts.emits, "verilog") != nullptr || find_slot(opts.emit_dirs, "verilog") != nullptr;
  if (!wants_verilog) {
    return;
  }
  if (var.graphs.empty()) {
    throw Lhd_error{"config",
                    "no synthesizable modules to emit as verilog",
                    "the design produced no LGraphs (e.g. a pure-comptime pyrope program has no module IO)"};
  }

  for (const auto& e : opts.emit_dirs) {
    if (e.kind != "verilog") {
      continue;
    }
    auto                                          names = cgen_into(opts, res, var, e.path, /*default_srcmap=*/true, opts.top);
    std::vector<std::pair<std::string, uint64_t>> manifest;
    for (const auto& n : names) {
      const auto content = livehd::file_utils::read_file(std::format("{}/{}.v", e.path, livehd::unit_file_stem(n)));
      manifest.emplace_back(n, hash_bytes(content.value_or("")));
    }
    write_manifest(e.path, "verilog", manifest);
    res.outputs.push_back(e.path);
  }

  for (const auto& e : opts.emits) {
    if (e.kind != "verilog") {
      continue;
    }
    // One declared file: per-module cgen into scratch, then a deterministic
    // (name-sorted) concatenation.
    auto          scratch = std::format("{}/cgen_{:03d}", workdir(opts), ++step_counter);
    auto          names   = cgen_into(opts, res, var, scratch, /*default_srcmap=*/false, opts.top);
    std::ofstream ofs(e.path);
    if (!ofs.is_open()) {
      throw Lhd_error{"config", std::format("could not write {}", e.path), ""};
    }
    for (const auto& n : names) {
      std::ifstream ifs(std::format("{}/{}.v", scratch, livehd::unit_file_stem(n)));
      ofs << ifs.rdbuf();
    }
    res.outputs.push_back(e.path);
  }
}

// The DUT side of `lhd sim`: lgraph -> typed LNAST -> native state kernels into `odir` (the stems it wrote).
std::vector<std::string> sim_into(Options& opts, Result& res, Eprp_var& var, const std::string& odir) {
  ensure_dir(odir);

  // Resolve the full graph name once to disambiguate modules with the same entity name.
  std::string top_full;
  if (!opts.top.empty() && opts.top != "-auto-top") {
    std::vector<std::string> names;
    names.reserve(var.graphs.size());
    for (const auto& g : var.graphs) {
      if (g) {
        names.emplace_back(g->get_name());
      }
    }
    top_full = resolve_top_name(names, opts.top, "lhd.sim");
    if (top_full.empty()) {
      livehd::diag::warn("lhd.sim", "top-not-found", "name")
          .msg("top '{}' matches no module (or is ambiguous); the VCD will not be rooted at it", opts.top)
          .emit();
      top_full = opts.top;
    }
  }

  Eprp_var::Eprp_dict labels{
      {"odir", odir}
  };
  if (opts.sim_observe) {
    labels["observe"] = "true";
  }
  labels["runtime_support"] = opts.sim_runtime_support ? "true" : "false";
  labels["incremental"]     = opts.incremental ? "true" : "false";
  merge_sets(opts, "compile.cgen", labels);
  // sim.* is the ONE sim vocabulary: the codegen
  // options ride the same names as the runtime `lhd sim` command, and the
  // compile.sim.* spelling does not exist (a --set of it errors with the
  // inline sim.* suggestion).
  for (const auto& [k, v] : opts.sets) {
    if (k == "sim.vcd") {
      labels["vcd"] = v;
    } else if (k == "sim.vcd_fake_delay") {
      labels["vcd_fake_delay"] = v;
    } else if (k == "sim.slop_u") {
      labels["slop_u"] = v;
    } else if (k == "sim.debug") {
      labels["debug"] = v;
    } else if (k == "compile.unknown_zero") {
      labels["unknown_zero"] = v;
    } else if (k == "sim.unroll_sites") {
      labels["unroll_sites"] = v;
    }
  }
  // The tune vector always reaches cgen RESOLVED and concrete (explicit --set >
  // sim.tune.file > the workdir's tuned decision > default), never through
  // opts.sets: see Options::sim_tune.
  labels["jobs"] = std::to_string(livehd::Job_manager::global().ceiling());
  for (auto& [label, value] : sim_tune_codegen_labels(opts, res)) {
    labels[label] = std::move(value);
  }
  // One knob, three shapes: false = no VCD, FILE = that path, true = a path
  // derived from the top ("<entity>.vcd" next to wherever the binary runs).
  if (auto it = labels.find("vcd"); it != labels.end()) {
    if (it->second == "false" || it->second == "0" || it->second == "off") {
      it->second.clear();
    } else if (str_tools::parse_bool(it->second).value_or(false)) {
      it->second = std::string{top_entity_of(top_full.empty() ? "sim" : top_full)} + ".vcd";
    }
  }
  if (!top_full.empty()) {
    labels["top"] = top_full;  // only the top module emits the VCD
  }
  // `lhd sim` has ONE flow (todo/livehd/2sl-llvm-only-sim.md): lgraph -> typed LNAST (pass.lg2lnast) -> native state
  // kernels (pass/lnast_llvm), with the testbench lowered to an object beside them (inou/prp/tb_llvm). A design or run
  // it cannot do is an error. The standalone kernel exporter is lhd pass lnast-llvm.
  if (opts.command == "sim") {
    std::string declined;
    if (labels["backend"] == "slop") {
      declined = "sim.tune.backend=slop: the generated-C++ Slop simulator was removed (the LLVM kernels are the only simulator)";
    } else {
      livehd::lnast_llvm::Sim_request request;
      request.graphs       = var.graphs;
      request.top          = top_full;
      request.odir         = odir;
      request.incremental  = opts.incremental;
      request.dump_bitcode = opts.sim_dump_bitcode;
      request.prune_dead   = !opts.sim_observe && !opts.sim_testbench_file.empty();
      if (request.prune_dead) {
        std::string err;
        if (!prp_tb::discover_cells(opts.sim_testbench_file, request.observed_cells, err)) {
          throw Lhd_error{"unsupported", err, ""};
        }
      }
      if (auto uz = labels.find("unknown_zero"); uz != labels.end()) {
        request.unknown_zero = str_tools::parse_bool(uz->second).value_or(false);
      }
      // sim.tune.dirty (the resolved tune vector): "true"/"false" when sim.tune.dirty itself is pinned (explicit or
      // tune file), "auto" otherwise -- a pinned fence alone does not force the gating (sim_tune_codegen_labels)
      if (auto d = labels.find("color_dirty"); d != labels.end() && d->second != "auto") {
        request.dirty = str_tools::parse_bool(d->second).value_or(false) ? "on" : "off";
      }
      for (const auto& [k, v] : opts.sets) {
        if (k == "pass.lg2lnast.passes") {
          request.passes = v;
        } else if (k == "sim.tune.region") {  // 3f-fluid TG2: token-region kernels (off | on | auto)
          request.region = v;
        }
      }
      // the last source holds the test blocks; the modules it imports are the DUTs
      if (request.top.empty() && !opts.sim_testbench_file.empty()) {
        std::vector<std::string> names;
        for (const auto& graph : request.graphs) {
          names.emplace_back(graph->get_name());
        }
        std::string err;
        if (!prp_tb::discover_duts(opts.sim_testbench_file, names, request.duts, err)) {
          throw Lhd_error{"unsupported", err, ""};
        }
      }
      Phase_timer phase(res, "pass.lnast_sim");
      const auto  emitted = livehd::lnast_llvm::emit_sim(request);
      if (emitted.ok) {
        res.recipe_steps.emplace_back(std::format("pass.lnast_sim words:{} instructions:{} invalid_checks:{}",
                                                  emitted.words,
                                                  emitted.instructions,
                                                  emitted.invalid_checks));
        return emitted.stems;
      }
      declined = emitted.why;
    }
    throw Lhd_error{"unsupported", std::format("`lhd sim` does not cover this run: {}", declined), ""};
  }
  // The generated C++ simulator (inou.cgen.sim) is gone: `--emit-dir sim:` is only the directory `lhd sim` writes.
  throw Lhd_error{"unsupported",
                  "`--emit-dir sim:` no longer generates a C++ simulator (inou.cgen.sim was removed)",
                  "run `lhd sim` to simulate, or `lhd pass lnast-llvm --emit-dir sim:DIR` for the native kernels"};
}

// Locate a header staged in the bazel RUNFILES of the running binary (e.g. the
// `cc_direct_headers` sim-runtime deps): walk up from the executable dir to a
// `*.runfiles` ancestor and bounded-search it for `header`, returning its
// directory (cached per header). Empty when there is no runfiles layout (a
// plain dev checkout) — the caller then falls back to the sibling ../hlop. This
// makes `lhd sim`'s host-compile self-sufficient in any runfiles context (a
// child sim spawned by `lhd lec`, a test that data-deps //lhd, ...), not only
// from a repo-root cwd where ../hlop resolves.
std::string find_header_in_runfiles(std::string_view header) {
  static absl::flat_hash_map<std::string, std::string> cache;
  std::string                                          key{header};
  if (auto it = cache.find(key); it != cache.end()) {
    return it->second;
  }
  // Candidate runfiles roots. `get_exe_path()` is symlink-RESOLVED (proc_pidpath
  // / readlink) so it usually points OUTSIDE the runfiles tree — the reliable
  // source is bazel's RUNFILES_DIR / TEST_SRCDIR env (set for a `bazel test`/`run`
  // and inherited by a child `lhd sim` spawned by `lhd lec`); the exe-ancestor
  // walk is a backstop for a genuinely in-runfiles executable.
  // The CWD anchor comes FIRST: a bazel test runs with cwd inside the LIVE
  // sandbox's runfiles (…/<target>.runfiles/_main), while RUNFILES_DIR /
  // TEST_SRCDIR can point at a torn-down/reused sandbox instance (observed: a
  // child `lhd sim` spawned by `lhd formal verify` got -I dirs into a dead
  // darwin-sandbox tree and the driver compile failed with "no such file").
  std::vector<fs::path> roots;
  {
    std::error_code cec;
    for (fs::path p = fs::current_path(cec); !cec && !p.empty() && p != p.root_path(); p = p.parent_path()) {
      if (p.filename().string().find(".runfiles") != std::string::npos) {
        roots.push_back(p);
        break;
      }
    }
    // Direct `./bazel-bin/lhd/lhd` execution has no RUNFILES_DIR and the
    // resolved executable path points into the output base, outside the
    // sibling `.runfiles` tree. The repository-root invocation is the normal
    // developer path, so probe its stable Bazel symlink explicitly.
    const auto direct = fs::current_path(cec) / "bazel-bin" / "lhd" / "lhd.runfiles";
    if (!cec && fs::is_directory(direct, cec)) {
      roots.push_back(direct);
    }
  }
  for (const char* env : {"RUNFILES_DIR", "TEST_SRCDIR"}) {
    if (const char* v = std::getenv(env); v != nullptr && *v != 0) {
      roots.emplace_back(v);
    }
  }
  for (fs::path p = livehd::file_utils::get_exe_path(); !p.empty() && p != p.root_path(); p = p.parent_path()) {
    if (p.filename().string().find(".runfiles") != std::string::npos) {
      roots.push_back(p);
      break;
    }
  }
  // A bazel-BUILT (not `bazel run`) lhd invoked BY PATH from another repo's cwd —
  // `../livehd/bazel-bin/lhd/lhd sim ... --workdir w` run from the lhdsuite
  // checkout — sets no RUNFILES_DIR, has no `.runfiles` ancestor, and the
  // cwd-anchored `bazel-bin/lhd/lhd.runfiles` probe above looks under the WRONG
  // repository. What it does have is the sibling `<exe>.runfiles` directory bazel
  // writes next to every binary; get_exe_path() is symlink-resolved, so this lands
  // in bazel-out where that sibling also exists. Without it the sim runtime probes
  // silently miss (slop.hpp/iassert.hpp still resolve from the ../hlop dev layout).
  {
    std::error_code   rec;
    const std::string exe_dir = livehd::file_utils::get_exe_path();  // the DIRECTORY holding the binary
    for (fs::directory_iterator it(exe_dir, fs::directory_options::skip_permission_denied, rec), end; !exe_dir.empty() && it != end;
         it.increment(rec)) {
      if (rec) {
        rec.clear();
        continue;
      }
      if (it->path().filename().string().ends_with(".runfiles")) {
        roots.push_back(it->path());
      }
    }
  }
  // Runfiles stage each external repo as a direct child; the sim headers live at
  // <repo>/hlop/<h> (hlop), <repo>/src/<h> (iassert), or flat. Probe those bounded
  // candidates per child — access() follows any repo symlink, so no recursive walk
  // (the runfiles tree has symlink cycles a naive follow-symlinks recursion hangs on).
  std::string     result;
  std::error_code ec;
  for (const auto& root : roots) {
    for (fs::directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; it != end && result.empty();
         it.increment(ec)) {
      if (ec) {
        ec.clear();
        continue;
      }
      for (const char* sub : {"", "hlop", "src", "ot", "inou/cgen"}) {
        fs::path cand = (*sub != 0) ? it->path() / sub / header : it->path() / header;
        if (::access(cand.c_str(), R_OK) == 0) {
          result = cand.parent_path().string();
          break;
        }
      }
    }
    if (!result.empty()) {
      break;
    }
  }
  cache.emplace(std::move(key), result);
  return result;
}

// `--emit-dir sim:DIR/` — the simulator directory `lhd sim` writes: the kernel objects of pass.lnast_sim plus a
// manifest of their content hashes.
void emit_sim_outputs(Options& opts, Result& res, Eprp_var& var) {
  const auto* sim_out = find_slot(opts.emit_dirs, "sim");
  if (sim_out == nullptr) {
    return;
  }
  if (var.graphs.empty()) {
    throw Lhd_error{"config",
                    "no synthesizable modules to emit as sim:",
                    "the design produced no LGraphs (a pure-comptime program has no module IO)"};
  }
  const auto&                                   dir   = sim_out->path;
  const auto                                    stems = sim_into(opts, res, var, dir);
  std::vector<std::pair<std::string, uint64_t>> manifest;
  const auto                                    record = [&](const std::string& unit, const fs::path& path) {
    const auto bytes = livehd::file_utils::read_file(path.string());
    if (!bytes) {
      throw Lhd_error{"config", "could not read simulator output " + path.string(), ""};
    }
    manifest.emplace_back(unit, hash_bytes(*bytes));
  };
  for (const auto& stem : stems) {
    record(stem, fs::path(dir) / (stem + ".dut.json"));
  }
  for (const auto& entry : fs::directory_iterator(dir)) {
    const auto filename = entry.path().filename().string();
    if (filename.ends_with(".llvm.o")) {
      record(filename, entry.path());
    }
  }
  std::ranges::sort(manifest);
  write_manifest(dir, "sim", manifest);
  compile_cache_store_sim_artifact(opts, res, dir);
  res.outputs.push_back(dir);
}

void emit_isabelle_outputs(Options& opts, Result& res, Eprp_var& var) {
  for (const auto& e : opts.emit_dirs) {
    if (e.kind != "isabelle") {
      continue;
    }
    if (var.graphs.empty()) {
      throw Lhd_error{"config", "no LGraphs to emit as Isabelle", "the input produced no synthesizable modules"};
    }
    ensure_dir(e.path);
    Eprp_var::Eprp_dict labels{
        {"path", e.path}
    };
    if (!opts.top.empty()) {
      labels["top"] = opts.top;
    }
    // The formal tools share the `formal.` root:
    // formal.normalize applies to Isabelle, and the
    // tool-specific formal.isabelle.* overrides them.
    for (const auto& [k, v] : opts.sets) {
      if (k == "formal.normalize") {
        labels["normalize"] = v;
      }
    }
    merge_sets(opts, "formal.isabelle", labels);
    run_step("pass.isabelle", var, labels, opts, res);
    res.outputs.push_back(e.path);
  }
}

void emit_lean_outputs(Options& opts, Result& res, Eprp_var& var) {
  for (const auto& e : opts.emit_dirs) {
    if (e.kind != "lean") {
      continue;
    }
    if (var.graphs.empty()) {
      throw Lhd_error{"config", "no LGraphs to emit as Lean", "the input produced no synthesizable modules"};
    }
    ensure_dir(e.path);
    Eprp_var::Eprp_dict labels{
        {"path", e.path}
    };
    if (!opts.top.empty()) {
      labels["top"] = opts.top;
    }
    merge_sets(opts, "formal.lean", labels);
    run_step("pass.lean", var, labels, opts, res);
    res.outputs.push_back(e.path);
  }
}

// Pyrope source emission (LNAST -> .prp via pass.prp_writer). Variable
// cardinality is inherent (one .prp per unit), so only --emit-dir pyrope:DIR/
// is supported; validate_emits rejects the single-file form.
void emit_pyrope_outputs(Options& opts, Result& res, Eprp_var& var) {
  for (const auto& e : opts.emit_dirs) {
    if (e.kind != "pyrope") {
      continue;
    }
    if (var.lnasts.empty()) {
      throw Lhd_error{"unsupported",
                      "no LNAST units to emit as pyrope",
                      "pyrope output needs lnast/pyrope inputs (there is no LGraph -> LNAST decompiler)"};
    }
    ensure_dir(e.path);
    Eprp_var::Eprp_dict labels;
    labels["odir"] = e.path;
    merge_sets(opts, "compile.prp_writer", labels);  // e.g. --set compile.prp_writer.debug=true
    run_step("pass.prp_writer", var, labels, opts, res);

    // pass.prp_writer emits one .prp per SOURCE FILE (a file-level unit plus
    // every `<file>.<entity>` lambda lifted out of it share `<file>.prp`), so
    // the manifest is keyed on the file, not on each unit.
    std::vector<std::string> names;
    names.reserve(var.lnasts.size());
    for (const auto& ln : var.lnasts) {
      if (ln->is_template()) {
        continue;  // never emitted (see pass.prp_writer)
      }
      std::string full(ln->get_top_module_name());
      names.emplace_back(full.substr(0, full.find('.')));
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    std::vector<std::pair<std::string, uint64_t>> manifest;
    for (const auto& n : names) {
      auto       f       = std::format("{}/{}.prp", e.path, livehd::unit_file_stem(n));
      const auto content = livehd::file_utils::read_file(f);
      if (!content) {
        throw Lhd_error{"internal", std::format("pass.prp_writer did not produce {}", f), "check the step log in --workdir"};
      }
      manifest.emplace_back(n, hash_bytes(*content));
    }
    write_manifest(e.path, "pyrope", manifest);
    res.outputs.push_back(e.path);
  }
}

// `--emit foo.prp` (single-file pyrope, inferred from the .prp extension).
// Pyrope re-emission is inherently one .prp per unit, so the single-file form
// is only valid for a one-unit design: emit that unit's .prp to the file; a
// multi-unit design must use --emit-dir pyrope:DIR/.
void emit_pyrope_single_file(Options& opts, Result& res, Eprp_var& var) {
  const auto* e = find_slot(opts.emits, "pyrope");
  if (e == nullptr) {
    return;
  }
  if (var.lnasts.empty()) {
    throw Lhd_error{"unsupported",
                    "no LNAST units to emit as pyrope",
                    "pyrope output needs source/ln: inputs (there is no LGraph -> LNAST decompiler)"};
  }
  // One .prp per source FILE (see emit_pyrope_outputs): a one-file design is
  // the single-file case even when the file holds several lambdas.
  std::vector<std::string> names;
  names.reserve(var.lnasts.size());
  for (const auto& ln : var.lnasts) {
    std::string full(ln->get_top_module_name());
    names.emplace_back(full.substr(0, full.find('.')));
  }
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  if (names.size() != 1) {
    throw Lhd_error{"usage",
                    std::format("--emit pyrope:{} is a single file, but the design has {} units", e->path, names.size()),
                    "use --emit-dir pyrope:DIR/ for a multi-unit design (one .prp per unit)"};
  }
  auto scratch = std::format("{}/prp_{:03d}", workdir(opts), ++step_counter);
  ensure_dir(scratch);
  Eprp_var::Eprp_dict labels;
  labels["odir"] = scratch;
  merge_sets(opts, "compile.prp_writer", labels);  // e.g. --set compile.prp_writer.debug=true
  run_step("pass.prp_writer", var, labels, opts, res);
  auto          src = std::format("{}/{}.prp", scratch, livehd::unit_file_stem(names.front()));
  std::ifstream ifs(src);
  if (!ifs.is_open()) {
    throw Lhd_error{"internal", std::format("pass.prp_writer did not produce {}", src), "check the step log in --workdir"};
  }
  std::ofstream ofs(e->path);
  if (!ofs.is_open()) {
    throw Lhd_error{"config", std::format("could not write {}", e->path), ""};
  }
  ofs << ifs.rdbuf();
  res.outputs.push_back(e->path);
}

// Depfile closure: a compiled unit's Source_locator file table is the
// list of source files its provenance actually references (its own file plus
// anything imports pulled in) — fold them into the depfile prerequisites.
// Returns the harvested closure by itself (res.inputs also holds the declared
// inputs) so write_unused_inputs can subtract it from the declared files.
std::vector<std::string> harvest_source_files(Result& res, const std::vector<std::shared_ptr<Lnast>>& units,
                                              std::vector<std::string> closure) {
  // A deferred Pyrope forest may contain only edited roots, or no roots on a
  // total graph hit. Its source scan already resolved every file actually read.
  if (closure.empty()) {
    for (const auto& ln : units) {
      if (!ln) {
        continue;
      }
      const auto& sl = ln->source_locator();
      for (uint32_t fid = 0; fid < sl.file_count(); ++fid) {
        closure.emplace_back(sl.file_path(fid));
      }
    }
  }
  std::sort(closure.begin(), closure.end());
  closure.erase(std::unique(closure.begin(), closure.end()), closure.end());
  res.inputs.insert(res.inputs.end(), closure.begin(), closure.end());
  std::sort(res.inputs.begin(), res.inputs.end());
  res.inputs.erase(std::unique(res.inputs.begin(), res.inputs.end()), res.inputs.end());
  return closure;
}

void write_depfile(const Options& opts, Result& res) {
  for (const auto& path : opts.metadata_files) {
    if (std::find(res.inputs.begin(), res.inputs.end(), path) == res.inputs.end()) {
      res.inputs.push_back(path);
    }
  }
  if (opts.depfile.empty()) {
    return;
  }
  std::ofstream ofs(opts.depfile);
  if (!ofs.is_open()) {
    throw Lhd_error{"config", std::format("could not write depfile {}", opts.depfile), ""};
  }
  // Make syntax: every primary output depends on every declared input plus
  // the frontend-harvested source closure (harvest_source_files folded each
  // compiled unit's Source_locator file table — imports included — into
  // res.inputs). Paths are emitted cwd(exec-root)-relative per the contract —
  // never absolute.
  auto relativize = [](const std::string& p) {
    std::error_code ec;
    auto            r = fs::proximate(p, ec);
    return (ec || r.empty()) ? p : r.string();
  };
  auto targets = res.outputs;
  if (targets.empty()) {
    targets.emplace_back("lhd.out");
  }
  for (auto& t : targets) {
    t = relativize(t);
  }
  auto prereqs = res.inputs;
  for (auto& p : prereqs) {
    p = relativize(p);
  }
  std::sort(prereqs.begin(), prereqs.end());
  bool first = true;
  for (const auto& t : targets) {
    if (!first) {
      ofs << ' ';
    }
    first = false;
    ofs << t;
  }
  ofs << ':';
  for (const auto& p : prereqs) {
    ofs << ' ' << p;
  }
  ofs << '\n';
  res.outputs.push_back(opts.depfile);
}

// --unused-inputs (Bazel `unused_inputs_list`): the declared source-file
// positionals whose contents did NOT reach the compiled closure — absent from
// every final unit's Source_locator table, e.g. a .sv whose modules fall
// outside the --top hierarchy (inou.slang elaborates only the requested top).
// One cwd(exec-root)-relative path per line, in the declared spelling; empty
// when everything was read. The file is ALWAYS created when the flag is given.
// Conservative by construction: every pyrope positional is compiled as a root
// (its module reaches the emits), so it is never listed; a flow that harvests
// no LNAST units (yosys-* readers, IR-only compiles) lists nothing. A listed
// file is still *parsed* today — pruning it trades away re-runs on its future
// parse errors, the standard unused_inputs_list contract — but its contents
// provably do not affect the produced artifacts.
void write_unused_inputs(const Options& opts, Result& res, const std::vector<std::string>& closure) {
  if (opts.unused_inputs.empty()) {
    return;
  }
  std::ofstream ofs(opts.unused_inputs);  // creation is unconditional (empty = all inputs used)
  if (!ofs.is_open()) {
    throw Lhd_error{"config", std::format("could not write unused-inputs list {}", opts.unused_inputs), ""};
  }
  auto canon = [](const std::string& p) {
    std::error_code ec;
    auto            c = fs::weakly_canonical(p, ec);
    return (ec || c.empty()) ? p : c.string();
  };
  // Canonicalize both sides before subtracting: harvest paths are the
  // Source_locator's workspace-relative form (srcloc::workspace_relative —
  // which strips the leading '/' from outside-workspace absolutes), declared
  // inputs are as-typed. Register each closure entry under both readings.
  absl::flat_hash_set<std::string> read;
  for (const auto& p : closure) {
    read.insert(canon(p));
    if (!p.empty() && p.front() != '/') {
      read.insert(canon("/" + p));  // outside-workspace ingress form
    }
  }
  if (!read.empty()) {  // no harvested closure -> nothing is provably unused
    absl::flat_hash_set<std::string> emitted;
    for (const auto& f : opts.files) {
      auto key = canon(f);
      if (read.contains(key) || !emitted.insert(key).second) {
        continue;
      }
      std::error_code ec;
      auto            r = fs::proximate(f, ec);  // same relativization as write_depfile
      ofs << ((ec || r.empty()) ? f : r.string()) << '\n';
    }
  }
  res.outputs.push_back(opts.unused_inputs);
}

}  // namespace lhd
