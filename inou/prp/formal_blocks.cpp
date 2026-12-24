// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "formal_blocks.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <sstream>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "prp_import.hpp"
#include "prpparse/ast.hpp"
#include "prpparse/parser.hpp"
#include "prpparse/prp_diag.hpp"
#include "prpparse/source_buffer.hpp"
#include "str_tools.hpp"

namespace livehd::formal_blocks {

namespace {

using prpparse::Ast;
using prpparse::Field;
using prpparse::Kind;

// `foo` == foo when the escaped text is plain identifier characters (the
// rule Prp2lnast::get_text applies): a node whose whole text is one such
// escaped name reads as the bare name; any larger node is untouched.
std::string_view text_of(std::string_view src, const Ast* n) {
  return str_tools::canonical_escaped_ident(src.substr(n->start_byte, n->end_byte - n->start_byte));
}

// A dotted chain with every plain escaped segment canonicalized (`` `top`.x ``
// -> `top.x`). A dot inside backticks belongs to its segment; a segment that
// genuinely needs its escape keeps it (and then fails is_dotted_path).
std::string canonical_dotted(std::string_view t) { return str_tools::canonical_escaped_path(t); }

int line_of(std::string_view src, uint32_t byte) {
  return 1 + static_cast<int>(std::count(src.begin(), src.begin() + std::min<size_t>(byte, src.size()), '\n'));
}

const Ast* find_field(const Ast* n, Field f) {
  for (const Ast* k : n->kids) {
    if (k->field == f) {
      return k;
    }
  }
  return nullptr;
}

// A dotted path "ident(.ident)+" — the shape a signal reference takes.
bool is_dotted_path(std::string_view t) {
  bool seen_dot = false;
  bool at_start = true;
  for (char c : t) {
    if (c == '.') {
      if (at_start) {
        return false;
      }
      seen_dot = true;
      at_start = true;
    } else if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
      at_start = false;
    } else {
      return false;
    }
  }
  return seen_dot && !at_start;
}

std::string sanitize(std::string_view path) {
  std::string out{"__p_"};
  for (char c : path) {
    out += (std::isalnum(static_cast<unsigned char>(c)) != 0) ? c : '_';
  }
  return out;
}

// One property statement's rewrite pass: find every maximal dot-chain rooted
// at a known alias, record it as a referenced input, and splice the generated
// identifier over its byte span. Nested function calls are out of the V2
// subset (a call INSIDE the condition — the outer assert/assume itself is the
// statement being processed).
struct Rewriter {
  std::string_view src;
  const absl::flat_hash_map<std::string, std::string>* aliases;  // alias -> target module ("" = top)
  absl::flat_hash_map<std::string, std::string>* path2ident;     // path -> ident (dedup)
  absl::flat_hash_set<std::string>* used_roots;                  // aliases this statement referenced
  std::vector<std::pair<uint32_t, uint32_t>> spans;              // replaced [start,end)
  std::vector<std::string> idents;                               // parallel to spans
  std::string error;

