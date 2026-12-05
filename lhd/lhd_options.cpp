//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "core/metadata.hpp"
#include "lhd.hpp"
#include "str_tools.hpp"

namespace lhd {

Diag_fmt default_diag_fmt() { return ::isatty(STDOUT_FILENO) != 0 ? Diag_fmt::pretty : Diag_fmt::jsonl; }

double placement_search_density(double utilization, double max_density) {
  if (!(utilization > 0 && utilization < 1) || !(max_density > 0 && max_density <= 1)) {
    throw Lhd_error{"usage", "invalid automatic placement density", "utilization must be in (0,1), hard bin cap in (0,1]"};
  }
  const double target = std::min(utilization + .05, std::nextafter(max_density, 0.0));
  if (!(target > 0)) {
    throw Lhd_error{"usage",
                    "hard bin cap is too small for a positive target density",
                    "increase synth.place.legalize.bin.max_density"};
  }
  return target;
}

namespace {

// Canonical kind vocabulary. `ln:` is an hhds::Forest::save directory (the
// LNAST units of a design); `lg:` is an hhds::GraphLibrary::save directory
// (the LGraphs of a design). The long spellings stay accepted as aliases.
const std::vector<std::string_view> kInputKinds{"ln", "lg", "verilog", "pyrope"};
const std::vector<std::string_view> kOutputKinds{"ln",
                                                 "lg",
                                                 "verilog",
                                                 "pyrope",
                                                 "lnast-dump",
                                                 "isabelle",
                                                 "lean",
                                                 "sim",
                                                 "graphviz",
                                                 "metadata",
                                                 "results",
                                                 "report",
                                                 "def",
                                                 "diagnostics"};

std::string canonical_kind(std::string_view kind) {
  if (kind == "lnast") {
    return "ln";
  }
  if (kind == "design" || kind == "lgraph") {
    return "lg";
  }
  return std::string{kind};
}

bool is_known_kind(std::string_view kind, bool output) {
  const auto& kinds = output ? kOutputKinds : kInputKinds;
  return std::find(kinds.begin(), kinds.end(), kind) != kinds.end();
}

bool is_route_input(std::string_view kind) {
  for (auto name : {"def",
                    "lef",
                    "plan",
                    "route",
                    "reuse",
                    "timing",
                    "timing-eco",
                    "targets",
                    "protect-failures",
                    "only",
                    "clock-nets",
                    "reserve-cells"}) {
    if (kind == name) {
      return true;
    }
  }
  return false;
}

// "KIND:PATH" -> Typed_path. Throws usage on a missing ':' or unknown kind.
Typed_path parse_typed(std::string_view flag, std::string_view arg, bool output) {
  auto pos = arg.find(':');
  if (pos == std::string_view::npos || pos == 0 || pos + 1 >= arg.size()) {
    throw Lhd_error{"usage",
                    std::format("{} expects KIND:PATH, got '{}'", flag, arg),
                    "see `lhd list emit-kinds` for the KIND vocabulary"};
  }
  Typed_path tp{canonical_kind(arg.substr(0, pos)), std::string(arg.substr(pos + 1))};
  if (!is_known_kind(tp.kind, output) && (output || !is_route_input(tp.kind))) {
    throw Lhd_error{"usage",
                    std::format("unknown {} kind '{}' in '{}'", output ? "output" : "input", tp.kind, arg),
                    "see `lhd list emit-kinds` for the KIND vocabulary"};
  }
  return tp;
}

// A positional argument may be a typed IR input ("ln:DIR" / "lg:DIR"); a
// plain path is a source file. Anything else with a known-kind prefix is
// routed as a typed input too (e.g. "verilog:foo.v").
bool route_positional(Options& opts, std::string_view a) {
  auto pos = a.find(':');
  if (pos == std::string_view::npos || pos == 0) {
    return false;
  }
  auto kind = canonical_kind(a.substr(0, pos));
  if (!is_known_kind(kind, /*output=*/false)) {
    return false;  // not a kind prefix (e.g. a path with a colon) -> source file
  }
  Typed_path tp{kind, std::string(a.substr(pos + 1))};
  if (tp.kind == "ln") {
    opts.in_dirs.push_back(tp);
  } else if (tp.kind == "lg") {
    opts.ins.push_back(tp);
  } else {
    // verilog:/pyrope: prefixed sources are just source files.
    opts.files.push_back(tp.path);
  }
  return true;
}

// The `=value` half of a `--flag=value` token. parse_args splits the token so
// both spellings (`--diag-fmt pretty` and `--diag-fmt=pretty`) reach the same
// branch; need_value hands out the inline value instead of the next argv, and
// a flag that never asks for it rejects the `=value` after dispatch.
struct Inline_value {
  std::string_view value;
  bool             present  = false;
  bool             consumed = false;
};

std::string_view need_value(std::string_view flag, int& i, int argc, char** argv, Inline_value& inl) {
  if (inl.present) {
    inl.consumed = true;
    return inl.value;
  }
  if (i + 1 >= argc) {
    throw Lhd_error{"usage", std::format("{} requires a value", flag), ""};
  }
  ++i;
  return argv[i];
}

// A non-negative integer flag value (cycle counts: --restart-cycle/--vcd-from/-to).
long parse_nonneg(std::string_view flag, std::string_view val) {
  size_t consumed = 0;
  long   n        = 0;
  try {
    n = std::stol(std::string{val}, &consumed, 0);  // base 0: decimal or 0x..
  } catch (const std::exception&) {
    consumed = 0;
  }
  if (val.empty() || consumed != val.size() || n < 0) {
    throw Lhd_error{"usage", std::format("{} expects a non-negative integer, got '{}'", flag, val), ""};
  }
  return n;
}

bool ends_with(std::string_view s, std::string_view suffix) {
  return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

// --impl/--ref sides: KIND:PATH, or a bare source path whose kind is
// inferred from the extension (.prp -> pyrope, .v/.sv -> verilog).
Typed_path parse_check_side(std::string_view flag, std::string_view arg) {
  auto pos = arg.find(':');
  if (pos != std::string_view::npos && pos != 0 && is_known_kind(canonical_kind(arg.substr(0, pos)), /*output=*/false)) {
    return parse_typed(flag, arg, /*output=*/false);
  }
  if (ends_with(arg, ".prp")) {
    return {"pyrope", std::string{arg}};
  }
  if (ends_with(arg, ".v") || ends_with(arg, ".sv")) {
    return {"verilog", std::string{arg}};
  }
  throw Lhd_error{"usage",
                  std::format("{} expects KIND:PATH or a .prp/.v/.sv file, got '{}'", flag, arg),
                  "input kinds: verilog, pyrope, ln, lg"};
}

void add_cli_set(Options& opts, std::string key, std::string val) {
  // One argv carrying the same flag with two DIFFERENT values is always a
  // mistake: which one wins is an implementation detail, so silently
  // picking one makes the command mean something its author did not write.
  // A caller layering an override on a base command must COLLAPSE the two
  // before building argv (see _set_override in inou/prp/tests/prplib.py),
  // not rely on last-wins. Repeating the SAME value is harmless and
  // accepted — a script may legitimately pass a default twice.
  for (const auto& [k, v] : opts.sets) {
    if (k == key && v != val) {
      throw Lhd_error{"usage",
                      std::format("--set {} given twice with different values ('{}' then '{}')", key, v, val),
                      "drop one — repeating a flag with the SAME value is fine, but two values are ambiguous"};
    }
  }
  opts.sets.emplace_back(std::move(key), std::move(val));
}

// --emit PATH: KIND:PATH, or a bare output path whose kind is inferred from the
// extension (.v/.sv -> verilog, .prp -> pyrope). Inference is `--emit` only (a
// single file); `--emit-dir` directory containers keep their explicit KIND:DIR.
Typed_path parse_emit_arg(std::string_view flag, std::string_view arg) {
  auto pos = arg.find(':');
  if (pos != std::string_view::npos && pos != 0 && is_known_kind(canonical_kind(arg.substr(0, pos)), /*output=*/true)) {
    return parse_typed(flag, arg, /*output=*/true);
  }
  if (ends_with(arg, ".prp")) {
    return {"pyrope", std::string{arg}};
  }
  if (ends_with(arg, ".v") || ends_with(arg, ".sv")) {
    return {"verilog", std::string{arg}};
  }
  // No extension match: defer to the typed parser for its precise KIND:PATH
  // usage error (a missing ':' or an unknown kind).
  return parse_typed(flag, arg, /*output=*/true);
}

// ---- --config lhd.toml --------------------------------------------------------
// A strict TOML *subset*: `#` comments, `[pass]` tables, and `key = value`
// where value is a quoted string, a boolean, or an integer. Each table entry
// becomes a `--set pass.flag=value` default (prepended, so an explicit CLI
// --set always wins). All keys belong to pass tables.
// Anything outside the subset is a config error — reject rather than misread.

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return s;
}

bool is_bare_key(std::string_view s) {
  if (s.empty()) {
    return false;
  }
  for (char c : s) {
    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')) {
      return false;
    }
  }
  return true;
}

// A --config table name = the command-path namespace (2h-set_path): one or
// more bare segments joined by dots, e.g. [cgen], [upass], [pass.abc].
bool is_table_name(std::string_view s) {
  size_t start = 0;
  for (size_t p = 0; p <= s.size(); ++p) {
    if (p == s.size() || s[p] == '.') {
      if (!is_bare_key(s.substr(start, p - start))) {
        return false;
      }
      start = p + 1;
    }
  }
  return true;
}

// "value" -> value; true/false; integer. Throws on anything else.
std::string toml_value(const std::string& file, int lineno, std::string_view raw, bool deferred_percent) {
  if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
    auto body = raw.substr(1, raw.size() - 2);
    if (body.find('"') != std::string_view::npos || body.find('\\') != std::string_view::npos) {
      throw Lhd_error{"config", std::format("{}:{}: escapes are not supported in config strings", file, lineno), ""};
    }
    return std::string{body};
  }
  if (raw == "true" || raw == "false") {
    return std::string{raw};
  }
  if (deferred_percent && !raw.empty()) {
    // Synthesis validates these decimal tokens with the same parser as --set.
    return std::string{raw};
  }
  auto digits = raw;
  if (!digits.empty() && digits.front() == '-') {
    digits.remove_prefix(1);
  }
  if (!digits.empty()
      && std::all_of(digits.begin(), digits.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) {
    return std::string{raw};
  }
  throw Lhd_error{"config",
                  std::format("{}:{}: unsupported value '{}'", file, lineno, raw),
                  "config values are \"quoted strings\", true/false, or integers"};
}

// Read `opts.config` and fold it into opts.sets. Strict subset; see
// the comment block above. Runs before run_id hashing, so a config file and
// the equivalent explicit flags produce the same run_id.
void load_config(Options& opts) {
  if (opts.config.empty()) {
    return;
  }
  std::ifstream ifs(opts.config);
  if (!ifs.is_open()) {
    throw Lhd_error{"missing_file", std::format("config file not found: {}", opts.config), ""};
  }

  std::vector<std::pair<std::string, std::string>> file_sets;
  std::string                                      table;  // current [pass] table ("" = top level)
  std::string                                      line;
  int                                              lineno = 0;
  while (std::getline(ifs, line)) {
    ++lineno;
    // Strip comments. The subset has no '#' inside strings to worry about
    // beyond quoted values, so scan outside quotes only.
    bool in_str = false;
    for (size_t p = 0; p < line.size(); ++p) {
      if (line[p] == '"') {
        in_str = !in_str;
      } else if (line[p] == '#' && !in_str) {
        line.resize(p);
        break;
      }
    }
    auto t = trim(line);
    if (t.empty()) {
      continue;
    }
    if (t.front() == '[') {
      if (t.back() != ']') {
        throw Lhd_error{"config", std::format("{}:{}: malformed table header '{}'", opts.config, lineno, t), ""};
      }
      auto name = trim(t.substr(1, t.size() - 2));
      if (!is_table_name(name)) {
        throw Lhd_error{"config",
                        std::format("{}:{}: unsupported table '[{}]'", opts.config, lineno, name),
                        "config tables are command-path pass names: [upass], [cgen], [pass.abc] (`lhd list options`)"};
      }
      table = name;
      continue;
    }
    auto eq = t.find('=');
    if (eq == std::string_view::npos) {
      throw Lhd_error{"config", std::format("{}:{}: expected key = value, got '{}'", opts.config, lineno, t), ""};
    }
    auto key = trim(t.substr(0, eq));
    if (!is_bare_key(key)) {
      throw Lhd_error{"config", std::format("{}:{}: malformed key '{}'", opts.config, lineno, key), ""};
    }
    const bool timing_percent = table == "synth.timing" && (key == "window_percent" || key == "max_cell_percent");
    auto       value          = toml_value(opts.config, lineno, trim(t.substr(eq + 1)), timing_percent);
    if (table.empty()) {
      throw Lhd_error{"config",
                      std::format("{}:{}: unknown top-level key '{}'", opts.config, lineno, key),
                      "pass flags go under [upass]/[cprop]/[bitwidth]/[cgen]; the compile pipeline is fixed"};
    }
    // Canonicalize against the `compile` context: a config table is portable
    // across commands, so a bare compile-pass table ([cprop]/[upass]/[cgen]…)
    // resolves to its `compile.*` namespace just as `lhd compile --set cprop.x`
    // does, while a fully-qualified table ([compile.cprop], [pass.abc], [lec])
    // passes through unchanged. An unknown table is left for
    // check_known_set_passes to reject.
    file_sets.emplace_back(canonical_set_key(std::format("{}.{}", table, key), "compile"), value);
  }

  // File entries are defaults: prepend so later (CLI) --set entries overwrite
  // them in merge_sets.
  opts.sets.insert(opts.sets.begin(), file_sets.begin(), file_sets.end());
}

}  // namespace

