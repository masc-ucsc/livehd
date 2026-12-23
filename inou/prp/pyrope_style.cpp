// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pyrope_style.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "tree_sitter/api.h"

extern "C" const TSLanguage* tree_sitter_pyrope();

namespace livehd::pyrope::style {
namespace {

bool digit(char c) { return c >= '0' && c <= '9'; }

// Leave signed bit patterns, unknown bits, and huge constants exact. Bounded
// values make the difference-of-differences check below overflow-free.
std::optional<int64_t> number(std::string_view text) {
  std::string clean;
  for (char c : text) {
    if (c != '_') {
      clean += c;
    }
  }
  std::string_view s = clean;
  bool negative = s.starts_with('-');
  if (negative) {
    s.remove_prefix(1);
  }
  int base = 10;
  if (s.starts_with("0x") || s.starts_with("0X")) {
    base = 16;
    s.remove_prefix(2);
  } else if (s.starts_with("0o") || s.starts_with("0O")) {
    base = 8;
    s.remove_prefix(2);
  } else if (s.starts_with("0d") || s.starts_with("0D")) {
    s.remove_prefix(2);
  }
  int64_t v = 0;
  auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, base);
  if (ec != std::errc{} || end != s.data() + s.size() || v > std::numeric_limits<int64_t>::max() / 4) {
    return std::nullopt;
  }
  return negative ? -v : v;
}

struct Atom {
  int64_t value;
  uint32_t start, end;
};

struct Statement {
  TSNode node;
  TSNode start_node;
  size_t shape;
  size_t tokens;
  std::vector<Atom> atoms;
};

Range range(TSNode first, TSNode last) {
  auto a = ts_node_start_point(first);
  auto b = ts_node_end_point(last);
  return {ts_node_start_byte(first), ts_node_end_byte(last), a.row + 1, a.column + 1, b.row + 1, b.column + 1};
}

// Cursor iteration is linear in the number of children, even for enormous
// generated scopes. Keep anonymous operator/keyword tokens, not just names.
template <typename Fn>
void children(TSNode node, Fn&& fn) {
  auto cursor = ts_tree_cursor_new(node);
  if (ts_tree_cursor_goto_first_child(&cursor)) {
    do {
      fn(ts_tree_cursor_current_node(&cursor), ts_tree_cursor_current_field_name(&cursor));
    } while (ts_tree_cursor_goto_next_sibling(&cursor));
  }
  ts_tree_cursor_delete(&cursor);
}

class Detector {
  std::string_view source;
  const Options& options;
  std::unordered_map<std::string, size_t> shapes;
  std::vector<Finding> candidates;
  std::vector<Range> parse_errors;
  std::unordered_set<uint32_t> io_identifiers;

  // `// prp-style-allow code-a, code-b` silences those rule codes from the end
  // of the comment to the end of the tree node that holds it (its scope). The
  // traversal pops that scope when it leaves the node, so the allow ends there.
  struct Allow {
    uint32_t start, end;
    std::vector<std::string> codes;
  };
  std::vector<Allow> allows;
  size_t suppressed = 0;