  void walk(const Ast* n) {
    if (!error.empty()) {
      return;
    }
    std::string_view kn = prpparse::kind_name(n->kind);
    // Nested calls (casts u8(x), reductions, …) are allowed: the statement is
    // compiled through the REAL Pyrope pipeline, which rejects anything a comb
    // cannot do — no need to pre-restrict here.
    if (kn == "dot_expression" || kn == "member_selection") {
      const std::string t = canonical_dotted(text_of(src, n));
      if (is_dotted_path(t)) {
        auto dot = t.find('.');
        std::string root(t.substr(0, dot));
        if (aliases->count(root) != 0) {
          used_roots->insert(root);
          std::string path(t.substr(dot + 1));
          auto it = path2ident->find(path);
          std::string id = it != path2ident->end() ? it->second : sanitize(path);
          path2ident->emplace(path, id);
          spans.emplace_back(n->start_byte, n->end_byte);
          idents.push_back(std::move(id));
          return;  // maximal chain consumed — do not recurse into it
        }
      }
    }
    if (kn == "identifier") {
      std::string t(text_of(src, n));
      if (aliases->count(t) != 0) {
        error = "a bare design alias ('" + t + "') is not a signal — reference a dotted path like " + t + ".<signal>";
        return;
      }
    }
    for (const Ast* k : n->kids) {
      walk(k);
    }
  }
};

// `const X = import("f.mod")` / `mut X = <alias-or-module>`: register the
// alias with the target module it names ("" = the verified top). The statement
// text is regex-free string surgery on an already-parsed declaration, so the
// shapes are trusted loose. Works for FILE-level bindings (the canonical
// `const top = import(...)` above the blocks) and block-body ones alike.
bool parse_alias_binding(std::string_view stmt_text, absl::flat_hash_map<std::string, std::string>& alias_target, std::string& error) {
  auto trim = [](std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
      s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
      s.remove_suffix(1);
    }
    return s;
  };
  std::string_view t = trim(stmt_text);
  bool is_decl = false;
  for (std::string_view kw : {"const ", "mut "}) {
    if (t.substr(0, kw.size()) == kw) {
      t = trim(t.substr(kw.size()));
      is_decl = true;
      break;
    }
  }
  if (!is_decl) {
    return false;
  }
  auto eq = t.find('=');
  if (eq == std::string_view::npos) {
    error = "formal-block declarations must be alias bindings (const X = import(...) / mut X = <alias>)";
    return true;
  }
  std::string name(str_tools::canonical_escaped_ident(trim(t.substr(0, eq))));
  std::string target;
  std::string_view rhs = str_tools::canonical_escaped_ident(trim(t.substr(eq + 1)));
  if (rhs.substr(0, 7) == "import(") {
    // import("file.mod") — the target is the imported entity (post-'.' tail).
    auto q1 = rhs.find('"');
    auto q2 = q1 == std::string_view::npos ? std::string_view::npos : rhs.find('"', q1 + 1);
    if (q2 == std::string_view::npos) {
      error = "malformed import(...) in formal block";
      return true;
    }
    std::string spec(rhs.substr(q1 + 1, q2 - q1 - 1));
    auto dot = spec.rfind('.');
    // "file.mod" imports entity mod; a bare "file" imports the whole file —
    // the driver resolves "" against the verified top either way.
    target = dot == std::string::npos ? std::string{} : spec.substr(dot + 1);
  } else if (auto it = alias_target.find(std::string(rhs)); it != alias_target.end()) {
    target = it->second;  // secondary alias of an existing alias: same target
  } else if (is_dotted_path(rhs) || rhs.find('(') != std::string_view::npos) {
    error = "formal-block alias RHS must be import(...), a prior alias, or a module name";
    return true;
  } else if (!rhs.empty()) {
    target = std::string(rhs);  // bare module name (same-file target)
  }
  if (!name.empty()) {
    alias_target.insert_or_assign(std::move(name), std::move(target));
  }
  return true;
}

