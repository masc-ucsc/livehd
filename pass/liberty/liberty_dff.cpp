// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "liberty_dff.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

#include "cell.hpp"
#include "dlop.hpp"
#include "liberty_expression.hpp"
#include "liberty_memo.hpp"
#include "liberty_stream.hpp"
#include "liberty_text.hpp"
#include "node_util.hpp"
#include "scanner.hpp"
#include "units.hpp"

namespace gu = livehd::graph_util;

namespace livehd::liberty {

namespace {

// The files as ONE owned text (a .gz library decompressed), only for a caller
// that keeps the snapshot (Cell_library). Every scan below reads a stream
// instead: a library can be gigabytes, and no scan needs more than one cell.
std::string read_files(const std::string& lib_files, size_t* reads = nullptr) {
  std::string all;
  std::stringstream ss(lib_files);
  std::string path;
  while (ss >> path) {
    if (auto text = livehd::liberty::read_liberty_file(path)) {  // a .gz library decompressed
      if (auto resolved = Liberty_expressions{}.rewrite(*text)) {
        *text = std::move(*resolved);
      }
      if (reads) {
        ++*reads;
      }
      if (all.empty()) {
        all = std::move(*text);  // the first (often the only) file is not copied
      } else {
        all.append(*text);
      }
      all.push_back('\n');
    }
  }
  return all;
}

// Index of the `}` matching the `{` at `open`, honoring quoted strings.
size_t match_brace(std::string_view s, size_t open) {
  int depth = 0;
  for (size_t i = find_any<'"', '{', '}'>(s, open); i != s.npos; i = find_any<'"', '{', '}'>(s, i + 1)) {
    const char c = s[i];
    if (c == '"') {
      i = quoted_end(s, i);
      if (i == s.npos) {
        return i;
      }
    } else if (c == '{') {
      ++depth;
    } else if (--depth == 0) {
      return i;
    }
  }
  return s.npos;
}

bool ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// Find `keyword (args) {` as a whole word at/after `from`. On success sets
// `args` to the parenthesized text and returns the index of the opening brace;
// std::string::npos when not found.
size_t find_group(const std::string& s, std::string_view keyword, size_t from, std::string& args) {
  for (size_t p = s.find(keyword, from); p != std::string::npos; p = s.find(keyword, p + 1)) {
    if (p > 0 && ident_char(s[p - 1])) {
      continue;  // part of a longer identifier
    }
    size_t q = p + keyword.size();
    while (q < s.size() && std::isspace(static_cast<unsigned char>(s[q]))) {
      ++q;
    }
    if (q >= s.size() || s[q] != '(') {
      continue;
    }
    size_t close = s.find(')', q);
    if (close == std::string::npos) {
      continue;
    }
    size_t brace = close + 1;
    while (brace < s.size() && std::isspace(static_cast<unsigned char>(s[brace]))) {
      ++brace;
    }
    if (brace >= s.size() || s[brace] != '{') {
      continue;
    }
    args = s.substr(q + 1, close - (q + 1));
    return brace;
  }
  return std::string::npos;
}

// A line break also terminates an unquoted scalar in some libraries.
std::string_view scalar_value(std::string_view body, size_t start) {
  while (start < body.size() && std::isspace(static_cast<unsigned char>(body[start]))) {
    ++start;
  }
  if (start == body.size()) {
    return {};
  }
  const auto end = body[start] == '"' ? quoted_end(body, start) : body.find_first_of(";\r\n", start);
  if (body[start] == '"' && end != body.npos) {
    return body.substr(start, end - start + 1);
  }
  return body.substr(start, end == body.npos ? body.npos : end - start);
}

// Value of a `key : value ;` attribute inside `body` (unquoted, trimmed). Empty
// when absent. Only scans `body` as given (pass a shallow group body).
std::string scalar_attr(const std::string& body, std::string_view key) {
  size_t from = 0;
  while (true) {
    size_t p = body.find(key, from);
    if (p == std::string::npos) {
      return {};
    }
    from = p + 1;
    bool word_boundary = (p == 0 || !ident_char(body[p - 1]));
    size_t after = p + key.size();
    if (!word_boundary) {
      continue;
    }
    size_t c = after;
    while (c < body.size() && std::isspace(static_cast<unsigned char>(body[c]))) {
      ++c;
    }
    if (c >= body.size() || body[c] != ':') {
      continue;
    }
    ++c;
    std::string v{scalar_value(body, c)};
    // trim whitespace and surrounding quotes
    size_t b = 0;
    size_t e = v.size();
    while (b < e && std::isspace(static_cast<unsigned char>(v[b]))) {
      ++b;
    }
    while (e > b && std::isspace(static_cast<unsigned char>(v[e - 1]))) {
      --e;
    }
    v = v.substr(b, e - b);
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
      v = v.substr(1, v.size() - 2);
    }
    return v;
  }
}

std::string unquote_trim(std::string_view s) {
  size_t b = 0;
  size_t e = s.size();
  while (b < e && (std::isspace(static_cast<unsigned char>(s[b])) || s[b] == '"')) {
    ++b;
  }
  while (e > b && (std::isspace(static_cast<unsigned char>(s[e - 1])) || s[e - 1] == '"')) {
    --e;
  }
  return std::string{s.substr(b, e - b)};
}

// A bare identifier only (a plain pin reference: no operators/parens/negation).
bool is_bare_ident(std::string_view s) {
  if (s.empty()) {
    return false;
  }
  for (char c : s) {
    if (!ident_char(c)) {
      return false;
    }
  }
  return true;
}

// A `next_state` that is one pin or its complement: `D`, `!D`, `D'`, `(!D)`, `!(D)`, `(D)'`, spaces anywhere. Sets `pin` and
// `inverted`; false for any other expression (scan muxes like `(SE*SI)+(!SE*D)`, enables, constants). Carry a complemented
// next state through the output polarity calculation.
bool parse_next_state(std::string_view expr, std::string& pin, bool& inverted) {
  std::string s;
  for (char c : expr) {
    if (!std::isspace(static_cast<unsigned char>(c))) {
      s.push_back(c);
    }
  }
  inverted = false;
  for (int guard = 0; guard < 16; ++guard) {  // guard: a hostile string of 16+ nested parens is not a pin
    if (s.size() >= 2 && s.front() == '(' && s.back() == ')') {
      s = s.substr(1, s.size() - 2);
      continue;
    }
    if (!s.empty() && s.front() == '!') {
      inverted = !inverted;
      s.erase(0, 1);
      continue;
    }
    if (!s.empty() && s.back() == '\'') {
      inverted = !inverted;
      s.pop_back();
      continue;
    }
    break;
  }
  if (!is_bare_ident(s)) {
    return false;
  }
  pin = s;
  return true;
}

// Keep only this group's own attributes, replacing nested bodies with
// whitespace. Consumers search attributes in this returned text; none use its
// offsets in the original body. Do not copy/blank large timing tables just to
// look up a scalar attribute (a library scope can contain tens of MB of tables).
std::string top_level_only(std::string_view body) {
  std::string out;
  out.reserve(std::min<size_t>(body.size(), 4096));
  int depth = 0;
  for (size_t i = 0; i < body.size(); ++i) {
    const char c = body[i];
    if (c == '"') {
      const auto end = quoted_end(body, i);
      if (depth <= 0) {
        out.append(body.substr(i, end == std::string::npos ? body.size() - i : end - i + 1));
      }
      if (end == std::string::npos) {
        break;
      }
      i = end;
    } else if (c == '{' && depth == 0) {
      out += ' ';
      const auto end = match_brace(body, i);
      if (end == std::string::npos) {
        break;
      }
      out += ' ';
      i = end;
    } else if (c == '{') {
      if (depth++ <= 0) {
        out += ' ';
      }
    } else if (c == '}') {
      if (--depth <= 0) {
        out += ' ';
      }
    } else if (depth <= 0) {
      out += c;
    }
  }
  return out;
}

// The groups a body states ITSELF -- every `kind (args) { ... }` at depth 0 -- in order, in one pass:
// visit(kind, args, open, close), `kind` a view into the body (its data() is the group's first byte) and the last two
// the indices of the group's braces. A group nested in another is that group's business, so a `pin` inside a
// `test_cell` (the scan view of a flop), a `bus` (a per-bit override) or a `bundle` is never mistaken for one of the
// cell's own. False when a group is not closed.
template <class Visit>
bool each_own_group(std::string_view s, Visit&& visit) {
  for (size_t i = 0; i < s.size();) {
    const char c = s[i];
    if (c == '"') {
      const auto end = quoted_end(s, i);
      if (end == std::string_view::npos) {
        return true;  // an unterminated string holds no group
      }
      i = end + 1;
      continue;
    }
    if (c == '{') {  // a body without a `kind (args)` head: not a group this reader knows
      const auto end = match_brace(s, i);
      if (end == std::string::npos) {
        return false;
      }
      i = end + 1;
      continue;
    }
    if (!ident_char(c)) {
      ++i;
      continue;
    }
    size_t word = i;
    while (word < s.size() && ident_char(s[word])) {
      ++word;
    }
    size_t paren = word;
    while (paren < s.size() && std::isspace(static_cast<unsigned char>(s[paren]))) {
      ++paren;
    }
    if (paren >= s.size() || s[paren] != '(') {
      i = word;
      continue;
    }
    size_t close = paren + 1;
    while (close < s.size() && s[close] != ')') {
      if (s[close] == '"') {
        close = quoted_end(s, close);
        if (close == std::string_view::npos) {
          return true;
        }
      }
      ++close;
    }
    if (close >= s.size()) {
      return true;
    }
    size_t brace = close + 1;
    while (brace < s.size() && std::isspace(static_cast<unsigned char>(s[brace]))) {
      ++brace;
    }
    if (brace >= s.size() || s[brace] != '{') {
      i = close + 1;  // a complex attribute: `members (A, B);`
      continue;
    }
    const auto end = match_brace(s, brace);
    if (end == std::string::npos) {
      return false;
    }
    visit(s.substr(i, word - i), s.substr(paren + 1, close - paren - 1), brace, end);
    i = end + 1;
  }
  return true;
}

// The names in a group head or a complex attribute: `A, B`, `"A", "B"`, `"A, B"`.
std::vector<std::string> name_list(std::string_view args) {
  std::vector<std::string> names;
  for (size_t from = 0; from <= args.size();) {
    const auto comma = std::min(args.find(',', from), args.size());
    if (auto name = unquote_trim(args.substr(from, comma - from)); !name.empty()) {
      names.push_back(std::move(name));
    }
    from = comma + 1;
  }
  return names;
}

// The arguments of the complex attribute `key (a, b);` among a group's own attributes (top_level_only text).
std::string complex_attr(const std::string& top, std::string_view key) {
  for (size_t p = top.find(key); p != std::string::npos; p = top.find(key, p + 1)) {
    if (p > 0 && ident_char(top[p - 1])) {
      continue;
    }
    size_t open = p + key.size();
    while (open < top.size() && std::isspace(static_cast<unsigned char>(top[open]))) {
      ++open;
    }
    if (open >= top.size() || top[open] != '(') {
      continue;
    }
    const auto close = top.find(')', open);
    return close == std::string::npos ? std::string{} : top.substr(open + 1, close - open - 1);
  }
  return {};
}

// One PORT of a cell: what an instance connects. A `pin (A, B)` group is one port per name and a `bus` is one port (its
// range comes from its bus type). A `bundle (N) { members (A, B); ... }` is one scalar port per member, in that order:
// the bundle name is no port, it only stands for "the member at my position" in an expression. A member takes the
// bundle's attributes and groups (direction, function, capacitance, timing) unless its own `pin` group inside the
// bundle states them, so attrs() lists its own attributes first (scalar_attr reads the first) and body() its own
// groups first. Nothing is copied until a reader asks: most readers stop at the first port that disqualifies a cell.
struct Cell_port {
  std::string name;
  bool bus = false;
  std::string_view own;      // the text of its own group, in the cell body; empty for a member without one
  std::string bundle;        // the bundle this port is a member of; empty for a pin or a bus
  size_t position = 0;       // its place in that bundle's `members`
  std::string shared_attrs;  // the bundle's own attributes
  std::string shared_body;   // the bundle's text without its pin groups

  [[nodiscard]] std::string attrs() const {
    auto text = top_level_only(own);
    if (!bundle.empty()) {
      text += "\n" + shared_attrs;
    }
    return text;
  }
  [[nodiscard]] std::string body() const {
    std::string text(own);
    if (!bundle.empty()) {
      text += "\n" + shared_body;
    }
    return text;
  }
};
struct Cell_ports {
  std::vector<Cell_port> ports;                                          // declaration order
  std::map<std::string, std::vector<std::string>, std::less<>> bundles;  // bundle name -> members
  bool closed = true;                                                    // false: a group is not closed
  std::string error;                                                     // a bundle this reader cannot expand

  [[nodiscard]] bool any_bus() const {
    return std::ranges::any_of(ports, [](const auto& p) { return p.bus; });
  }
  // What an expression's operand stands for at one port: the member at the same position of a bundle (OpenSTA's
  // bitSubExpr rule; a one-member bundle is that member at every position), the name itself otherwise.
  [[nodiscard]] std::string_view operand(std::string_view name, const Cell_port& at) const {
    const auto found = bundles.find(name);
    if (found == bundles.end()) {
      return name;
    }
    if (found->second.size() == 1) {
      return found->second.front();
    }
    return !at.bundle.empty() && at.position < found->second.size() ? std::string_view(found->second[at.position]) : name;
  }
  // `expr` (a function, three_state or related_pin value) as it reads at port `at`.
  [[nodiscard]] std::string at_port(std::string_view expr, const Cell_port& at) const {
    if (bundles.empty()) {
      return std::string(expr);
    }
    std::string out;
    for (size_t i = 0; i < expr.size();) {
      if (!ident_char(expr[i])) {
        out.push_back(expr[i++]);
        continue;
      }
      size_t end = i;
      while (end < expr.size() && ident_char(expr[end])) {
        ++end;
      }
      const auto word = expr.substr(i, end - i);
      out.append(end < expr.size() && expr[end] == '[' ? word : operand(word, at));  // `A[2]` already names its bit
      i = end;
    }
    return out;
  }
};

// `cell` must outlive the result (the ports view its text).
Cell_ports cell_ports(const std::string& cell) {
  Cell_ports out;
  const std::string_view text(cell);
  out.closed = each_own_group(text, [&](std::string_view kind, std::string_view args, size_t open, size_t close) {
    const auto body = text.substr(open + 1, close - open - 1);
    if (kind == "pin" || kind == "bus") {
      for (auto& name : name_list(args)) {
        out.ports.push_back(Cell_port{std::move(name), kind == "bus", body, {}, 0, {}, {}});
      }
      return;
    }
    if (kind != "bundle") {
      return;
    }
    const auto bundle = unquote_trim(args);
    auto top = top_level_only(body);
    const auto members = name_list(complex_attr(top, "members"));
    if (members.empty()) {
      out.error = "Liberty bundle '" + bundle + "' has no members";
      return;
    }
    // The members' own pin groups, and the rest of the bundle: what every member inherits.
    std::vector<std::pair<std::string, std::string_view>> own;
    std::string shared;
    size_t kept = 0;
    out.closed &= each_own_group(body, [&](std::string_view inner, std::string_view names, size_t from, size_t to) {
      if (inner != "pin") {
        return;
      }
      const auto head = static_cast<size_t>(inner.data() - body.data());
      shared.append(body.substr(kept, head - kept));
      kept = to + 1;
      for (auto& name : name_list(names)) {
        own.emplace_back(std::move(name), body.substr(from + 1, to - from - 1));
      }
    });
    shared.append(body.substr(kept));
    for (size_t i = 0; i < members.size(); ++i) {
      const auto mine = std::ranges::find(own, members[i], [](const auto& o) -> const std::string& { return o.first; });
      out.ports.push_back(Cell_port{members[i], false, mine == own.end() ? std::string_view{} : mine->second, bundle, i, top, shared});
    }
    // A pin group in the bundle that is not one of its members is a port of its own (OpenSTA makes one too).
    for (const auto& [name, group] : own) {
      if (std::ranges::find(members, name) == members.end()) {
        out.ports.push_back(Cell_port{name, false, group, {}, 0, {}, {}});
      }
    }
    out.bundles.emplace(bundle, members);
  });
  return out;
}

double area_from_attrs(const std::string& attrs) {
  const std::string v = scalar_attr(attrs, "area");
  double a = 0;
  auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), a);
  if (ec != std::errc{} || a < 0) {
    return 0;
  }
  return a;
}