void load_metadata(Options& opts) {
  for (const auto& [key, value] : opts.sets) {
    if (key == "synth.metadata" || key == "synth.tune.file" || key == "sim.tune.file" || key == "synth.place.row_access") {
      throw Lhd_error{"usage",
                      std::format("{} was removed; pass '{}' as a positional JSON input", key, value),
                      "record classes select placement hints, tuning, or row-access conventions"};
    }
  }
  if (opts.metadata_files.empty()) {
    return;
  }
  auto bundle = std::make_shared<livehd::metadata::Bundle>();
  for (const auto& path : opts.metadata_files) {
    if (!std::filesystem::exists(path)) {
      throw Lhd_error{"missing_file", "metadata input not found: " + path, "pass an existing class-tagged JSON file"};
    }
    try {
      bundle->merge(livehd::metadata::Bundle::read(path));
    } catch (const std::exception& e) {
      throw Lhd_error{"config",
                      std::format("metadata '{}': {}", path, e.what()),
                      "use an array of class-tagged records; conflicting identities are not overridden"};
    }
  }
  opts.metadata = std::move(bundle);
}

// ---- @FILE: options read from a file ------------------------------------------
namespace {
std::vector<std::string> option_file_tokens(const std::string& path) {
  std::error_code ec;
  std::ifstream in;
  if (std::filesystem::is_regular_file(path, ec)) {
    in.open(path, std::ios::binary);
  }
  if (!in.is_open()) {
    throw Lhd_error{"missing_file",
                    std::format("options file not found: {}", path),
                    "an argument that starts with @ names a file of command-line options (`lhd @run.opts`)"};
  }
  const std::string        text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::vector<std::string> tokens;
  std::string              token;
  bool                     open  = false;  // a token is being read (an empty quoted one counts)
  char                     quote = 0;
  for (size_t at = 0; at < text.size(); ++at) {
    const char c = text[at];
    if (quote != 0) {
      if (c == quote) {
        quote = 0;
      } else if (c == '\\' && quote == '"' && at + 1 < text.size() && (text[at + 1] == '"' || text[at + 1] == '\\')) {
        token.push_back(text[++at]);
      } else {
        token.push_back(c);
      }
    } else if (c == '\'' || c == '"') {
      quote = c;
      open  = true;
    } else if (c == '\\' && at + 1 < text.size()) {
      ++at;
      if (text[at] == '\r' && at + 1 < text.size() && text[at + 1] == '\n') {
        ++at;
      }
      if (text[at] != '\n') {  // a backslash at the end of a line continues it
        token.push_back(text[at]);
        open = true;
      }
    } else if (std::isspace(static_cast<unsigned char>(c)) != 0) {
      if (open) {
        tokens.push_back(std::move(token));
        token.clear();
        open = false;
      }
    } else if (c == '#' && !open) {
      at = std::min(text.find('\n', at), text.size());
    } else {
      token.push_back(c);
      open = true;
    }
  }
  if (quote != 0) {
    throw Lhd_error{"usage", std::format("options file {}: unterminated {} quote", path, quote), ""};
  }
  if (open) {
    tokens.push_back(std::move(token));
  }
  return tokens;
}

void expand_option_arg(const std::string& arg, bool& raw, std::vector<std::string>& active, std::vector<std::string>& out) {
  if (raw || arg.size() < 2 || arg.front() != '@') {
    raw = raw || arg == "--";  // what follows are plain file names: `lhd synth -- @odd.v`
    out.push_back(arg);
    return;
  }
  const auto      path = arg.substr(1);
  std::error_code ec;
  const auto      id = std::filesystem::weakly_canonical(path, ec).string();
  if (std::ranges::find(active, id) != active.end() || active.size() >= 32) {
    throw Lhd_error{"usage", std::format("options file {} includes itself", path), "remove the @FILE cycle"};
  }
  active.push_back(id);
  for (const auto& token : option_file_tokens(path)) {
    expand_option_arg(token, raw, active, out);
  }
  active.pop_back();
}
}  // namespace