Block build_block(std::string_view src, const std::string& path, const Ast* fnode, const absl::flat_hash_map<std::string, std::string>& file_aliases,
                  bool allow_nocheck) {
  Block b;
  b.line = line_of(src, fnode->start_byte);
  if (const Ast* name = find_field(fnode, Field::f_name)) {
    b.name = canonical_dotted(text_of(src, name));  // `cnt`.`bounded` == cnt.bounded
  }
  const Ast* code = find_field(fnode, Field::f_code);
  if (code == nullptr) {
    b.error = path + ":" + std::to_string(b.line) + ": formal block has no body";
    return b;
  }
  absl::flat_hash_map<std::string, std::string> alias_target = file_aliases;  // file-scope bindings visible in-block
  absl::flat_hash_map<std::string, std::string> path2ident;
  absl::flat_hash_set<std::string> used_roots;
  for (const Ast* stmt : code->kids) {
    std::string_view kn = prpparse::kind_name(stmt->kind);
    if (kn == "comment") {
      continue;
    }
    const int sline = line_of(src, stmt->start_byte);
    std::string stext(text_of(src, stmt));
    auto err = [&](const std::string& why) { b.error = path + ":" + std::to_string(sline) + ": " + why; };

    if (kn == "declaration_statement" || kn == "assignment") {
      std::string e;
      if (parse_alias_binding(stext, alias_target, e)) {
        if (!e.empty()) {
          err(e);
          return b;
        }
        continue;
      }
      err("unsupported statement in formal block (V2: alias bindings and assert/assume/assert_always only)");
      return b;
    }

    // Property statement: an assert/assume/assert_always call.
    std::string callee;
    if (!stext.empty() && stext.front() == '`') {
      // An escaped callee (`` `assert`(...) ``) is the same builtin.
      if (const auto close = stext.find('`', 1); close != std::string::npos) {
        callee = std::string(str_tools::canonical_escaped_ident(std::string_view(stext).substr(0, close + 1)));
      }
    } else {
      for (char c : stext) {
        if (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_') {
          callee += c;
        } else {
          break;
        }
      }
    }
    const bool nocheck = callee == "assume_nocheck" || callee == "assume_nocheck_formal" || callee == "assume_nocheck_synth";
    if (callee != "assert" && callee != "assume" && callee != "assert_always" && !(allow_nocheck && nocheck)) {
      // Only advertise the forms THIS caller accepts (a nocheck rejection that
      // lists assume_nocheck* as supported is self-contradictory guidance).
      err(allow_nocheck ? "unsupported statement in formal block (alias bindings and "
                          "assert/assume/assert_always/assume_nocheck only; got '"
                              + callee + "')"
                        : "unsupported statement in formal block (alias bindings and assert/assume/assert_always only; got '" + callee + "')");
      return b;
    }
    Rewriter rw{src, &alias_target, &path2ident, &used_roots, {}, {}, {}};
    rw.walk(stmt);
    if (!rw.error.empty()) {
      err(rw.error);
      return b;
    }
    // Splice the replacements (already in walk order; sort by start to be safe).
    std::vector<size_t> order(rw.spans.size());
    for (size_t i = 0; i < order.size(); ++i) {
      order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t c) { return rw.spans[a].first < rw.spans[c].first; });
    std::string out;
    uint32_t pos = stmt->start_byte;
    for (size_t i : order) {
      out += src.substr(pos, rw.spans[i].first - pos);
      out += rw.idents[i];
      pos = rw.spans[i].second;
    }
    out += src.substr(pos, stmt->end_byte - pos);
    std::sort(rw.idents.begin(), rw.idents.end());
    rw.idents.erase(std::unique(rw.idents.begin(), rw.idents.end()), rw.idents.end());
    b.stmts.push_back(Stmt{std::move(out), std::move(rw.idents), sline});
  }
  // The block's target module = the (unique) target of the aliases it USED.
  for (const auto& root : used_roots) {
    const std::string& t = alias_target.at(root);
    if (t.empty()) {
      continue;
    }
    if (!b.target.empty() && b.target != t) {
      b.error = path + ":" + std::to_string(b.line) + ": block references two different target modules ('" + b.target + "' and '" + t + "')";
      return b;
    }
    b.target = t;
  }
  for (const auto& [p, id] : path2ident) {
    b.inputs.push_back(Input{id, p});
  }
  std::sort(b.inputs.begin(), b.inputs.end(), [](const Input& a, const Input& c) { return a.ident < c.ident; });
  return b;
}

// The import spelling (`file.mod`) behind each alias; a bare same-file lambda
// name stands for itself.
using Specs = absl::flat_hash_map<std::string, std::string>;

void note_spec(std::string_view src, const Ast* stmt, Specs& specs) {
  const Ast* lv = find_field(stmt, Field::f_lvalue);
  const Ast* rv = find_field(stmt, Field::f_rvalue);
  if (lv == nullptr || rv == nullptr) {
    return;
  }
  const std::string name(str_tools::canonical_escaped_ident(text_of(src, lv)));
  std::string rhs(text_of(src, rv));
  if (rhs.starts_with("import(")) {
    const auto a = rhs.find_first_of("\"'");
    const auto b = a == std::string::npos ? a : rhs.find(rhs[a], a + 1);
    if (b != std::string::npos) {
      specs[name] = rhs.substr(a + 1, b - a - 1);
    }
    return;
  }
  rhs = rhs.substr(0, rhs.find('<'));  // `core<C=…>`: the facts hold for every specialization
  const auto it = specs.find(rhs);
  specs.insert_or_assign(name, it != specs.end() ? std::string(it->second) : rhs);
}

// The file and lambda a spec names, seen from `path`.
std::pair<std::string, std::string> resolve_spec(const std::string& path, const std::string& spec) {
  const auto dot = spec.rfind('.');
  if (dot == std::string::npos) {
    return {path, spec};
  }
  livehd::prp_import::Resolver resolver;
  return {resolver.find(livehd::prp_import::dir_of(path), spec.substr(0, dot)), spec.substr(dot + 1)};
}