double parse_area(const std::string& body) { return area_from_attrs(top_level_only(body)); }

// The lightweight scan uses the Liberty defaults for an absent or unreadable unit.
double time_unit_ps_default(std::string_view value) { return liberty::time_unit_ps(unquote_trim(value)).value_or(1000.0); }

// The `values(...)` matrix of a Liberty table group: rows are the quoted
// strings (`\\` line continuations sit between them and are skipped with
// everything else outside the quotes), a 1-D table is one row. Empty when the
// group has no parsable values.
std::vector<std::vector<double>> table_values(const std::string& table_body) {
  std::vector<std::vector<double>> rows;
  size_t v = table_body.find("values");
  while (v != std::string::npos && v > 0 && ident_char(table_body[v - 1])) {
    v = table_body.find("values", v + 1);
  }
  if (v == std::string::npos) {
    return rows;
  }
  const size_t open = table_body.find('(', v);
  if (open == std::string::npos) {
    return rows;
  }
  const size_t close = table_body.find(')', open);
  if (close == std::string::npos) {
    return rows;
  }
  for (size_t q0 = table_body.find('"', open); q0 != std::string::npos && q0 < close; q0 = table_body.find('"', q0 + 1)) {
    const size_t q1 = quoted_end(table_body, q0);
    if (q1 == std::string::npos || q1 > close) {
      break;
    }
    std::vector<double> row;
    const auto text = std::string_view(table_body).substr(q0 + 1, q1 - (q0 + 1));
    for (size_t b = 0; b < text.size();) {
      size_t e = text.find(',', b);
      if (e == std::string::npos) {
        e = text.size();
      }
      size_t tb = b;
      size_t te = e;
      while (tb < te && std::isspace(static_cast<unsigned char>(text[tb]))) {
        ++tb;
      }
      while (te > tb && std::isspace(static_cast<unsigned char>(text[te - 1]))) {
        --te;
      }
      double x = 0;
      auto [p, ec] = std::from_chars(text.data() + tb, text.data() + te, x);
      if (ec != std::errc{} || p != text.data() + te) {
        return {};  // a value we cannot read: the whole table is untrusted
      }
      row.push_back(x);
      b = e + 1;
    }
    if (!row.empty()) {
      rows.push_back(std::move(row));
    }
    q0 = q1;
  }
  return rows;
}

// Estimate flop overhead from the timing tables. The ideal clock selects the first slew row for clock-to-Q. Use the middle
// load column for a register driving several gates. Sample setup at the table center so either slew axis order works.
enum class Table_pick : uint8_t { zero_slew_mid_load, center };

std::optional<double> table_entry(const std::string& table_body, Table_pick pick) {
  const auto rows = table_values(table_body);
  if (rows.empty()) {
    return std::nullopt;
  }
  const size_t r = pick == Table_pick::center ? rows.size() / 2 : 0;
  const auto& row = rows[r];
  return row[row.size() / 2];
}

// The largest `pick` entry over the `keys` tables of every `timing()` group in
// `pin_body` whose `related_pin` is `related` and whose `timing_type` is `type`
// (`rising_edge` on the output pin for clk->Q, `setup_rising` on the data pin
// for setup). Hold/min_pulse_width/recovery groups are skipped by the type. 0
// when the pin has no such table -- the caller adds nothing then.
double pin_timing_max(const std::string& pin_body, std::string_view related, std::string_view type, Table_pick pick,
                      std::initializer_list<std::string_view> keys) {
  double best = 0;
  std::string args;
  for (size_t t = find_group(pin_body, "timing", 0, args); t != std::string::npos; t = find_group(pin_body, "timing", t + 1, args)) {
    const size_t tclose = match_brace(pin_body, t);
    if (tclose == std::string::npos) {
      break;
    }
    const std::string tbody = pin_body.substr(t + 1, tclose - (t + 1));
    const std::string top = top_level_only(tbody);
    if (scalar_attr(top, "related_pin") != related || scalar_attr(top, "timing_type") != type) {
      continue;
    }
    for (const auto key : keys) {
      std::string targs;
      const size_t k = find_group(tbody, key, 0, targs);
      if (k == std::string::npos) {
        continue;
      }
      const size_t kclose = match_brace(tbody, k);
      if (kclose == std::string::npos) {
        continue;
      }
      if (const auto x = table_entry(tbody.substr(k + 1, kclose - (k + 1)), pick); x.has_value()) {
        best = std::max(best, *x);
      }
    }
  }
  return best;
}

// Try to read a plain posedge D-flop out of one `cell { body }`. `name` is the
// cell name (already unquoted). Returns nullopt when the cell is not a plain
// posedge D-flop.
std::optional<Dff_cell> parse_cell(const std::string& name, const std::string& body, double unit_ps) {
  std::string ff_args;
  size_t ff_open = find_group(body, "ff", 0, ff_args);
  if (ff_open == std::string::npos) {
    return std::nullopt;  // combinational (or a latch: parse_latch_cell)
  }
  size_t ff_close = match_brace(body, ff_open);
  if (ff_close == std::string::npos) {
    return std::nullopt;
  }
  std::string ff_body = body.substr(ff_open + 1, ff_close - (ff_open + 1));
  std::string next_state = scalar_attr(ff_body, "next_state");
  std::string clocked_on = scalar_attr(ff_body, "clocked_on");
  // Plain posedge D-flop only: one D pin (either phase), a bare POSEDGE clock -- `!CLK` is a negedge flop -- and no async
  // clear/preset (those need a reset-cell mapping we do not do).
  std::string next_pin;
  bool next_inv = false;
  if (!parse_next_state(next_state, next_pin, next_inv) || !is_bare_ident(clocked_on)) {
    return std::nullopt;
  }
  // An asynchronous clear/preset must be one input pin or its complement
  // (`!RESET_B`, `RN'`): anything richer (a gated clear, a clock-qualified
  // preset) is not a reset pin pass.abc can drive. The cell is then an async
  // candidate (Dff_cell::is_async), never a plain one -- scan_cells splits them.
  const std::string clear_expr = scalar_attr(ff_body, "clear");
  const std::string preset_expr = scalar_attr(ff_body, "preset");
  std::string clear_pin;
  std::string preset_pin;
  bool clear_low = false;
  bool preset_low = false;
  if (!clear_expr.empty() && !parse_next_state(clear_expr, clear_pin, clear_low)) {
    return std::nullopt;
  }
  if (!preset_expr.empty() && !parse_next_state(preset_expr, preset_pin, preset_low)) {
    return std::nullopt;
  }
  if (!clear_pin.empty() && clear_pin == preset_pin) {
    return std::nullopt;
  }
  for (const auto* rp : {&clear_pin, &preset_pin}) {
    if (!rp->empty() && (*rp == next_pin || *rp == clocked_on)) {
      return std::nullopt;
    }
  }
  // clear_preset_var1/2: the state var / its complement while both are asserted.
  auto cp_value = [](const std::string& raw) -> int {
    const std::string v = unquote_trim(raw);
    if (v == "L") {
      return 0;
    }
    if (v == "H") {
      return 1;
    }
    return -1;
  };
  const int both_state = cp_value(scalar_attr(ff_body, "clear_preset_var1"));
  const int both_nstate = cp_value(scalar_attr(ff_body, "clear_preset_var2"));
  // ff state vars: the first head arg is the stored state, the second its
  // complement. An output whose function is the state var is a Q candidate,
  // one that reads the complement is a QN candidate.
  std::string state_var;
  std::string nstate_var;
  if (size_t comma = ff_args.find(','); comma != std::string::npos) {
    state_var = unquote_trim(ff_args.substr(0, comma));
    nstate_var = unquote_trim(ff_args.substr(comma + 1));
  } else {
    state_var = unquote_trim(ff_args);
  }

  // Walk every `pin (NAME) { ... }` group; collect the Q / QN candidates (fall
  // back to the sole output), and confirm D/CLK exist as inputs.
  std::string q_pin;
  std::string qn_pin;
  std::string sole_output;
  int n_output = 0;
  bool has_d = false;
  bool has_clk = false;
  bool has_clr = clear_pin.empty();
  bool has_pre = preset_pin.empty();
  double setup = 0;
  // Per output pin: its clk->Q first-entry delay, resolved once the Q/QN choice
  // below is made (the overhead is the pin the netlist actually uses).
  std::vector<std::pair<std::string, double>> out_clk_to_q;
  const auto ports = cell_ports(body);
  if (!ports.closed || !ports.error.empty() || ports.any_bus()) {
    return std::nullopt;  // a single-bit register cell has no bus port
  }
  for (const auto& port : ports.ports) {
    const std::string& pin_name = port.name;
    const std::string pin_body = port.body();
    const std::string attrs = port.attrs();
    const std::string dir = scalar_attr(attrs, "direction");
    if (dir == "output") {
      ++n_output;
      sole_output = pin_name;
      const std::string fun = ports.at_port(scalar_attr(attrs, "function"), port);
      if (fun == state_var && q_pin.empty()) {
        q_pin = pin_name;
      } else if (!nstate_var.empty() && fun == nstate_var && qn_pin.empty()) {
        qn_pin = pin_name;
      }
      out_clk_to_q.emplace_back(pin_name, pin_timing_max(pin_body, clocked_on, "rising_edge", Table_pick::zero_slew_mid_load, {"cell_rise", "cell_fall"}));
    } else if (dir == "input") {
      if (pin_name == next_pin) {
        has_d = true;
        setup = pin_timing_max(pin_body, clocked_on, "setup_rising", Table_pick::center, {"rise_constraint", "fall_constraint"});
      }
      if (pin_name == clocked_on) {
        has_clk = true;
      }
      if (pin_name == clear_pin) {
        has_clr = true;
      }
      if (pin_name == preset_pin) {
        has_pre = true;
      }
    }
  }
  // Prefer the non-inverted output (when both are available, Q keeps the netlist
  // free of a read-back inversion), else the inverted one, else the sole
  // output of a cell whose function names neither state var.
  bool out_inv = false;
  std::string out_pin = q_pin;
  if (out_pin.empty() && !qn_pin.empty()) {
    out_pin = qn_pin;
    out_inv = true;
  }
  if (out_pin.empty()) {
    if (n_output == 1) {
      out_pin = sole_output;  // single-output flop: unambiguous
    } else {
      return std::nullopt;
    }
  }
  if (!has_d || !has_clk || next_pin == clocked_on || !has_clr || !has_pre) {
    return std::nullopt;
  }
  // Which output value each async pin forces: clear drives the STATE var to 0,
  // preset to 1, so on a pin showing the complement var (out_inv) they swap. A
  // sole output whose function names neither var leaves that unknown: such a
  // cell cannot be an async candidate.
  const bool is_async = !clear_pin.empty() || !preset_pin.empty();
  if (is_async && out_pin != q_pin && out_pin != qn_pin) {
    return std::nullopt;
  }
  Dff_cell c;
  c.name = name;
  const auto startup = scalar_attr(top_level_only(body), "livehd_power_on");
  if (!startup.empty()) {
    if (is_async || (startup != "0" && startup != "1")) {
      throw std::invalid_argument("livehd_power_on requires a plain FF and a Q value of 0 or 1: " + name);
    }
    c.power_on = startup == "1";
  }
  c.d_pin = next_pin;
  c.clk_pin = clocked_on;
  c.q_pin = out_pin;
  // Combine the next-state and output inversions. Two inversions cancel.
  c.q_inverted = next_inv != out_inv;
  c.area = parse_area(body);
  c.n_out = n_output;
  for (const auto& [pin, d] : out_clk_to_q) {
    if (pin == out_pin) {
      c.clk_to_q_ps = d * unit_ps;
    }
  }
  c.setup_ps = setup * unit_ps;
  if (is_async) {
    // clear: state var -> 0, preset: state var -> 1; a complement-var output
    // sees them swapped.
    c.reset0_pin = out_inv ? preset_pin : clear_pin;
    c.reset0_low = out_inv ? preset_low : clear_low;
    c.reset1_pin = out_inv ? clear_pin : preset_pin;
    c.reset1_low = out_inv ? clear_low : preset_low;
    c.both_value = out_inv ? both_nstate : both_state;
  }
  return c;
}

// Ranking key for the auto-pick: area first (missing area sorts LAST -- a cell
// the library does not size is not a bargain), then the fewest outputs, then a
// true Q over a QN (no inversion to carry), then the name for determinism.
bool rank_less(const Dff_cell& a, const Dff_cell& b) {
  const double aa = a.area > 0 ? a.area : std::numeric_limits<double>::infinity();
  const double ba = b.area > 0 ? b.area : std::numeric_limits<double>::infinity();
  if (aa != ba) {
    return aa < ba;
  }
  if (a.n_out != b.n_out) {
    return a.n_out < b.n_out;
  }
  if (a.q_inverted != b.q_inverted) {
    return !a.q_inverted;
  }
  return a.name < b.name;
}

bool same_shape(const Dff_cell& a, const Dff_cell& b) {
  return a.d_pin == b.d_pin && a.clk_pin == b.clk_pin && a.q_pin == b.q_pin && a.q_inverted == b.q_inverted && a.reset0_pin == b.reset0_pin
         && a.reset0_low == b.reset0_low && a.reset1_pin == b.reset1_pin && a.reset1_low == b.reset1_low && a.both_value == b.both_value && a.latch == b.latch
         && a.en_low == b.en_low && a.power_on == b.power_on;
}