  static bool blank(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

  void directive(TSNode comment, TSNode scope) {
    auto body = text(comment);
    if (body.starts_with("//")) {
      body.remove_prefix(2);
    } else if (body.starts_with("/*") && body.ends_with("*/") && body.size() >= 4) {
      body = body.substr(2, body.size() - 4);
    } else {
      return;
    }
    constexpr std::string_view tag = "prp-style-allow";
    while (!body.empty() && blank(body.front())) {
      body.remove_prefix(1);
    }
    if (!body.starts_with(tag)) {
      return;
    }
    body.remove_prefix(tag.size());
    if (!body.empty() && !blank(body.front())) {
      return;  // e.g. `prp-style-allowed`
    }
    Allow allow{ts_node_end_byte(comment), ts_node_end_byte(scope), {}};
    for (;;) {
      while (!body.empty() && (body.front() == ',' || blank(body.front()))) {
        body.remove_prefix(1);
      }
      if (body.empty()) {
        break;
      }
      const auto n = body.find_first_of(", \t\r\n");
      allow.codes.emplace_back(body.substr(0, n));
      body.remove_prefix(n == std::string_view::npos ? body.size() : n);
    }
    if (!allow.codes.empty()) {
      allows.push_back(std::move(allow));
    }
  }

  bool allowed(const Finding& f) const {
    const auto code = rule_name(f.rule);
    for (const auto& a : allows) {
      if (f.range.start_byte >= a.start && f.range.start_byte < a.end && std::find(a.codes.begin(), a.codes.end(), code) != a.codes.end()) {
        return true;
      }
    }
    return false;
  }

  std::string_view text(TSNode n) const { return source.substr(ts_node_start_byte(n), ts_node_end_byte(n) - ts_node_start_byte(n)); }

  // Mark IO occurrences before comparing subtrees, including whole lambdas.
  // Keep enclosing IOs visible to nested lambdas, but never leak names between
  // sibling modules. Only parameter bindings count, not types or defaults.
  void track_ios(TSNode node, std::unordered_map<std::string_view, size_t>& names, TSNode signature = {}) {
    if (ts_node_is_null(signature)) {
      signature = node;
    }
    std::vector<std::string_view> declared;
    if (std::string_view(ts_node_type(signature)) == "lambda") {
      auto binding = [&](TSNode arg) {
        if (std::string_view(ts_node_type(arg)) == "typed_identifier") {
          auto id = ts_node_child_by_field_name(arg, "identifier", 10);
          if (!ts_node_is_null(id)) {
            auto name = text(id);
            declared.push_back(name);
            ++names[name];
          }
        }
      };
      children(signature, [&](TSNode child, const char*) {
        if (std::string_view(ts_node_type(child)) != "function_definition_decl") {
          return;
        }
        children(child, [&](TSNode args, const char* field) {
          if (!field || (std::string_view(field) != "input" && std::string_view(field) != "output")) {
            return;
          }
          if (std::string_view(ts_node_type(args)) == "arg_list") {
            children(args, [&](TSNode arg, const char* arg_field) {
              if (!arg_field || std::string_view(arg_field) != "definition") {
                binding(arg);
              }
            });
          } else {
            binding(args);
          }
        });
      });
    }
    if (std::string_view(ts_node_type(node)) == "identifier" && names.contains(text(node))) {
      io_identifiers.insert(ts_node_start_byte(node));
    }
    TSNode previous{};
    children(node, [&](TSNode child, const char*) {
      auto kind = std::string_view(ts_node_type(child));
      if (kind == "comment") {
        return;
      }
      // Tree-sitter can end a lambda at its signature and parse its body as
      // the next sibling (e.g. after an import). Treat that adjacent scope as
      // its body too. A semicolon or any intervening statement breaks the link.
      TSNode body_signature{};
      if (kind == "scope_statement" && !ts_node_is_null(previous) && std::string_view(ts_node_type(previous)) == "lambda"
          && ts_node_is_null(ts_node_child_by_field_name(previous, "code", 4))) {
        body_signature = previous;
      }
      track_ios(child, names, body_signature);
      previous = child;
    });
    for (auto name : declared) {
      if (--names.at(name) == 0) {
        names.erase(name);
      }
    }
  }

  void fingerprint(TSNode n, std::string& shape, Statement& stmt, bool type = false) {
    std::string_view kind = ts_node_type(n);
    if (kind == "comment" || kind == ";") {
      return;
    }
    type = type || kind == "type_cast" || kind.ends_with("_type");
    shape += '(';
    shape += kind;
    shape += ':';
    if (kind == "string_literal" || kind == "interpolated_string_literal") {
      ++stmt.tokens;
      shape += text(n);
    } else if (ts_node_child_count(n) == 0) {
      ++stmt.tokens;
      auto s = text(n);
      if (!type && kind == "integer_literal") {
        if (auto v = number(s)) {
          shape += "{number}";
          stmt.atoms.push_back({*v, ts_node_start_byte(n), ts_node_end_byte(n)});
        } else {
          shape += s;
        }
      } else if (!type && kind == "identifier" && !io_identifiers.contains(ts_node_start_byte(n))) {
        for (size_t i = 0; i < s.size();) {
          size_t j = i;
          if (digit(s[i])) {
            while (j < s.size() && digit(s[j])) {
              ++j;
            }
            if (auto v = number(s.substr(i, j - i))) {
              shape += "{index}";
              stmt.atoms.push_back({*v, ts_node_start_byte(n) + static_cast<uint32_t>(i), ts_node_start_byte(n) + static_cast<uint32_t>(j)});
            } else {
              shape += s.substr(i, j - i);
            }
          } else {
            shape += s[i];
            ++j;
          }
          i = j;
        }
      } else {
        shape += s;
      }
    } else {
      children(n, [&](TSNode c, const char* field) {
        if (field) {
          shape += field;
          shape += '=';
        }
        fingerprint(c, shape, stmt, type);
      });
    }
    shape += ')';
  }

  static bool same_progression(const Statement& a, const Statement& b, const Statement& c) {
    if (a.shape != b.shape || b.shape != c.shape) {
      return false;
    }
    for (size_t k = 0; k < a.atoms.size(); ++k) {
      if (b.atoms[k].value - a.atoms[k].value != c.atoms[k].value - b.atoms[k].value) {
        return false;
      }
    }
    return true;
  }

  void candidate(const std::vector<Statement>& stmts, size_t start, size_t period, size_t copies) {
    const auto& first = stmts[start];
    Finding f{};
    f.range = range(first.start_node, stmts[start + period * copies - 1].node);
    f.first_copy = range(first.start_node, stmts[start + period - 1].node);
    f.statements = period;
    f.repetitions = copies;
    uint32_t pos = f.first_copy.start_byte;
    // Each distinct affine progression gets a placeholder, shared across all
    // statements of the template. Fixed values retain their original spelling.
    std::map<std::pair<int64_t, int64_t>, size_t> variables;
    for (size_t j = 0; j < period; ++j) {
      const auto& a = stmts[start + j];
      const auto& b = stmts[start + period + j];
      f.score += a.tokens * (copies - 1);
      for (size_t k = 0; k < a.atoms.size(); ++k) {
        auto atom = a.atoms[k];
        auto step = b.atoms[k].value - atom.value;
        if (step == 0) {
          continue;
        }
        f.progressing = true;
        auto [it, inserted] = variables.try_emplace({atom.value, step}, variables.size());
        if (inserted && it->second < 8) {
          if (!f.progression.empty()) {
            f.progression += "; ";
          }
          f.progression += std::format("p{} = {} + ({} * i)", it->second, atom.value, step);
        }
        if (f.pattern.size() < 1200) {
          f.pattern += source.substr(pos, atom.start - pos);
          f.pattern += std::format("{{p{}}}", it->second);
        }
        pos = atom.end;
      }
    }
    if (f.pattern.size() < 1200) {
      f.pattern += source.substr(pos, f.first_copy.end_byte - pos);
    }
    if (f.pattern.size() > 1200) {
      f.pattern.resize(1200);
      f.pattern += " ... [template truncated; see first-copy location]";
    }
    if (variables.size() > 8) {
      f.progression += std::format("; {} more progressions", variables.size() - 8);
    }
    f.rule = f.progressing ? Rule::LikelyUnrolledLoop : Rule::RepeatedCode;
    candidates.push_back(std::move(f));
  }

  void sequence(const std::vector<Statement>& stmts) {
    // A run of matching triples at distance p identifies tandem copies of a
    // p-statement block. O(max_block_statements * source tokens), without an
    // all-pairs comparison or enumerating every subrange of a repeated run.
    const size_t limit = std::min(options.max_block_statements, stmts.size() / options.min_repeats);
    for (size_t p = 1; p <= limit; ++p) {
      size_t start = 0;
      for (size_t i = 0; i <= stmts.size() - 2 * p; ++i) {
        if (i < stmts.size() - 2 * p && same_progression(stmts[i], stmts[i + p], stmts[i + 2 * p])) {
          continue;
        }
        const size_t copies = (i - start) / p + 2;
        if (copies >= options.min_repeats) {
          candidate(stmts, start, p, copies);
        }
        start = i + 1;
      }
    }
  }

  static TSNode field(TSNode node, std::string_view name) {
    if (ts_node_is_null(node)) {
      return node;
    }
    return ts_node_child_by_field_name(node, name.data(), static_cast<uint32_t>(name.size()));
  }

  using Path = std::vector<std::string>;

  // Only static, unescaped field paths. In particular, a literal identifier
  // `a.b` is not a selection of field b from a, and a[i].b is not static.
  bool path(TSNode node, Path& result) const {
    const auto kind = std::string_view(ts_node_type(node));
    if (kind == "identifier") {
      const auto name = text(node);
      if (name.starts_with('`')) {
        return false;
      }
      result.emplace_back(name);
      return true;
    }
    if (kind != "dot_expression" && kind != "typed_identifier") {
      return false;
    }
    bool valid = true;
    children(node, [&](TSNode child, const char*) {
      const auto ck = std::string_view(ts_node_type(child));
      if (ck == "comment" || ck == ".") {
        return;
      }
      valid = path(child, result) && valid;
    });
    return valid && !result.empty();
  }

  static std::string spelling(const Path& parts, size_t count) {
    std::string result;
    for (size_t i = 0; i < count; ++i) {
      if (i) {
        result += '.';
      }
      result += parts[i];
    }
    return result;
  }

  static bool prefix(const Path& a, const Path& b) { return a.size() <= b.size() && std::equal(a.begin(), a.end(), b.begin()); }

  static size_t common_prefix(const Path& a, const Path& b, size_t limit) {
    size_t n = 0;
    while (n < limit && n < b.size() && a[n] == b[n]) {
      ++n;
    }
    return n;
  }

  static bool same_suffix(const Path& a, size_t ai, const Path& b, size_t bi) {
    return a.size() - ai == b.size() - bi && std::equal(a.begin() + ai, a.end(), b.begin() + bi);
  }

  static size_t tokens(TSNode node) {
    if (std::string_view(ts_node_type(node)) == "comment") {
      return 0;
    }
    if (!ts_node_child_count(node)) {
      return 1;
    }
    size_t count = 0;
    children(node, [&](TSNode c, const char*) { count += tokens(c); });
    return count;
  }

  static void related(Finding& f, TSNode node, std::string message) {
    // Keep diagnostics bounded even for enormous generated scopes.
    if (f.related.size() < 8) {
      f.related.push_back({range(node, node), std::move(message)});
    }
  }

  bool plain_assignment(TSNode node, Path& destination) const {
    if (std::string_view(ts_node_type(node)) != "assignment" || !ts_node_is_null(field(node, "decl")) || !ts_node_is_null(field(node, "type"))) {
      return false;
    }
    const auto op = field(node, "operator");
    return !ts_node_is_null(op) && text(op) == "=" && path(field(node, "lvalue"), destination);
  }

  struct Copy {
    TSNode node;
    Path destination, source;
  };

  // Resolve locally declared shapes only. Unknown imports and expressions
  // cannot establish that copying two leaves would replace a whole record.
  using Shape = std::map<Path, std::string_view>;
  std::unordered_map<std::string_view, TSNode> aliases;
  std::map<std::pair<uint32_t, std::string_view>, TSNode> types;

  void index_shapes(TSNode root) {
    descend(root, [&](TSNode n) {
      if (kind_of(n) == "type_statement") {
        auto [it, fresh] = aliases.emplace(text(field(n, "name")), field(n, "alias"));
        if (!fresh) {
          it->second = {};
        }
      }
      if (kind_of(n) == "typed_identifier") {
        auto fn = enclosing(n, "lambda");
        if (!ts_node_is_null(fn)) {
          const auto key = std::pair{ts_node_start_byte(fn), text(field(n, "identifier"))};
          auto [it, fresh] = types.emplace(key, field(field(n, "type"), "type"));
          if (!fresh) {
            it->second = {};
          }
        }
      }
      return true;
    });
  }

  bool leaves(TSNode ty, Path& key, Shape& shape, unsigned depth = 0) const {
    if (depth > 32 || ts_node_is_null(ty) || shape.size() > 4096) {
      return false;
    }
    if (kind_of(ty) == "expression_type" && ts_node_named_child_count(ty) == 1) {
      ty = ts_node_named_child(ty, 0);
    }
    if (kind_of(ty) == "identifier") {
      const auto it = aliases.find(text(ty));
      if (it != aliases.end()) {
        return leaves(it->second, key, shape, depth + 1);
      }
    }
    if (kind_of(ty) != "tuple") {
      return !key.empty() && shape.emplace(key, text(ty)).second;
    }
    for (uint32_t i = 0; i < ts_node_named_child_count(ty); ++i) {
      const auto child = ts_node_named_child(ty, i);
      if (kind_of(child) == "comment") {
        continue;
      }
      if (kind_of(child) != "typed_field") {
        return false;
      }
      key.emplace_back(text(field(child, "identifier")));
      if (!leaves(field(field(child, "type"), "type"), key, shape, depth + 1)) {
        return false;
      }
      key.pop_back();
    }
    return true;
  }

  Shape shape_of(TSNode at, const Path& path, size_t len) const {
    auto fn = enclosing(at, "lambda");
    if (ts_node_is_null(fn)) {
      return {};
    }
    const auto it = types.find({ts_node_start_byte(fn), path.front()});
    if (it == types.end()) {
      return {};
    }
    Shape all, result;
    Path key;
    if (!leaves(it->second, key, all)) {
      return {};
    }
    for (const auto& [name, ty] : all) {
      if (name.size() >= len && std::equal(path.begin() + 1, path.begin() + len, name.begin())) {
        result.emplace(Path(name.begin() + len - 1, name.end()), ty);
      }
    }
    return result;
  }

  static bool covered(const Shape& shape, const std::vector<Copy>& copies, size_t dp) {
    for (const auto& [leaf, ty] : shape) {
      if (std::none_of(copies.begin(), copies.end(), [&](const Copy& c) { return prefix(Path(c.destination.begin() + dp, c.destination.end()), leaf); })) {
        return false;
      }
    }
    return true;
  }

  void tuple_copies(const std::vector<Statement>& stmts) {
    std::vector<Copy> run;
    std::set<Path> destinations;
    size_t dp = 0, sp = 0;
    auto flush = [&] {
      if (run.size() >= 2) {
        const auto to = shape_of(run.front().node, run.front().destination, dp);
        const auto from = shape_of(run.front().node, run.front().source, sp);
        if (!covered(to, run, dp) || !covered(from, run, dp) || (!to.empty() && !from.empty() && to != from)) {
          run.clear();
          destinations.clear();
          return;
        }
        Finding f{};
        f.rule = Rule::WholeTupleCopy;
        f.range = range(run.front().node, run.back().node);
        const auto dst = spelling(run.front().destination, dp);
        const auto src = spelling(run.front().source, sp);
        f.message = std::format("{} matching field copies from '{}' to '{}'", run.size(), src, dst);
        f.hint = std::format(
            "consider '{} = {}' only if these fields form the complete compatible bundle; "
            "check assignment semantics and LEC the collapsed copy against the original",
            dst, src);
        if (to.empty() || from.empty()) {
          f.hint = "source-only analysis cannot confirm a complete compatible bundle here; check both shapes and LEC before changing the copy";
        }
        f.attributes = {
            {"destination",                        dst},
            {     "source",                        src},
            {"field_count", std::to_string(run.size())}
        };
        // Each additional copy repeats the two bundle paths and an assignment.
        f.score = (run.size() - 1) * (2 * (dp + sp) + 1);
        for (const auto& copy : run) {
          related(f, copy.node, "matching field copy");
        }
        candidates.push_back(std::move(f));
      }
      run.clear();
      destinations.clear();
    };
    for (const auto& stmt : stmts) {
      Copy copy{stmt.node, {}, {}};
      if (!ts_node_eq(stmt.start_node, stmt.node) || !plain_assignment(stmt.node, copy.destination) || !path(field(stmt.node, "rvalue"), copy.source)
          || copy.destination.size() < 2 || copy.source.size() < 2 || copy.destination.front() == copy.source.front()
          || copy.destination.back() != copy.source.back()) {
        flush();
        continue;
      }
      if (!run.empty()) {
        const auto& first = run.front();
        // Grow a contiguous run, broadening both bundle prefixes together only
        // when all the previously matching suffixes still match.
        const auto drop = std::max(dp - common_prefix(first.destination, copy.destination, dp), sp - common_prefix(first.source, copy.source, sp));
        const auto next = destinations.lower_bound(copy.destination);
        const bool overlap
            = (next != destinations.end() && prefix(copy.destination, *next)) || (next != destinations.begin() && prefix(*std::prev(next), copy.destination));
        if (drop >= dp || drop >= sp || overlap || !same_suffix(first.destination, dp - drop, first.source, sp - drop)
            || !same_suffix(copy.destination, dp - drop, copy.source, sp - drop)) {
          flush();
        } else {
          dp -= drop;
          sp -= drop;
        }
      }
      if (run.empty()) {
        dp = copy.destination.size() - 1;
        sp = copy.source.size() - 1;
      }
      destinations.insert(copy.destination);
      run.push_back(std::move(copy));
    }
    flush();
  }

  void bundle_arguments(TSNode node) {
    if (std::string_view(ts_node_type(node)) != "function_call_expression") {
      return;
    }
    const auto args = field(node, "argument");
    if (ts_node_is_null(args) || std::string_view(ts_node_type(args)) != "arg_tuple") {
      return;
    }
    std::map<std::string, std::vector<TSNode>> groups;
    children(args, [&](TSNode arg, const char*) {
      if (std::string_view(ts_node_type(arg)) != "arg_assignment") {
        return;
      }
      const auto lhs = field(arg, "lvalue");
      if (ts_node_is_null(lhs) || std::string_view(ts_node_type(lhs)) != "identifier") {
        return;
      }
      auto name = text(lhs);
      if (name.size() < 3 || !name.starts_with('`') || !name.ends_with('`')) {
        return;
      }
      name = name.substr(1, name.size() - 2);
      const auto dot = name.find('.');
      if (dot == std::string_view::npos || dot == 0 || dot + 1 == name.size()) {
        return;
      }
      // Dotted generated paths only, not arbitrary escaped Verilog names.
      bool segment_start = true;
      for (char c : name) {
        if (c == '.') {
          if (segment_start) {
            return;
          }
          segment_start = true;
        } else {
          const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
          if (!letter && (segment_start || (!digit(c) && c != '$'))) {
            return;
          }
          segment_start = false;
        }
      }
      groups[std::string(name.substr(0, dot))].push_back(arg);
    });
    for (const auto& [bundle, args_in_group] : groups) {
      Finding f{};
      f.rule = Rule::FlattenedBundleArguments;
      // Anchor on the first contributing argument: separate groups in the
      // same call must not suppress one another even if they interleave.
      f.range = range(args_in_group.front(), args_in_group.front());
      f.message = std::format("{} flattened named arguments for bundle '{}'", args_in_group.size(), bundle);
      f.hint = std::format(
          "consider a structured '{}' argument; reuse an existing bundle or construct a named tuple, "
          "and update the callee interface and its callers together",
          bundle);
      f.attributes = {
          {        "bundle",                               bundle},
          {"argument_count", std::to_string(args_in_group.size())}
      };
      for (auto arg : args_in_group) {
        f.score += tokens(field(arg, "lvalue")) + 2;
        related(f, arg, "flattened bundle argument");
      }
      candidates.push_back(std::move(f));
    }
  }

  static bool pure_value(TSNode node) {
    const auto kind = std::string_view(ts_node_type(node));
    if (kind == "function_call_expression" || kind == "lambda" || kind == "assignment" || kind == "arg_assignment" || kind == "ref_identifier"
        || kind == "if_expression" || kind == "match_expression" || kind == "scope_statement") {
      return false;
    }
    bool pure = true;
    children(node, [&](TSNode c, const char*) { pure = pure_value(c) && pure; });
    return pure;
  }

  // A branch scope holding exactly one plain assignment with a pure value. `overflow` receives the
  // `wrap`/`sat` modifier in front of it (empty when none); false when the scope is anything else.
  bool single_assignment(TSNode scope, TSNode& assignment, std::string_view& overflow, Path& lhs) const {
    bool ok = true;
    assignment = TSNode{};
    overflow = {};
    children(scope, [&](TSNode statement, const char*) {
      const auto sk = std::string_view(ts_node_type(statement));
      if (sk == "comment" || sk == "{" || sk == "}" || sk == ";") {
        return;
      }
      if (sk == "wrap" || sk == "sat") {
        ok = ok && overflow.empty() && ts_node_is_null(assignment);
        overflow = sk;
        return;
      }
      if (!ts_node_is_null(assignment) || sk != "assignment") {
        ok = false;
      }
      assignment = statement;
    });
    return ok && !ts_node_is_null(assignment) && plain_assignment(assignment, lhs) && pure_value(field(assignment, "rvalue"));
  }

  // A standalone `if` chain (needs an `else`) or `match` (always exhaustive) whose branches each only
  // assign one destination. `wrap`/`sat` arms qualify in a `match` when every arm uses the same one.
  void conditional(TSNode node) {
    const auto node_kind = std::string_view(ts_node_type(node));
    const bool is_match = node_kind == "match_expression";
    if (node_kind != "if_expression" && !is_match) {
      return;
    }
    bool valid = true, has_else = false;
    std::vector<TSNode> assignments;
    Path destination;
    std::string_view overflow;
    children(node, [&](TSNode child, const char* name) {
      const auto kind = std::string_view(ts_node_type(child));
      if (kind == "unique" || (name && std::string_view(name) == "init")) {
        valid = false;
      }
      if (kind == "else") {
        has_else = true;
      }
      if (kind != "scope_statement") {
        return;
      }
      TSNode assignment{};
      std::string_view arm_overflow;
      Path lhs;
      if (!single_assignment(child, assignment, arm_overflow, lhs) || (!is_match && !arm_overflow.empty())) {
        valid = false;
        return;
      }
      if (assignments.empty()) {
        destination = lhs;
        overflow = arm_overflow;
      } else if (lhs != destination || arm_overflow != overflow) {
        valid = false;
      }
      assignments.push_back(assignment);
    });
    if (!valid || (!is_match && !has_else) || assignments.size() < 2) {
      return;
    }
    const auto dst = spelling(destination, destination.size());
    const auto prefix = overflow.empty() ? std::string() : std::format("{} ", overflow);
    Finding f{};
    f.rule = Rule::SingleDestinationConditional;
    f.range = range(node, node);
    if (is_match) {
      f.message = std::format("{} match arms each assign '{}'", assignments.size(), dst);
      f.hint = std::format(
          "consider '{}{} = match ... {{ == V {{ value }} ... }}'; "
          "preserve the existing arm order and arm values",
          prefix, dst);
    } else {
      f.message = std::format("{} exhaustive branches each assign '{}'", assignments.size(), dst);
      f.hint = std::format(
          "consider '{} = if ... {{ ... }} elif ... {{ ... }} else {{ ... }}'; "
          "preserve the existing branch order and branch values",
          dst);
    }
    f.attributes = {
        { "destination",                                dst},
        {"branch_count", std::to_string(assignments.size())}
    };
    f.score = (assignments.size() - 1) * (2 * destination.size());
    for (auto assignment : assignments) {
      related(f, assignment, "assignment to the same destination");
    }
    candidates.push_back(std::move(f));
  }

  // ---- reset rules -------------------------------------------------------
  // A module input that only ever acts as a reset should be (1) a structural
  // `reset_pin` of the registers it clears and (2) typed `Reset`, whatever its
  // name. "Only acts as a reset" is functional: every use of the port is either
  // the condition of a hand-written `if PORT { reg = CONST }` clear or a
  // `reset_pin=PORT` attribute; any other use (arithmetic, data, an argument)
  // disqualifies it. A port NAMED like a reset (`reset`, `rst_ni`, ...) may also
  // be forwarded unchanged to calls (`child(reset=reset)`) or be unused: the
  // usual shape of translated RTL, where every module gets `clock`/`reset`.
  //
  // The same holds for clocks: a 1-bit input used only as `clock_pin=PORT` (or,
  // when named like a clock, only forwarded to calls or unused) should be typed
  // `Clock`. A `U1` "clock" is an ordinary data bit: registers silently bind
  // the implicit clock instead.
  struct Port {
    TSNode node;
    std::string type;  // as written: "U1", "Bool", "Reset", "Clock" or legacy "u1"/"bool"
    size_t total = 0, hardcoded = 0, structural = 0, clock_pins = 0, forwarded = 0;
  };

  // Lower-case '_'-separated words of a name.
  static std::vector<std::string> name_words(std::string_view name) {
    std::vector<std::string> words(1);
    for (const char c : name) {
      if (c == '_') {
        if (!words.back().empty()) {
          words.emplace_back();
        }
      } else {
        if (c != '`') {  // a backticked `reset` is still named reset
          words.back() += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
      }
    }
    if (words.back().empty()) {
      words.pop_back();
    }
    return words;
  }
  // The clock/reset word must END the name, before an optional polarity/index
  // suffix (`clk_i`, `rst_ni`, `clock_0`): a long bundle name that merely
  // contains it (`tl_slave_clock_xing_out_a_ready`) is data.
  static std::string last_word(std::string_view name) {
    auto words = name_words(name);
    while (words.size() > 1) {
      const auto& w = words.back();
      if (w == "i" || w == "in" || w == "n" || w == "ni" || w == "p" || std::all_of(w.begin(), w.end(), digit)) {
        words.pop_back();
      } else {
        break;
      }
    }
    return words.empty() ? std::string{} : words.back();
  }
  static bool clock_like(std::string_view name) {
    const auto w = last_word(name);
    return w == "clk" || w == "clock" || (w.size() <= 6 && (w.ends_with("clk") || w.ends_with("clock")));
  }
  static bool reset_like(std::string_view name) {
    static constexpr std::array<std::string_view, 10> resets{"rst", "rstn", "nrst", "arst", "srst", "reset", "resetn", "nreset", "areset", "sreset"};
    const auto w = last_word(name);
    return std::find(resets.begin(), resets.end(), w) != resets.end();
  }
  struct RegInfo {
    TSNode scope{};    // A reset_pin is active throughout this declaration's scope.
    std::string type;  // declared type text; empty when untyped
    bool has_attributes = false;
    // Arrays (a memory) and latches are not flop resets: clearing a whole array
    // in one cycle changes the hardware, and a latch has no clock for a sync reset.
    bool eligible = true;
    // A register that already has a reset (`reset_pin=`, or any initial value
    // other than `nil`, which binds the implicit reset) is not "missing" one: a
    // later conditional write to it is ordinary next-state logic.
    bool has_reset = false;
  };
  struct ResetIf {
    TSNode node;
    std::string_view port, value;
    bool active_high;
    std::vector<std::string_view> regs;
    std::vector<TSNode> assigns;
    size_t removable;
  };

  template <typename Fn>
  static void descend(TSNode n, Fn&& fn) {  // pre-order over named nodes; fn returns false to prune
    if (!fn(n)) {
      return;
    }
    children(n, [&](TSNode c, const char*) {
      if (ts_node_is_named(c)) {
        descend(c, fn);
      }
    });
  }

  static std::string_view kind_of(TSNode n) { return ts_node_is_null(n) ? std::string_view{} : std::string_view(ts_node_type(n)); }

  // `X`, `(X)`, `!X`, `not X`, `~X`, `X == 0|1`, `X != 0|1` (also true/false).
  bool reset_condition(TSNode cond, std::string_view& port, bool& active_high) const {
    if (ts_node_is_null(cond)) {
      return false;
    }
    const auto k = kind_of(cond);
    if (k == "identifier") {
      port = text(cond);
      active_high = true;
      return true;
    }
    if (k == "tuple" || k == "paren_group") {
      return ts_node_named_child_count(cond) == 1 && reset_condition(ts_node_named_child(cond, 0), port, active_high);
    }
    if (k == "unary_expression") {
      const auto op = kind_of(field(cond, "operator"));
      if ((op != "op_log_not" && op != "op_bit_not") || !reset_condition(field(cond, "argument"), port, active_high)) {
        return false;
      }
      active_high = !active_high;
      return true;
    }
    if (k == "expression_item" && ts_node_named_child_count(cond) == 3) {
      const auto lhs = ts_node_named_child(cond, 0), op = ts_node_named_child(cond, 1), rhs = ts_node_named_child(cond, 2);
      if (kind_of(op) != "binary_compare_op" || (text(op) != "==" && text(op) != "!=")) {
        return false;
      }
      const bool eq = text(op) == "==";
      auto ident = lhs, konst = rhs;
      if (kind_of(lhs) == "constant") {
        ident = rhs;
        konst = lhs;
      }
      if (kind_of(ident) != "identifier" || kind_of(konst) != "constant") {
        return false;
      }
      const auto v = text(konst);
      if (v != "0" && v != "1" && v != "true" && v != "false") {
        return false;
      }
      port = text(ident);
      active_high = eq == (v == "1" || v == "true");
      return true;
    }
    return false;
  }

  // A scope whose every statement is `reg = CONSTANT` (at least one).
  bool constant_reg_arm(TSNode scope, const std::map<std::string_view, RegInfo>& regs, ResetIf& out) const {
    bool ok = true;
    children(scope, [&](TSNode st, const char*) {
      const auto k = kind_of(st);
      if (!ts_node_is_named(st) || k == "comment") {
        return;
      }
      Path dst;
      if (!ok || !plain_assignment(st, dst) || dst.size() != 1 || kind_of(field(st, "rvalue")) != "constant") {
        ok = false;
        return;
      }
      const auto it = regs.find(dst.front());
      if (it == regs.end() || !it->second.eligible || it->second.has_reset) {
        ok = false;
        return;
      }
      out.regs.push_back(it->first);
      out.assigns.push_back(st);
      if (out.value.empty()) {
        out.value = text(field(st, "rvalue"));
      }
    });
    return ok && !out.regs.empty();
  }

  static std::string_view root_name(TSNode n, const std::string_view src) {
    while (!ts_node_is_null(n) && std::string_view(ts_node_type(n)) != "identifier") {
      TSNode next{};
      for (uint32_t i = 0; i < ts_node_named_child_count(n) && ts_node_is_null(next); ++i) {
        auto c = ts_node_named_child(n, i);
        if (std::string_view(ts_node_type(c)) != "comment") {
          next = c;
        }
      }
      n = next;
    }
    return ts_node_is_null(n) ? std::string_view{} : src.substr(ts_node_start_byte(n), ts_node_end_byte(n) - ts_node_start_byte(n));
  }

  bool writes_any(TSNode n, const std::vector<std::string_view>& regs) const {
    bool hit = false;
    descend(n, [&](TSNode c) {
      if (hit || kind_of(c) == "lambda") {
        return false;
      }
      if (kind_of(c) == "assignment") {
        const auto name = root_name(field(c, "lvalue"), source);
        hit = std::find(regs.begin(), regs.end(), name) != regs.end();
      }
      return !hit;
    });
    return hit;
  }

  void analyze_reset_if(const std::vector<TSNode>& stmts, size_t idx, const std::map<std::string_view, RegInfo>& regs, std::map<std::string_view, Port>& ports,
                        std::vector<ResetIf>& found) const {
    const auto node = stmts[idx];
    if (kind_of(node) != "if_expression" || ts_node_has_error(node)) {
      return;
    }
    TSNode cond{}, first{}, other{};
    size_t conditions = 0;
    bool valid = true;
    children(node, [&](TSNode c, const char* name) {
      const std::string_view f = name ? name : "";
      if (kind_of(c) == "unique" || f == "init") {
        valid = false;
      } else if (f == "condition" && conditions++ == 0) {
        cond = c;
      } else if (f == "code" && ts_node_is_null(first)) {
        first = c;
      } else if (f == "else") {
        other = c;
      }
    });
    std::string_view port;
    bool high = true;
    if (!valid || ts_node_is_null(first) || !reset_condition(cond, port, high)) {
      return;
    }
    const auto pit = ports.find(port);
    if (pit == ports.end()) {
      return;
    }
    ResetIf r{node, port, {}, high, {}, {}, 0};
    ResetIf alt = r;
    const bool first_const = constant_reg_arm(first, regs, r);
    const bool other_const = !ts_node_is_null(other) && constant_reg_arm(other, regs, alt);
    if (first_const && !other_const) {
      r.removable = tokens(cond) + tokens(first);
    } else if (other_const && !first_const && conditions == 1) {
      r = alt;  // the clear is the `else` arm: it runs when the condition is false
      r.active_high = !high;
      r.removable = tokens(cond) + tokens(other);
    } else {
      return;  // both arms constant (a data mux of constants) or neither
    }
    for (const auto reg : r.regs) {
      if (!ts_node_eq(regs.at(reg).scope, ts_node_parent(node))) {
        return;  // lifting a nested clear onto an outer register would discard its guard
      }
    }
    for (size_t i = idx + 1; i < stmts.size(); ++i) {
      if (writes_any(stmts[i], r.regs)) {
        return;  // a later write wins over the clear, so it is not a priority reset
      }
    }
    ++pit->second.hardcoded;
    found.push_back(std::move(r));
  }

  void resets(TSNode lambda) {
    TSNode sig{};
    children(lambda, [&](TSNode c, const char*) {
      if (kind_of(c) == "function_definition_decl") {
        sig = c;
      }
    });
    const auto code = field(lambda, "code");
    if (ts_node_is_null(sig) || ts_node_is_null(code) || ts_node_is_null(field(sig, "input"))) {
      return;
    }
    std::map<std::string_view, Port> ports;
    std::map<std::string_view, RegInfo> regs;
    children(field(sig, "input"), [&](TSNode a, const char*) {
      if (kind_of(a) != "typed_identifier") {
        return;
      }
      const auto id = field(a, "identifier");
      auto ty = field(field(a, "type"), "type");
      if (kind_of(ty) == "expression_type" && ts_node_named_child_count(ty) == 1) {
        ty = ts_node_named_child(ty, 0);  // `x:u1`: a plain name in a type position
      }
      if (ts_node_is_null(id) || ts_node_is_null(ty)) {
        return;
      }
      // The legacy lower-case spellings (`u1`, `bool`) parse as identifiers; the
      // compiler rejects them (renamed-type), but translated sources still use them.
      const auto tk = kind_of(ty);
      if (tk == "reset_type" || tk == "clock_type" || tk == "clear_type" || tk == "bool_type" || (tk == "uint_type" && text(ty) == "U1")
          || (tk == "identifier" && (text(ty) == "u1" || text(ty) == "bool"))) {
        ports.try_emplace(text(id), Port{a, std::string(text(ty))});
      }
    });
    if (ports.empty()) {
      return;
    }
    if (const auto output = field(sig, "output"); !ts_node_is_null(output)) {
      bool reg_next = false;
      std::string_view last_reg;
      children(output, [&](TSNode a, const char* name) {
        const std::string_view f = name ? name : "";
        if (f == "mod") {
          reg_next = text(a) == "reg";
        } else if (f == "definition") {
          if (!last_reg.empty() && !(kind_of(a) == "identifier" && text(a) == "nil")) {
            regs.at(last_reg).has_reset = true;
          }
        } else if (kind_of(a) == "typed_identifier") {
          last_reg = {};
          if (reg_next && !ts_node_is_null(field(a, "identifier"))) {
            last_reg = text(field(a, "identifier"));
            regs[last_reg].scope = code;
          }
          reg_next = false;
        }
      });
    }
    std::vector<TSNode> scopes;
    descend(code, [&](TSNode n) {
      const auto k = kind_of(n);
      if (k == "lambda") {
        return false;
      }
      if (k == "identifier") {
        if (const auto it = ports.find(text(n)); it != ports.end()) {
          // `child(name=PORT)` / `child(PORT)`: the argument NAME is not a use;
          // the value is forwarded unchanged.
          const auto parent = ts_node_parent(n);
          const auto pk = kind_of(parent);
          if (pk == "arg_assignment" && ts_node_eq(field(parent, "lvalue"), n)) {
            return false;
          }
          ++it->second.total;
          if (pk == "arg_tuple" || (pk == "arg_assignment" && ts_node_eq(field(parent, "rvalue"), n))) {
            ++it->second.forwarded;
          }
        }
        return false;
      }
      if (k == "scope_statement") {
        scopes.push_back(n);
      } else if (k == "assignment" || k == "declaration_statement") {  // `reg r:T = v` or a bare `reg r:T`
        const auto decl = field(n, "decl");
        const auto lv = field(n, "lvalue");
        if (!ts_node_is_null(decl) && kind_of(field(decl, "storage")) == "reg_decl" && !ts_node_is_null(lv)) {
          RegInfo info;
          info.scope = ts_node_parent(n);
          auto id = lv;
          if (kind_of(lv) == "typed_identifier") {
            id = field(lv, "identifier");
            const auto cast = field(lv, "type");
            if (!ts_node_is_null(cast)) {
              // The `attribute` field also labels the ':' token; find the bracket list itself.
              children(cast, [&](TSNode c, const char*) {
                if (kind_of(c) == "attribute_sq") {
                  info.has_attributes = true;
                  const auto list = text(c);
                  if (list.find("latch") != std::string_view::npos) {
                    info.eligible = false;
                  }
                  if (list.find("reset_pin") != std::string_view::npos && list.find("reset_pin=false") == std::string_view::npos) {
                    info.has_reset = true;
                  }
                }
              });
              if (const auto t = field(cast, "type"); !ts_node_is_null(t)) {
                info.type = std::string(text(t));
                if (kind_of(t) == "array_type") {
                  info.eligible = false;
                }
              }
            }
          }
          const auto init = field(n, "rvalue");
          if (!ts_node_is_null(init) && !(kind_of(init) == "identifier" && text(init) == "nil")) {
            info.has_reset = true;
          }
          if (!ts_node_is_null(id) && kind_of(id) == "identifier") {
            regs.try_emplace(text(id), std::move(info));
          }
        }
      } else if (k == "attribute_assignment") {
        const auto lv = field(n, "lvalue"), rv = field(n, "rvalue");
        if (!ts_node_is_null(lv) && !ts_node_is_null(rv) && kind_of(rv) == "identifier") {
          if (const auto it = ports.find(text(rv)); it != ports.end()) {
            if (text(lv) == "reset_pin") {
              ++it->second.structural;
            } else if (text(lv) == "clock_pin") {
              ++it->second.clock_pins;
            }
          }
        }
      }
      return true;
    });
    std::vector<ResetIf> found;
    for (const auto scope : scopes) {
      std::vector<TSNode> stmts;
      children(scope, [&](TSNode c, const char*) {
        if (ts_node_is_named(c) && kind_of(c) != "comment") {
          stmts.push_back(c);
        }
      });
      for (size_t i = 0; i < stmts.size(); ++i) {
        analyze_reset_if(stmts, i, regs, ports, found);
      }
    }
    // Name-based evidence (forwarding, no use at all) only in a `mod`: a `comb`
    // has no registers, so a reset-named input there is ordinary data.
    const bool stateful = kind_of(field(lambda, "func_type")) != "comb_lambda";
    const auto reset_uses = [&](std::string_view name) {
      const auto& p = ports.at(name);
      return p.hardcoded + p.structural + (stateful && reset_like(name) ? p.forwarded : 0);
    };
    const auto pure = [&](std::string_view name) {
      const auto& p = ports.at(name);
      return p.total > 0 && p.total == reset_uses(name);
    };
    for (auto& r : found) {
      if (!pure(r.port)) {
        continue;
      }
      std::string names;
      for (auto reg : r.regs) {
        names += (names.empty() ? "" : ", ");
        names += reg;
      }
      const std::string polarity = r.active_high ? "active-high" : "active-low";
      const std::string attr = std::format("reset_pin={}{}", r.port, r.active_high ? "" : ", negreset=true");
      Finding f{};
      f.rule = Rule::HardcodedReset;
      f.range = range(r.node, r.node);
      f.message = std::format("'{}' is cleared to a constant by an 'if' on '{}', which is used only as a reset", names, r.port);
      f.hint = std::format(
          "use ':[{}]' on each register with its own reset value from the clearing arm; keep guards on other writes and "
          "side effects. The default reset is synchronous",
          attr);
      const auto reg = regs.at(r.regs.front());
      if (r.regs.size() == 1 && !reg.type.empty() && !reg.has_attributes) {
        f.hint += std::format("; e.g. 'reg {}:{}:[{}] = {}'", names, reg.type, attr, r.value);
      }
      f.attributes = {
          {    "reset",   std::string(r.port)},
          {"registers",                 names},
          { "polarity",              polarity},
          {"port_type", ports.at(r.port).type}
      };
      bool uniform_value = true;
      f.score = r.removable;
      for (auto a : r.assigns) {
        const auto value = text(field(a, "rvalue"));
        uniform_value &= value == r.value;
        related(f, a, std::format("register reset value: {}", value));
      }
      if (uniform_value) {
        f.attributes.emplace_back("value", r.value);
      }
      candidates.push_back(std::move(f));
    }
    for (const auto& [name, port] : ports) {
      if (port.type == "Reset" || port.type == "Clock" || port.type == "Clear") {
        continue;
      }
      const auto uses = reset_uses(name);
      // Functional (only reset uses), or a reset-named port that is never read.
      const bool functional = pure(name) && port.hardcoded + port.structural > 0;
      const bool by_name = stateful && reset_like(name) && port.total == uses && port.clock_pins == 0;
      if (!functional && !by_name) {
        continue;
      }
      Finding f{};
      f.rule = Rule::ResetPortType;
      f.range = range(port.node, port.node);
      f.message = port.total == 0 ? std::format("'{}' is named like a reset but is declared '{}' (and never read)", name, port.type)
                  : functional    ? std::format("'{}' only acts as a reset but is declared '{}'", name, port.type)
                                  : std::format("'{}' is named like a reset and only forwarded to calls, but is declared '{}'", name, port.type);
      f.hint = std::format("declare it as '{}:Reset': clocks and resets bind by type, not by name; polarity stays per register (negreset=true)", name);
      f.attributes = {
          {         "port",              std::string(name)},
          {"declared_type",                      port.type},
          {   "reset_uses",           std::to_string(uses)},
          {    "forwarded", std::to_string(port.forwarded)}
      };
      f.score = 1 + uses;
      // A port named like a reset, or already a structural reset_pin, is almost
      // surely a reset: warn. A hand-cleared data control (`clear`, `flush`)
      // stays an info suggestion.
      f.warning = reset_like(name) || port.structural > 0;
      candidates.push_back(std::move(f));
    }
    for (const auto& [name, port] : ports) {
      if (port.type == "Reset" || port.type == "Clock" || port.type == "Clear") {
        continue;
      }
      const bool functional = port.clock_pins > 0 && port.total == port.clock_pins;
      const bool by_name = stateful && clock_like(name) && port.total == port.clock_pins + port.forwarded;
      if (!functional && !by_name) {
        continue;
      }
      Finding f{};
      f.rule = Rule::ClockPortType;
      f.range = range(port.node, port.node);
      f.message = port.total == 0       ? std::format("'{}' is named like a clock but is declared '{}' (and never read)", name, port.type)
                  : port.forwarded == 0 ? std::format("'{}' only acts as a clock but is declared '{}'", name, port.type)
                                        : std::format("'{}' is named like a clock and only drives clock pins or calls, but is declared '{}'", name, port.type);
      f.hint = std::format(
          "declare it as '{}:Clock': clocks bind by type, not by name; a '{}' input is a data bit, so the registers use the "
          "implicit clock instead",
          name, port.type);
      f.attributes = {
          {         "port",               std::string(name)},
          {"declared_type",                       port.type},
          {   "clock_pins", std::to_string(port.clock_pins)},
          {    "forwarded",  std::to_string(port.forwarded)}
      };
      f.score = 1 + port.clock_pins + port.forwarded;
      f.warning = true;
      candidates.push_back(std::move(f));
    }
  }

  // These rules need complete def/use evidence. Ambiguous bindings (including
  // names repeated in separate lambdas) are intentionally left alone.
  struct LocalValue {
    TSNode declaration{}, id{}, cast{};
    size_t bindings = 0;
    std::vector<TSNode> uses;
  };
  std::unordered_map<std::string_view, LocalValue> local_values;

  static bool contains(TSNode outer, TSNode inner) {
    return !ts_node_is_null(outer) && !ts_node_is_null(inner) && ts_node_start_byte(outer) <= ts_node_start_byte(inner)
           && ts_node_end_byte(inner) <= ts_node_end_byte(outer);
  }

  static TSNode enclosing(TSNode node, std::string_view kind) {
    for (auto p = ts_node_parent(node); !ts_node_is_null(p); p = ts_node_parent(p)) {
      if (kind_of(p) == kind) {
        return p;
      }
    }
    return {};
  }

  void index_values(TSNode root) {
    descend(root, [&](TSNode n) {
      if (kind_of(n) == "identifier") {
        const auto parent = ts_node_parent(n);
        const auto pk = kind_of(parent);
        // Field names and named-argument labels are not reads of a local.
        const bool label = (pk == "dot_expression" && !contains(field(parent, "item"), n))
                           || (pk == "typed_field" && ts_node_eq(field(parent, "identifier"), n))
                           || ((pk == "arg_assignment" || pk == "attribute_assignment" || pk == "generic_assignment") && contains(field(parent, "lvalue"), n));
        if (!label) {
          local_values[text(n)].uses.push_back(n);
        }
      }
      TSNode id{}, cast{}, declaration{};
      if (kind_of(n) == "assignment" && !ts_node_is_null(field(n, "decl"))) {
        declaration = n;
        id = field(n, "lvalue");
        cast = field(n, "type");
        if (kind_of(id) == "typed_identifier") {
          cast = field(id, "type");
          id = field(id, "identifier");
        }
      } else if (kind_of(n) == "typed_identifier" && !ts_node_is_null(enclosing(n, "function_definition_decl"))) {
        id = field(n, "identifier");
        cast = field(n, "type");
      }
      if (kind_of(id) == "identifier") {
        auto& v = local_values[text(id)];
        ++v.bindings;
        v.declaration = declaration;
        v.id = id;
        v.cast = cast;
      }
      return true;
    });
  }

  const LocalValue* value(TSNode id) const {
    if (kind_of(id) != "identifier") {
      return nullptr;
    }
    const auto it = local_values.find(text(id));
    if (it == local_values.end() || it->second.bindings != 1) {
      return nullptr;
    }
    const auto& v = it->second;
    const auto scope = enclosing(v.id, ts_node_is_null(v.declaration) ? "lambda" : "scope_statement");
    // Do not infer a type from a later or out-of-scope declaration.
    if (ts_node_start_byte(v.id) > ts_node_start_byte(id) || !contains(scope, id)) {
      return nullptr;
    }
    return &v;
  }

  std::optional<int64_t> unsigned_width(TSNode type) const {
    if (kind_of(type) != "uint_type" && kind_of(type) != "identifier") {
      return std::nullopt;
    }
    auto s = text(type);
    if (s.size() < 2 || !s.starts_with('U') || !std::all_of(s.begin() + 1, s.end(), digit)) {
      return std::nullopt;
    }
    const auto bits = number(s.substr(1));
    return bits && *bits > 0 ? bits : std::nullopt;
  }

  // Only literal indices and increasing literal ranges; no masks, strides,
  // reductions, extensions, open endpoints, or dynamic offsets.
  std::optional<std::pair<int64_t, int64_t>> bit_window(TSNode node) const {
    if (kind_of(node) != "bit_selection" || !ts_node_is_null(field(node, "reduction")) || !ts_node_is_null(field(node, "extension"))) {
      return std::nullopt;
    }
    TSNode select{};
    children(node, [&](TSNode c, const char*) {
      if (kind_of(c) == "select") {
        select = c;
      }
    });
    const auto index = field(select, "index");
    if (ts_node_is_null(index)) {
      return std::nullopt;
    }
    std::vector<TSNode> parts;
    children(index, [&](TSNode c, const char*) {
      if (kind_of(c) != "comment" && ts_node_is_named(c)) {
        parts.push_back(c);
      }
    });
    if (kind_of(index) == "constant") {
      const auto bit = number(text(index));
      if (bit && *bit >= 0) {
        return std::pair{*bit, *bit + 1};
      }
    } else if (kind_of(index) == "expression_item" && parts.size() == 3) {
      const auto lo = number(text(parts[0])), hi = number(text(parts[2]));
      const auto op = text(parts[1]);
      if (lo && hi && *lo >= 0 && (op == "..<" || op == "..=")) {
        const auto end = *hi + (op == "..=" ? 1 : 0);
        if (end > *lo) {
          return std::pair{*lo, end};
        }
      }
    }
    return std::nullopt;
  }

  struct ArrayLane {
    TSNode array;
    int64_t index, count, width;
  };

  std::optional<ArrayLane> array_lane(TSNode node) const {
    if (kind_of(node) != "member_selection") {
      return std::nullopt;
    }
    const auto array = field(node, "argument"), select = field(node, "select");
    const auto v = value(array);
    const auto index = number(text(field(select, "index")));
    if (!v || !index) {
      return std::nullopt;
    }
    const auto type = field(v->cast, "type");
    const auto width = unsigned_width(field(type, "base"));
    const auto count = number(text(field(field(type, "length"), "index")));
    if (kind_of(type) != "array_type" || !width || !count || *count <= 0 || *index < 0 || *index >= *count) {
      return std::nullopt;
    }
    // Exactly one selector, rather than e.g. a[0][1].
    size_t selectors = 0;
    children(node, [&](TSNode c, const char*) { selectors += kind_of(c) == "select"; });
    return selectors == 1 ? std::optional<ArrayLane>{{array, *index, *count, *width}} : std::nullopt;
  }

  std::optional<int64_t> expression_width(TSNode node) const {
    if (kind_of(node) == "identifier") {
      if (const auto v = value(node)) {
        return unsigned_width(field(v->cast, "type"));
      }
    } else if (const auto lane = array_lane(node)) {
      return lane->width;
    } else if (const auto window = bit_window(node)) {
      return window->second - window->first;
    } else if (kind_of(node) == "function_call_expression") {
      return unsigned_width(field(node, "function"));
    }
    return std::nullopt;
  }

  // Casts are pure, but arbitrary calls/ref arguments/statement expressions
  // may mutate values between lanes and must never be collapsed.
  bool packing_value(TSNode node) const {
    const auto kind = kind_of(node);
    if (kind == "function_call_expression" && !unsigned_width(field(node, "function"))) {
      return false;
    }
    if (kind == "assignment" || kind == "arg_assignment" || kind == "ref_identifier" || kind == "scope_statement" || kind == "lambda" || kind == "if_expression"
        || kind == "match_expression" || kind == "attribute_set") {
      return false;
    }
    bool ok = true;
    children(node, [&](TSNode c, const char*) { ok = packing_value(c) && ok; });
    return ok;
  }

  bool simple_mut(const LocalValue& v) const {
    const auto decl = field(v.declaration, "decl");
    if (v.bindings != 1 || ts_node_is_null(decl) || text(decl) != "mut" || kind_of(ts_node_parent(v.declaration)) != "scope_statement") {
      return false;
    }
    // Preserve ordinary unsigned annotations. Custom constructors, attributes,
    // timing annotations and signed types require elaboration to reason about.
    return ts_node_is_null(v.cast) || (unsigned_width(field(v.cast, "type")) && text(v.cast) == ":" + std::string(text(field(v.cast, "type"))));
  }

  // Prove every occurrence is either a known LHS or a later read in this scope
  // and lambda. Any other assignment target, ref escape, capture or early read
  // disqualifies the recommendation (also covers destructuring/partial writes).
  bool later_reads(const LocalValue& v, TSNode scope, TSNode after, const std::vector<TSNode>& writes) const {
    size_t reads = 0;
    for (auto use : v.uses) {
      if (ts_node_eq(use, v.id)) {
        continue;
      }
      bool lhs = false;
      for (auto write : writes) {
        lhs = lhs || contains(field(write, "lvalue"), use);
      }
      if (lhs) {
        continue;
      }
      if (!contains(scope, use) || ts_node_start_byte(use) < ts_node_end_byte(after) || !ts_node_eq(enclosing(use, "lambda"), enclosing(v.id, "lambda"))) {
        return false;
      }
      for (auto p = ts_node_parent(use); !ts_node_is_null(p); p = ts_node_parent(p)) {
        const auto kind = kind_of(p);
        if (kind == "ref_identifier" || kind == "attribute_read" || (kind == "assignment" && contains(field(p, "lvalue"), use))) {
          return false;
        }
        if (ts_node_eq(p, scope)) {
          break;
        }
      }
      ++reads;
    }
    return reads > 0;
  }

  // Replacing a snapshot is safe only if both names keep their meanings. Reject
  // writes (including to a field), reference escapes, and loop/callable bindings.
  static bool ordinary_value_use(TSNode use, bool replacing) {
    for (auto item = use, p = ts_node_parent(use); !ts_node_is_null(p); item = p, p = ts_node_parent(p)) {
      const auto kind = kind_of(p);
      if (kind == "scope_statement") {
        break;
      }
      // A bare argument can bind by name. Substitution could select a different
      // formal, including in a generic call or a typed tuple constructor.
      if (replacing && (kind == "arg_tuple" || kind == "generic_type_list" || kind == "tuple")) {
        if (ts_node_start_byte(item) == ts_node_start_byte(use) && ts_node_end_byte(item) == ts_node_end_byte(use)) {
          return false;
        }
      }
      if (kind == "ref_identifier" || kind == "attribute_read" || kind == "typed_identifier" || kind == "timed_identifier" || kind == "function_definition_decl"
          || kind == "lambda" || (kind == "assignment" && contains(field(p, "lvalue"), use))) {
        return false;
      }
    }
    return true;
  }

  bool stable_source(const LocalValue& v) const {
    if (ts_node_is_null(v.declaration)) {
      const auto arg = ts_node_parent(v.id), args = ts_node_parent(arg);
      const auto sig = ts_node_parent(args);
      auto modifier = ts_node_prev_sibling(arg);
      while (kind_of(modifier) == "comment") {
        modifier = ts_node_prev_sibling(modifier);
      }
      if ((!ts_node_eq(field(sig, "input"), args) && kind_of(args) != "typed_identifier_list") || kind_of(modifier) == "ref" || kind_of(modifier) == "reg") {
        return false;
      }
    } else {
      const auto storage = text(field(v.declaration, "decl"));
      if (storage != "const" && storage != "mut") {
        return false;
      }
    }
    return std::ranges::all_of(v.uses, [&](TSNode use) { return ts_node_eq(use, v.id) || ordinary_value_use(use, false); });
  }

  // A write takes effect *after* its RHS. Compare static access paths,
  // skipping disjoint fields and mutually exclusive arms. Dynamic indices
  // may alias, so report the array as a whole rather than guessing a lane.
  void register_order(TSNode lambda) {
    for (const auto& [name, v] : local_values) {
      if (v.bindings != 1 || kind_of(field(field(v.declaration, "decl"), "storage")) != "reg_decl" || !ts_node_eq(enclosing(v.id, "lambda"), lambda)) {
        continue;
      }
      bool old = false, other = false;
      descend(v.declaration, [&](TSNode n) {
        if (kind_of(n) == "attribute_assignment" && text(field(n, "lvalue")) == "ordering") {
          const auto order = text(field(n, "rvalue"));
          old = order == "\"old\"";
          other = !old && order != "\"program\"";
        }
        return true;
      });
      if (other) {
        continue;
      }
      std::vector<std::pair<TSNode, Path>> writes;
      for (TSNode id : v.uses) {
        if (contains(v.declaration, id) || !ts_node_eq(enclosing(id, "lambda"), lambda)) {
          continue;
        }
        auto access = id;
        while (kind_of(ts_node_parent(access)) == "dot_expression") {
          access = ts_node_parent(access);
        }
        Path parts;
        if (!path(access, parts)) {
          continue;
        }
        const auto stmt = enclosing(id, "assignment");
        if (!ts_node_is_null(stmt) && contains(field(stmt, "lvalue"), id)) {
          if (text(field(stmt, "lvalue")).starts_with(name)) {
            writes.emplace_back(stmt, parts);
          }
          continue;
        }
        for (auto it = writes.rbegin(); it != writes.rend(); ++it) {
          const auto& [write, which] = *it;
          if (ts_node_end_byte(write) > ts_node_start_byte(id) || (!prefix(parts, which) && !prefix(which, parts))) {
            continue;
          }
          bool exclusive = false;
          auto branch = write;
          for (auto ancestor = ts_node_parent(write); !ts_node_is_null(ancestor) && !ts_node_eq(ancestor, lambda);
               branch = ancestor, ancestor = ts_node_parent(ancestor)) {
            if ((kind_of(ancestor) == "if_expression" || kind_of(ancestor) == "match_expression") && contains(ancestor, id) && !contains(branch, id)) {
              exclusive = true;
              break;
            }
          }
          if (exclusive) {
            continue;
          }
          Finding f{};
          f.rule = Rule::RegisterOrder;
          f.range = range(access, access);
          f.message = std::format("read of register '{}' follows a write on line {} ({})", name, ts_node_start_point(write).row + 1,
                                  old ? "old data" : "program order");
          f.hint = old ? "read the previous value before the update, then check every consumer before removing ordering=\"old\""
                       : "this read may see the same-cycle update; read before the write if the previous value was intended";
          related(f, write, "preceding register write");
          related(f, v.declaration, "register declared here");
          f.attributes = {
              {    "name",       std::string(name)},
              {"ordering", old ? "old" : "program"}
          };
          f.score = 1;
          candidates.push_back(std::move(f));
          break;
        }
      }
    }
  }

  void redundant_aliases(TSNode lambda) {
    // Reuse the def/use index, but count independently in sibling modules.
    // Nested lambdas stay in the index so captures and shadowing disqualify a name.
    index_values(lambda);
    if (options.register_order) {
      register_order(lambda);
    }
    std::unordered_map<std::string_view, bool> stable;
    for (const auto& [name, v] : local_values) {
      if (v.bindings != 1 || ts_node_is_null(v.declaration) || !ts_node_is_null(v.cast) || v.uses.size() < 2) {
        continue;
      }
      const auto decl = v.declaration, scope = ts_node_parent(decl), rhs = field(decl, "rvalue");
      const auto storage = text(field(decl, "decl"));
      if ((storage != "const" && storage != "mut") || kind_of(scope) != "scope_statement" || name.starts_with('`') || !ts_node_eq(field(decl, "lvalue"), v.id)
          || text(field(decl, "operator")) != "=" || (kind_of(rhs) != "identifier" && kind_of(rhs) != "dot_expression")) {
        continue;
      }
      Path parts;
      if (!path(rhs, parts)) {
        continue;
      }
      auto root = rhs;
      while (kind_of(root) == "dot_expression") {
        root = field(root, "item");
      }
      const auto source_value = value(root);
      const auto original = spelling(parts, parts.size());
      const auto reads = v.uses.size() - 1;
      if (!source_value || (reads > 2 && name.size() <= original.size()) || !later_reads(v, scope, decl, {})
          || !std::ranges::all_of(v.uses, [&](TSNode use) { return ts_node_eq(use, v.id) || ordinary_value_use(use, true); })) {
        continue;
      }
      auto [entry, inserted] = stable.try_emplace(text(root));
      if (inserted) {
        entry->second = !local_values.contains(std::format("`{}`", text(root))) && stable_source(*source_value);
      }
      if (!entry->second || local_values.contains(std::format("`{}`", name))) {
        continue;
      }
      Finding f{};
      f.rule = Rule::RedundantAlias;
      f.range = range(decl, decl);
      f.message = std::format("'{}' aliases '{}' and is read {} time{}{}", name, original, reads, reads == 1 ? "" : "s",
                              name.size() > original.size() ? "; the alias is longer than its source" : "");
      f.hint = std::format("use '{}' directly at the reads and remove the declaration", original);
      f.score = tokens(decl);
      f.attributes = {
          { "alias",     std::string(name)},
          {"source",              original},
          { "reads", std::to_string(reads)}
      };
      for (auto use : v.uses) {
        if (!ts_node_eq(use, v.id)) {
          related(f, use, "read of the alias");
        }
      }
      candidates.push_back(std::move(f));
    }
    local_values.clear();
  }

  void narrow_mut() {
    for (const auto& [name, v] : local_values) {
      if (!simple_mut(v) || kind_of(field(v.declaration, "rvalue")) != "constant") {
        continue;
      }
      TSNode write{};
      for (auto use : v.uses) {
        const auto parent = ts_node_parent(use);
        Path dst;
        if (plain_assignment(parent, dst) && dst.size() == 1 && dst.front() == name && ts_node_eq(field(parent, "lvalue"), use)) {
          if (!ts_node_is_null(write)) {
            write = {};
            break;
          }
          write = parent;
        }
      }
      if (ts_node_is_null(write) || kind_of(ts_node_parent(write)) != "scope_statement") {
        continue;
      }
      const auto scope = ts_node_parent(write), outer = ts_node_parent(v.declaration);
      if (ts_node_eq(scope, outer) || !contains(outer, scope) || ts_node_start_byte(write) < ts_node_end_byte(v.declaration)
          || !later_reads(v, scope, write, {write})) {
        continue;
      }
      // Prefix modifiers sit beside assignments, so check the preceding token.
      auto previous = ts_node_prev_sibling(write);
      while (kind_of(previous) == "comment") {
        previous = ts_node_prev_sibling(previous);
      }
      if (kind_of(previous) == "wrap" || kind_of(previous) == "sat") {
        continue;
      }
      Finding f{};
      f.rule = Rule::NarrowScopedMut;
      f.range = range(v.declaration, v.declaration);
      f.message = std::format("'{}' is assigned once and read only later in a narrower scope", name);
      f.hint = std::format("remove the outer declaration and replace the inner assignment with 'const {}{} = ...', preserving its value and type", name,
                           ts_node_is_null(v.cast) ? std::string_view{} : text(v.cast));
      f.score = tokens(v.declaration) + 1;
      f.attributes = {
          {       "variable",                                  std::string(name)},
          {"assignment_line", std::to_string(ts_node_start_point(write).row + 1)}
      };
      related(f, write, "single assignment; declare the const here");
      candidates.push_back(std::move(f));
    }
  }

  void bit_packing(const std::vector<Statement>& stmts) {
    for (size_t i = 0; i + 2 < stmts.size(); ++i) {
      const auto declaration = stmts[i].node;
      auto id = field(declaration, "lvalue");
      if (kind_of(id) == "typed_identifier") {
        id = field(id, "identifier");
      }
      const auto v = value(id);
      if (!v || !ts_node_eq(v->declaration, declaration) || !simple_mut(*v) || !ts_node_eq(stmts[i].start_node, declaration)) {
        continue;
      }
      std::vector<TSNode> writes;
      std::string packed, array;
      bool full_array = true;
      int64_t end = 0, array_count = 0;
      size_t j = i + 1;
      for (; j < stmts.size(); ++j) {
        const auto write = stmts[j].node, lhs = field(write, "lvalue"), rhs = field(write, "rvalue");
        const auto window = bit_window(lhs);
        const auto width = expression_width(rhs);
        if (kind_of(write) != "assignment" || !ts_node_eq(write, stmts[j].start_node) || !ts_node_is_null(field(write, "decl"))
            || !ts_node_is_null(field(write, "type")) || text(field(write, "operator")) != "=" || !window || text(field(lhs, "argument")) != text(id)
            || window->first != end || !width || *width != window->second - end || !packing_value(rhs)) {
          break;
        }
        const auto lane = array_lane(rhs);
        if (!lane || lane->index != static_cast<int64_t>(writes.size()) || (!array.empty() && text(lane->array) != array)) {
          full_array = false;
        } else {
          array = text(lane->array);
          array_count = lane->count;
        }
        packed += (packed.empty() ? "" : ", ");
        packed += text(rhs);
        writes.push_back(write);
        end = window->second;
      }
      if (writes.size() < 2) {
        continue;
      }
      const auto init = field(declaration, "rvalue");
      const auto declared_width = unsigned_width(field(v->cast, "type"));
      const auto init_width = expression_width(init);
      // Untyped zero has no preserved high bits; otherwise prove the complete
      // initialized/declared width is overwritten, including signedness.
      if ((declared_width && *declared_width != end) || (!declared_width && !(kind_of(init) == "constant" && number(text(init)) == 0) && init_width != end)
          || !packing_value(init) || !later_reads(*v, ts_node_parent(declaration), writes.back(), writes)) {
        continue;
      }
      const auto expression = full_array && array_count == static_cast<int64_t>(writes.size()) ? array + "#[..]" : "(" + packed + ")#[..]";
      Finding f{};
      f.rule = Rule::CompactBitPacking;
      f.range = range(declaration, writes.back());
      f.message = std::format("'{}' is assembled by {} contiguous writes covering all {} bits", text(id), writes.size(), end);
      f.hint = std::format("replace the declaration and bit writes with 'const {}{} = {}' (entry 0 occupies the low bits)", text(id),
                           ts_node_is_null(v->cast) ? std::format(":U{}", end) : std::string(text(v->cast)), expression);
      f.score = writes.size() * 5;
      f.attributes = {
          {"destination",         std::string(text(id))},
          { "lane_count", std::to_string(writes.size())},
          {       "bits",           std::to_string(end)},
          {    "packing",                    expression}
      };
      for (auto write : writes) {
        related(f, write, "contiguous, width-matched lane");
      }
      candidates.push_back(std::move(f));
      i = j - 1;
    }
  }

  void visit(TSNode node) {
    std::string_view kind = ts_node_type(node);
    if (kind == "ERROR" || ts_node_is_missing(node)) {
      if (parse_errors.size() < 8) {
        parse_errors.push_back(range(node, node));
      }
      return;
    }
    if (!ts_node_has_error(node)) {
      bundle_arguments(node);
      if (kind == "lambda") {
        resets(node);
      }
    }
    if (kind == "scope_statement" || kind == "description") {
      std::vector<Statement> stmts;
      std::string prefix;
      TSNode prefix_node{};
      children(node, [&](TSNode c, const char* field) {
        std::string_view ck = ts_node_type(c);
        if (ck == "comment") {
          return;
        }
        if (!ts_node_is_named(c)) {
          // wrap/sat live beside assignment nodes in the grammar. Preserve
          // these modifiers so narrowing policies never match one another.
          if (ck == "wrap" || ck == "sat") {
            prefix_node = c;
            prefix += ck;
          }
          return;
        }
        if (ts_node_has_error(c) || ts_node_is_missing(c) || ck == "ERROR" || (field && std::string_view(field) == "attributes")) {
          sequence(stmts);
          tuple_copies(stmts);
          bit_packing(stmts);
          stmts.clear();
          prefix.clear();
          prefix_node = {};
          return;
        }
        if (prefix.empty() && !ts_node_has_error(c)) {
          conditional(c);
        }
        Statement s{c, ts_node_is_null(prefix_node) ? c : prefix_node, 0, 0, {}};
        std::string shape = std::move(prefix);
        prefix.clear();
        prefix_node = {};
        fingerprint(c, shape, s);
        auto [it, inserted] = shapes.try_emplace(std::move(shape), shapes.size());
        (void)inserted;
        s.shape = it->second;
        stmts.push_back(std::move(s));
      });
      sequence(stmts);
      tuple_copies(stmts);
      bit_packing(stmts);
    }
    children(node, [&](TSNode c, const char*) {
      if (!ts_node_is_named(c) && !ts_node_is_missing(c)) {
        return;
      }
      if (std::string_view(ts_node_type(c)) == "comment") {
        directive(c, node);
      } else {
        visit(c);
      }
    });
  }

public:
  Detector(std::string_view src, const Options& opts) : source(src), options(opts) {}

  // ``clock`` / ``reset`` were reserved before the upper-case type rule; now the
  // types are `Clock`/`Reset` and `clock`/`reset` are ordinary names, so the
  // backticks are old style. One finding per word, at its first use.
  void unneeded_backticks(TSNode root) {
    std::map<std::string_view, std::vector<TSNode>> uses;
    descend(root, [&](TSNode n) {
      const auto k = kind_of(n);
      if (k == "ERROR") {
        return false;
      }
      if (k == "identifier") {
        const auto t = text(n);
        if (t == "`clock`" || t == "`reset`") {
          uses[t].push_back(n);
        }
        return false;
      }
      return true;
    });
    for (const auto& [word, nodes] : uses) {
      const auto bare = word.substr(1, word.size() - 2);
      Finding f{};
      f.rule = Rule::UnneededBacktick;
      f.range = range(nodes.front(), nodes.front());
      f.message = std::format("'{}' does not need backticks ({} use{}): '{}' is an ordinary name", word, nodes.size(), nodes.size() == 1 ? "" : "s", bare);
      f.hint = std::format("write '{}': only the type words '{}' are reserved since the upper-case type rule; backticked '{}' is old style", bare,
                           bare == "clock" ? "Clock" : "Reset", bare);
      f.attributes = {
          {"name",            std::string(bare)},
          {"uses", std::to_string(nodes.size())}
      };
      for (size_t i = 1; i < nodes.size() && i <= 8; ++i) {
        related(f, nodes[i], "another backticked use");
      }
      f.score = nodes.size();
      f.warning = true;
      candidates.push_back(std::move(f));
    }
  }

  Report run(TSNode root) {
    index_shapes(root);
    unneeded_backticks(root);
    std::unordered_map<std::string_view, size_t> io_names;
    track_ios(root, io_names);
    if (!ts_node_has_error(root)) {
      descend(root, [&](TSNode n) {
        if (kind_of(n) != "lambda") {
          return true;
        }
        redundant_aliases(n);
        return false;
      });
      index_values(root);
      narrow_mut();
    }
    visit(root);
    if (!allows.empty()) {
      std::erase_if(candidates, [&](const Finding& f) {
        const bool drop = allowed(f);
        suppressed += drop;
        return drop;
      });
    }
    std::sort(candidates.begin(), candidates.end(), [](const Finding& a, const Finding& b) {
      if (a.warning != b.warning) {
        return a.warning;  // --max-findings never hides a warning behind suggestions
      }
      if (a.score != b.score) {
        return a.score > b.score;
      }
      if (a.statements != b.statements) {
        return a.statements < b.statements;
      }
      if (a.range.start_byte != b.range.start_byte) {
        return a.range.start_byte < b.range.start_byte;
      }
      return a.rule < b.rule;
    });
    Report report;
    report.partial = ts_node_has_error(root);
    report.parse_errors = std::move(parse_errors);
    report.suppressed = suppressed;
    std::map<Rule, std::map<uint32_t, uint32_t>> occupied_by_rule;
    for (auto& f : candidates) {
      // The two repetition codes are one detector and retain their shared
      // overlap suppression; independent recommendations may overlap.
      const auto family = f.rule == Rule::LikelyUnrolledLoop ? Rule::RepeatedCode : f.rule;
      auto& occupied = occupied_by_rule[family];
      auto next = occupied.lower_bound(f.range.start_byte);
      if ((next != occupied.end() && next->first < f.range.end_byte) || (next != occupied.begin() && std::prev(next)->second > f.range.start_byte)) {
        continue;
      }
      occupied.emplace(f.range.start_byte, f.range.end_byte);
      ++report.total_findings;
      if (report.findings.size() < options.max_findings) {
        report.findings.push_back(std::move(f));
      }
    }
    return report;
  }
};

}  // namespace

std::string_view rule_name(Rule rule) {
  switch (rule) {
    case Rule::RepeatedCode                : return "repeated-code";
    case Rule::LikelyUnrolledLoop          : return "likely-unrolled-loop";
    case Rule::RegisterOrder               : return "register-order";
    case Rule::WholeTupleCopy              : return "whole-tuple-copy";
    case Rule::FlattenedBundleArguments    : return "flattened-bundle-arguments";
    case Rule::SingleDestinationConditional: return "single-destination-conditional";
    case Rule::HardcodedReset              : return "hardcoded-reset";
    case Rule::ResetPortType               : return "reset-port-type";
    case Rule::ClockPortType               : return "clock-port-type";
    case Rule::UnneededBacktick            : return "unneeded-backtick";
    case Rule::NarrowScopedMut             : return "narrow-scoped-mut";
    case Rule::RedundantAlias              : return "redundant-alias";
    case Rule::CompactBitPacking           : return "compact-bit-packing";
  }
  throw std::invalid_argument("unknown style rule");
}

Report analyze(std::string_view source, const Options& options) {
  if (options.min_repeats < 3 || options.max_block_statements == 0 || options.max_findings == 0) {
    throw std::invalid_argument("style requires at least three repetitions and positive limits");
  }
  if (source.size() > std::numeric_limits<uint32_t>::max()) {
    throw std::runtime_error("source exceeds Tree-sitter's 32-bit byte limit");
  }
  std::unique_ptr<TSParser, decltype(&ts_parser_delete)> parser(ts_parser_new(), ts_parser_delete);
  if (!parser || !ts_parser_set_language(parser.get(), tree_sitter_pyrope())) {
    throw std::runtime_error("cannot initialize the Pyrope Tree-sitter parser");
  }
  std::unique_ptr<TSTree, decltype(&ts_tree_delete)> tree(ts_parser_parse_string(parser.get(), nullptr, source.data(), static_cast<uint32_t>(source.size())),
                                                          ts_tree_delete);
  if (!tree) {
    throw std::runtime_error("Tree-sitter could not parse the source");
  }
  return Detector(source, options).run(ts_tree_root_node(tree.get()));
}

}  // namespace livehd::pyrope::style