bool has_kind(const Ast* n, std::initializer_list<Kind> kinds) {
  if (std::find(kinds.begin(), kinds.end(), n->kind) != kinds.end()) {
    return true;
  }
  return std::any_of(n->kids.begin(), n->kids.end(), [&](const Ast* k) { return has_kind(k, kinds); });
}

std::string read_file(const std::string& path) {
  if (const auto text = prp_library::source(path)) {
    return std::string(*text);
  }
  std::ifstream f(path);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

const Ast* find_lambda(prpparse::Parser& parser, std::string_view src, const std::string& lambda) {
  while (const Ast* top = parser.parse_next()) {
    const Ast* name = top->kind == prpparse::Kind::lambda ? find_field(top, Field::f_name) : nullptr;
    if (name != nullptr && str_tools::canonical_escaped_ident(text_of(src, name)) == lambda) {
      return top;
    }
  }
  return nullptr;
}

}  // namespace

bool declares(const std::string& file, const std::string& lambda) {
  const std::string src = read_file(file);
  try {
    prpparse::Source_buffer buf(file, src);
    prpparse::Parser parser(buf);
    return find_lambda(parser, src, lambda) != nullptr;
  } catch (const prpparse::Parse_error&) {  // the compile reports it
    return false;
  }
}

bool has_contract(const std::string& file, const std::string& lambda) {
  const std::string src = read_file(file);
  if (!src.contains("ensures") && !src.contains("requires") && !src.contains("token") && !src.contains("serves") && !src.contains("uses")) {
    return false;
  }
  try {
    prpparse::Source_buffer buf(file, src);
    prpparse::Parser parser(buf);
    const Ast* top = find_lambda(parser, src, lambda);
    return top != nullptr && has_kind(top, {Kind::contract_clause, Kind::token_declaration, Kind::protocol_clause});
  } catch (const prpparse::Parse_error&) {  // the compile reports it
    return false;
  }
}

namespace {

// The unique spec a block is about ("" when it uses none or several).
std::string block_spec(std::string_view src, const Ast* code, Specs& specs) {
  absl::flat_hash_set<std::string> used;
  const auto walk = [&](const auto& self, const Ast* n) -> void {
    if (n->kind == Kind::dot_expression && !n->kids.empty()) {
      if (const auto it = specs.find(std::string(str_tools::canonical_escaped_ident(text_of(src, n->kids.front())))); it != specs.end()) {
        used.insert(it->second);
      }
    }
    for (const Ast* k : n->kids) {
      self(self, k);
    }
  };
  for (const Ast* k : code->kids) {
    if (find_field(k, Field::f_decl) != nullptr) {
      note_spec(src, k, specs);
    } else {
      walk(walk, k);
    }
  }
  return used.size() == 1 ? *used.begin() : std::string{};
}

// Helpers are spliced into the design after stripping the instance alias.
// Leave writes to the ordinary block validator, which rejects them. Tuple
// fields use assignment syntax too, but do not write the enclosing scope.
bool writes_design(const Ast* n, Kind parent) {
  if (n->kind == Kind::assignment && parent != Kind::tuple && find_field(n, Field::f_decl) == nullptr) {
    return true;
  }
  return std::ranges::any_of(n->kids, [&](const Ast* k) { return writes_design(k, n->kind); });
}

bool is_helper(std::string_view src, const std::string& path, const Ast* fnode, Specs specs) {
  const Ast* code = find_field(fnode, Field::f_code);
  if (code == nullptr || text_of(src, code).contains("assume_nocheck") || writes_design(code, fnode->kind)) {
    return false;
  }
  const auto spec = block_spec(src, code, specs);
  if (spec.empty()) {
    return false;
  }
  const auto [file, lambda] = resolve_spec(path, spec);
  return !file.empty() && has_contract(file, lambda);
}

}  // namespace

std::pair<std::string, std::string> resolve_import(const std::string& importer, const std::string& spec) { return resolve_spec(importer, spec); }