std::optional<double> positive_number(const std::string& value);

// Keep the ranking data out of the physical cell inventory. Power and drive
// are compared only within one library, in its own units.
struct Icg_candidate {
  Icg_cell cell;
  size_t library = 0;
  std::optional<double> drive, max_cap, max_fanout, leakage;
  std::array<std::optional<double>, 4> energy{};  // CLK rise/fall, GCLK rise/fall
};

// No activity is known when building the ladder. Sample the center of each
// table and keep the worst condition per transition. Ignore enable/test arcs.
void icg_clock_energy(Icg_candidate& gate, const std::string& pin, bool output) {
  each_own_group(pin, [&](auto kind, auto, size_t from, size_t to) {
    if (kind != "internal_power") {
      return;
    }
    const auto arc = std::string_view(pin).substr(from + 1, to - from - 1);
    const auto related = unquote_trim(scalar_attr(top_level_only(arc), "related_pin"));
    if (!related.empty() && related != gate.cell.clk_pin) {
      return;
    }
    each_own_group(arc, [&](auto table, auto, size_t open, size_t close) {
      if (table != "rise_power" && table != "fall_power" && table != "power") {
        return;
      }
      const std::string body(arc.substr(open + 1, close - open - 1));
      auto value = table_entry(body, Table_pick::center);
      if (!value) {
        value = positive_number(unquote_trim(complex_attr(body, "values")));  // unquoted scalar
      }
      if (!value || !std::isfinite(*value)) {
        return;
      }
      for (size_t edge = 0; edge < 2; ++edge) {
        if (table == "power" || table == (edge ? "fall_power" : "rise_power")) {
          auto& sample = gate.energy[(output ? 2 : 0) + edge];
          sample = std::max(sample.value_or(*value), *value);
        }
      }
    });
  });
}

// A `latch_posedge*` integrated clock gate (Icg_cell). The Liberty's
// clock_gate_*_pin attributes name the pins; the gated-clock output's
// (state_)function must be the AND of the clock pin and one state variable
// (`CLK & IQ`, `(CLK*M0)`), which is what makes the posedge flavour a clock that
// only rises with CLK. Any other input or output (an `_obs` pin, a second
// enable) is a shape the mapper does not drive: the cell does not qualify.
std::optional<Icg_candidate> parse_icg_cell(const std::string& name, const std::string& body, size_t library) {
  const auto attrs = top_level_only(body);
  const std::string kind = unquote_trim(scalar_attr(attrs, "clock_gating_integrated_cell"));
  if (!kind.starts_with("latch_posedge") || kind.ends_with("_obs")) {
    return std::nullopt;
  }
  auto is_true = [](std::string v) {
    v = unquote_trim(v);
    std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return v == "true";
  };
  Icg_candidate gate;
  auto& c = gate.cell;
  std::string out_fn, function, state_function;
  const auto ports = cell_ports(body);
  if (!ports.closed || !ports.error.empty() || ports.any_bus()) {
    return std::nullopt;
  }
  for (const auto& port : ports.ports) {
    const std::string& pin_name = port.name;
    const std::string top = port.attrs();
    const std::string dir = scalar_attr(top, "direction");
    std::string* slot = nullptr;
    if (dir == "input") {
      if (is_true(scalar_attr(top, "clock_gate_clock_pin"))) {
        slot = &c.clk_pin;
      } else if (is_true(scalar_attr(top, "clock_gate_enable_pin"))) {
        slot = &c.en_pin;
      } else if (is_true(scalar_attr(top, "clock_gate_test_pin"))) {
        slot = &c.test_pin;
      } else {
        return std::nullopt;  // an input the mapper would not know how to drive
      }
    } else if (dir == "output") {
      if (!is_true(scalar_attr(top, "clock_gate_out_pin"))) {
        return std::nullopt;
      }
      slot = &c.out_pin;
      gate.max_cap = positive_number(scalar_attr(top, "max_capacitance"));
      gate.max_fanout = positive_number(scalar_attr(top, "max_fanout"));
      function = ports.at_port(scalar_attr(top, "function"), port);
      state_function = ports.at_port(scalar_attr(top, "state_function"), port);
      out_fn = state_function.empty() ? function : state_function;
    } else {
      continue;  // internal state node
    }
    if (!slot->empty()) {
      return std::nullopt;  // two pins claim one role
    }
    *slot = pin_name;
  }
  if (c.clk_pin.empty() || c.en_pin.empty() || c.out_pin.empty()) {
    return std::nullopt;
  }
  // `CLK & S` / `(CLK*S)` / `S CLK` (Liberty's implicit AND): exactly two
  // bare operands, one the clock pin, the other neither input pin.
  std::vector<std::string> ops;
  std::string cur;
  for (char ch : out_fn + " ") {
    if (ident_char(ch)) {
      cur.push_back(ch);
      continue;
    }
    if (!cur.empty()) {
      ops.push_back(cur);
      cur.clear();
    }
    if (ch != ' ' && ch != '\t' && ch != '(' && ch != ')' && ch != '&' && ch != '*' && ch != '"') {
      return std::nullopt;  // a negation, an OR, ...: not the posedge AND
    }
  }
  if (ops.size() != 2) {
    return std::nullopt;
  }
  const std::string& other = ops[0] == c.clk_pin ? ops[1] : ops[0];
  if ((ops[0] != c.clk_pin && ops[1] != c.clk_pin) || other == c.clk_pin || other == c.en_pin || other == c.test_pin) {
    return std::nullopt;
  }
  // A new drive variant must implement the same storage and output function.
  // Incomplete or compound state descriptions still allow a same-master copy.
  for (auto group : {"statetable", "latch", "latch_bank", "ff", "ff_bank"}) {
    std::string args;
    const size_t open = find_group(body, group, 0, args);
    if (open == std::string::npos) {
      continue;
    }
    const size_t end = match_brace(body, open);
    std::string extra;
    if (!c.state_model.empty() || end == std::string::npos || find_group(body, group, end + 1, extra) != std::string::npos) {
      c.state_model.clear();
      break;
    }
    c.state_model = {kind, function, state_function, group, args, body.substr(open, end - open + 1)};
  }
  c.name = name;
  c.area = parse_area(body);
  gate.library = library;
  gate.drive = positive_number(scalar_attr(attrs, "drive_strength"));
  gate.leakage = positive_number(scalar_attr(attrs, "cell_leakage_power"));
  if (!gate.leakage) {
    each_own_group(body, [&](auto group, auto, size_t open, size_t close) {
      if (group == "leakage_power") {
        const auto state = top_level_only(std::string_view(body).substr(open + 1, close - open - 1));
        if (auto value = positive_number(scalar_attr(state, "value"))) {
          gate.leakage = std::max(gate.leakage.value_or(0), *value);
        }
      }
    });
  }
  for (const auto& port : ports.ports) {
    if (port.name == c.clk_pin || port.name == c.out_pin) {
      icg_clock_energy(gate, port.body(), port.name == c.out_pin);
    }
  }
  return gate;
}

// A transparent data LATCH cell (Dff_cell::latch): a `latch(IQ,IQN)` group whose data_in and enable are each one pin or its
// complement, an optional bare clear/preset, and an output whose function is a state var. Every input must be one of those
// pins: a scan latch (an SE/SI pair), an extra enable or a sleep pin is a shape the mapper does not drive. Isolation /
// level-shifter / clock-gate cells hold a latch too but are not data latches, and never qualify.
std::optional<Dff_cell> parse_latch_cell(const std::string& name, const std::string& body) {
  const std::string top = top_level_only(body);
  auto is_true = [](std::string v) {
    v = unquote_trim(v);
    std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return v == "true";
  };
  if (is_true(scalar_attr(top, "is_isolation_cell")) || is_true(scalar_attr(top, "is_level_shifter"))
      || !scalar_attr(top, "clock_gating_integrated_cell").empty()) {
    return std::nullopt;
  }
  std::string ff_args;
  if (find_group(body, "ff", 0, ff_args) != std::string::npos || find_group(body, "statetable", 0, ff_args) != std::string::npos) {
    return std::nullopt;
  }
  std::string l_args;
  const size_t l_open = find_group(body, "latch", 0, l_args);
  if (l_open == std::string::npos) {
    return std::nullopt;
  }
  const size_t l_close = match_brace(body, l_open);
  if (l_close == std::string::npos) {
    return std::nullopt;
  }
  if (std::string more; find_group(body, "latch", l_close, more) != std::string::npos) {
    return std::nullopt;  // a multi-bit / master-slave pair: not one data latch
  }
  const std::string l_body = body.substr(l_open + 1, l_close - (l_open + 1));
  std::string d_pin;
  std::string en_pin;
  bool d_inv = false;
  bool en_low = false;
  if (!parse_next_state(scalar_attr(l_body, "data_in"), d_pin, d_inv) || !parse_next_state(scalar_attr(l_body, "enable"), en_pin, en_low) || d_pin == en_pin) {
    return std::nullopt;
  }
  const std::string clear_expr = scalar_attr(l_body, "clear");
  const std::string preset_expr = scalar_attr(l_body, "preset");
  std::string clear_pin;
  std::string preset_pin;
  bool clear_low = false;
  bool preset_low = false;
  if (!clear_expr.empty() && !parse_next_state(clear_expr, clear_pin, clear_low)) {
    return std::nullopt;
  }
  if (!preset_expr.empty() && !parse_next_state(preset_expr, preset_pin, preset_low)) {
    return std::nullopt;
  }
  for (const auto* rp : {&clear_pin, &preset_pin}) {
    if (!rp->empty() && (*rp == d_pin || *rp == en_pin)) {
      return std::nullopt;
    }
  }
  if (!clear_pin.empty() && clear_pin == preset_pin) {
    return std::nullopt;
  }
  auto cp_value = [](const std::string& raw) -> int {
    const std::string v = unquote_trim(raw);
    return v == "L" ? 0 : (v == "H" ? 1 : -1);
  };
  const int both_state = cp_value(scalar_attr(l_body, "clear_preset_var1"));
  const int both_nstate = cp_value(scalar_attr(l_body, "clear_preset_var2"));
  std::string state_var;
  std::string nstate_var;
  if (size_t comma = l_args.find(','); comma != std::string::npos) {
    state_var = unquote_trim(l_args.substr(0, comma));
    nstate_var = unquote_trim(l_args.substr(comma + 1));
  } else {
    state_var = unquote_trim(l_args);
  }
  std::string q_pin;
  std::string qn_pin;
  int n_output = 0;
  bool has_d = false, has_en = false, has_clr = clear_pin.empty(), has_pre = preset_pin.empty();
  const auto ports = cell_ports(body);
  if (!ports.closed || !ports.error.empty() || ports.any_bus()) {
    return std::nullopt;
  }
  for (const auto& port : ports.ports) {
    const std::string& pin_name = port.name;
    const std::string ptop = port.attrs();
    const std::string dir = scalar_attr(ptop, "direction");
    if (dir == "output") {
      ++n_output;
      const std::string fun = ports.at_port(scalar_attr(ptop, "function"), port);
      if (fun == state_var && q_pin.empty()) {
        q_pin = pin_name;
      } else if (!nstate_var.empty() && fun == nstate_var && qn_pin.empty()) {
        qn_pin = pin_name;
      }
    } else if (dir == "input") {
      if (pin_name == d_pin) {
        has_d = true;
      } else if (pin_name == en_pin) {
        has_en = true;
      } else if (pin_name == clear_pin) {
        has_clr = true;
      } else if (pin_name == preset_pin) {
        has_pre = true;
      } else {
        return std::nullopt;  // an input the mapper would not know how to drive
      }
    } else if (dir == "inout") {
      return std::nullopt;
    }
  }
  if (!has_d || !has_en || !has_clr || !has_pre) {
    return std::nullopt;
  }
  // Q (the state var) over QN (its complement); never a sole output whose
  // function names neither -- that is an ICG-like gated output, not the state.
  const bool out_inv = q_pin.empty();
  if (out_inv && qn_pin.empty()) {
    return std::nullopt;
  }
  Dff_cell c;
  c.name = name;
  c.latch = true;
  c.en_low = en_low;
  c.d_pin = d_pin;
  c.clk_pin = en_pin;
  c.q_pin = out_inv ? qn_pin : q_pin;
  c.q_inverted = d_inv != out_inv;
  c.area = parse_area(body);
  c.n_out = n_output;
  if (!clear_pin.empty() || !preset_pin.empty()) {
    c.reset0_pin = out_inv ? preset_pin : clear_pin;
    c.reset0_low = out_inv ? preset_low : clear_low;
    c.reset1_pin = out_inv ? clear_pin : preset_pin;
    c.reset1_low = out_inv ? clear_low : preset_low;
    c.both_value = out_inv ? both_nstate : both_state;
  }
  return c;
}

// ICG drive ladder and fallback order when power models tie or are missing.
bool icg_rank_less(const Icg_cell& a, const Icg_cell& b) {
  const double aa = a.area > 0 ? a.area : std::numeric_limits<double>::infinity();
  const double ba = b.area > 0 ? b.area : std::numeric_limits<double>::infinity();
  if (aa != ba) {
    return aa < ba;
  }
  if (a.test_pin.empty() != b.test_pin.empty()) {
    return a.test_pin.empty();
  }
  return a.name < b.name;
}

bool icg_same_shape(const Icg_cell& a, const Icg_cell& b) {
  return a.clk_pin == b.clk_pin && a.en_pin == b.en_pin && a.test_pin == b.test_pin && a.out_pin == b.out_pin;
}

// Start each rung with the old area pick. Compare exactly the clock
// transitions modeled there, so missing tables never count as zero energy.
// Leakage breaks ties and is the primary metric in a leakage-only library.
// A null result means there was no comparable model at this rung.
const Icg_candidate* icg_pick(const std::vector<Icg_candidate>& gates, const Icg_candidate& seed, bool first) {
  const bool dynamic = std::ranges::any_of(seed.energy, [](auto value) { return value.has_value(); });
  if (!dynamic && !seed.leakage) {
    return nullptr;
  }
  const auto cost = [&](const Icg_candidate& gate) {
    double energy = 0;
    for (size_t i = 0; i < seed.energy.size(); ++i) {
      if (seed.energy[i]) {
        energy += gate.energy[i].value_or(std::numeric_limits<double>::infinity());
      }
    }
    return std::pair{energy, seed.leakage ? gate.leakage.value_or(std::numeric_limits<double>::infinity()) : 0.0};
  };
  const auto* best = &seed;
  auto best_cost = cost(seed);
  bool compared = false;
  for (const auto& gate : gates) {
    if (&gate == &seed || gate.library != seed.library || gate.cell.area < seed.cell.area || gate.drive < seed.drive || gate.max_cap < seed.max_cap
        || gate.max_fanout < seed.max_fanout || (!first && !icg_same_shape(gate.cell, seed.cell))) {
      continue;
    }
    const auto candidate_cost = cost(gate);
    if (!std::isfinite(candidate_cost.first) || (!dynamic && !gate.leakage)) {
      continue;
    }
    compared = true;
    if (candidate_cost < best_cost) {
      best = &gate;
      best_cost = candidate_cost;
    }
  }
  return compared ? best : nullptr;
}