std::vector<std::string> expand_option_files(const std::vector<std::string>& args) {
  std::vector<std::string> out, active;
  bool                     raw = false;
  for (size_t i = 0; i < args.size(); ++i) {
    if (i == 0) {
      out.push_back(args[i]);
    } else {
      expand_option_arg(args[i], raw, active, out);
    }
  }
  return out;
}

Options parse_args(int argc, char** argv) {
  Options opts;
  for (int i = 0; i < argc; ++i) {
    opts.invocation_argv.emplace_back(argv[i]);
  }

  // --version anywhere before `--`.
  for (int j = 1; j < argc; ++j) {
    std::string_view a{argv[j]};
    if (a == "--version") {
      opts.command = "version";
      return opts;
    }
    if (a == "--") {
      break;
    }
  }

  // One pass over argv: the first bare word is the command, so shared flags
  // may come before or after it (`lhd --diag-fmt json list options` ==
  // `lhd list options --diag-fmt json`). Value-taking flags consume their
  // value wherever they sit (`lhd --top foo synth ...` keeps foo with --top).
  bool        raw_mode  = false;
  bool        want_help = false;
  // The command-path established by the command words seen so far, dotted
  // (2h-set_path): "" before the command word, the command after it, and
  // "pass.<sub>" once a `pass` sub-command is read. Each --set key to its
  // right is canonicalized against this so abbreviated keys resolve.
  std::string cmd_path;
  // Count the logical tokens the user typed (one per loop turn; a value-flag's
  // value is consumed via ++i, so it is not counted separately). A command word
  // is one token, so `n_user_tokens == 1` means the command was typed bare.
  int         n_user_tokens = 0;
  for (int i = 1; i < argc; ++i) {
    std::string_view a{argv[i]};
    ++n_user_tokens;

    if (raw_mode) {
      opts.raw_args.emplace_back(a);
      continue;
    }
    if (a == "--") {
      raw_mode = true;
      continue;
    }

    // `--flag=value` == `--flag value` for every value-taking long option.
    Inline_value inl;
    if (a.starts_with("--")) {
      if (auto eq = a.find('='); eq != std::string_view::npos && eq > 2) {
        inl.value   = a.substr(eq + 1);
        inl.present = true;
        a           = a.substr(0, eq);
      }
    }

    if (a == "--emit") {
      opts.emits.emplace_back(parse_emit_arg(a, need_value(a, i, argc, argv, inl)));
    } else if (a == "--emit-dir") {
      opts.emit_dirs.emplace_back(parse_typed(a, need_value(a, i, argc, argv, inl), true));
    } else if (a == "--in") {
      opts.ins.emplace_back(parse_typed(a, need_value(a, i, argc, argv, inl), false));
    } else if (a == "--lib") {
      opts.libs.emplace_back(parse_typed(a, need_value(a, i, argc, argv, inl), false));
    } else if (a == "--collapse") {  // lec: proven def(s) to force-blackbox (repeatable / comma-sep)
      std::string v{need_value(a, i, argc, argv, inl)};
      size_t      pos = 0;
      while (pos < v.size()) {
        size_t c   = v.find(',', pos);
        size_t end = c == std::string::npos ? v.size() : c;
        if (end > pos) {
          opts.collapse.emplace_back(v.substr(pos, end - pos));
        }
        pos = end + 1;
      }
    } else if (a == "--trust") {  // lec: def(s) ASSUMED equal without proof (latch escape hatch; repeatable / comma-sep)
      std::string v{need_value(a, i, argc, argv, inl)};
      size_t      pos = 0;
      while (pos < v.size()) {
        size_t c   = v.find(',', pos);
        size_t end = c == std::string::npos ? v.size() : c;
        if (end > pos) {
          opts.trust.emplace_back(v.substr(pos, end - pos));
        }
        pos = end + 1;
      }
    } else if (a == "--top") {
      opts.top = need_value(a, i, argc, argv, inl);
    } else if (a == "--target") {  // `lhd tool`: node|pin|edge|all, or tree's kind:<X>
      auto v = std::string{need_value(a, i, argc, argv, inl)};
      // `tool tree --target kind:register --target kind:memory` (repeatable):
      // a kind:<X> / kind=<X> value selects node kinds to surface in the tree;
      // anything else is the cat/grep/diff node|pin|edge|all target.
      if (v.starts_with("kind:") || v.starts_with("kind=")) {
        opts.tool_kinds.push_back(v.substr(5));
      } else {
        opts.tool_target = std::move(v);
      }
    } else if (a == "--attr") {  // explicit display column CSV
      opts.tool_attr = need_value(a, i, argc, argv, inl);
    } else if (a == "-v" || a == "--invert-match") {  // `tool grep -v`: keep non-matching records
      opts.tool_invert = true;
    } else if (a == "--match") {  // `tool diff --match`: visualize via the semdiff `match` attribute
      opts.tool_match = true;
    } else if (a == "--structural") {  // `tool diff --structural`: strict compile-cache H5 comparison
      opts.tool_structural = true;
    } else if (a == "--max" || a == "-C" || a == "--context") {  // row cap / diff context
      auto   v        = std::string{need_value(a, i, argc, argv, inl)};
      size_t consumed = 0;
      long   n        = 0;
      try {
        n = std::stol(v, &consumed);
      } catch (const std::exception&) {
        consumed = 0;
      }
      if (v.empty() || consumed != v.size() || n < 0) {
        throw Lhd_error{"usage", std::format("{} expects a non-negative integer, got '{}'", a, v), ""};
      }
      if (a == "--max") {
        opts.tool_max = static_cast<int>(n);
      } else {
        opts.tool_context = static_cast<int>(n);
      }
    } else if (a == "--hier") {  // optional integer depth; bare = all levels
      if (inl.present) {
        inl.consumed = true;
        const auto v = inl.value;
        if (v.empty() || !std::all_of(v.begin(), v.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
          throw Lhd_error{"usage", std::format("--hier expects a non-negative integer depth, got '{}'", v), ""};
        }
        opts.tool_hier = static_cast<int>(std::stol(std::string{v}));
      } else if (i + 1 < argc) {
        std::string_view nx{argv[i + 1]};
        if (!nx.empty() && std::all_of(nx.begin(), nx.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
          opts.tool_hier = static_cast<int>(std::stol(std::string{nx}));
          ++i;
        } else {
          opts.tool_hier = std::numeric_limits<int>::max();
        }
      } else {
        opts.tool_hier = std::numeric_limits<int>::max();
      }
    } else if (a == "--reader") {
      opts.reader = need_value(a, i, argc, argv, inl);
      if (opts.reader == "yosys") {
        opts.reader = "yosys-slang";
      }
      if (opts.reader != "yosys-verilog" && opts.reader != "yosys-slang" && opts.reader != "slang") {
        throw Lhd_error{"usage",
                        std::format("--reader must be slang, yosys, yosys-slang, or yosys-verilog, got '{}'", opts.reader),
                        "yosys-* elaborate to LGraphs via yosys; slang is the direct SV -> LNAST front-end"};
      }
    } else if (a == "--config") {
      opts.config = need_value(a, i, argc, argv, inl);
    } else if (a == "--depfile") {
      opts.depfile = need_value(a, i, argc, argv, inl);
    } else if (a == "--unused-inputs") {  // Bazel unused_inputs_list (compile)
      opts.unused_inputs = need_value(a, i, argc, argv, inl);
      // The consuming pass decides what the report is: pass.semdiff the aggregate
      // match report, pass.color the partition-size report, and lec / formal verify
      // (lhd.stats) the cvc5 solve-insight report — that last one costs ~8x.
      //
      // On the formal paths that ~8x is NOT purely observational: it eats the same
      // formal.timeout budget the proof does, so a run that proves in time without
      // --stats can time out with it and report TIMEOUT instead of a proof. Both help blocks
      // (lhd_meta.cpp `lec` and `formal verify`) say so; raise formal.timeout when
      // diagnosing a run that still has to pass.
    } else if (a == "--stats") {
      add_cli_set(opts, "lhd.stats", "true");
    } else if (a == "--set") {
      auto kv  = std::string{need_value(a, i, argc, argv, inl)};
      auto pos = kv.find('=');
      if (pos == std::string::npos || pos == 0) {
        throw Lhd_error{"usage", std::format("--set expects pass.flag=value, got '{}'", kv), ""};
      }
      // Canonicalize the key against the command path seen so far so an
      // abbreviated key (`adder` after `pass abc`) resolves to `pass.abc.adder`
      // (2h-set_path). Fully-qualified keys pass through unchanged.
      auto key = canonical_set_key(kv.substr(0, pos), cmd_path);
      auto val = kv.substr(pos + 1);
      add_cli_set(opts, std::move(key), std::move(val));
    } else if (a == "--dump") {
      // Repeatable, comma-separable: --dump parse --dump lg == --dump parse,lg
      std::string v{need_value(a, i, argc, argv, inl)};
      size_t      start = 0;
      while (start <= v.size()) {
        auto        end  = v.find(',', start);
        std::string what = v.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (what == "lgraph") {  // mirror the lg: kind alias
          what = "lg";
        }
        if (what != "parse" && what != "lnast" && what != "lg") {
          throw Lhd_error{"usage",
                          std::format("--dump expects parse|lnast|lg, got '{}'", what),
                          "parse = post-frontend LNAST, lnast = post-upass LNAST, lg = textual LGraph dump (all to stderr)"};
        }
        opts.dumps.push_back(what);
        if (end == std::string::npos) {
          break;
        }
        start = end + 1;
      }
    } else if (a == "--impl" || a == "--ref") {
      // Each side is ONE source. A repeated side used to be last-wins, so
      // `--impl p2/fz.prp --impl p2/h0.prp` checked only h0 and reported the
      // top missing (random Pyrope round-trip fuzz, 2026-10-08): the same
      // ambiguity add_cli_set rejects for --set.
      const bool  impl = a == "--impl";
      auto        tp   = parse_check_side(a, need_value(a, i, argc, argv, inl));
      const auto& prev = impl ? opts.impl_path : opts.ref_path;
      if (!prev.empty() && prev != tp.path) {
        throw Lhd_error{"usage",
                        std::format("{} given twice ('{}' then '{}'): each side is one source", a, prev, tp.path),
                        "a Pyrope top resolves its import()s from its own directory, pyrope:DIR/ loads every .prp in it, "
                        "and a multi-file Verilog side compiles to lg:DIR first"};
      }
      (impl ? opts.impl_kind : opts.ref_kind) = tp.kind;
      (impl ? opts.impl_path : opts.ref_path) = tp.path;
    } else if (a == "--formal") {  // formal verify / lec: fnmatch glob over formal-block dotted names
      // Block names are canonical (`cnt`.`bounded` == cnt.bounded), so is the glob.
      opts.formal_filter = str_tools::canonical_escaped_path(need_value(a, i, argc, argv, inl));
    } else if (a == "--impl-top") {
      opts.impl_top = need_value(a, i, argc, argv, inl);
    } else if (a == "--ref-top") {
      opts.ref_top = need_value(a, i, argc, argv, inl);
    } else if (a == "--result-json") {
      opts.result_json = need_value(a, i, argc, argv, inl);
    } else if (a == "--from") {  // `synth`: restart the flow at a step from its entry checkpoint (3f-flowsteps)
      opts.step_from = need_value(a, i, argc, argv, inl);
    } else if (a == "--until") {  // `synth`: stop the flow after a step
      opts.step_until = need_value(a, i, argc, argv, inl);
    } else if (a == "--only") {  // `synth`: --from STEP --until STEP
      opts.step_from  = need_value(a, i, argc, argv, inl);
      opts.step_until = opts.step_from;
    } else if (a == "--list-steps") {  // `synth`: the steps of the workdir and their status; no flow runs
      opts.step_list = true;
    } else if (a == "--strict-binary") {  // `synth --from`: a checkpoint of another binary is an error, not a warning
      opts.step_strict_binary = true;
    } else if (a == "--diag-fmt") {
      auto v = need_value(a, i, argc, argv, inl);
      if (v == "json" || v == "jsonl") {
        opts.diag_fmt = Diag_fmt::jsonl;
      } else if (v == "pretty") {
        opts.diag_fmt = Diag_fmt::pretty;
      } else if (v != "auto") {  // auto = keep the isatty-resolved default
        throw Lhd_error{"usage",
                        std::format("--diag-fmt expects auto|json|pretty, got '{}'", v),
                        "auto = pretty on a terminal, json when piped/captured"};
      }
    } else if (a == "--gui") {
      opts.gui = true;
    } else if (a == "--gui-interactive") {
      opts.gui = opts.gui_interactive = true;
    } else if (a == "--gui-no-open") {
      opts.gui = opts.gui_no_open = true;
    } else if (a == "--gui-port") {
      const std::string v{need_value(a, i, argc, argv, inl)};
      char*             end  = nullptr;
      const long        port = std::strtol(v.c_str(), &end, 10);
      if (v.empty() || *end != '\0' || port < 0 || port > 65535) {
        throw Lhd_error{"usage", std::format("--gui-port expects 0..65535, got '{}'", v), "0 picks a free port"};
      }
      opts.gui      = true;
      opts.gui_port = int(port);
    } else if (a == "--gui-resume" || a == "--gui-replay" || a == "--gui-token" || a == "--gui-replay-seq") {
      const std::string v{need_value(a, i, argc, argv, inl)};
      opts.gui = true;
      if (a == "--gui-resume") {
        opts.gui_resume = v;
      } else if (a == "--gui-replay") {
        opts.gui_replay = v;
      } else if (a == "--gui-token") {
        opts.gui_token = v;
      } else {
        opts.gui_replay_seq = std::strtoull(v.c_str(), nullptr, 10);
      }
    } else if (a == "--gui-trace") {
      opts.gui       = true;
      opts.gui_trace = need_value(a, i, argc, argv, inl);
    } else if (a == "--workdir") {
      opts.workdir = need_value(a, i, argc, argv, inl);
    } else if (a == "-d" || a == "--debug") {  // log categories, e.g. -d synth.place,pass.abc (see core/diag.hpp)
      if (!opts.debug.empty()) {
        opts.debug += ',';
      }
      // A trailing -d or one immediately before another option selects all.
      // Use --debug=WORD to make an explicit value unambiguous.
      if (!inl.present && (i + 1 == argc || std::string_view{argv[i + 1]}.starts_with("-"))) {
        opts.debug += "all";
      } else {
        const auto words = need_value(a, i, argc, argv, inl);
        opts.debug += words.empty() ? "all" : std::string{words};
      }
    } else if (a == "-q" || a == "--quiet") {
      opts.quiet = true;
    } else if (a == "--verbose") {
      opts.verbose = true;
    } else if (a == "--bench") {  // --bench or --bench=PATH (a separate word would read as a source file)
      opts.bench = true;
      if (inl.present) {
        inl.consumed = true;
        if (inl.value.empty()) {
          throw Lhd_error{"usage", "--bench= expects a file path", "plain --bench writes lhd_bench.json"};
        }
        opts.bench_path = inl.value;
      }
      if (opts.bench_path.empty()) {
        opts.bench_path = "lhd_bench.json";
      }
    } else if (a == "--bench-hw") {
      opts.bench = opts.bench_hw = true;
      if (opts.bench_path.empty()) {
        opts.bench_path = "lhd_bench.json";
      }
    } else if (a == "--setup-only") {  // `sim`: generate the C++ sim, do not build/run
      opts.sim_setup_only = true;
    } else if (a == "--run-only") {  // `sim`: build/run an existing sim (needs --workdir)
      opts.sim_run_only = true;
    } else if (a == "--list-tests") {  // `sim`/`formal verify`: print the test units as JSON, then exit (no build/proof)
      opts.list_tests = true;
    } else if (a == "--arg") {  // `sim`: bind a test parameter, repeatable: --arg key=value
      auto v  = std::string{need_value(a, i, argc, argv, inl)};
      auto eq = v.find('=');
      if (eq == std::string::npos || eq == 0) {
        throw Lhd_error{"usage",
                        std::format("--arg expects key=value, got '{}'", v),
                        "e.g. `lhd sim foo.prp foo.bar --arg max_cycles=30`"};
      }
      opts.sim_plusargs.emplace_back("+" + v);
    } else if (a == "--restart-cycle") {  // `sim`: resume from the nearest checkpoint <= N
      opts.sim_restart_cycle = parse_nonneg(a, need_value(a, i, argc, argv, inl));
    } else if (a == "--vcd-from") {  // `sim`: trace VCD starting at cycle N (restart to N first)
      opts.sim_vcd_from = parse_nonneg(a, need_value(a, i, argc, argv, inl));
    } else if (a == "--vcd-to") {  // `sim`: trace VCD up to cycle N (with --vcd-from)
      opts.sim_vcd_to = parse_nonneg(a, need_value(a, i, argc, argv, inl));
    } else if (a == "--vcd-on-fail") {  // `sim`: re-run a failed test with a VCD of the failure region
      opts.sim_vcd_on_fail = true;
    } else if (a == "--vcd-fail-window") {  // `sim`: cycles before the failure to trace (with --vcd-on-fail)
      opts.sim_vcd_fail_window = parse_nonneg(a, need_value(a, i, argc, argv, inl));
    } else if (a == "--list-signals") {  // `sim`: enumerate observable signals, then exit
      opts.sim_list_signals = true;
    } else if (a == "--probe") {  // `sim`: per-cycle JSON trajectory of SIG,... (no re-instrumenting)
      opts.sim_probe = need_value(a, i, argc, argv, inl);
    } else if (a == "--probe-from") {  // `sim`: probe trajectory start cycle
      opts.sim_probe_from = parse_nonneg(a, need_value(a, i, argc, argv, inl));
    } else if (a == "--probe-to") {  // `sim`: probe trajectory end cycle
      opts.sim_probe_to = parse_nonneg(a, need_value(a, i, argc, argv, inl));
    } else if (a == "--break-when") {  // `sim`: first cycle a `SIG OP VALUE|SIG` condition holds
      opts.sim_break_when = need_value(a, i, argc, argv, inl);
    } else if (a == "--query") {  // `sim`: batched JSON query request — a path, `-` for stdin, or inline `{...}`
      // need_value takes the NEXT argv verbatim, so `--query -` (stdin) survives.
      // An empty value would silently read as "no query at all", so reject it.
      opts.sim_query = need_value(a, i, argc, argv, inl);
      if (opts.sim_query.empty()) {
        throw Lhd_error{"usage",
                        "--query expects a file path, `-` for stdin, or an inline JSON object",
                        "e.g. --query q.json, --query -, or --query '{\"schema_version\":1,\"kind\":\"sim_query\",...}'"};
      }
    } else if (a == "--seed") {  // shared RNG seed (alias for `--set lhd.seed=N`); `sim` forwards it to drivers
      auto   v        = std::string{need_value(a, i, argc, argv, inl)};
      size_t consumed = 0;
      try {
        (void)std::stoull(v, &consumed, 0);  // base 0: decimal or 0x.. ; validate the whole token
      } catch (const std::exception&) {
        consumed = 0;
      }
      // stoull silently wraps a leading `-` to a huge value — reject it so the
      // "non-negative" contract holds (and matches the driver's _to_u64).
      if (v.empty() || consumed != v.size() || v.front() == '-') {
        throw Lhd_error{"usage", std::format("--seed expects a non-negative integer, got '{}'", v), ""};
      }
      opts.seed          = v;
      opts.seed_explicit = true;
    } else if (a == "-i" || a == "--inplace") {  // `pyrope fmt`: rewrite the input file(s) in place
      opts.fmt_inplace = true;
    } else if (a == "-o" || a == "--output") {  // `pyrope fmt`: write to a file instead of stdout
      opts.fmt_output = need_value(a, i, argc, argv, inl);
    } else if (a == "--mode") {  // `pyrope fmt`: layout mode
      const auto v = std::string{need_value(a, i, argc, argv, inl)};
      if (v != "ai" && v != "human") {
        throw Lhd_error{"usage", std::format("--mode expects ai or human, got '{}'", v), ""};
      }
      opts.fmt_human = v == "human";
    } else if (a == "--indent" || a == "--width") {  // `pyrope fmt`: indent size / wrap column
      auto   v        = std::string{need_value(a, i, argc, argv, inl)};
      size_t consumed = 0;
      long   n        = 0;
      try {
        n = std::stol(v, &consumed);
      } catch (const std::exception&) {
        consumed = 0;
      }
      if (v.empty() || consumed != v.size() || n <= 0 || n > std::numeric_limits<int>::max()) {
        throw Lhd_error{"usage", std::format("{} expects a positive integer, got '{}'", a, v), ""};
      }
      if (a == "--indent") {
        opts.fmt_indent = static_cast<int>(n);
      } else {
        opts.fmt_width = static_cast<int>(n);
      }
    } else if (a == "--min-repeats" || a == "--max-block-statements" || a == "--max-findings") {
      auto   v        = std::string{need_value(a, i, argc, argv, inl)};
      size_t consumed = 0;
      long   n        = 0;
      try {
        n = std::stol(v, &consumed);
      } catch (const std::exception&) {
        consumed = 0;
      }
      const long minimum = a == "--min-repeats" ? 3 : 1;
      const long maximum = a == "--max-block-statements" ? 4096 : 1000000;
      if (v.empty() || consumed != v.size() || n < minimum || n > maximum) {
        throw Lhd_error{"usage", std::format("{} expects an integer in [{}, {}], got '{}'", a, minimum, maximum, v), ""};
      }
      if (a == "--min-repeats") {
        opts.style_min_repeats = static_cast<size_t>(n);
      } else if (a == "--max-block-statements") {
        opts.style_max_block_statements = static_cast<size_t>(n);
      } else {
        opts.style_max_findings = static_cast<size_t>(n);
      }
    } else if (a == "--verify") {  // `pyrope fmt`: re-parse the formatted output
      opts.fmt_verify = true;
    } else if (a == "-h" || a == "--help") {
      want_help = true;  // resolved after the loop, once the command word is known
    } else if (opts.command == "sim" && a.starts_with("+")) {
      if (a.size() == 1 || a[1] == '=') {
        throw Lhd_error{"usage", "simulation arguments require +name or +name=value", "e.g. +cycles=10000000"};
      }
      opts.sim_plusargs.emplace_back(a);
    } else if (!a.empty() && a[0] == '-') {
      throw Lhd_error{"usage",
                      std::format("unknown option '{}'", a),
                      opts.command.empty() ? "run `lhd help`" : std::format("run `lhd help {}`", opts.command)};
    } else if (opts.command.empty()) {
      if (a == "check") {
        // `check` merged into `lec` (the lgcheck/yosys backend is now a solver).
        throw Lhd_error{"usage",
                        "the `check` command merged into `lec` — use `lhd lec ... --set formal.solver=lgyosys`",
                        "lec defaults to the in-process cvc5 solver; lgyosys is the yosys/lgcheck backend"};
      }
      if (a == "semdiff") {
        // `semdiff` is now a `pass` subcommand (it runs a single graph pass over
        // two lg: libraries), not a top-level command.
        throw Lhd_error{"usage",
                        "`semdiff` is now a `pass` subcommand — use `lhd pass semdiff --ref lg:… --impl lg:…`",
                        "e.g. `lhd pass semdiff --ref lg:gold --impl lg:opt --top adder`"};
      }
      if (a == "lsp") {
        // The LSP server is now a `pyrope` subcommand (next to `pyrope fmt`).
        throw Lhd_error{"usage",
                        "the LSP server is now `lhd pyrope lsp` (not `lhd lsp`)",
                        "run `lhd pyrope lsp` (or point your editor's launcher at it)"};
      }
      if (a == "compile" || a == "lec" || a == "scan" || a == "pyrope" || a == "list" || a == "describe" || a == "version"
          || a == "help" || a == "tool" || a == "tools" || a == "pass" || a == "sim" || a == "synth" || a == "route"
          || a == "formal") {
        // tool keeps its positionals raw and ORDERED in opts.files: the verb
        // (cat/grep/diff/tree), the filter terms (name:/color:/from:…), and the
        // ln:/lg: inputs all keep their place — tool_command classifies them.
        // `tools` is silently accepted as an alias for `tool` (common typo).
        opts.command = (a == "tools") ? std::string{"tool"} : std::string{a};
        // Command-path root for --set abbreviation (2h-set_path). `synth` runs
        // the pass.color / pass.abc / pass.opentimer steps, so its root is
        // `pass`: `--set abc.adder=cla` resolves to pass.abc exactly as it does
        // after `lhd pass abc` (the synth.* namespace itself never collects a
        // prefix — canonical_set_key keeps it verbatim). `lec` is `formal lec`
        // under its own command word, so its root is `formal.lec` too: `--set
        // engine=ind` resolves identically after either spelling.
        cmd_path     = (a == "synth") ? std::string{"pass"} : (a == "lec") ? std::string{"formal.lec"} : opts.command;
      } else {
        throw Lhd_error{"usage", std::format("unknown command '{}'", a), "run `lhd help` for the command list"};
      }
    } else if (opts.command == "route" && a.find(':') != std::string_view::npos) {
      opts.ins.emplace_back(parse_typed("--in", a, false));
    } else if (opts.command == "compile" && opts.language.empty() && opts.files.empty() && opts.ins.empty() && opts.in_dirs.empty()
               && (a == "verilog" || a == "pyrope")) {
      // The optional language word: the first positional after compile (flags
      // may intervene); inferred from the source-file extensions (.prp ->
      // pyrope, .v/.sv -> verilog) when omitted.
      opts.language = a;
    } else if (opts.command == "compile" || opts.command == "pass" || opts.command == "sim" || opts.command == "synth") {
      // `pass` positionals: the subcommand word(s) (color/partition/clear/<alg>)
      // land in opts.files; an lg:DIR is routed to opts.ins by route_positional.
      // `sim` positionals are the .prp source(s) plus an optional test selector,
      // and its IR inputs are routed exactly like compile's (ln:DIR ->
      // opts.in_dirs, lg:DIR -> opts.ins) so a design compiled once can be
      // simulated without re-reading its sources. Routing them here is what makes
      // that possible: sim classifies a positional by extension, so an unrouted
      // `lg:dir` was silently taken as the TEST NAME (the design never loaded).
      if (!route_positional(opts, a)) {
        // The first `pass` positional is the sub-command (abc/color/partition/
        // liberty): extend the command path to pass.<sub> so a --set to its
        // right may drop the `pass.<sub>.` prefix (2h-set_path).
        if (opts.command == "pass" && opts.files.empty()) {
          cmd_path = "pass." + std::string{a};
        }
        opts.files.emplace_back(a);
      }
    } else if (opts.command == "formal") {
      // `formal <sub>`: the first positional picks the engine face (2f-verify).
      // `formal lec` IS the lec command (behavior-preserving rename — rewrite the
      // command word so everything downstream, --impl/--ref included, is
      // untouched); `formal verify` keeps command=formal with the subcommand in
      // files[0] (the `pass` convention). Later positionals are the design /
      // formal-block sources (lg:DIR routed to opts.ins by route_positional).
      if (opts.files.empty() && a == "lec") {
        opts.command = "lec";
        cmd_path     = "formal.lec";  // --set abbreviations resolve under the formal root
      } else if (opts.files.empty() && a == "verify") {
        cmd_path = "formal.verify";
        opts.files.emplace_back(a);
      } else if (!route_positional(opts, a)) {
        opts.files.emplace_back(a);
      }
    } else {
      opts.files.emplace_back(a);
    }
    if (inl.present && !inl.consumed) {
      throw Lhd_error{"usage",
                      std::format("option '{}' does not take a value (got '{}={}')", a, a, inl.value),
                      std::format("drop the '={}'", inl.value)};
    }
  }

  // A command that needs an argument to do anything, typed bare (`lhd compile`
  // with nothing else), is treated as a request for that command's help — show
  // `lhd <cmd> --help` rather than erroring on the missing input. A wrong or
  // extra argument/option does NOT trigger this: an unknown option already threw
  // above, and a stray positional leaves n_user_tokens > 1, so the command runs
  // and reports its own real error.
  if (!want_help && n_user_tokens == 1
      && (opts.command == "compile" || opts.command == "lec" || opts.command == "scan" || opts.command == "tool"
          || opts.command == "pass" || opts.command == "sim" || opts.command == "synth" || opts.command == "route"
          || opts.command == "formal")) {
    want_help = true;
  }

  if (want_help) {
    // `lhd -h [command]` / `lhd <command> -h`: the command word (possibly
    // empty -> the general page) becomes the help topic.
    opts.files.insert(opts.files.begin(), opts.command);
    opts.command = "help";
  }
  if (opts.command.empty()) {
    opts.command = "help";
    return opts;
  }

  if (opts.command != "synth" && opts.command != "help"
      && (opts.step_list || opts.step_strict_binary || !opts.step_from.empty() || !opts.step_until.empty())) {
    throw Lhd_error{"usage",
                    "--from/--until/--only/--list-steps/--strict-binary belong to lhd synth",
                    "e.g. `lhd synth --workdir W --only pass.timing` (or `lhd step pass.timing --workdir W`)"};
  }
  if (opts.command != "route" && opts.command != "help") {
    for (const auto& in : opts.ins) {
      if (is_route_input(in.kind)) {
        throw Lhd_error{"usage", "input " + in.kind + ": belongs to lhd route", ""};
      }
    }
  }

  // Fold --config file defaults into sets BEFORE anything hashes or
  // consumes the resolved config (a config file and the equivalent explicit
  // flags must be indistinguishable downstream).
  load_config(opts);

  // JSON positionals are shared metadata, never HDL sources or simulator selectors.
  if (opts.command == "compile" || opts.command == "synth" || opts.command == "sim" || opts.command == "pass") {
    for (auto it = opts.files.begin(); it != opts.files.end();) {
      if (!ends_with(*it, ".json")) {
        ++it;
        continue;
      }
      opts.metadata_files.push_back(*it);
      it = opts.files.erase(it);
    }
  }

  // Infer the source language from the file extensions when not given.
  if ((opts.command == "compile" || opts.command == "sim" || opts.command == "synth") && opts.language.empty()
      && !opts.files.empty()) {
    bool any_prp = false;
    bool any_v   = false;
    for (const auto& f : opts.files) {
      any_prp |= ends_with(f, ".prp");
      any_v   |= ends_with(f, ".v") || ends_with(f, ".sv");
    }
    if (any_prp && any_v) {
      throw Lhd_error{"usage", "cannot mix pyrope and verilog sources in one invocation", "split into two compiles"};
    }
    if (any_prp || (opts.command == "sim" && opts.sim_run_only && !any_v)) {
      opts.language = "pyrope";
    } else if (any_v) {
      opts.language = "verilog";
    } else {
      throw Lhd_error{"usage",
                      std::format("cannot infer the source language of '{}'", opts.files.front()),
                      "use `lhd compile pyrope|verilog ...` or .prp/.v/.sv extensions"};
    }
  }

  if (opts.reader != "slang" && opts.command != "compile") {
    throw Lhd_error{"usage",
                    "Yosys readers are only supported by lhd compile; source inputs otherwise use Slang",
                    "for a debug comparison, run lhd compile --reader yosys SOURCE --emit-dir lg:DIR, then lhd lec with lg:DIR"};
  }

  // The verilog readers (`slang`, `yosys-slang`, `yosys-verilog`) can take their
  // sources via the raw `--` args (e.g. `-- -F filelist.f`) instead of a
  // positional .v file, in which case there is no extension to infer from, so
  // pin the language to verilog.
  if ((opts.command == "compile" || opts.command == "synth") && opts.language.empty() && !opts.raw_args.empty()
      && (opts.reader == "slang" || opts.reader == "yosys-slang" || opts.reader == "yosys-verilog")) {
    opts.language = "verilog";
  }

  // `--emit results:PATH` is the typed-slot spelling of --result-json.
  for (auto it = opts.emits.begin(); it != opts.emits.end();) {
    if (it->kind == "results") {
      if (opts.result_json.empty()) {
        opts.result_json = it->path;
      }
      it = opts.emits.erase(it);
    } else {
      ++it;
    }
  }
  return opts;
}

}  // namespace lhd