std::vector<std::string> helper_statements(const std::string& path, const std::string& design_file, const std::string& lambda) {
  std::vector<std::string> out;
  const std::string src = read_file(path);
  if (!src.contains("formal")) {
    return out;
  }
  std::error_code ec;
  try {
    prpparse::Source_buffer buf(path, src);
    prpparse::Parser parser(buf);
    Specs file_specs;
    while (const Ast* top = parser.parse_next()) {
      if (find_field(top, Field::f_decl) != nullptr) {
        note_spec(src, top, file_specs);
        continue;
      }
      if (top->kind != Kind::formal_statement || !is_helper(src, path, top, file_specs)) {
        continue;
      }
      Specs specs = file_specs;
      const Ast* code = find_field(top, Field::f_code);
      const auto spec = block_spec(src, code, specs);
      const auto [file, target] = resolve_spec(path, spec);
      if (target != lambda || !std::filesystem::equivalent(file, design_file, ec)) {
        continue;
      }
      const auto text = [&](const Ast* n) {
        std::string t;
        uint32_t pos = n->start_byte;
        const auto walk = [&](const auto& self, const Ast* k) -> void {
          if (k->kind == Kind::dot_expression && k->kids.size() > 1 && k->kids[0]->kind == Kind::identifier
              && specs.contains(str_tools::canonical_escaped_ident(text_of(src, k->kids[0])))) {
            t += src.substr(pos, k->start_byte - pos);
            pos = k->kids[1]->start_byte;
          }
          for (const Ast* c : k->kids) {
            self(self, c);
          }
        };
        walk(walk, n);
        t += src.substr(pos, n->end_byte - pos);
        return t;
      };
      for (const Ast* stmt : code->kids) {
        const std::string_view kn = prpparse::kind_name(stmt->kind);
        if (kn == "comment" || find_field(stmt, Field::f_decl) != nullptr) {
          continue;
        }
        const Ast* branch = kn == "expression_item" && stmt->kids.size() == 1 ? stmt->kids.front() : stmt;
        if (branch->kind != Kind::if_expression) {
          out.push_back(text(stmt));
          continue;
        }
        std::string before;  // the conditions of the branches above
        std::string cond;
        for (const Ast* k : branch->kids) {
          if (k->field == Field::f_condition) {
            cond = "(" + text(k) + ")";
            continue;
          }
          if (k->kind != Kind::scope_statement) {
            continue;
          }
          const auto guard = before + (before.empty() || cond.empty() ? "" : " and ") + cond;
          for (const Ast* s : k->kids) {
            if (s->kind != Kind::comment) {
              out.push_back("if " + guard + " {\n" + text(s) + "\n}");
            }
          }
          before += (before.empty() ? "!" : " and !") + cond;
          cond.clear();
        }
      }
    }
  } catch (const prpparse::Parse_error&) {  // `extract` reports it
  }
  return out;
}

std::vector<Block> extract(const std::string& path, bool allow_nocheck) {
  std::vector<Block> out;
  std::ifstream f(path);
  if (!f) {
    Block b;
    b.error = path + ": cannot read file";
    out.push_back(std::move(b));
    return out;
  }
  std::stringstream ss;
  ss << f.rdbuf();
  const std::string src = ss.str();

  try {
    prpparse::Source_buffer buf(path, src);
    prpparse::Parser parser(buf);
    // File-scope alias bindings (`const top = import("file.mod")` ABOVE the
    // blocks — the canonical sidecar shape) are visible to every later block.
    absl::flat_hash_map<std::string, std::string> file_aliases;
    Specs file_specs;
    while (const Ast* top = parser.parse_next()) {
      std::string_view kn = prpparse::kind_name(top->kind);
      if (kn == "declaration_statement" || kn == "assignment") {
        std::string e;  // non-binding declarations are design code — ignore quietly
        (void)parse_alias_binding(text_of(src, top), file_aliases, e);
        note_spec(src, top, file_specs);
        continue;
      }
      if (kn != "formal_statement") {
        continue;
      }
      if (is_helper(src, path, top, file_specs)) {
        Block b;
        b.helper = true;
        b.line = line_of(src, top->start_byte);
        b.name = canonical_dotted(text_of(src, find_field(top, Field::f_name)));
        out.push_back(std::move(b));
        continue;
      }
      // parse_next() recycles the arena on the NEXT call, so build now.
      out.push_back(build_block(src, path, top, file_aliases, allow_nocheck));
    }
  } catch (const prpparse::Parse_error& pe) {
    Block b;
    b.error = path + ": parse error: " + std::string(pe.what());
    out.push_back(std::move(b));
  }
  return out;
}

}  // namespace livehd::formal_blocks