// The async pick for one reset value: area first (like rank_less), then a
// single-purpose cell over one that also carries the other pin (it ties that
// pin off for nothing), then rank_less's remaining tie-breaks.
bool async_rank_less(const Dff_cell& a, const Dff_cell& b) {
  const double aa = a.area > 0 ? a.area : std::numeric_limits<double>::infinity();
  const double ba = b.area > 0 ? b.area : std::numeric_limits<double>::infinity();
  if (aa != ba) {
    return aa < ba;
  }
  const int ap = (a.reset0_pin.empty() ? 0 : 1) + (a.reset1_pin.empty() ? 0 : 1);
  const int bp = (b.reset0_pin.empty() ? 0 : 1) + (b.reset1_pin.empty() ? 0 : 1);
  if (ap != bp) {
    return ap < bp;
  }
  return rank_less(a, b);
}

}  // namespace

namespace {

// A cell's own `dont_use : true` (nested pin/timing groups are masked off).
// ABC's Liberty reader skips such a cell -- any `dont_use` attribute, in
// fact: it never looks at the value -- so the register cell and its drive
// ladder must never name one either, and pass.abc reports the skipped set
// once per run.
bool cell_is_dont_use(const std::string& body) {
  // Most cells have no such attribute. Avoid copying and scanning their full
  // timing tables merely to discover that an exact key is absent. A possible
  // occurrence still goes through the top-level parser (including comments).
  if (body.find("dont_use") == std::string::npos) {
    return false;
  }
  std::string v = scalar_attr(top_level_only(body), "dont_use");
  std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return v == "true";
}

struct Cell_scan {
  std::vector<Dff_cell> dffs;         // the plain flop cells, dont_use ones excluded
  std::vector<Dff_cell> async;        // the async clear/preset flop cells, dont_use ones excluded
  std::vector<Icg_candidate> icgs;    // the integrated clock-gate cells, dont_use ones excluded
  std::vector<Dff_cell> latches;      // the transparent data-latch cells, dont_use ones excluded
  std::vector<std::string> dont_use;  // every cell marked `dont_use : true`, in file order

  std::vector<Icg_candidate> restricted_icgs;

  std::vector<Icg_cell> take_icgs(bool include_dont_use = false) {
    if (include_dont_use) {
      std::ranges::move(restricted_icgs, std::back_inserter(icgs));
    }
    std::vector<Icg_cell> cells;
    cells.reserve(icgs.size());
    for (auto& gate : icgs) {
      cells.push_back(std::move(gate.cell));
    }
    return cells;
  }
};

// The time unit of a cell's tables: the nearest time_unit stated before the
// cell, in its library or an earlier one (several libraries are read in a
// row; one that states none keeps the last). Before the first, the Liberty
// default, 1ns.
class Time_unit {
public:
  double before_cell(const Liberty_cursor& at) {
    if (at.in_library) {
      read(at.library_so_far, library_seen_);
    } else {
      read(at.file_so_far, file_seen_);
    }
    return ps_;
  }
  void library_open(const Liberty_cursor& at) {
    read(at.file_so_far, file_seen_);
    library_seen_ = 0;
  }
  void library_close(const Liberty_cursor& at) { read(at.library_so_far, library_seen_); }
  void input_end(const Liberty_cursor& at) {
    if (at.in_library) {
      read(at.library_so_far, library_seen_);
    }
    read(at.file_so_far, file_seen_);
    file_seen_ = 0;
  }

private:
  void read(std::string_view text, size_t& seen) {
    constexpr std::string_view key{"time_unit"};
    for (size_t u = text.find(key, std::min(seen, text.size())); u != std::string_view::npos; u = text.find(key, u + 1)) {
      if (u > 0 && ident_char(text[u - 1])) {
        continue;
      }
      size_t c = u + key.size();
      while (c < text.size() && std::isspace(static_cast<unsigned char>(text[c]))) {
        ++c;
      }
      if (c >= text.size() || text[c] != ':') {
        continue;
      }
      ps_ = time_unit_ps_default(scalar_value(text, c + 1));
    }
    seen = text.size();
  }
  double ps_ = 1000.0;
  size_t file_seen_ = 0, library_seen_ = 0;
};

// Every part sees every event of ONE pass over the text.
template <class... Parts>
class Each : public Liberty_visitor {
public:
  std::tuple<Parts...> parts;
  Each() = default;
  explicit Each(Parts... each) : parts(std::move(each)...) {}
  template <class Part>
  Part& get() {
    return std::get<Part>(parts);
  }
  void cell(const Liberty_cursor& at, std::string_view args, const std::string& body) override {
    std::apply([&](auto&... part) { (part.cell(at, args, body), ...); }, parts);
  }
  void library_open(const Liberty_cursor& at, std::string_view args) override {
    std::apply([&](auto&... part) { (part.library_open(at, args), ...); }, parts);
  }
  void library_close(const Liberty_cursor& at) override {
    std::apply([&](auto&... part) { (part.library_close(at), ...); }, parts);
  }
  void input_end(const Liberty_cursor& at, bool unclosed_library) override {
    std::apply([&](auto&... part) { (part.input_end(at, unclosed_library), ...); }, parts);
  }
};

// The flops (the register pick) and the dont_use set (the one-time report)
// come from the same pass over the cells.
class Cell_scan_visitor : public Liberty_visitor {
public:
  Cell_scan out;
  void cell(const Liberty_cursor& at, std::string_view args, const std::string& body) override {
    const double unit_ps = units_.before_cell(at);
    const std::string name = unquote_trim(args);
    if (cell_is_dont_use(body)) {
      out.dont_use.push_back(name);
      if (auto gate = parse_icg_cell(name, body, at.libraries)) {
        out.restricted_icgs.push_back(std::move(*gate));
      }
      return;
    }
    if (auto dff = parse_cell(name, body, unit_ps)) {
      (dff->is_async() ? out.async : out.dffs).push_back(std::move(*dff));
    } else if (auto icg = parse_icg_cell(name, body, at.libraries)) {
      out.icgs.push_back(std::move(*icg));
    } else if (auto lat = parse_latch_cell(name, body)) {
      out.latches.push_back(std::move(*lat));
    }
  }
  void library_open(const Liberty_cursor& at, std::string_view /*args*/) override { units_.library_open(at); }
  void library_close(const Liberty_cursor& at) override { units_.library_close(at); }
  void input_end(const Liberty_cursor& at, bool /*unclosed_library*/) override { units_.input_end(at); }

private:
  Time_unit units_;
};

Cell_scan scan_cells_text(const std::string& contents) {
  Cell_scan_visitor scan;
  scan_liberty_text(contents, scan);
  return std::move(scan.out);
}

Cell_scan scan_cells(const std::string& lib_files) {
  return memo_files<Cell_scan>("cells", lib_files, [&] {
    Cell_scan_visitor scan;
    scan_liberty_files(lib_files, scan);
    return std::move(scan.out);
  });
}

}  // namespace

namespace {
std::optional<double> positive_number(const std::string& value) {
  double number = 0;
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
  return error == std::errc{} && end == value.data() + value.size() && std::isfinite(number) && number >= 0 ? std::optional<double>{number} : std::nullopt;
}
struct Electrical_units {
  double time = 1000, cap = 1000;
  std::optional<double> slew, fanout;
  // lu_table_template name -> body: variable_1/variable_2 say which axis is the load.
  std::map<std::string, std::string> templates;
};
// What ONE library states about its units, limits and table templates. body:
// the library's text without its cells.
Electrical_units library_units(const std::string& body) {
  const auto header = top_level_only(body);
  Electrical_units u;
  u.time = time_unit_ps_default(scalar_attr(header, "time_unit"));
  auto cap = header.find("capacitive_load_unit");
  if (cap != std::string::npos) {
    cap = header.find('(', cap);
    const auto comma = header.find(',', cap), end = header.find(')', comma);
    if (cap != std::string::npos && comma != std::string::npos && end != std::string::npos) {
      const auto value = positive_number(unquote_trim(header.substr(cap + 1, comma - cap - 1)));
      const auto unit = unquote_trim(header.substr(comma + 1, end - comma - 1));
      if (value) {
        u.cap = capacitance_unit_ff(*value, unit).value_or(u.cap);
      }
    }
  }
  u.slew = positive_number(scalar_attr(header, "default_max_transition"));
  if (u.slew) {
    *u.slew *= u.time;
  }
  u.fanout = positive_number(scalar_attr(header, "default_max_fanout"));
  std::string args;
  for (auto t = find_group(body, "lu_table_template", 0, args); t != std::string::npos; t = find_group(body, "lu_table_template", t + 1, args)) {
    if (const auto end = match_brace(body, t); end != std::string::npos) {
      u.templates.emplace(unquote_trim(args), body.substr(t + 1, end - t - 1));
    }
  }
  return u;
}
// The units of the library a cell is in. A cell outside every library group
// takes those of the last library read, and the Liberty defaults before the
// first.
class Library_units {
public:
  const Electrical_units& of(const Liberty_cursor& at) {
    if (at.in_library && at.libraries != library_) {
      units_ = library_units(std::string(at.library_text));
      library_ = at.libraries;
    }
    return units_;
  }

private:
  Electrical_units units_;
  size_t library_ = 0;
};
void repair_timing(Comb_cell& cell, const std::string& body, const Electrical_units& units) {
  std::string args;
  for (const auto* key : {"cell_rise", "cell_fall"}) {
    for (auto open = find_group(body, key, 0, args); open != std::string::npos; open = find_group(body, key, open + 1, args)) {
      const auto end = match_brace(body, open);
      if (end == std::string::npos) {
        break;
      }
      const auto table = body.substr(open + 1, end - open - 1);
      const auto rows = table_values(table);
      if (rows.empty() || rows.front().empty()) {
        continue;
      }
      cell.intrinsic_ps = std::max(cell.intrinsic_ps, std::max(0.0, rows.front().front() * units.time));
      // The load axis comes from the template (some libraries put it in variable_1).
      // An undeclared template keeps the common variable_2 = load layout.
      std::string load_axis = "index_2";
      if (const auto tmpl = units.templates.find(unquote_trim(args)); tmpl != units.templates.end()) {
        const auto own = top_level_only(tmpl->second);
        if (scalar_attr(own, "variable_1") == "total_output_net_capacitance") {
          load_axis = "index_1";
        } else if (scalar_attr(own, "variable_2") != "total_output_net_capacitance") {
          continue;  // no load axis: no drive-resistance estimate
        }
      }
      const auto index = table.find(load_axis);
      if (index == std::string::npos) {
        continue;
      }
      const auto loads = table_values("values" + table.substr(index + 7));
      // Delay along the load axis at the first entry of the other axis: row 0
      // for a variable_2 load (or a 1-D table), column 0 for a 2-D variable_1 load.
      std::vector<double> values;
      if (load_axis == "index_2" || rows.size() == 1) {
        values = rows.front();
      } else {
        for (const auto& row : rows) {
          values.push_back(row.front());
        }
      }
      if (loads.empty() || loads.front().size() != values.size() || values.size() < 2) {
        continue;
      }
      const auto dc = (loads.front().back() - loads.front().front()) * units.cap;
      if (dc > 0) {
        cell.resistance_ohm = std::max(cell.resistance_ohm, (values.back() - values.front()) * units.time / dc * 1000);
      }
    }
  }
}
}  // namespace

namespace {
std::optional<int> integer(const std::string& value) {
  int number = 0;
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
  if (error != std::errc{} || end != value.data() + value.size() || number < 0 || number > 1000000) {
    return std::nullopt;
  }
  return number;
}
bool shallow(const std::string& body, size_t position) {
  int depth = 0;
  bool quote = false, escape = false;
  for (size_t i = 0; i < position; ++i) {
    const auto c = body[i];
    if (escape) {
      escape = false;
      continue;
    }
    if (quote && c == '\\') {
      escape = true;
      continue;
    }
    if (c == '"') {
      quote = !quote;
      continue;
    }
    if (!quote) {
      depth += (c == '{') - (c == '}');
    }
  }
  return depth == 0;
}
// `type()` groups at one scope (library or cell; Liberty allows both). Only
// malformed braces are fatal here: a group with absent or contradictory
// bit_from/bit_to/bit_width is kept with its error, which only refuses the
// library when an accepted RAM bus actually names that type.
struct Bus_type {
  int hi = 0, lo = 0;
  std::string error;
};
std::map<std::string, Bus_type> bus_types(const std::string& scope) {
  std::map<std::string, Bus_type> types;
  std::string targs;
  for (size_t at = find_group(scope, "type", 0, targs); at != std::string::npos; at = find_group(scope, "type", at + 1, targs)) {
    if (!shallow(scope, at)) {
      continue;
    }
    const auto close = match_brace(scope, at);
    if (close == std::string::npos) {
      throw std::runtime_error("unclosed Liberty bus type");
    }
    const auto type = top_level_only(scope.substr(at + 1, close - at - 1));
    const auto hi = integer(scalar_attr(type, "bit_from")), lo = integer(scalar_attr(type, "bit_to"));
    const auto width = integer(scalar_attr(type, "bit_width"));
    Bus_type entry;
    if (!hi || !lo || !width) {
      entry.error = "invalid Liberty bus type integer: " + targs;
    } else if (std::abs(*hi - *lo) + 1 != *width) {
      entry.error = "inconsistent Liberty bus width: " + targs;
    } else {
      entry.hi = *hi;
      entry.lo = *lo;
    }
    types.emplace(unquote_trim(targs), std::move(entry));
  }
  return types;
}

// wanted == nullptr is the RAM inventory: every cell with a memory() group.
// Otherwise the interface of exactly the NAMED cells that have no memory()
// group (standard cells a design instantiates by name): pins and buses, their
// directions, and which outputs are state boundaries. No behavior is lowered.
// Only the wanted cells are stored and parsed; the rest of the library goes by.
class Interface_visitor : public Liberty_visitor {
public:
  explicit Interface_visitor(const std::set<std::string>* wanted = nullptr) : wanted_(wanted) {}
  std::vector<Memory_cell> cells;
  std::vector<Memory_skip> skips;

  bool wants(std::string_view args) override { return wanted_ == nullptr || wanted_->contains(unquote_trim(args)); }
  void input_end(const Liberty_cursor& /*at*/, bool unclosed_library) override {
    if (unclosed_library) {
      throw std::runtime_error("unclosed Liberty library");
    }
  }
  void cell(const Liberty_cursor& at, std::string_view args, const std::string& cell) override {
    if (!at.in_library) {
      return;  // an interface is read from a library group only
    }
    if (at.libraries != types_library_) {
      types_ = bus_types(std::string(at.library_text));
      types_library_ = at.libraries;
    }
    const auto* wanted = wanted_;
    auto* skipped = &skips;
    const auto& types = types_;
    const auto name = unquote_trim(args);
    if (wanted != nullptr && !wanted->contains(name)) {
      return;  // only the named cells are parsed
    }
    std::string group;
    auto memory = find_group(cell, "memory", 0, group);
    if (wanted != nullptr) {
      if (memory != std::string::npos) {
        if (skipped != nullptr) {
          skipped->push_back(Memory_skip{name, "a Liberty RAM is declared by the memory inventory"});
        }
        return;
      }
      memory = 0;  // no memory() group: the logic-cell branch below
    }
    if (memory != std::string::npos) {
      const auto mend = wanted != nullptr ? std::string::npos : match_brace(cell, memory);
      if (mend == std::string::npos && wanted == nullptr) {
        throw std::runtime_error("unclosed Liberty memory");
      }
      // A memory cell this inventory cannot represent (a ROM, an inout pin,
      // an untyped bus, ...) is skipped, not fatal: the selected library is
      // scanned on every slang read, and a design that never instantiates the
      // cell must not fail for it. Instantiating a skipped cell stays an
      // unknown-module error. Contradictions inside an accepted RAM still throw.
      Memory_cell result;
      const auto reason = [&]() -> std::string {
        result.name = name;
        result.area = parse_area(cell);
        if (wanted == nullptr) {
          const auto info = top_level_only(cell.substr(memory + 1, mend - memory - 1));
          const auto kind = scalar_attr(info, "type");
          if (kind != "ram") {
            return "unsupported Liberty memory type '" + kind + "'";
          }
          const auto address_bits = integer(scalar_attr(info, "address_width"));
          const auto word_bits = integer(scalar_attr(info, "word_width"));
          if (!address_bits || !word_bits) {
            return "invalid Liberty memory address_width/word_width";
          }
          if (*address_bits == 0 || *word_bits == 0) {
            return "empty Liberty RAM";
          }
          result.address_bits = *address_bits;
          result.word_bits = *word_bits;
        }
        // A latch Q has combinational D->Q timing arcs, and an asynchronous
        // flop Q also has clear/preset arcs. Those tables do not make either
        // output combinational for graph scheduling. Recognize direct state
        // functions per output; another output of the cell may bypass state.
        std::set<std::string> state_variables;
        if (wanted != nullptr) {
          for (const auto* kind : {"ff", "latch", "ff_bank", "latch_bank"}) {
            std::string state_args;
            for (auto state_open = find_group(cell, kind, 0, state_args); state_open != std::string::npos;
                 state_open = find_group(cell, kind, state_open + 1, state_args)) {
              if (!shallow(cell, state_open)) {
                continue;
              }
              std::istringstream arguments(state_args);
              std::string variable;
              for (int i = 0; i < 2 && std::getline(arguments, variable, ','); ++i) {
                variable = unquote_trim(variable);
                if (is_bare_ident(variable)) {
                  state_variables.insert(std::move(variable));
                }
              }
            }
          }
        }
        std::vector<std::string> address_names;
        const auto local = bus_types(cell);
        // Declaration order across scalar pins, buses and bundle members (each member is a scalar port).
        const auto ports = cell_ports(cell);
        if (!ports.closed) {
          throw std::runtime_error("unclosed Liberty memory pin");
        }
        if (!ports.error.empty()) {
          return ports.error;
        }
        for (const auto& declared : ports.ports) {
          const auto pin_body = declared.body();
          const auto header = declared.attrs();
          Memory_pin port;
          port.name = declared.name;
          port.direction = scalar_attr(header, "direction");
          port.bus = declared.bus;
          port.clock_input = scalar_attr(header, "clock") == "true";
          for (const auto* operation : {"memory_read", "memory_write"}) {
            std::string memory_args;
            for (auto m = find_group(pin_body, operation, 0, memory_args); m != std::string::npos; m = find_group(pin_body, operation, m + 1, memory_args)) {
              const auto memory_end = match_brace(pin_body, m);
              if (memory_end == std::string::npos) {
                throw std::runtime_error("unclosed Liberty memory port: " + name);
              }
              const auto address = scalar_attr(top_level_only(pin_body.substr(m + 1, memory_end - m - 1)), "address");
              if (!address.empty()) {
                address_names.push_back(address);
                (std::string_view(operation) == "memory_read" ? port.read_address : port.write_address) = address;
              }
              port.address_data_input |= port.direction == "input" && std::string_view(operation) == "memory_write";
            }
          }
          if (port.direction == "internal") {
            continue;  // an internal node, not part of the cell's port list
          }
          if (port.direction != "input" && port.direction != "output") {
            return "unsupported Liberty memory pin direction '" + port.direction + "' on " + port.name;
          }
          if (port.direction == "output") {
            bool saw_edge = false, only_edges = true;
            std::string timing_args;
            for (auto t = find_group(pin_body, "timing", 0, timing_args); t != std::string::npos; t = find_group(pin_body, "timing", t + 1, timing_args)) {
              const auto timing_end = match_brace(pin_body, t);
              if (timing_end == std::string::npos) {
                throw std::runtime_error("unclosed Liberty memory timing: " + name);
              }
              const auto timing = top_level_only(pin_body.substr(t + 1, timing_end - t - 1));
              const auto type = scalar_attr(timing, "timing_type");
              const bool edge = (type == "rising_edge" || type == "falling_edge") && !scalar_attr(timing, "related_pin").empty();
              saw_edge |= edge;
              only_edges &= edge;
            }
            std::string state;
            bool inverted = false;
            const bool state_output = !state_variables.empty() && scalar_attr(header, "three_state").empty()
                                      && parse_next_state(scalar_attr(header, "function"), state, inverted) && state_variables.contains(state);
            port.clocked = state_output || (saw_edge && only_edges);
          }
          if (port.bus) {
            // The innermost scope wins: a cell-level type shadows the library's.
            const auto type_name = scalar_attr(header, "bus_type");
            auto type = local.find(type_name);
            if (type == local.end()) {
              type = types.find(type_name);
              if (type == types.end()) {
                return "missing Liberty bus type '" + type_name + "' on " + port.name;
              }
            }
            if (!type->second.error.empty()) {
              throw std::runtime_error(type->second.error + " (" + name + ":" + port.name + ")");
            }
            port.msb = type->second.hi;
            port.lsb = type->second.lo;
          }
          if (std::ranges::any_of(result.pins, [&](const auto& p) { return p.name == port.name; })) {
            throw std::runtime_error("duplicate Liberty memory pin: " + name + ":" + port.name);
          }
          result.pins.push_back(std::move(port));
        }
        if (result.pins.empty()) {
          return "Liberty RAM has no pins";
        }
        if (wanted != nullptr) {
          // Inputs first, then outputs: the port-id order pass.abc declares for a mapped cell of the
          // same name (declare_cell), so a standard cell the design instantiated and one the mapper
          // re-instantiates share one interface, whatever order the Liberty lists the pins in.
          std::stable_partition(result.pins.begin(), result.pins.end(), [](const auto& p) { return p.direction == "input"; });
        }
        // An address that names a bundle is every member of it.
        for (size_t i = 0, stated = address_names.size(); i < stated; ++i) {
          if (const auto bundle = ports.bundles.find(address_names[i]); bundle != ports.bundles.end()) {
            address_names.insert(address_names.end(), bundle->second.begin(), bundle->second.end());
          }
        }
        for (auto& p : result.pins) {
          p.address_data_input
              = p.direction == "input" && !p.clock_input && (p.address_data_input || std::ranges::find(address_names, p.name) != address_names.end());
        }
        return {};
      }();
      if (!reason.empty()) {
        if (skipped != nullptr) {
          skipped->push_back(Memory_skip{name, reason});
        }
      } else if (const auto duplicate = std::ranges::find_if(cells, [&](const auto& c) { return c.name == name; }); duplicate == cells.end()) {
        cells.push_back(std::move(result));
      } else if (duplicate->pins != result.pins || duplicate->word_bits != result.word_bits || duplicate->address_bits != result.address_bits) {
        throw std::runtime_error("conflicting Liberty memory interfaces: " + name);
      }
    }
  }

private:
  const std::set<std::string>* wanted_;
  std::map<std::string, Bus_type> types_;
  size_t types_library_ = 0;
};
}  // namespace

namespace {
// Drive estimates of every instantiable output, RAM bus bits included. The RAM
// interfaces come from the same pass (a bus output is a RAM's).
class Drive_visitor : public Liberty_visitor {
public:
  Interface_visitor rams;
  std::vector<Output_drive> result;

  void library_open(const Liberty_cursor& at, std::string_view args) override { rams.library_open(at, args); }
  void library_close(const Liberty_cursor& at) override {
    rams.library_close(at);
    units_.of(at);
  }
  void input_end(const Liberty_cursor& at, bool unclosed_library) override { rams.input_end(at, unclosed_library); }
  void cell(const Liberty_cursor& at, std::string_view args, const std::string& body) override {
    rams.cell(at, args, body);
    const auto& memories = rams.cells;
    const auto name = unquote_trim(args);
    const auto& unit = units_.of(at);
    std::vector<const Memory_pin*> memory_outputs;
    for (const auto& memory : memories) {
      if (memory.name == name) {
        for (const auto& port : memory.pins) {
          if (port.direction == "output") {
            memory_outputs.push_back(&port);
          }
        }
      }
    }
    const auto ports = cell_ports(body);
    for (const bool bus : {false, true}) {  // the scalar outputs (bundle members included), then the RAM bus bits
      for (const auto& declared : ports.ports) {
        if (declared.bus != bus) {
          continue;
        }
        const auto attrs = declared.attrs();
        const auto& output = declared.name;
        if (scalar_attr(attrs, "direction") != "output" || !scalar_attr(attrs, "three_state").empty() || !is_bare_ident(output)) {
          continue;
        }
        const auto pin_body = declared.body();
        const auto port = std::ranges::find_if(memory_outputs, [&](const auto* p) { return p->name == output; });
        if (bus && (port == memory_outputs.end() || !(*port)->bus)) {
          continue;
        }
        Output_drive drive;
        std::string state_args;
        for (const auto* state_kind : {"ff", "ff_bank", "latch", "latch_bank", "statetable"}) {
          drive.sequential |= find_group(body, state_kind, 0, state_args) != std::string::npos;
        }
        drive.sequential |= port != memory_outputs.end();
        drive.name = name;
        drive.output = output;
        drive.max_capacitance_ff = positive_number(scalar_attr(attrs, "max_capacitance"));
        if (drive.max_capacitance_ff) {
          *drive.max_capacitance_ff *= unit.cap;
        }
        drive.max_transition_ps = unit.slew;
        if (const auto slew = positive_number(scalar_attr(attrs, "max_transition"))) {
          drive.max_transition_ps = *slew * unit.time;
        }
        drive.max_fanout = unit.fanout;
        if (const auto fanout = positive_number(scalar_attr(attrs, "max_fanout"))) {
          drive.max_fanout = fanout;
        }
        Comb_cell estimate;
        repair_timing(estimate, pin_body, unit);
        drive.intrinsic_ps = estimate.intrinsic_ps;
        drive.resistance_ohm = estimate.resistance_ohm;
        if (bus) {
          for (int bit = std::min((*port)->msb, (*port)->lsb); bit <= std::max((*port)->msb, (*port)->lsb); ++bit) {
            drive.output = output + "[" + std::to_string(bit) + "]";
            result.push_back(drive);
          }
        } else {
          result.push_back(std::move(drive));
        }
      }
    }
  }

private:
  Library_units units_;
};
}  // namespace

std::vector<Output_drive> scan_output_drives_text(const std::string& contents) {
  Drive_visitor scan;
  scan_liberty_text(contents, scan);
  return std::move(scan.result);
}
std::vector<Output_drive> scan_output_drives(const std::string& lib_files) {
  Drive_visitor scan;
  scan_liberty_files(lib_files, scan);
  return std::move(scan.result);
}

namespace {
// Many libraries distinguish clock drivers only by cell_footprint or the cell family.
// Use that convention only after checking the single-input identity function.
bool clock_buffer_family(std::string_view name) {
  std::string family;
  for (const unsigned char ch : name) {
    if (ch != '_' && ch != '-') {
      family.push_back(static_cast<char>(std::toupper(ch)));
    }
  }
  return std::ranges::any_of(std::array{"CLOCKBUF", "CLKBUF", "CKBUF", "BUFCLOCK", "BUFCLK", "BUFCK"},
                             [&](const auto token) { return family.contains(token); });
}

class Comb_visitor : public Liberty_visitor {
public:
  std::vector<Comb_cell> cells;
  unsigned max_inputs = 6;
  std::vector<Comb_cell>* clock_only = nullptr;

  void library_close(const Liberty_cursor& at) override { units_.of(at); }
  void cell(const Liberty_cursor& at, std::string_view args, const std::string& body) override {
    std::string ignored;
    const bool restricted = cell_is_dont_use(body);
    if ((restricted && !clock_only) || find_group(body, "ff", 0, ignored) != std::string::npos || find_group(body, "latch", 0, ignored) != std::string::npos
        || find_group(body, "ff_bank", 0, ignored) != std::string::npos || find_group(body, "latch_bank", 0, ignored) != std::string::npos
        || find_group(body, "statetable", 0, ignored) != std::string::npos) {
      return;
    }
    const auto own = top_level_only(body);
    if (!scalar_attr(own, "clock_gating_integrated_cell").empty()) {
      return;
    }
    const auto& unit = units_.of(at);
    Comb_cell cell;
    cell.max_transition_ps = unit.slew;
    cell.max_fanout = unit.fanout;
    cell.name = unquote_trim(args);
    cell.area = area_from_attrs(own);
    cell.footprint = scalar_attr(own, "cell_footprint");
    bool clock = scalar_attr(own, "is_clock_cell") == "true";
    cell.physical_barrier
        = scalar_attr(own, "is_isolation_cell") == "true" || scalar_attr(own, "is_level_shifter") == "true" || scalar_attr(own, "always_on") == "true";
    bool legal = cell.area > 0;
    const auto ports = cell_ports(body);
    legal = legal && ports.closed && ports.error.empty() && !ports.any_bus();  // scalar ports only
    for (const auto& port : ports.ports) {
      if (!legal) {
        break;
      }
      const auto attrs = port.attrs();
      clock |= scalar_attr(attrs, "clock") == "true";
      const auto direction = scalar_attr(attrs, "direction");
      auto name = port.name;
      if (!is_bare_ident(name)) {
        legal = false;
        break;
      }
      if (direction == "input") {
        if (std::find(cell.inputs.begin(), cell.inputs.end(), name) != cell.inputs.end() || name == cell.output) {
          legal = false;
          break;
        }
        auto cap = positive_number(scalar_attr(attrs, "capacitance"));
        for (const auto* key : {"rise_capacitance", "fall_capacitance"}) {
          if (const auto value = positive_number(scalar_attr(attrs, key)); value) {
            cap = std::max(cap.value_or(0), *value);
          }
        }
        cell.input_capacitance_ff.push_back(cap.value_or(0) * unit.cap);
        cell.inputs.push_back(std::move(name));
      } else if (direction == "output" && cell.output.empty() && scalar_attr(attrs, "three_state").empty()) {
        if (std::find(cell.inputs.begin(), cell.inputs.end(), name) != cell.inputs.end()) {
          legal = false;
          break;
        }
        cell.output = std::move(name);
        cell.function = ports.at_port(scalar_attr(attrs, "function"), port);
        cell.max_capacitance_ff = positive_number(scalar_attr(attrs, "max_capacitance"));
        if (cell.max_capacitance_ff) {
          *cell.max_capacitance_ff *= unit.cap;
        }
        if (const auto slew = positive_number(scalar_attr(attrs, "max_transition")); slew) {
          cell.max_transition_ps = *slew * unit.time;
        }
        if (const auto fanout = positive_number(scalar_attr(attrs, "max_fanout")); fanout) {
          cell.max_fanout = fanout;
        }
        repair_timing(cell, port.body(), unit);
      } else {
        legal = false;
        break;
      }
    }
    if (legal && !cell.inputs.empty() && cell.inputs.size() <= max_inputs && !cell.output.empty() && !cell.function.empty()) {
      cell.clock_buffer = cell.inputs.size() == 1 && (clock || clock_buffer_family(cell.footprint) || clock_buffer_family(cell.name))
                          && cell_truth(cell) == 0xaaaaaaaaaaaaaaaaULL;
      if (!restricted) {
        cells.push_back(std::move(cell));
      } else if (cell.inputs.size() == 1) {
        clock_only->push_back(std::move(cell));
      }
    }
  }

private:
  Library_units units_;
};
}  // namespace

std::vector<Comb_cell> scan_comb_cells_text(const std::string& contents, unsigned max_inputs) {
  // The pin limit is a filter on completed cells. The mapper and the
  // technology proxy can take different subsets of the same inventory.
  auto cells = memo_text<std::vector<Comb_cell>>("comb", contents, [&] {
    Comb_visitor scan;
    scan.max_inputs = std::numeric_limits<unsigned>::max();
    scan_liberty_text(contents, scan);
    return std::move(scan.cells);
  });
  std::erase_if(cells, [&](const auto& cell) { return cell.inputs.size() > max_inputs; });
  return cells;
}

std::vector<Comb_cell> scan_comb_cells(const std::string& lib_files) {
  Comb_visitor scan;
  scan_liberty_files(lib_files, scan);
  return std::move(scan.cells);
}

std::vector<Comb_cell> scan_clock_only_cells(const std::string& lib_files) {
  Comb_visitor scan;
  std::vector<Comb_cell> restricted;
  scan.clock_only = &restricted;
  scan_liberty_files(lib_files, scan);
  return restricted;
}

std::vector<Comb_cell> scan_buffer_cells(const std::string& lib_files) {
  return memo_files<std::vector<Comb_cell>>("buffers", lib_files, [&] {
    Comb_visitor scan;
    scan.max_inputs = 1;
    scan_liberty_files(lib_files, scan);
    std::erase_if(scan.cells, [](const auto& cell) { return cell.physical_barrier || cell_truth(cell) != 0xaaaaaaaaaaaaaaaaULL; });
    return std::move(scan.cells);
  });
}

namespace {
class Function_visitor : public Liberty_visitor {
public:
  std::vector<Function_cell> cells;
  Library_units units;
  void library_close(const Liberty_cursor& at) override { units.of(at); }
  bool complete = false;

  void input_end(const Liberty_cursor& at, bool unclosed) override { complete = at.libraries > 0 && !unclosed; }

  void cell(const Liberty_cursor& at, std::string_view args, const std::string& body) override {
    std::string ignored;
    const auto own = top_level_only(body);
    if (cell_is_dont_use(body) || !scalar_attr(own, "clock_gating_integrated_cell").empty()) {
      return;
    }
    for (const auto* state_kind : {"ff", "ff_bank", "latch", "latch_bank", "statetable"}) {
      if (find_group(body, state_kind, 0, ignored) != std::string::npos) {
        return;
      }
    }
    const auto ports = cell_ports(body);
    if (!ports.closed || !ports.error.empty() || ports.any_bus()) {
      return;
    }
    Function_cell cell;
    cell.name = unquote_trim(args);
    cell.area = area_from_attrs(own);
    cell.physical_barrier
        = scalar_attr(own, "is_isolation_cell") == "true" || scalar_attr(own, "is_level_shifter") == "true" || scalar_attr(own, "always_on") == "true";
    const auto known = [&](const std::string& name) {
      return std::find(cell.inputs.begin(), cell.inputs.end(), name) != cell.inputs.end()
             || std::ranges::any_of(cell.outputs, [&](const auto& out) { return out.first == name; });
    };
    for (const auto& port : ports.ports) {
      const auto attrs = port.attrs();
      const auto direction = scalar_attr(attrs, "direction");
      if (!is_bare_ident(port.name) || known(port.name)) {
        return;
      }
      if (direction == "input") {
        cell.inputs.push_back(port.name);
      } else if (direction == "output" && scalar_attr(attrs, "three_state").empty()) {
        auto function = ports.at_port(scalar_attr(attrs, "function"), port);
        if (function.empty()) {
          return;
        }
        cell.outputs.emplace_back(port.name, std::move(function));
        const auto limit = positive_number(scalar_attr(attrs, "max_fanout"));
        cell.max_fanout.push_back(limit ? limit : units.of(at).fanout);
      } else {
        return;
      }
    }
    if (!cell.inputs.empty() && !cell.outputs.empty()) {
      cells.push_back(std::move(cell));
    }
  }
};
}  // namespace

std::vector<Function_cell> scan_function_cells_text(const std::string& contents) {
  return memo_text<std::vector<Function_cell>>("function", contents, [&] {
    Function_visitor scan;
    scan_liberty_text(contents, scan);
    return std::move(scan.cells);
  });
}

std::optional<std::vector<Function_cell>> scan_function_cells(const std::string& path) {
  Function_visitor scan;
  size_t libraries = 0;
  auto input = Liberty_input::open(path);
  if (!input || !scan_liberty(*input, scan, libraries) || !scan.complete) {
    return std::nullopt;
  }
  return std::move(scan.cells);
}

namespace {
class Constant_visitor : public Liberty_visitor {
public:
  explicit Constant_visitor(std::set<std::string> physical_ties = {}) : physical_ties_(std::move(physical_ties)) {}
  std::vector<Constant_cell> result;

  void cell(const Liberty_cursor& /*at*/, std::string_view args, const std::string& body) override {
    const auto& physical_ties = physical_ties_;
    std::string ignored;
    if ((cell_is_dont_use(body) && !physical_ties.contains(unquote_trim(args))) || find_group(body, "ff", 0, ignored) != std::string::npos
        || find_group(body, "latch", 0, ignored) != std::string::npos || find_group(body, "ff_bank", 0, ignored) != std::string::npos
        || find_group(body, "latch_bank", 0, ignored) != std::string::npos || find_group(body, "statetable", 0, ignored) != std::string::npos
        || find_group(body, "memory", 0, ignored) != std::string::npos) {
      return;
    }
    Constant_cell cell{unquote_trim(args), {}};
    const auto ports = cell_ports(body);
    bool valid = ports.closed && ports.error.empty() && !ports.any_bus();
    for (const auto& port : ports.ports) {
      if (!valid) {
        break;
      }
      const auto own = port.attrs();  // a bundle member reads the bundle's direction and function
      const auto direction = scalar_attr(own, "direction");
      const auto function = scalar_attr(own, "function");
      if (direction != "output" || (function != "0" && function != "1") || !scalar_attr(own, "three_state").empty()) {
        valid = false;
        break;
      }
      cell.outputs.emplace_back(port.name, function == "1");
    }
    if (valid && !cell.outputs.empty()) {
      result.push_back(std::move(cell));
    }
  }

private:
  std::set<std::string> physical_ties_;
};
}  // namespace

std::vector<Constant_cell> scan_constant_cells(const std::string& lib_files) {
  Constant_visitor scan;
  scan_liberty_files(lib_files, scan);
  return std::move(scan.result);
}

Cell_library::Cell_library(const std::string& lib_files, const std::set<std::string>& physical_ties) : contents(read_files(lib_files, &file_reads)) {
  // ONE pass over the owned snapshot fills every inventory.
  Each<Cell_scan_visitor, Comb_visitor, Constant_visitor, Drive_visitor> scan{Cell_scan_visitor{}, Comb_visitor{}, Constant_visitor{physical_ties},
                                                                              Drive_visitor{}};
  scan.get<Comb_visitor>().clock_only = &clock_only;
  scan_liberty_text(contents, scan);
  auto& state = scan.get<Cell_scan_visitor>().out;
  dont_use = std::move(state.dont_use);
  dffs = std::move(state.dffs);
  async_dffs = std::move(state.async);
  latches = std::move(state.latches);
  icgs = state.take_icgs(true);
  combinational = std::move(scan.get<Comb_visitor>().cells);
  constants = std::move(scan.get<Constant_visitor>().result);
  memories = std::move(scan.get<Drive_visitor>().rams.cells);
  drives = std::move(scan.get<Drive_visitor>().result);
}

namespace {
class Flop_area_visitor : public Liberty_visitor {
public:
  std::optional<double> smallest;
  void cell(const Liberty_cursor& /*at*/, std::string_view /*args*/, const std::string& body) override {
    std::string ff;
    const double area = parse_area(body);
    if (!cell_is_dont_use(body) && find_group(body, "ff", 0, ff) != std::string::npos && area > 0 && area < std::numeric_limits<double>::infinity()
        && (!smallest || area < *smallest)) {
      smallest = area;
    }
  }
};

class Sequential_visitor : public Liberty_visitor {
public:
  std::set<std::string> names;
  void cell(const Liberty_cursor& /*at*/, std::string_view args, const std::string& body) override {
    std::string ignored;
    bool state = false;
    for (const auto* group : {"ff", "latch", "ff_bank", "latch_bank"}) {
      state = state || find_group(body, group, 0, ignored) != std::string::npos;
    }
    if (state && body.find("clock_gating_integrated_cell") == std::string::npos) {
      std::string name{args};
      std::erase_if(name, [](unsigned char c) { return c == '"' || std::isspace(c); });
      names.insert(std::move(name));
    }
  }
};
}  // namespace

std::optional<double> smallest_flop_area(const std::string& lib_files) {
  Flop_area_visitor scan;
  scan_liberty_files(lib_files, scan);
  return scan.smallest;
}

std::set<std::string> sequential_cell_names_text(const std::string& contents) {
  Sequential_visitor scan;
  scan_liberty_text(contents, scan);
  return std::move(scan.names);
}

std::set<std::string> sequential_cell_names(const std::string& lib_files) {
  Sequential_visitor scan;
  scan_liberty_files(lib_files, scan);
  return std::move(scan.names);
}

std::set<std::string> single_bit_flop_names(const std::string& lib_files) {
  struct Flop_names : Liberty_visitor {
    std::set<std::string> names;
    void cell(const Liberty_cursor&, std::string_view args, const std::string& body) override {
      std::string ignored;
      if (find_group(body, "ff", 0, ignored) == body.npos || body.find("clock_gating_integrated_cell") != body.npos) {
        return;
      }
      int bits = 0;
      bool other_state = false;
      each_own_group(body, [&](auto kind, auto, auto, auto) {
        bits += kind == "ff";
        other_state |= kind == "ff_bank" || kind == "latch_bank" || kind == "latch";
      });
      if (bits == 1 && !other_state) {
        names.insert(unquote_trim(args));
      }
    }
  } scan;
  scan_liberty_files(lib_files, scan);
  return std::move(scan.names);
}

std::vector<Dff_cell> scan_dff_cells(const std::string& lib_files) { return scan_cells(lib_files).dffs; }

std::vector<Dff_cell> scan_async_dff_cells(const std::string& lib_files) { return scan_cells(lib_files).async; }

std::vector<std::string> scan_dont_use_cells(const std::string& lib_files) { return scan_cells(lib_files).dont_use; }

std::vector<Icg_cell> scan_icg_cells(const std::string& lib_files, bool include_dont_use) { return scan_cells(lib_files).take_icgs(include_dont_use); }
std::vector<Icg_cell> scan_icg_cells_text(const std::string& contents) { return scan_cells_text(contents).take_icgs(); }

std::vector<Dff_cell> scan_latch_cells(const std::string& lib_files) { return scan_cells(lib_files).latches; }

namespace {
// The register, reset, clock-gate and latch picks out of one scan.
Dff_selection select_cells(Cell_scan scan, std::string_view prefer) {
  Dff_selection sel;
  sel.dont_use = std::move(scan.dont_use);
  std::ranges::stable_sort(scan.icgs, icg_rank_less, &Icg_candidate::cell);
  const Icg_candidate* prev = nullptr;
  bool compared = false;
  for (const auto& gate : scan.icgs) {
    if (prev && !icg_same_shape(gate.cell, prev->cell)) {
      continue;
    }
    if (prev && gate.cell.area <= prev->cell.area) {
      if (!compared) {
        break;  // Preserve the area-only ladder's stop at a tie.
      }
      continue;  // The previous rung already considered these alternatives.
    }
    if (compared && prev->library == gate.library
        && ((prev->drive && gate.drive && gate.drive <= prev->drive) || gate.max_cap < prev->max_cap || gate.max_fanout < prev->max_fanout)) {
      continue;
    }
    const auto* pick = icg_pick(scan.icgs, gate, prev == nullptr);
    compared = pick != nullptr;
    prev = pick ? pick : &gate;
    sel.icg_ladder.push_back(prev->cell);
    if (sel.icg_ladder.size() == 5) {
      break;
    }
  }
  for (int v = 0; v < 2; ++v) {
    std::vector<Dff_cell> cand;
    for (const auto& c : scan.async) {
      if (!c.reset_pin(v != 0).empty()) {
        cand.push_back(c);
      }
    }
    auto best = std::min_element(cand.begin(), cand.end(), async_rank_less);
    if (best == cand.end()) {
      continue;
    }
    for (const auto& c : cand) {
      if (same_shape(c, *best)) {
        sel.areset_ladder[v].push_back(c);
      }
    }
    std::stable_sort(sel.areset_ladder[v].begin(), sel.areset_ladder[v].end(), async_rank_less);
  }
  // Data latches: per enable polarity, a plain pick (no reset pin) and one per
  // reset value, each with its same-shaped drive ladder.
  for (int low = 0; low < 2; ++low) {
    for (int kind = 0; kind < 3; ++kind) {
      std::vector<Dff_cell> cand;
      for (const auto& c : scan.latches) {
        if (c.en_low != (low != 0)) {
          continue;
        }
        if (kind == 0 ? c.is_async() : c.reset_pin(kind == 2).empty()) {
          continue;
        }
        cand.push_back(c);
      }
      auto best = std::min_element(cand.begin(), cand.end(), async_rank_less);
      if (best == cand.end()) {
        continue;
      }
      auto& ladder = sel.latch_ladder[low][kind];
      for (const auto& c : cand) {
        if (same_shape(c, *best)) {
          ladder.push_back(c);
        }
      }
      std::stable_sort(ladder.begin(), ladder.end(), async_rank_less);
    }
  }
  if (!prefer.empty()) {
    // Explicit request: take it as-is (the ladder is that one cell -- the user
    // named a drive strength, so no fanout-driven swap to a sibling). An
    // explicit async cell can implement a plain register with its controls
    // tied inactive.
    for (const auto* candidates : {&scan.dffs, &scan.async}) {
      for (const auto& c : *candidates) {
        if (c.name == prefer) {
          if (c.power_on >= 0) {
            sel.startup.push_back(c);
          }
          sel.base = c;
          sel.ladder.push_back(c);
          return sel;
        }
      }
    }
    return sel;
  }
  for (const auto& c : scan.dffs) {
    if (c.power_on >= 0) {
      sel.startup.push_back(c);
    }
  }
  std::stable_sort(sel.startup.begin(), sel.startup.end(), rank_less);
  // Keep startup-only variants out of ordinary drive substitutions.
  if (sel.startup.size() < scan.dffs.size()) {
    std::erase_if(scan.dffs, [](const auto& c) { return c.power_on >= 0; });
  }
  // Some libraries have only clear/preset flops. The region writer holds every unused control inactive for a plain register.
  const auto& cells = scan.dffs.empty() ? scan.async : scan.dffs;
  const auto rank = scan.dffs.empty() ? async_rank_less : rank_less;
  const auto best = std::min_element(cells.begin(), cells.end(), rank);
  if (best == cells.end()) {
    return sel;
  }
  sel.base = *best;
  for (const auto& c : cells) {
    if (same_shape(c, *best)) {
      sel.ladder.push_back(c);
    }
  }
  std::stable_sort(sel.ladder.begin(), sel.ladder.end(), rank);
  return sel;
}
}  // namespace

Dff_selection resolve_dff_cells(const std::string& lib_files, std::string_view prefer, const std::set<std::string>* physical_icgs) {
  auto scan = scan_cells(lib_files);
  if (physical_icgs) {
    const auto missing = [&](const auto& gate) { return !physical_icgs->contains(gate.cell.name); };
    std::erase_if(scan.icgs, missing);
    if (scan.icgs.empty()) {
      scan.icgs = std::move(scan.restricted_icgs);
      std::erase_if(scan.icgs, missing);
    }
  }
  return select_cells(std::move(scan), prefer);
}

std::vector<Dff_cell> selection_cells(const Dff_selection& sel) {
  std::vector<Dff_cell> out;
  auto add = [&](const Dff_cell& c) {
    if (std::none_of(out.begin(), out.end(), [&](const Dff_cell& o) { return o.name == c.name; })) {
      out.push_back(c);
    }
  };
  if (sel.base.has_value()) {
    add(*sel.base);
  }
  for (const auto& c : sel.ladder) {
    add(c);
  }
  for (const auto& c : sel.startup) {
    add(c);
  }
  for (const auto& l : sel.areset_ladder) {
    for (const auto& c : l) {
      add(c);
    }
  }
  for (const auto& pol : sel.latch_ladder) {
    for (const auto& l : pol) {
      for (const auto& c : l) {
        add(c);
      }
    }
  }
  return out;
}

std::optional<Dff_cell> find_dff_cell(const std::string& lib_files, std::string_view prefer) {
  auto base = resolve_dff_cells(lib_files, prefer).base;
  if (base && base->is_async()) {
    return std::nullopt;  // callers of this query use plain flops without control pins
  }
  return base;
}

std::vector<Dff_cell> find_dff_ladder(const std::string& lib_files, const Dff_cell& base) {
  std::vector<Dff_cell> ladder;
  for (auto& c : scan_dff_cells(lib_files)) {
    if (same_shape(c, base)) {
      ladder.push_back(std::move(c));
    }
  }
  std::stable_sort(ladder.begin(), ladder.end(), rank_less);
  return ladder;
}

std::string dff_descriptor(const Dff_cell& dff) {
  if (dff.latch) {
    return std::format("{}:{}:{}{}:{}:{}:latch:r0={}{}:r1={}{}", dff.name, dff.d_pin, dff.en_low ? "!" : "", dff.clk_pin, dff.q_pin, dff.q_inverted ? 1 : 0,
                       dff.reset0_pin, dff.reset0_low ? "/L" : "", dff.reset1_pin, dff.reset1_low ? "/L" : "");
  }
  auto key = std::format("{}:{}:{}:{}:{}", dff.name, dff.d_pin, dff.clk_pin, dff.q_pin, dff.q_inverted ? 1 : 0);
  if (dff.power_on >= 0) {
    key += std::format(":init={}", dff.power_on);
  }
  return key;
}

std::string dff_selection_descriptor(const Dff_selection& sel, std::string_view fallback) {
  std::string d = sel.base.has_value() ? dff_descriptor(*sel.base) : std::string{fallback};
  for (const auto& c : sel.startup) {
    d += "|startup=" + dff_descriptor(c);
  }
  for (int v = 0; v < 2; ++v) {
    if (sel.areset_ladder[v].empty()) {
      continue;
    }
    const auto& c = sel.areset_ladder[v].front();
    d += std::format("|areset{}={}:r0={}{}:r1={}{}:b{}", v, dff_descriptor(c), c.reset0_pin, c.reset0_low ? "/L" : "", c.reset1_pin, c.reset1_low ? "/L" : "",
                     c.both_value);
  }
  for (size_t i = 0; i < sel.icg_ladder.size(); ++i) {
    d += std::format("{}{}", i == 0 ? "|icg=" : ",", icg_descriptor(sel.icg_ladder[i]));
  }
  for (int low = 0; low < 2; ++low) {
    for (int kind = 0; kind < 3; ++kind) {
      const auto& l = sel.latch_ladder[low][kind];
      for (size_t i = 0; i < l.size(); ++i) {
        d += std::format("{}{}", i == 0 ? std::format("|latch{}{}=", low, kind) : std::string{","}, dff_descriptor(l[i]));
      }
    }
  }
  return d;
}

std::string icg_descriptor(const Icg_cell& icg) { return std::format("{}:{}:{}:{}:{}", icg.name, icg.clk_pin, icg.en_pin, icg.test_pin, icg.out_pin); }

std::shared_ptr<hhds::GraphIO> create_icg_io(hhds::GraphLibrary& outlib, const Icg_cell& icg) {
  if (auto existing = outlib.find_io(icg.name)) {
    return existing;
  }
  auto io = outlib.create_io(icg.name);
  auto in1 = [&](const std::string& pin, hhds::Port_id pid) {
    io->add_input(pin, pid);
    io->set_bits(pin, 1);
    io->set_unsign(pin, true);
  };
  in1(icg.clk_pin, 1);
  in1(icg.en_pin, 2);
  if (!icg.test_pin.empty()) {
    in1(icg.test_pin, 3);
  }
  io->add_output(icg.out_pin, 4);
  io->set_bits(icg.out_pin, 1);
  io->set_unsign(icg.out_pin, true);
  return io;
}

// The logical negation of a one-bit control: EQ(p, 0), a 0/1 result. Not(p) is the COMPLEMENT of the unbounded integer p (-1 or -2
// for a 0/1 p), nonzero for every value, so a width stamp on it does not make it a condition: a pin that reads its operand as
// one (a latch or flop enable, a reset) must never be driven by a Not, or the e-graph engine rightly proves it constant.
hhds::Pin_class logical_not(hhds::Graph& body, const hhds::Pin_class& p) {
  auto n = gu::create_typed_node(body, Ntype_op::EQ);
  gu::setup_sink_pid(n, 0).connect_driver(p);
  gu::setup_sink_pid(n, 0).connect_driver(gu::create_const(body, *Dlop::create_integer(0)));
  auto out = n.create_driver_pin(0);
  gu::set_bits(out, 1);
  gu::set_unsign(out);
  return out;
}

void emit_icg_model(hhds::GraphLibrary& outlib, const Icg_cell& icg) {
  if (outlib.find_io(icg.name)) {
    return;  // already modeled
  }
  auto io = create_icg_io(outlib, icg);
  auto body = io->create_graph();
  auto bit1 = [](hhds::Pin_class p) {
    gu::set_bits(p, 1);
    gu::set_unsign(p);
    return p;
  };
  auto clk = body->get_input_pin(icg.clk_pin);
  // The latched value: the enable, forced on by the (active-high) test pin.
  hhds::Pin_class d = body->get_input_pin(icg.en_pin);
  if (!icg.test_pin.empty()) {
    auto o = gu::create_typed_node(*body, Ntype_op::Or);
    d.connect_sink(gu::setup_sink_pid(o, 0));
    body->get_input_pin(icg.test_pin).connect_sink(gu::setup_sink_pid(o, 0));
    d = bit1(o.create_driver_pin(0));
  }
  // Transparent while CLK is low: an active-high enable driven by !CLK (the
  // polarity spelling every reader and match_icg_def agree on).
  const auto nclk = logical_not(*body, clk);
  auto L = gu::create_typed_node(*body, Ntype_op::Latch);
  auto Lq = bit1(L.create_driver_pin(0));
  L.attr(hhds::attrs::name).set("IQ");
  d.connect_sink(gu::setup_sink_by_name(L, "din"));
  bit1(nclk).connect_sink(gu::setup_sink_by_name(L, "enable"));
  auto g = gu::create_typed_node(*body, Ntype_op::And);
  clk.connect_sink(gu::setup_sink_pid(g, 0));
  Lq.connect_sink(gu::setup_sink_pid(g, 0));
  bit1(g.create_driver_pin(0)).connect_sink(body->get_output_pin(icg.out_pin));
  body->commit();
}

std::shared_ptr<hhds::GraphIO> create_comb_io(hhds::GraphLibrary& outlib, const std::string& name, std::span<const std::string> inputs,
                                              const std::string& output) {
  if (auto existing = outlib.find_io(name)) {
    return existing;
  }
  auto io = outlib.create_io(name);
  hhds::Port_id pid = 1;
  for (const auto& input : inputs) {
    io->add_input(input, pid++);
    io->set_bits(input, 1);
  }
  io->add_output(output, pid);
  io->set_bits(output, 1);
  return io;
}

std::shared_ptr<hhds::GraphIO> create_dff_io(hhds::GraphLibrary& outlib, const Dff_cell& dff) {
  if (auto existing = outlib.find_io(dff.name)) {
    return existing;
  }
  auto io = outlib.create_io(dff.name);
  auto in1 = [&](const std::string& pin, hhds::Port_id pid) {
    io->add_input(pin, pid);
    io->set_bits(pin, 1);
    io->set_unsign(pin, true);
  };
  in1(dff.d_pin, 1);
  in1(dff.clk_pin, 2);
  // The state output: every instance of this cell is then a loop break (hhds
  // stamps it from the declaration), also when the cell has no body. A mapped
  // netlist is full of body-less DFF instances; without the mark a hierarchy
  // that nests them looks combinational D -> Q to legalize/port_reach and a
  // counter's registered outputs close false loops.
  io->add_output(dff.q_pin, 3, /*loop_break=*/true);
  io->set_bits(dff.q_pin, 1);
  io->set_unsign(dff.q_pin, true);
  if (!dff.reset0_pin.empty()) {
    in1(dff.reset0_pin, 4);
  }
  if (!dff.reset1_pin.empty()) {
    in1(dff.reset1_pin, 5);
  }
  return io;
}

void emit_dff_model(hhds::GraphLibrary& outlib, const Dff_cell& dff) {
  if (outlib.find_io(dff.name)) {
    return;  // already modeled
  }
  auto io = create_dff_io(outlib, dff);
  auto body = io->create_graph();

  // A data latch: the same state-is-the-pin encoding as the flop below, with
  // the enable polarity spelled the way the readers spell it (an active-high
  // `enable`, through a Not for the active-low cell -- the ICG model and
  // latch_contract::control_root agree on that form) and the Latch's own
  // level-sensitive reset (priority over the enable, cgen's `if (rst) q <=
  // init; else if (en) q <= d;`).
  const Ntype_op state_op = dff.latch ? Ntype_op::Latch : Ntype_op::Flop;
  auto F = gu::create_typed_node(*body, state_op);
  auto Fq = F.create_driver_pin(0);
  gu::set_bits(Fq, 1);
  gu::set_unsign(Fq);
  if (!dff.latch) {
    body->get_input_pin(dff.clk_pin).connect_sink(gu::setup_sink_by_name(F, "clock_pin"));
  } else if (!dff.en_low) {
    body->get_input_pin(dff.clk_pin).connect_sink(gu::setup_sink_by_name(F, "enable"));
  } else {
    logical_not(*body, body->get_input_pin(dff.clk_pin)).connect_sink(gu::setup_sink_by_name(F, "enable"));
  }
  hhds::Pin_class din = body->get_input_pin(dff.d_pin);
  if (dff.q_inverted) {
    // A QN cell shows the complement of what it latched (QN = !IQN, IQN <- D) and pass.abc's read-back wires that QN pin as
    // the register's Q, feeding the D pin ~f. Two models are functionally identical from the first clock on -- Not(Flop(D))
    // (the Liberty's own wording) and Flop(Not(D)) -- but they differ in WHICH bit the model's state cell holds, and pass/lec
    // keys its cut correspondence on exactly that: the impl's `<reg>[<bit>]` / `<mem>._mem[i][<bit>]` model flop SHARES its
    // power-on symbol with the source register or memory entry (query.cpp bit-blast + memory-bank bridges), so the state must
    // BE the value the netlist observes at the pin. Use Flop(Not(D)) so resetless reads before the first write share the
    // observed power-on bit.
    auto N = gu::create_typed_node(*body, Ntype_op::Not);
    din.connect_sink(gu::setup_sink_by_name(N, "a"));
    din = N.create_driver_pin(0);
    gu::set_bits(din, 1);
    gu::set_unsign(din);
  }
  din.connect_sink(gu::setup_sink_by_name(F, "din"));
  if (dff.power_on >= 0) {
    gu::create_const(*body, *Dlop::create_integer(dff.power_on)).connect_sink(gu::setup_sink_by_name(F, "initial"));
  }
  if (dff.is_async()) {
    // The state is the q_pin value (see above), and reset0/reset1 are stated in
    // q_pin terms, so the reset loads the forced value straight into the state.
    auto one_bit = [](hhds::Pin_class p) {
      gu::set_bits(p, 1);
      gu::set_unsign(p);
      return p;
    };
    auto konst = [&](int v) { return gu::create_const(*body, *Dlop::create_integer(v)); };
    auto node1 = [&](Ntype_op op, const std::vector<hhds::Pin_class>& ins) {
      if (op == Ntype_op::Not) {
        return logical_not(*body, ins.front());  // reset polarity: read as a condition
      }
      auto n = gu::create_typed_node(*body, op);
      for (const auto& p : ins) {
        p.connect_sink(gu::setup_sink_pid(n, 0));
      }
      return one_bit(n.create_driver_pin(0));
    };
    if (!dff.latch) {
      konst(1).connect_sink(gu::setup_sink_by_name(F, "async"));  // a latch reset is level-sensitive by definition
    }
    if (dff.reset0_pin.empty() || dff.reset1_pin.empty()) {
      const bool v = dff.reset0_pin.empty();
      body->get_input_pin(dff.reset_pin(v)).connect_sink(gu::setup_sink_by_name(F, "reset_pin"));
      if (dff.reset_low(v)) {
        konst(1).connect_sink(gu::setup_sink_by_name(F, "negreset"));
      }
      konst(v ? 1 : 0).connect_sink(gu::setup_sink_by_name(F, "initial"));
    } else {
      // Both pins: one reset (either asserted) loading a computed value.
      auto act = [&](bool v) {
        auto p = body->get_input_pin(dff.reset_pin(v));
        return dff.reset_low(v) ? node1(Ntype_op::Not, {p}) : p;
      };
      const auto act0 = act(false);
      const auto act1 = act(true);
      node1(Ntype_op::Or, {act0, act1}).connect_sink(gu::setup_sink_by_name(F, "reset_pin"));
      const auto init = dff.both_value == 1 ? act1 : node1(Ntype_op::And, {act1, node1(Ntype_op::Not, {act0})});
      init.connect_sink(gu::setup_sink_by_name(F, "initial"));
    }
  }
  Fq.connect_sink(body->get_output_pin(dff.q_pin));
  body->commit();
}

std::vector<Memory_cell> scan_memory_cells(const std::string& lib_files, std::vector<Memory_skip>* skipped) {
  struct Memories {
    std::vector<Memory_cell> cells;
    std::vector<Memory_skip> skips;
  };
  auto found = memo_files<Memories>("memories", lib_files, [&] {
    Interface_visitor scan;
    scan_liberty_files(lib_files, scan);
    return Memories{std::move(scan.cells), std::move(scan.skips)};
  });
  if (skipped != nullptr) {
    skipped->insert(skipped->end(), found.skips.begin(), found.skips.end());
  }
  return std::move(found.cells);
}

std::vector<Memory_cell> scan_memory_cells_text(const std::string& contents, std::vector<Memory_skip>* skipped) {
  Interface_visitor scan;
  scan_liberty_text(contents, scan);
  if (skipped != nullptr) {
    skipped->insert(skipped->end(), scan.skips.begin(), scan.skips.end());
  }
  return std::move(scan.cells);
}

std::vector<Memory_cell> scan_logic_cells(const std::string& lib_files, const std::set<std::string>& names, std::vector<Memory_skip>* skipped) {
  if (names.empty()) {
    return {};
  }
  Interface_visitor scan(&names);
  scan_liberty_files(lib_files, scan);
  if (skipped != nullptr) {
    skipped->insert(skipped->end(), scan.skips.begin(), scan.skips.end());
  }
  return std::move(scan.cells);
}

std::string memory_cell_declarations(const std::vector<Memory_cell>& cells) {
  std::string text;
  const auto identifier = [](const std::string& name) {
    if (name.empty() || name.find_first_of(" \t\r\n\\") != std::string::npos) {
      throw std::runtime_error("unsupported Liberty memory identifier: " + name);
    }
    return "\\" + name + " ";
  };
  for (const auto& cell : cells) {
    text += "(* blackbox *) module " + identifier(cell.name) + "(";
    for (size_t i = 0; i < cell.pins.size(); ++i) {
      text += (i ? ", " : "") + identifier(cell.pins[i].name);
    }
    text += ");\n";
    for (const auto& p : cell.pins) {
      text += p.direction + " ";
      if (p.bus) {
        text += std::format("[{}:{}] ", p.msb, p.lsb);
      }
      text += identifier(p.name) + ";\n";
    }
    text += "endmodule\n";
  }
  return text;
}

void declare_memory_cells(hhds::GraphLibrary& library, const std::vector<Memory_cell>& cells) {
  for (const auto& cell : cells) {
    if (const auto existing = library.find_io(cell.name)) {
      if (existing->has_graph()) {
        // A real module owns the name (possibly another design in a shared lg:
        // dir): binding the macro to it would give the RAM a functional body.
        throw std::runtime_error("Liberty memory cell collides with a module that has a body: " + cell.name);
      }
      std::map<std::string, std::pair<std::string, int>> ports;
      for (const auto& p : existing->get_input_pin_decls()) {
        ports.emplace(p.name, std::pair{"input", static_cast<int>(p.bits)});
      }
      for (const auto& p : existing->get_output_pin_decls()) {
        ports.emplace(p.name, std::pair{"output", static_cast<int>(p.bits)});
      }
      bool matches = ports.size() == cell.pins.size();
      for (const auto& p : cell.pins) {
        const auto found = ports.find(p.name);
        matches &= found != ports.end() && found->second == std::pair{p.direction, std::abs(p.msb - p.lsb) + 1};
        if (matches && p.direction == "output") {  // is_loop_break asserts on an undeclared pin
          matches &= existing->is_loop_break(p.name) == p.clocked;
        }
      }
      if (matches) {
        continue;  // unchanged Liberty: leave the saved library untouched
      }
      // A declaration-only leftover of an earlier run (a reused lg: dir or
      // workdir lgdb) describing an older .lib: the current Liberty wins. The
      // name-hash gid is reused, so instances rebuilt this run bind to it.
      library.delete_graphio(cell.name);
    }
    auto io = library.create_io(cell.name);
    hhds::Port_id id = 1;
    for (const auto& p : cell.pins) {
      if (p.direction == "input") {
        io->add_input(p.name, id++);
      } else {
        io->add_output(p.name, id++, p.clocked);
      }
      io->set_bits(p.name, std::abs(p.msb - p.lsb) + 1);
      io->set_unsign(p.name, true);
    }
  }
}

std::optional<uint64_t> cell_truth(const Comb_cell& cell) { return function_truth(cell.function, cell.inputs); }

std::optional<Clock_gate_form> clock_gate_form(const Comb_cell& cell) { return clock_gate_form(cell.function, cell.inputs); }

namespace {
// The default wire load of the FIRST library group. No cell is read.
class Wire_load_visitor : public Liberty_visitor {
public:
  Wire_load_library result;

  void library_open(const Liberty_cursor&, std::string_view args) override {
    // Only an explicit nm unit identifies a node in a library name. Corner and track counts are often numeric too.
    const auto name = unquote_trim(args);
    for (size_t at = name.find("nm"); at != std::string::npos; at = name.find("nm", at + 2)) {
      size_t begin = at;
      while (begin > 0 && (std::isdigit(static_cast<unsigned char>(name[begin - 1])) || name[begin - 1] == '.')) {
        --begin;
      }
      if (begin == at || (at + 2 < name.size() && std::isalnum(static_cast<unsigned char>(name[at + 2])))) {
        continue;
      }
      double value = 0;
      const auto [end, error] = std::from_chars(name.data() + begin, name.data() + at, value);
      if (error == std::errc{} && end == name.data() + at && std::isfinite(value) && value > 0) {
        result.node_nm = value;
        break;
      }
    }
  }

  bool wants(std::string_view /*args*/) override { return false; }
  void cell(const Liberty_cursor& /*at*/, std::string_view /*args*/, const std::string& /*body*/) override {}
  void library_close(const Liberty_cursor& at) override { read(std::string(at.library_text), true); }
  void input_end(const Liberty_cursor& at, bool unclosed_library) override {
    if (unclosed_library) {
      read(std::string(at.library_text), false);
    }
  }
  [[nodiscard]] bool done() const override { return done_; }

private:
  void read(const std::string& body, bool closed) {
    done_ = true;
    const auto header = top_level_only(body);
    for (const auto* key : {"technology_node_nm", "process_node_nm"}) {
      if (const auto nm = positive_number(unquote_trim(scalar_attr(header, key))); nm && *nm > 0) {
        result.node_nm = *nm;
        break;
      }
    }
    const auto name = unquote_trim(scalar_attr(header, "default_wire_load"));
    if (name.empty()) {
      return;
    }
    const double cap_ff = closed ? library_units(body).cap : 1000;
    double res_ohm = 1000;
    if (const auto unit = unquote_trim(scalar_attr(header, "pulling_resistance_unit")); !unit.empty()) {
      res_ohm = unit.ends_with("kohm") ? 1000 * std::strtod(unit.c_str(), nullptr) : std::strtod(unit.c_str(), nullptr);
    }
    std::string args;
    for (auto g = find_group(body, "wire_load", 0, args); g != std::string::npos; g = find_group(body, "wire_load", g + 1, args)) {
      if (unquote_trim(args) != name) {
        continue;
      }
      const auto end = match_brace(body, g);
      const auto group = body.substr(g + 1, end - g - 1);
      Wire_load_model m;
      m.cap_ff_um = std::strtod(scalar_attr(group, "capacitance").c_str(), nullptr) * cap_ff;
      m.res_ohm_um = std::strtod(scalar_attr(group, "resistance").c_str(), nullptr) * res_ohm;
      m.slope_um = std::strtod(scalar_attr(group, "slope").c_str(), nullptr);
      for (size_t at = group.find("fanout_length"); at != std::string::npos; at = group.find("fanout_length", at + 1)) {
        const auto open = group.find('(', at), comma = group.find(',', open), stop = group.find(')', comma);
        if (open == std::string::npos || comma == std::string::npos || stop == std::string::npos) {
          break;
        }
        const auto fanout = std::strtoul(group.substr(open + 1, comma - open - 1).c_str(), nullptr, 10);
        const auto length = std::strtod(group.substr(comma + 1, stop - comma - 1).c_str(), nullptr);
        if (fanout > 0 && length >= 0) {
          m.length_um[static_cast<unsigned>(fanout)] = length;
        }
      }
      if (!m.length_um.empty() || m.cap_ff_um > 0 || m.res_ohm_um > 0) {
        result.model = std::move(m);
      }
      return;
    }
  }
  bool done_ = false;
};

// The first nom_voltage the libraries state.
class Voltage_visitor : public Liberty_visitor {
public:
  std::string value;

  void cell(const Liberty_cursor& /*at*/, std::string_view /*args*/, const std::string& /*body*/) override {}
  void library_open(const Liberty_cursor& at, std::string_view /*args*/) override {
    read(at.file_so_far.substr(std::min(file_seen_, at.file_so_far.size())));
    file_seen_ = at.file_so_far.size();
  }
  void library_close(const Liberty_cursor& at) override { read(at.library_text); }
  void input_end(const Liberty_cursor& at, bool unclosed_library) override {
    if (unclosed_library) {
      read(at.library_text);
    }
    read(at.file_so_far.substr(std::min(file_seen_, at.file_so_far.size())));
    file_seen_ = 0;
  }

private:
  void read(std::string_view text) {
    if (value.empty()) {
      value = scalar_attr(std::string(text), "nom_voltage");
    }
  }
  size_t file_seen_ = 0;
};
}  // namespace

Wire_load_library wire_load_library(const std::string& lib_files) {
  Wire_load_visitor scan;
  scan_liberty_files(lib_files, scan);
  return std::move(scan.result);
}

namespace {
std::optional<Tech_proxy> scan_proxy(const std::string& lib_files) {
  // Reuse the mapper and register inventories in synthesis. A standalone
  // proxy request still streams all three together in bounded memory.
  Each<Comb_visitor, Cell_scan_visitor, Voltage_visitor> scan;
  if (const auto text = shared_liberty_text(lib_files)) {
    scan.get<Comb_visitor>().cells = scan_comb_cells_text(*text, 1);
    scan.get<Cell_scan_visitor>().out = scan_cells(lib_files);
    scan_liberty_text(*text, scan.get<Voltage_visitor>());
  } else {
    scan_liberty_files(lib_files, scan);
  }
  Tech_proxy proxy;
  // cell_truth repeats a one-input table over 64 bits: f(0)=1, f(1)=0.
  const Comb_cell* pick = nullptr;
  const auto& cells = scan.get<Comb_visitor>().cells;
  for (const auto& cell : cells) {
    if (cell.inputs.size() == 1 && !cell.physical_barrier && cell.area > 0 && cell_truth(cell) == 0x5555555555555555ULL
        && (!pick || std::tie(cell.area, cell.name) < std::tie(pick->area, pick->name))) {
      pick = &cell;
    }
  }
  if (!pick) {
    return std::nullopt;
  }
  proxy.not_cell = pick->name;
  proxy.not_area = pick->area;
  for (const auto c : pick->input_capacitance_ff) {
    proxy.not_cin_ff = std::max(proxy.not_cin_ff, c);
  }
  if (proxy.not_cin_ff > 0 && pick->intrinsic_ps > 0) {
    // ohm * fF = 1e-3 ps
    proxy.not_fo4_ps = pick->intrinsic_ps + pick->resistance_ohm * 4 * proxy.not_cin_ff / 1000;
  }
  if (const auto flop = select_cells(std::move(scan.get<Cell_scan_visitor>().out), {}).base) {
    proxy.flop_cell = flop->name;
    proxy.flop_area = flop->area;
    proxy.flop_clk_to_q_ps = flop->clk_to_q_ps;
    proxy.flop_setup_ps = flop->setup_ps;
  }
  const auto& voltage = scan.get<Voltage_visitor>().value;
  char* end = nullptr;
  const auto v = std::strtod(voltage.c_str(), &end);
  if (!voltage.empty() && end != voltage.c_str() && *end == 0 && std::isfinite(v) && v > 0) {
    proxy.voltage = v;
  }
  return proxy;
}
}  // namespace

std::optional<Tech_proxy> tech_proxy(const std::string& lib_files, std::string* why) {
  auto proxy = memo_files<std::optional<Tech_proxy>>("proxy", lib_files, [&] { return scan_proxy(lib_files); });
  if (!proxy && why) {
    *why = "the Liberty has no single-input NOT cell with an area";
  }
  return proxy;
}

}  // namespace livehd::liberty
