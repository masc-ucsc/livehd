// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// Goals of the formal contracts (docs pyrope/16-formal_contracts), only for
// `lhd formal verify` (Prp2lnast::set_contract_goals). Every other build drops
// the contracts (prp2lnast_contracts.cpp) and its hardware never sees them.
//
// Each clause and each hop of a token becomes ordinary Pyrope in the lambda it
// belongs to: ghost registers, and `assert`/`assume` statements. The engine
// needs no new notion, and an instance is checked in its own context.
//
//   stage        an occupied bit, and the values the token carries
//   order, one   a queue of at most `max` entries, oldest first
//   tag          one bit per tag, and the values of one arbitrary tag: a
//                register that is never written, so the proof covers them all
//                (every tag has its entry when a claim indexes the token or is
//                assumed)
//
// Everything is read at the end of the scope that declares the token, when each
// wire and variable has its final value. A register means the value the cycle
// started with, whatever the body wrote since.
//
// What cannot be expressed yet is an OPEN goal: a `contract-goal-open` warning
// with its name and reason. It is never counted as proven.

#include <algorithm>
#include <bit>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "diag.hpp"
#include "formal_blocks.hpp"
#include "prp2lnast.hpp"
#include "prpparse/parser.hpp"
#include "prpparse/prp_diag.hpp"
#include "prpparse/source_buffer.hpp"
#include "str_tools.hpp"

using prpparse::Ast;
using prpparse::Field;
using prpparse::Kind;

namespace {

const Ast* kid(const Ast* n, Field f) {
  for (const Ast* k : n->kids) {
    if (k->field == f) {
      return k;
    }
  }
  return nullptr;
}

const Ast* kid(const Ast* n, Kind kind) {
  for (const Ast* k : n->kids) {
    if (k->kind == kind) {
      return k;
    }
  }
  return nullptr;
}

constexpr int k_default_max = 8;  // entries of an `order` model; `::[max=N]` changes it

bool g_goals = false;
std::string g_top;
std::vector<std::string> g_helpers;

}  // namespace

void Prp2lnast::set_contract_goals(bool on, std::string_view top, std::vector<std::string> helper_files) {
  g_goals = on;
  g_top = top;
  g_helpers = std::move(helper_files);
}
bool Prp2lnast::contract_goals() { return g_goals; }

std::string Prp2lnast::contract_goals_key() {
  if (!g_goals) {
    return {};
  }
  std::string key = "contract_goals|" + g_top;
  for (const auto& file : g_helpers) {
    std::ifstream f(file);
    std::stringstream ss;
    ss << f.rdbuf();
    key += "|" + file + "|" + ss.str();
  }
  return key;
}

class Contract_goals {
public:
  Contract_goals(Prp2lnast& p, Ast* lambda) : p_(p), lambda_(lambda) {}

  // Reads the contract of the lambda; `apply` adds the goals once the contract
  // syntax is out of the tree.
  void build();
  void apply();

private:
  using Point = Prp2lnast::Contract_point;
  using Token = Prp2lnast::Contract_token;

  struct Decl {
    const Ast* stmt = nullptr;  // null: a port or a loop variable
    const Ast* scope = nullptr;
    std::string type;
    std::string home_token;
    std::string home_point;
    bool is_reg = false;
    bool reads_old = false;
    bool comptime = false;
    bool is_input = false;
    bool is_output = false;
  };
  // A value a token carries from the point it is homed at.
  struct Value {
    std::string expr;  // at its home, in the current cycle
    std::string type;  // declared type, or empty
    size_t home = 0;
    std::set<size_t> at;  // points that read it later
  };
  struct Tok {
    Token t;
    const Ast* scope = nullptr;
    bool signature = false;
    std::string label;  // how the user names it: `mem.tx` for the token of a protocol
    std::string attrs;  // `clock_pin=…` for its registers
    int max = k_default_max;
    std::vector<Value> values;
    bool indexed = false;  // some claim reads `t[tag]`
    bool assumed = false;  // some claim about it is used as a fact

    [[nodiscard]] int depth(size_t point) const { return t.points[point].pair == "one" ? 1 : max; }
  };
  struct Claim {
    const Ast* node = nullptr;  // where diagnostics point
    const Ast* cond = nullptr;
    const Ast* scope = nullptr;
    std::string token;  // empty: one cycle
    std::string kind;   // requires, ensures, assert, assume
    std::string name;
    std::string self;
    bool on_decl = false;
    bool environment = false;  // the other side owes it
  };
  // `serves m = p<G=..>(a=(..), d=(..))`: one use of a protocol.
  struct Link {
    std::string name;
    std::string file;    // of the protocol
    std::string prefix;  // of its import: `TileLink.`
    std::string_view src;
    std::map<std::string, std::string> generics;
    std::map<std::string, std::map<std::string, const Ast*>> ports;
    std::map<std::string, std::string> points;  // port -> `token.point`
    std::set<std::string> lambdas;
  };
  struct Edit {
    const Ast* scope;
    const Ast* after;  // null: at the end
    Ast* stmt;
    bool front = false;
    std::string after_decl;  // or: after the declaration of this name
  };
  struct Open {
    std::string why;
  };

  Prp2lnast& p_;
  Ast* lambda_;
  Ast* code_ = nullptr;
  std::string lambda_name_;
  std::string lambda_kind_;
  std::map<std::string, std::vector<Decl>> decls_;
  std::map<const Ast*, const Ast*> scope_parent_;
  std::vector<Tok> toks_;
  std::vector<Claim> claims_;
  std::vector<Edit> edits_;
  std::set<std::string> snapshots_;
  std::map<std::string, int> unnamed_;
  std::set<std::string> guards_;              // when the values just rendered are the followed tag's
  std::set<std::string> dead_links_;          // protocol uses that could not be expanded
  std::map<std::string, std::string> links_;  // `mem.tx` -> the token of that use of the protocol

  [[nodiscard]] std::string raw(const Ast* n) const { return std::string(p_.get_text(TSNode{const_cast<Ast*>(n), p_.prp_buf.get()})); }
  [[nodiscard]] std::string word(const Ast* n) const { return p_.contract_text(n); }

  void open(const Ast* at, const std::string& name, std::string_view why) {
    livehd::diag::warn("inou.prp", "contract-goal-open", "unsupported")
        .msg("open goal: `{}.{}` is not checked: {}", lambda_name_, name, why)
        .emit();
    (void)at;
  }

  void collect_ports(const Ast* sig);
  void collect_scope(const Ast* scope, const Ast* parent);
  void collect_stmt(const Ast* s, const Ast* scope);
  void add_token(const Ast* decl, const Ast* scope, bool signature);
  void add_claim(const Ast* call, const Ast* select, const Ast* args, const Ast* scope, std::string kind, std::string self, bool on_decl);
  void expand_protocol(const Ast* clause);
  std::string substitute(const Ast* n, Link& l);
  std::string port_field(Link& l, const std::string& port, const std::string& field);
  void add_helpers();
  void add_helper_stmt(const Ast* s);
  void lower_token(Tok& t);
  void lower_claim(const Claim& c);

  [[nodiscard]] const Decl* lookup(std::string_view name, const Ast* scope) const {
    const auto it = decls_.find(std::string(name));
    if (it == decls_.end()) {
      return nullptr;
    }
    for (const Ast* s = scope;; s = scope_parent_.at(s)) {
      for (const auto& d : it->second) {
        if (d.scope == s) {
          return &d;
        }
      }
      if (s == nullptr) {
        return nullptr;
      }
    }
  }
  [[nodiscard]] Tok* token_named(std::string_view n) {
    for (auto& t : toks_) {
      if (t.t.name == n) {
        return &t;
      }
    }
    return nullptr;
  }

  // `mem.tx.resp` is the point `resp` of the token `tx` of the protocol use `mem`.
  [[nodiscard]] std::string linked(const std::string& path) const {
    for (const auto& [user, name] : links_) {
      if (path_in(path, user)) {
        return name + path.substr(user.size());
      }
    }
    return path;
  }
  [[nodiscard]] bool names_token(const std::string& path) {
    const auto p = linked(path);
    return token_named(p.substr(0, p.find('.'))) != nullptr || dead_links_.contains(p.substr(0, p.find('.')));
  }

  // ── expressions ──────────────────────────────────────────────────────────
  // How the operands of one expression are read.
  struct Read {
    Tok* tok = nullptr;       // per token: null for one cycle
    size_t point = 0;         // the point the claim is checked at
    bool strict = false;      // an operand with no home is an error of the claim
    bool measure = false;     // first pass: find the latest point
    size_t latest = 0;
    bool any_home = false;
    bool nested = false;      // inside a scope below the token's: no carried values
    std::string self;
    const Ast* scope = nullptr;
  };
  std::string render(const Ast* n, Read& r);
  std::string operand(const Ast* n, const std::string& path, Read& r);
  [[nodiscard]] std::optional<std::string> dotted(const Ast* n) const;
  [[nodiscard]] std::string current(const std::string& path, const Ast* scope);
  std::optional<std::string> model(const std::string& path, std::string_view what, const std::string& index, Read& r);
  [[nodiscard]] std::optional<size_t> home_of(const Tok& t, const std::string& path, const Ast* scope) const;
  [[nodiscard]] static bool path_in(const std::string& path, const std::string& root) {
    return path == root || (path.size() > root.size() && path.starts_with(root) && path[root.size()] == '.');
  }

  // The declared type behind a path: of a name, or of a field of a tuple type
  // written out where the name is declared. Empty when it is not there.
  [[nodiscard]] std::string type_of(const std::string& path, const Ast* scope) const {
    size_t dot = path.find('.');
    const auto* d = lookup(path.substr(0, dot), scope);
    std::string type = d == nullptr ? std::string{} : d->type;
    while (dot != std::string::npos && !type.empty()) {
      const auto end = path.find('.', dot + 1);
      const auto field = path.substr(dot + 1, end == std::string::npos ? end : end - dot - 1);
      std::string found;
      if (type.front() == '(' && type.back() == ')') {
        int depth = 0;
        size_t from = 1;
        for (size_t i = 1; i < type.size(); ++i) {
          if (depth == 0 && (type[i] == ',' || i + 1 == type.size())) {
            auto item = type.substr(from, i - from);
            item.erase(0, std::min(item.find_first_not_of(" \n\t"), item.size()));
            if (item.starts_with(field + ":")) {
              found = item.substr(field.size() + 1);
              found.resize(found.find_last_not_of(" \n\t") + 1);
            }
            from = i + 1;
          } else if (type[i] == '(' || type[i] == '[') {
            ++depth;
          } else if (type[i] == ')' || type[i] == ']') {
            --depth;
          }
        }
      }
      type = found.contains('=') && !found.contains("(bits=") ? std::string{} : found;  // a field with a default
      dot = end;
    }
    return type;
  }

  size_t value_index(Tok& t, const std::string& expr, size_t home, const std::string& type) {
    for (size_t i = 0; i < t.values.size(); ++i) {
      if (t.values[i].home == home && t.values[i].expr == expr) {
        return i;
      }
    }
    t.values.push_back(Value{.expr = expr, .type = type, .home = home, .at = {}});
    return t.values.size() - 1;
  }
  [[nodiscard]] static bool follows_one(const Tok& t, size_t point) { return !t.indexed && !t.assumed && point + 1 == t.t.points.size(); }
  // The values of all tags side by side in one register: a memory costs a proof
  // much more. Only for integers, whose width is known.
  [[nodiscard]] static bool packs(const Tok& t, size_t v, size_t point) {
    const auto& type = t.values[v].type;
    const bool sized = type.size() > 1 && (type[0] == 'U' || type[0] == 'S' || type[0] == 'I')
                       && std::all_of(type.begin() + 1, type.end(), [](char c) { return c >= '0' && c <= '9'; });
    return !t.indexed && !follows_one(t, point) && (sized || type.starts_with("Unsigned(") || type.starts_with("Signed("));
  }
  std::string value_at(Tok& t, size_t v, size_t point) {
    auto& val = t.values[v];
    for (size_t q = val.home + 1; q <= point; ++q) {
      val.at.insert(q);
    }
    if (point == val.home) {
      return std::format("{}_v{}", pre(t), v);
    }
    const auto& pair = t.t.points[point].pair;
    const auto here = std::format("{}_v{}", pre(t, point), v);
    if (pair == "stage") {
      return here;
    }
    if (pair == "tag") {
      if (follows_one(t, point)) {
        guards_.insert(std::format("{0}_tag != {0}_any", pre(t, point)));
        return std::format("(if {}_set#[{}_tag] != 0 {{ {} }} else {{ {} }})", pre(t, point), pre(t, point), here, value_at(t, v, point - 1));
      }
      if (packs(t, v, point)) {
        return std::format("(if {0}_set#[{0}_tag] != 0 {{ {0}_r{1} }} else {{ {2} }})", pre(t, point), v, value_at(t, v, point - 1));
      }
      return std::format("(if {0}_set#[{0}_tag] != 0 {{ {1}[{0}_tag] }} else {{ {2} }})", pre(t, point), here, value_at(t, v, point - 1));
    }
    return std::format("(if {}_len != 0 {{ {}_0 }} else {{ {} }})", pre(t, point), here, value_at(t, v, point - 1));
  }
  // The value of the `data` of the point before `point`: what an entry holds.
  std::optional<size_t> data_value(Tok& t, size_t point) {
    for (size_t q = point; q-- > 0;) {
      const auto& f = t.t.points[q].fields;
      if (const auto it = f.find("data"); it != f.end()) {
        Read r{.scope = t.scope};
        std::string type;
        if (const auto path = dotted(it->second)) {
          if (const auto* d = lookup(*path, t.scope)) {
            type = d->type;
          }
        }
        return value_index(t, render(it->second, r), q, type);
      }
    }
    return std::nullopt;
  }

  static std::string pre(const Tok& t) { return "__ct_" + t.t.name; }
  static std::string pre(const Tok& t, size_t point) { return "__ct_" + t.t.name + "_" + t.t.points[point].name; }

  // ── statements ───────────────────────────────────────────────────────────
  void add(const Ast* scope, const std::string& text, const Ast* at, const Ast* after = nullptr, bool front = false) {
    Ast* s = p_.parse_synth(text, at, /*as_statement=*/true);
    edits_.push_back(Edit{.scope = scope, .after = after, .stmt = s, .front = front});
  }
  void check(const Ast* scope, std::string_view verb, const std::string& cond, const std::string& name, const Ast* at) {
    add(scope, std::format("{}({}, \"{}\")", verb, cond, name), at);
  }
  [[nodiscard]] bool is_top() const {
    if (!p_.contract_scopes_.empty()) {
      return false;  // nested lambda
    }
    if (!g_top.empty()) {
      return g_top == lambda_name_ || g_top == std::format("{}.{}", p_.lnast->get_top_module_name(), lambda_name_);
    }
    // Without --top the driver accepts only a sole module. An inlined
    // generic can contribute goals to that graph without being the top.
    std::error_code ec;
    if (g_helpers.empty() || !std::filesystem::equivalent(p_.src_filename, g_helpers.front(), ec)) {
      return false;
    }
    prpparse::Parser parser(*p_.prp_buf);
    size_t count = 0;
    while (const auto* item = parser.parse_next()) {
      const auto* sig = item->kind == Kind::lambda ? kid(item, Kind::function_definition_decl) : nullptr;
      if (sig == nullptr) {
        continue;
      }
      ++count;
      if (item->start_byte != lambda_->start_byte && kid(sig, Field::f_generic) == nullptr) {
        return false;
      }
    }
    return count == 1 || kid(kid(lambda_, Kind::function_definition_decl), Field::f_generic) == nullptr;
  }
  // A fact the environment owes: proven at an instance, a disclosed constraint at the top.
  std::optional<bool> top_;
  [[nodiscard]] std::string_view environment() {
    if (!top_) {
      top_ = is_top();
    }
    return *top_ ? "assume_nocheck" : "assume";
  }
  [[nodiscard]] std::string field(Tok& t, size_t point, std::string_view name, std::string_view missing) {
    const auto& f = t.t.points[point].fields;
    const auto it = f.find(std::string(name));
    if (it == f.end()) {
      return std::string(missing);
    }
    Read r{.tok = &t, .point = point, .scope = t.scope};
    guards_.clear();
    const auto text = "(" + render(it->second, r) + ")";
    if (!guards_.empty()) {
      throw Open{std::format("`{}` of a point reached by tag reads a value of an earlier point", name)};
    }
    return text;
  }
  [[nodiscard]] bool checks_stability(const Point& q) const {
    const auto it = q.fields.find("stable");
    return it != q.fields.end() && word(it->second) != "false";
  }

  // A register placed as early as its type allows.
  void ghost_reg(const Tok& t, const std::string& name, const std::string& type, const std::string& init, const Ast* at, bool inferred) {
    const auto text = std::format("reg {}:{}{} = {}", name, type, t.attrs.empty() ? "" : ":[" + t.attrs + "]", init);
    if (inferred) {
      add(t.scope, text, at);
      return;
    }
    const Ast* after = nullptr;
    for (const Ast* s : t.scope->kids) {
      for (const auto& [n, list] : decls_) {
        for (const auto& d : list) {
          if (d.stmt == s && d.scope == t.scope && mentions(type + " " + t.attrs, n)) {
            after = s;
          }
        }
      }
    }
    add(t.scope, text, at, after, after == nullptr);
  }
  static bool mentions(std::string_view text, std::string_view name) {
    const auto is_word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
    for (size_t i = text.find(name); i != std::string_view::npos; i = text.find(name, i + 1)) {
      if ((i == 0 || !is_word(text[i - 1])) && (i + name.size() == text.size() || !is_word(text[i + name.size()]))) {
        return true;
      }
    }
    return false;
  }
  [[nodiscard]] bool from_environment(const Tok& t, size_t point) const {
    if (!t.signature) {
      return false;
    }
    const auto& f = t.t.points[point].fields;
    const auto it = f.find("valid");
    if (it == f.end()) {
      return false;
    }
    bool output = false;
    const auto walk = [&](const auto& self, const Ast* n) -> void {
      if (n->kind == Kind::identifier) {
        const auto* d = lookup(word(n), t.scope);
        output |= d != nullptr && !d->is_input;
      }
      for (const Ast* k : n->kids) {
        self(self, k);
      }
    };
    walk(walk, it->second);
    return !output;
  }
};

// ── reading the lambda ──────────────────────────────────────────────────────

// The type of a declaration without its cycle, home and attributes.
static std::string type_text(const Ast* cast, const std::function<std::string(const Ast*)>& raw) {
  const Ast* type = cast == nullptr ? nullptr : kid(cast, Field::f_type);
  return type == nullptr ? std::string{} : raw(type);
}

void Contract_goals::collect_ports(const Ast* sig) {
  const auto text = [this](const Ast* n) { return raw(n); };
  for (const auto side : {Field::f_input, Field::f_output}) {
    const Ast* list = kid(sig, side);
    if (list == nullptr) {
      continue;
    }
    for (size_t i = 0; i < list->kids.size(); ++i) {
      const Ast* port = list->kids[i];
      if (port->kind != Kind::typed_identifier) {
        continue;
      }
      Decl d;
      d.scope = nullptr;
      d.type = type_text(kid(port, Field::f_type), text);
      d.is_input = side == Field::f_input;
      d.is_output = !d.is_input;
      const Ast* cast = kid(port, Field::f_type);
      const Ast* attrs = cast == nullptr ? nullptr : kid(cast, Field::f_attribute);
      if (d.is_output && attrs != nullptr && mentions(raw(attrs), "debug")) {
        d.is_reg = i > 0 && list->kids[i - 1]->field == Field::f_mod;  // state of the body
      }
      decls_[word(kid(port, Field::f_identifier))].push_back(std::move(d));
    }
  }
}

void Contract_goals::collect_stmt(const Ast* s, const Ast* scope) {
  const auto text = [this](const Ast* n) { return raw(n); };
  if (s->kind == Kind::lambda) {
    return;
  }
  if (s->kind == Kind::token_declaration) {
    add_token(s, scope, false);
    return;
  }
  if (s->kind == Kind::type_statement) {
    if (const Ast* n = kid(s, Field::f_name)) {
      decls_[word(n)].push_back(Decl{.stmt = s, .scope = scope, .comptime = true});
    }
    return;
  }
  if (s->kind == Kind::function_call_expression && !s->kids.empty() && s->kids.front()->kind == Kind::member_selection) {
    const Ast* sel = s->kids.front();
    const auto name = word(sel->kids.front());
    if (sel->kids.size() == 2 && (name == "assert" || name == "assume")) {
      add_claim(s, sel->kids[1], kid(s, Field::f_argument), scope, name, "", false);
      return;
    }
  }
  const Ast* storage = kid(s, Field::f_decl);
  if ((s->kind == Kind::assignment || s->kind == Kind::declaration_statement) && storage != nullptr) {
    const Ast* lv = kid(s, Field::f_lvalue);
    const auto declare = [&](const Ast* target) {
      Decl d;
      d.stmt = s;
      d.scope = scope;
      const auto kind = raw(storage);
      d.is_reg = mentions(kind, "reg");
      d.comptime = mentions(kind, "comptime");
      const Ast* id = target;
      const Ast* slot = nullptr;
      if (target->kind == Kind::typed_identifier || target->kind == Kind::timed_identifier) {
        id = kid(target, Field::f_identifier);
        const Ast* cast = kid(target, Field::f_type);
        d.type = type_text(cast, text);
        slot = kid(target, Kind::timing_slot);
        if (slot == nullptr && cast != nullptr) {
          slot = kid(cast, Field::f_timing);
        }
        const auto all = raw(target);
        d.reads_old = all.contains("ordering=\"old\"") || all.contains("ordering='old'");
      }
      if (id == nullptr || id->kind != Kind::identifier) {
        return;
      }
      if (slot != nullptr) {
        if (const Ast* index = kid(slot, Field::f_index); index != nullptr && index->kind == Kind::dot_expression && index->kids.size() == 2) {
          d.home_token = word(index->kids[0]);
          d.home_point = word(index->kids[1]);
        }
      }
      const auto name = word(id);
      decls_[name].push_back(std::move(d));
      for (const Ast* c : s->kids) {
        if (c->kind == Kind::contract_clause) {
          add_claim(c, kid(c, Field::f_select), kid(c, Field::f_argument), scope, "ensures", name, true);
        }
      }
    };
    if (lv != nullptr) {
      if (lv->kind == Kind::lvalue_list) {
        for (const Ast* k : lv->kids) {
          declare(k);
        }
      } else {
        declare(lv);
      }
    }
  }
  if (s->kind == Kind::for_statement) {
    const Ast* body = kid(s, Field::f_code);
    if (const Ast* index = kid(s, Field::f_index); index != nullptr && body != nullptr) {
      const auto walk = [&](const auto& self, const Ast* n) -> void {
        if (n->kind == Kind::identifier) {
          decls_[word(n)].push_back(Decl{.scope = body, .comptime = true});
        }
        for (const Ast* k : n->kids) {
          self(self, k);
        }
      };
      walk(walk, index);
    }
  }
  const auto scopes = [&](const auto& self, const Ast* n) -> void {
    for (const Ast* k : n->kids) {
      if (k->kind == Kind::scope_statement) {
        collect_scope(k, scope);
      } else if (k->kind != Kind::lambda) {
        self(self, k);
      }
    }
  };
  if (s->kind == Kind::scope_statement) {
    collect_scope(s, scope);
  } else {
    scopes(scopes, s);
  }
}

void Contract_goals::collect_scope(const Ast* scope, const Ast* parent) {
  scope_parent_[scope] = parent;
  for (const Ast* s : scope->kids) {
    collect_stmt(s, scope);
  }
}

void Contract_goals::add_token(const Ast* decl, const Ast* scope, bool signature) {
  Tok t;
  t.t = p_.read_contract_token(decl);
  t.scope = scope;
  t.signature = signature;
  if (const Ast* attrs = kid(decl, Field::f_attribute)) {
    for (const Ast* a : attrs->kids) {
      const Ast* lv = kid(a, Field::f_lvalue);
      if (lv != nullptr && word(lv) == "max") {
        const auto v = raw(kid(a, Field::f_rvalue));
        const bool digits = !v.empty() && std::all_of(v.begin(), v.end(), [](char c) { return c >= '0' && c <= '9'; });
        t.max = digits && v.size() <= 4 ? std::stoi(v) : 0;
        if (t.max < 1 || t.max > 64) {
          p_.report_error(TSNode{const_cast<Ast*>(a), p_.prp_buf.get()}, "token-max", "type", "`max` of a token is a number from 1 to 64",
                          "it bounds the tokens a proof keeps between two points");
        }
      } else {
        t.attrs += (t.attrs.empty() ? "" : ", ") + raw(a);
      }
    }
  }
  toks_.push_back(std::move(t));
}

void Contract_goals::add_claim(const Ast* node, const Ast* select, const Ast* args, const Ast* scope, std::string kind, std::string self,
                               bool on_decl) {
  Claim c{.node = node, .scope = scope, .kind = std::move(kind), .self = std::move(self), .on_decl = on_decl};
  if (args == nullptr || args->kids.empty()) {
    return;  // strip_contracts reports it
  }
  c.cond = args->kids.front();
  if (args->kids.size() > 1) {
    auto label = raw(args->kids[1]);
    if (label.size() >= 2) {
      label = label.substr(1, label.size() - 2);
    }
    c.name = c.kind + "." + label;
  } else if (!c.self.empty()) {
    c.name = c.kind + "." + c.self;
  } else {
    c.name = std::format("{}.{}", c.kind, ++unnamed_[c.kind]);
  }
  if (select != nullptr) {
    if (const Ast* index = kid(select, Field::f_index)) {
      c.token = linked(raw(index));
    }
  }
  c.environment = c.kind == "requires";
  claims_.push_back(std::move(c));
}

// ── expressions ─────────────────────────────────────────────────────────────

std::optional<std::string> Contract_goals::dotted(const Ast* n) const {
  if (n->kind == Kind::identifier) {
    return word(n);
  }
  if (n->kind != Kind::dot_expression) {
    return std::nullopt;
  }
  std::string out;
  for (const Ast* k : n->kids) {
    if (k->kind != Kind::identifier) {
      return std::nullopt;
    }
    out += (out.empty() ? "" : ".") + word(k);
  }
  return out;
}

// The final value of a wire or variable; the value a register started with.
std::string Contract_goals::current(const std::string& path, const Ast* scope) {
  const auto dot = path.find('.');
  const auto root = path.substr(0, dot);
  const auto* d = lookup(root, scope);
  if (d == nullptr || !d->is_reg || d->reads_old) {
    return path;
  }
  const auto name = "__ct_old_" + root;
  if (snapshots_.insert(name).second) {
    add(d->stmt != nullptr ? d->scope : code_, std::format("const {} = {}", name, root), d->stmt != nullptr ? d->stmt : lambda_, d->stmt);
    if (d->stmt == nullptr) {
      edits_.back().after_decl = root;  // a `[debug]` output: strip_contracts declares it in the body
    }
  }
  return dot == std::string::npos ? name : name + path.substr(dot);
}

std::optional<size_t> Contract_goals::home_of(const Tok& t, const std::string& path, const Ast* scope) const {
  const auto root = path.substr(0, path.find('.'));
  const auto& pts = t.t.points;
  if (const auto* d = lookup(root, scope); d != nullptr && d->home_token == t.t.name) {
    for (size_t i = 0; i < pts.size(); ++i) {
      if (pts[i].name == d->home_point) {
        return i;
      }
    }
  }
  std::optional<size_t> found;
  for (size_t i = 0; i < pts.size(); ++i) {
    for (const auto* f : {"data", "tag", "port"}) {
      const auto it = pts[i].fields.find(f);
      if (it == pts[i].fields.end()) {
        continue;
      }
      std::vector<const Ast*> items{it->second};
      if (it->second->kind == Kind::tuple) {
        items.assign(it->second->kids.begin(), it->second->kids.end());
      }
      for (const Ast* item : items) {
        const Ast* v = kid(item, Field::f_rvalue);
        const auto p = dotted(v != nullptr ? v : item);
        if (p && path_in(path, *p)) {
          if (found && *found != i) {
            throw Open{std::format("`{}` belongs to two points of `{}`", path, t.t.name)};
          }
          found = i;
        }
      }
    }
  }
  return found;
}

std::string Contract_goals::operand(const Ast* n, const std::string& path, Read& r) {
  auto root = path.substr(0, path.find('.'));
  auto full = path;
  if (root == "self" && !r.self.empty()) {
    full = r.self + path.substr(4);
    root = r.self;
  }
  const auto* d = lookup(root, r.scope);
  if (d == nullptr || d->comptime) {
    return full;  // a generic, a constant, an import, a loop variable
  }
  if (r.tok == nullptr) {
    return current(full, r.scope);
  }
  const auto home = home_of(*r.tok, full, r.scope);
  if (!home) {
    if (r.strict) {
      if (!r.self.empty()) {
        throw Open{std::format("it reads `{}` as each older token leaves it (token-atomic state)", full)};
      }
      p_.report_error(TSNode{const_cast<Ast*>(n), p_.prp_buf.get()}, "claim-home", "type",
                      std::format("`{}` belongs to no point of token `{}`", full, r.tok->t.name),
                      std::format("give its declaration a home, `{}@[{}.{}]`, or name it in the `data` of a point", root, r.tok->t.name,
                                  r.tok->t.points.front().name));
    }
    return current(full, r.scope);
  }
  r.any_home = true;
  if (r.measure) {
    r.latest = std::max(r.latest, *home);
    return full;
  }
  if (*home >= r.point) {
    return current(full, r.scope);
  }
  if (r.nested) {
    throw Open{std::format("it compares two points of `{}` inside a nested block", r.tok->t.name)};
  }
  const auto v = value_index(*r.tok, current(full, r.scope), *home, type_of(full, r.scope));
  return value_at(*r.tok, v, r.point);
}

// `items.len()`, `items[i]`, `r in inst.late`.
std::optional<std::string> Contract_goals::model(const std::string& user_path, std::string_view what, const std::string& index, Read&) {
  const auto path = linked(user_path);
  if (dead_links_.contains(path.substr(0, path.find('.')))) {
    throw Open{std::format("`{}` is a protocol with an open goal", path.substr(0, path.find('.')))};
  }
  const auto dot = path.find('.');
  Tok* t = token_named(path.substr(0, dot));
  if (t == nullptr) {
    return std::nullopt;
  }
  std::optional<size_t> point;
  for (size_t i = 1; i < t->t.points.size(); ++i) {
    const auto& q = t->t.points[i];
    if (q.pair == "stage") {
      continue;
    }
    if (dot != std::string::npos ? q.name == path.substr(dot + 1) : t->t.points.size() == 2) {
      point = i;
    }
  }
  if (!point) {
    throw Open{std::format("`{}` has no model", path)};
  }
  const bool tag = t->t.points[*point].pair == "tag";
  const auto name = pre(*t, *point);
  if (what == "len") {
    return tag ? std::format("{}_set#+[..]", name) : name + "_len";
  }
  if (what == "in") {
    if (!tag) {
      throw Open{std::format("`{}` is a sequence, not a map", path)};
    }
    return std::format("({}_set#[{}] != 0)", name, index);
  }
  const auto v = data_value(*t, *point);
  if (!v) {
    throw Open{std::format("the points of `{}` name no `data`", path)};
  }
  (void)value_at(*t, *v, *point);
  if (tag) {
    return std::format("{}_v{}[{}]", name, *v, index);
  }
  if (!index.empty() && std::all_of(index.begin(), index.end(), [](char c) { return c >= '0' && c <= '9'; })) {
    return std::format("{}_v{}_{}", name, *v, index);
  }
  const int depth = t->depth(*point);
  std::string sel = "(if ";
  for (int i = 0; i + 1 < depth; ++i) {
    sel += std::format("{}({}) == {} {{ {}_v{}_{} }}", i == 0 ? "" : " elif ", index, i, name, *v, i);
  }
  return depth == 1 ? std::format("{}_v{}_0", name, *v) : sel + std::format(" else {{ {}_v{}_{} }})", name, *v, depth - 1);
}

std::string Contract_goals::render(const Ast* n, Read& r) {
  if (n->kind == Kind::constant || n->kind == Kind::comment) {
    return raw(n);
  }
  if (const auto path = dotted(n)) {
    return operand(n, *path, r);
  }
  std::vector<std::pair<const Ast*, std::string>> parts;
  const auto splice = [&]() {
    const auto src = p_.source_bytes(n->start_byte, n->end_byte);
    std::string out;
    size_t pos = 0;
    for (const auto& [k, text] : parts) {
      out += src.substr(pos, k->start_byte - n->start_byte - pos);
      out += text;
      pos = k->end_byte - n->start_byte;
    }
    out += src.substr(pos);
    return out;
  };
  if (n->kind == Kind::function_call_expression) {
    const Ast* f = kid(n, Field::f_function);
    const auto path = f == nullptr ? std::nullopt : dotted(f);
    if (path && path->ends_with(".len")) {
      if (const auto m = model(path->substr(0, path->size() - 4), "len", "", r)) {
        return *m;
      }
    }
    for (const Ast* k : n->kids) {
      if (k != f && k->kind != Kind::generic_type_list) {
        parts.emplace_back(k, render(k, r));
      }
    }
    return splice();
  }
  if (n->kind == Kind::member_selection && n->kids.size() == 2) {
    if (const auto path = dotted(n->kids[0]); path && names_token(*path)) {
      const Ast* index = kid(n->kids[1], Field::f_index);
      if (index != nullptr) {
        if (const auto m = model(*path, "at", render(index, r), r)) {
          return *m;
        }
      }
    }
  }
  if (n->kind == Kind::expression_item && n->kids.size() == 3 && kid(n->kids[1], Kind::op_in) != nullptr) {
    if (const auto path = dotted(n->kids[2]); path && names_token(*path)) {
      if (const auto m = model(*path, "in", render(n->kids[0], r), r)) {
        return *m;
      }
    }
  }
  const bool named = n->kind == Kind::arg_assignment || n->kind == Kind::assignment;
  for (size_t i = 0; i < n->kids.size(); ++i) {
    const Ast* k = n->kids[i];
    if ((named && k->field == Field::f_lvalue) || (n->kind == Kind::attribute_read && k->field != Field::f_argument)
        || (n->kind == Kind::dot_expression && i > 0)) {
      continue;  // a label, not a value
    }
    parts.emplace_back(k, render(k, r));
  }
  return splice();
}

// ── protocols ───────────────────────────────────────────────────────────────

// The wire behind `a.size`: `size` of what the user gave as the data of `a`.
std::string Contract_goals::port_field(Link& l, const std::string& port, const std::string& field) {
  const auto name = std::format("__ct_{}_{}_{}", l.name, port, field);
  if (decls_.contains(name)) {
    return name;
  }
  const auto& given = l.ports.at(port);
  const auto data = given.find("data");
  if (data == given.end()) {
    throw Open{std::format("`{}` gives no `data`, and the protocol reads `{}.{}`", port, port, field)};
  }
  Read r{.scope = code_};
  std::string value;
  std::string type;
  if (data->second->kind == Kind::tuple) {
    for (const Ast* item : data->second->kids) {
      const Ast* lv = kid(item, Field::f_lvalue);
      if (lv != nullptr && word(lv) == field) {
        value = render(kid(item, Field::f_rvalue), r);
        if (const auto path = dotted(kid(item, Field::f_rvalue))) {
          type = type_of(*path, code_);
        }
      }
    }
    if (value.empty()) {
      throw Open{std::format("the `data` of `{}` has no field `{}`", port, field)};
    }
  } else if (dotted(data->second)) {
    value = render(data->second, r) + "." + field;
    type = type_of(*dotted(data->second) + "." + field, code_);
  } else {
    throw Open{std::format("the `data` of `{}` is neither a tuple nor a name", port)};
  }
  add(code_, std::format("const {} = {}", name, value), lambda_);
  Decl d{.scope = code_, .type = type};
  if (const auto home = l.points.find(port); home != l.points.end()) {
    const auto dot = home->second.find('.');
    d.home_token = home->second.substr(0, dot);
    d.home_point = home->second.substr(dot + 1);
  }
  decls_[name].push_back(std::move(d));
  return name;
}

// An expression of the protocol, over the wires and generics of this use.
std::string Contract_goals::substitute(const Ast* n, Link& l) {
  const auto text = [&](const Ast* k) { return std::string(l.src.substr(k->start_byte, k->end_byte - k->start_byte)); };
  if (n->kind == Kind::constant || n->kind == Kind::comment) {
    return text(n);
  }
  if (n->kind == Kind::identifier) {
    const auto name = text(n);
    if (const auto g = l.generics.find(name); g != l.generics.end()) {
      return g->second;
    }
    if (l.ports.contains(name)) {
      throw Open{std::format("the protocol reads all of `{}` at once", name)};
    }
    return name;
  }
  if (n->kind == Kind::dot_expression && n->kids.size() >= 2 && n->kids[0]->kind == Kind::identifier && l.ports.contains(text(n->kids[0]))) {
    auto out = port_field(l, text(n->kids[0]), text(n->kids[1]));
    for (size_t i = 2; i < n->kids.size(); ++i) {
      out += "." + text(n->kids[i]);
    }
    return out;
  }
  std::string out;
  size_t pos = n->start_byte;
  for (size_t i = 0; i < n->kids.size(); ++i) {
    const Ast* k = n->kids[i];
    if ((k->field == Field::f_lvalue && (n->kind == Kind::arg_assignment || n->kind == Kind::assignment))
        || (n->kind == Kind::dot_expression && i > 0)) {
      continue;
    }
    std::string part;
    if (n->kind == Kind::function_call_expression && k->field == Field::f_function && l.lambdas.contains(text(k))) {
      part = text(k);
      if (!l.prefix.empty()) {  // a lambda beside the protocol
        const auto name = "__ct_fn_" + part;
        if (!decls_.contains(name)) {
          add(code_, std::format("const {} = import(\"{}{}\")", name, l.prefix, part), lambda_);
          decls_[name].push_back(Decl{.scope = code_, .comptime = true});
        }
        part = name;
      }
    } else {
      part = substitute(k, l);
    }
    out += l.src.substr(pos, k->start_byte - pos);
    out += part;
    pos = k->end_byte;
  }
  out += l.src.substr(pos, n->end_byte - pos);
  return out;
}

// One use of a protocol is its tokens and claims over the wires given here. The
// side that serves owes the `ensures`, the side that uses owes the `requires`.
void Contract_goals::expand_protocol(const Ast* clause) {
  Link l;
  l.name = word(kid(clause, Field::f_name));
  const bool serves = word(kid(clause, Field::f_function)) == "serves";
  const Ast* call = kid(clause, Field::f_rvalue);
  const Ast* args = call == nullptr ? nullptr : kid(call, Field::f_argument);
  if (args == nullptr) {
    throw Open{"it is not a call of a protocol"};
  }
  const auto callee = word(kid(call, Field::f_function));
  // The protocol: in this file, or behind an import of this file.
  const auto parse = [](const std::string& file, const std::string& src, const std::function<void(const Ast*, std::string_view)>& on) {
    try {
      prpparse::Source_buffer buf(file, src);
      prpparse::Parser parser(buf);
      while (const Ast* top = parser.parse_next()) {
        on(top, src);
      }
    } catch (const prpparse::Parse_error&) {
      throw Open{std::format("`{}` does not parse", file)};
    }
  };
  const auto in = [](std::string_view src, const Ast* n) { return std::string(str_tools::canonical_escaped_ident(src.substr(n->start_byte, n->end_byte - n->start_byte))); };
  std::string spec;
  const std::string own(p_.prp_file);
  l.file = p_.src_filename;
  auto target = callee;
  parse(l.file, own, [&](const Ast* top, std::string_view src) {
    const Ast* lv = kid(top, Field::f_lvalue);
    const Ast* rv = kid(top, Field::f_rvalue);
    if (lv == nullptr || rv == nullptr || in(src, lv) != callee) {
      return;
    }
    const auto text = in(src, rv);
    const auto a = text.find_first_of("\"'");
    const auto b = a == std::string::npos ? a : text.find(text[a], a + 1);
    if (text.starts_with("import(") && b != std::string::npos) {
      spec = text.substr(a + 1, b - a - 1);
    }
  });
  std::string src = own;
  if (!spec.empty()) {
    std::tie(l.file, target) = livehd::formal_blocks::resolve_import(p_.src_filename, spec);
    if (l.file.empty()) {
      throw Open{std::format("`{}` is not found", spec)};
    }
    l.prefix = spec.substr(0, spec.size() - target.size());
    std::ifstream f(l.file);
    std::stringstream ss;
    ss << f.rdbuf();
    src = ss.str();
  }
  l.src = src;
  for (const Ast* a : args->kids) {
    const Ast* lv = kid(a, Field::f_lvalue);
    const Ast* rv = kid(a, Field::f_rvalue);
    if (lv == nullptr || rv == nullptr || rv->kind != Kind::tuple) {
      throw Open{"a side of the protocol is not `name=(valid=…, data=…)`"};
    }
    auto& fields = l.ports[word(lv)];
    for (const Ast* f : rv->kids) {
      const Ast* name = kid(f, Field::f_lvalue);
      if (name == nullptr) {
        throw Open{"a side of the protocol takes named fields only"};
      }
      fields.emplace(word(name), kid(f, Field::f_rvalue));
    }
  }
  bool found = false;
  parse(l.file, src, [&](const Ast* top, std::string_view) {
    if (top->kind == Kind::lambda && kid(top, Field::f_name) != nullptr) {
      l.lambdas.insert(in(src, kid(top, Field::f_name)));
    }
  });
  parse(l.file, src, [&](const Ast* top, std::string_view) {
    if (top->kind != Kind::protocol_statement || in(src, kid(top, Field::f_name)) != target) {
      return;
    }
    found = true;
    const Ast* sig = kid(top, Kind::function_definition_decl);
    if (const Ast* formal = kid(sig, Field::f_generic)) {
      const Ast* given = kid(call, Field::f_generic);
      for (size_t i = 0; i < formal->kids.size(); ++i) {
        const auto name = in(src, kid(formal->kids[i], Field::f_identifier));
        if (given != nullptr) {
          for (size_t j = 0; j < given->kids.size(); ++j) {
            const Ast* lv = kid(given->kids[j], Field::f_lvalue);
            if (lv != nullptr ? word(lv) == name : i == j) {
              l.generics[name] = raw(lv != nullptr ? kid(given->kids[j], Field::f_rvalue) : given->kids[j]);
            }
          }
        }
        if (!l.generics.contains(name)) {
          throw Open{std::format("generic `{}` of the protocol has no value here", name)};
        }
      }
    }
    for (const auto side : {Field::f_input, Field::f_output}) {
      if (const Ast* list = kid(sig, side)) {
        for (const Ast* port : list->kids) {
          if (port->kind == Kind::typed_identifier && !l.ports.contains(in(src, kid(port, Field::f_identifier)))) {
            throw Open{std::format("`{}` of the protocol is not given", in(src, kid(port, Field::f_identifier)))};
          }
        }
      }
    }
    std::vector<const Ast*> tokens;
    for (const Ast* c : sig->kids) {
      if (c->kind != Kind::token_declaration) {
        continue;
      }
      tokens.push_back(c);
      const auto token = in(src, kid(c, Field::f_name));
      links_[l.name + "." + token] = l.name + "_" + token;
      for (const Ast* item : kid(c, Field::f_argument)->kids) {  // where each port belongs
        const Ast* lv = kid(item, Field::f_lvalue);
        const Ast* rv = kid(item, Field::f_rvalue);
        const auto point = in(src, lv != nullptr ? lv : item);
        if (lv == nullptr) {
          l.points.emplace(point, l.name + "_" + token + "." + point);
        } else if (rv->kind == Kind::tuple) {
          for (const Ast* f : rv->kids) {
            if (in(src, kid(f, Field::f_lvalue)) == "port") {
              l.points.emplace(in(src, kid(f, Field::f_rvalue)), l.name + "_" + token + "." + point);
            }
          }
        }
      }
    }
    for (const Ast* c : tokens) {
      const auto token = in(src, kid(c, Field::f_name));
      const auto* attrs = kid(c, Field::f_attribute);
      std::string text = std::format("token {}_{}{}(", l.name, token, attrs ? "::" + substitute(attrs, l) : "");
      const auto port_fields = [&](const std::string& port) {
        std::string out;
        if (!l.ports.contains(port)) {
          throw Open{std::format("`{}` is not a port of the protocol", port)};
        }
        for (const auto& [f, e] : l.ports.at(port)) {
          out += std::format("{}={}, ", f, raw(e));
        }
        return out;
      };
      for (const Ast* item : kid(c, Field::f_argument)->kids) {
        const Ast* lv = kid(item, Field::f_lvalue);
        const Ast* rv = kid(item, Field::f_rvalue);
        if (lv == nullptr) {
          text += std::format("{}=({}), ", in(src, item), port_fields(in(src, item)));
        } else if (rv->kind != Kind::tuple) {
          text += std::format("{}={}, ", in(src, lv), in(src, lv) == "pair" ? in(src, rv) : substitute(rv, l));
        } else {
          text += in(src, lv) + "=(";
          for (const Ast* f : rv->kids) {
            const auto name = in(src, kid(f, Field::f_lvalue));
            const Ast* value = kid(f, Field::f_rvalue);
            if (name == "port") {
              text += port_fields(in(src, value));
            } else {
              text += std::format("{}={}, ", name, name == "pair" ? in(src, value) : substitute(value, l));
            }
          }
          text += "), ";
        }
      }
      // A token is declared in a scope, never at the top of a file.
      const Ast* decl = nullptr;
      const auto find = [&](const auto& self, const Ast* n) -> void {
        decl = n->kind == Kind::token_declaration ? n : decl;
        for (const Ast* k : n->kids) {
          self(self, k);
        }
      };
      find(find, p_.parse_synth("comb __ct_scope() -> () {\n" + text + ")\n}", clause, /*as_statement=*/true));
      if (decl == nullptr) {
        throw Open{std::format("its token `{}` cannot be written here", token)};
      }
      add_token(decl, code_, true);
      toks_.back().label = l.name + "." + token;
    }
    int unnamed = 0;
    for (const Ast* c : sig->kids) {
      const Ast* claim_args = c->kind == Kind::contract_clause ? kid(c, Field::f_argument) : nullptr;
      if (claim_args == nullptr || claim_args->kids.empty()) {
        continue;
      }
      Claim g{.node = clause, .scope = nullptr, .kind = in(src, kid(c, Field::f_function))};
      const Ast* s = p_.parse_synth(std::format("assert({})", substitute(claim_args->kids.front(), l)), clause, /*as_statement=*/true);
      g.cond = kid(s, Field::f_argument)->kids.front();
      auto label = claim_args->kids.size() > 1 ? in(src, claim_args->kids[1]) : std::format("\"{}\"", ++unnamed);
      g.name = std::format("{}.{}.{}", g.kind, l.name, label.substr(1, label.size() - 2));
      if (const Ast* select = kid(c, Field::f_select); select != nullptr && kid(select, Field::f_index) != nullptr) {
        g.token = l.name + "_" + in(src, kid(select, Field::f_index));
      }
      g.environment = (g.kind == "requires") == serves;
      claims_.push_back(std::move(g));
    }
  });
  if (!found) {
    throw Open{std::format("`{}` is not a protocol", callee)};
  }
}

// ── goals ───────────────────────────────────────────────────────────────────

void Contract_goals::lower_claim(const Claim& c) {
  try {
    const std::string verb(c.environment ? environment() : c.kind == "assume" ? "assume" : "assert");
    const Ast* scope = c.scope != nullptr ? c.scope : code_;
    if (c.token.empty()) {
      if (lambda_kind_ == "pipe" && !c.on_decl) {
        throw Open{"a clause of a `pipe` relates cycles of one call"};
      }
      Read r{.self = c.self, .scope = scope};
      check(scope, verb, render(c.cond, r), c.name, c.node);
      return;
    }
    Tok* t = token_named(c.token);
    if (t == nullptr) {
      throw Open{std::format("token `{}` comes from a protocol or an instance", c.token)};
    }
    Read m{.tok = t, .strict = true, .measure = true, .self = c.self, .scope = scope};
    (void)render(c.cond, m);
    Read r{.tok = t, .point = m.latest, .strict = true, .nested = scope != t->scope, .self = c.self, .scope = scope};
    guards_.clear();
    auto cond = render(c.cond, r);
    for (const auto& g : guards_) {
      cond = std::format("{} or ({})", g, cond);
    }
    const auto here = pre(*t, m.latest) + "_here";
    if (!r.nested) {
      check(scope, verb, std::format("!{} or ({})", here, cond), c.name, c.node);
      return;
    }
    // Inside a loop or a branch: note a violation, and judge it at the end.
    const auto flag = std::format("__ct_ok{}", edits_.size());
    add(t->scope, std::format("mut {} = true", flag), c.node, nullptr, true);
    add(scope, std::format("if !({}) {{ {} = false }}", cond, flag), c.node);
    check(t->scope, verb, std::format("!{} or {}", here, flag), c.name, c.node);
  } catch (const Open& o) {
    open(c.node, c.name, o.why);
  }
}

void Contract_goals::lower_token(Tok& t) {
  const auto& pts = t.t.points;
  const Ast* at = t.t.decl;
  const auto label = [&](std::string_view rule) { return std::format("token.{}.{}", t.label.empty() ? t.t.name : t.label, rule); };
  const auto size_edits = edits_.size();
  std::vector<std::string> enters(pts.size());
  std::vector<std::string> offered(pts.size());
  std::vector<std::string> tag_in(pts.size());
  try {
    if (t.t.kill != nullptr) {
      throw Open{"`kill` is not supported yet"};
    }
    for (const auto& q : pts) {
      if (q.fields.contains("port")) {
        throw Open{"a fluid port as a point is not supported yet"};
      }
      if (q.fields.contains("beats") && q.fields.contains("drop")) {
        throw Open{"a point with `beats` and `drop` is not supported yet"};
      }
    }
    // Which values each hop carries is known once every tag and `when` is read.
    for (size_t i = 0; i < pts.size(); ++i) {
      if (i > 0 && pts[i].pair == "tag") {
        size_t q = i - 1;
        while (!pts[q].fields.contains("tag")) {
          --q;
        }
        Read r{.tok = &t, .point = q, .scope = t.scope};
        tag_in[i] = value_at(t, value_index(t, render(pts[q].fields.at("tag"), r), q, ""), i - 1);
      }
      if (i > 0) {
        enters[i] = std::format("{}_leaves", pre(t, i - 1));
        offered[i] = std::format("{}_here", pre(t, i - 1));
        if (const auto w = pts[i].fields.find("when"); w != pts[i].fields.end()) {
          Read r{.tok = &t, .point = i - 1, .scope = t.scope};
          const auto when = render(w->second, r);
          enters[i] = std::format("({} and ({}))", enters[i], when);
          offered[i] = std::format("({} and ({}))", offered[i], when);
        }
      }
    }
    // The state of each hop.
    for (size_t i = 1; i < pts.size(); ++i) {
      const auto n = pre(t, i);
      const int depth = t.depth(i);
      if (pts[i].pair == "stage") {
        ghost_reg(t, n + "_occ", "Bool", "false", at, false);
      } else if (pts[i].pair != "tag") {
        ghost_reg(t, n + "_len", std::format("Unsigned(bits={})", std::bit_width(static_cast<unsigned>(depth))), "0", at, false);
      }
    }
    // The events of each point, in this cycle.
    for (size_t v = 0; v < t.values.size(); ++v) {
      add(t.scope, std::format("const {}_v{} = {}", pre(t), v, t.values[v].expr), at);
    }
    // Point by point: a later one may read what the token carries to it.
    for (size_t i = 0; i < pts.size(); ++i) {
      const auto n = pre(t, i);
      const bool tag = pts[i].pair == "tag";
      if (tag) {
        add(t.scope, std::format("const {}_tin = {}", n, tag_in[i]), at);
      }
      if (tag || (pts[i].fields.contains("tag") && pts[i].fields.contains("beats"))) {
        add(t.scope, std::format("const {}_tag = {}", n, field(t, i, "tag", "0")), at);
      }
      if (tag) {
        add(t.scope, std::format("comptime const {0}_nb = if {0}_tin.[bits] == nil {{ {0}_tag.[bits] }} else {{ {0}_tin.[bits] }}", n), at);
        ghost_reg(t, n + "_set", std::format("Unsigned(bits=1 << {}_nb)", n), "0", at, true);
        if (follows_one(t, i)) {
          ghost_reg(t, n + "_any", std::format("Unsigned(bits={}_nb)", n), "nil", at, true);
        }
      }
      for (size_t v = 0; v < t.values.size(); ++v) {
        const auto& val = t.values[v];
        if (!val.at.contains(i)) {
          continue;
        }
        const auto type = val.type.empty() ? std::format("{}_v{}", pre(t), v) : val.type;
        const auto name = std::format("{}_v{}", n, v);
        if (pts[i].pair == "stage") {
          ghost_reg(t, name, type, "nil", at, val.type.empty());
        } else if (tag && follows_one(t, i)) {
          ghost_reg(t, name, type, "nil", at, val.type.empty());
        } else if (tag && packs(t, v, i)) {
          add(t.scope, std::format("comptime const {}_w{} = {}_v{}.[bits]", n, v, pre(t), v), at);
          ghost_reg(t, name, std::format("Unsigned(bits=(1 << {0}_nb)*{0}_w{1})", n, v), "0", at, true);
          add(t.scope, std::format("wrap const {0}_r{1}:{2} = {0}_v{1}#[{0}_tag*{0}_w{1}..+{0}_w{1}]", n, v, type), at);
        } else if (tag) {
          ghost_reg(t, name, std::format("[1 << {}_nb]{}", n, type), "nil", at, true);
        } else {
          for (int e = 0; e < t.depth(i); ++e) {
            ghost_reg(t, std::format("{}_{}", name, e), type, "nil", at, val.type.empty());
          }
        }
      }
      add(t.scope, std::format("const {}_valid = {}", n, field(t, i, "valid", n + "_occ")), at);
      add(t.scope, std::format("const {}_drop = {}", n, field(t, i, "drop", "false")), at);
      add(t.scope, std::format("const {0}_here = {0}_valid and !{0}_drop", n), at);
      add(t.scope, std::format("const {0}_takes = {0}_here and !{1}", n, field(t, i, "retry", "false")), at);
      if (checks_stability(pts[i])) {
        add(t.scope, std::format("const {}_stable = {}", n, field(t, i, "stable", "false")), at);
      }
      if (!pts[i].fields.contains("beats")) {
        add(t.scope, std::format("const {0}_leaves = {0}_takes", n), at);
        add(t.scope, std::format("const {0}_gone = {0}_takes or ({0}_valid and {0}_drop)", n), at);
        continue;
      }
      // A transfer of several beats: the token moves on with the first beat and
      // is over with the last one.
      add(t.scope, std::format("const {}_beats = {}", n, field(t, i, "beats", "1")), at);
      ghost_reg(t, n + "_left", n + "_beats", "0", at, true);
      add(t.scope, std::format("const {0}_first = {0}_left == 0", n), at);
      add(t.scope, std::format("const {0}_todo = if {0}_first {{ {0}_beats }} else {{ {0}_left }}", n), at);
      add(t.scope, std::format("const {0}_leaves = {0}_takes and {0}_first", n), at);
      add(t.scope, std::format("const {0}_gone = {0}_takes and {0}_todo == 1", n), at);
      if (pts[i].fields.contains("tag")) {
        ghost_reg(t, n + "_btag", n + "_tag", "nil", at, true);
      }
    }
  } catch (const Open& o) {
    edits_.resize(size_edits);
    open(at, label("*"), o.why);
    t.t.points.clear();
    return;
  }
  for (size_t i = 0; i < pts.size(); ++i) {
    const auto n = pre(t, i);
    if (checks_stability(pts[i])) {
      const std::string verb(from_environment(t, i) ? environment() : "assert");
      ghost_reg(t, n + "_held", "Bool", "false", at, false);
      std::string same;
      for (const auto* key : {"data", "tag"}) {
        const auto d = pts[i].fields.find(key);
        if (d == pts[i].fields.end()) {
          continue;
        }
        Read r{.scope = t.scope};
        const auto path = dotted(d->second);
        const auto type = path ? type_of(*path, t.scope) : std::string{};
        const auto base = n + "_" + key;
        add(t.scope, std::format("const {}_now = {}", base, render(d->second, r)), at);
        ghost_reg(t, base + "_was", type.empty() ? base + "_now" : type, "nil", at, type.empty());
        same += std::format(" and {0}_now == {0}_was", base);
      }
      check(t.scope, verb, std::format("!{0}_held or ({0}_valid{1})", n, same), label(std::format("stable.{}", pts[i].name)), at);
    }
    if (pts[i].fields.contains("beats") && pts[i].fields.contains("tag")) {
      check(t.scope, from_environment(t, i) ? environment() : std::string_view("assert"),
            std::format("!{0}_valid or {0}_first or {0}_tag == {0}_btag", n), label(std::format("burst.{}", pts[i].name)), at);
    }
    if (i == 0) {
      continue;
    }
    const auto& pair = pts[i].pair;
    const std::string arrives(from_environment(t, i) ? environment() : "assert");
    if (pair == "stage") {
      if (pts[i].fields.contains("valid")) {
        check(t.scope, "assert", std::format("{0}_valid == {0}_occ", n), label(std::format("stage.{}", pts[i].name)), at);
      }
      check(t.scope, "assert", std::format("!({1} and {0}_valid and !{0}_gone)", n, enters[i]), label(std::format("overwritten.{}", pts[i].name)), at);
    } else if (pair == "tag") {
      check(t.scope, arrives, std::format("!{0}_valid or {0}_set#[{0}_tag] != 0 or ({1} and {0}_tin == {0}_tag)", n, enters[i]),
            label(std::format("tag.{}", pts[i].name)), at);
      check(t.scope, from_environment(t, i - 1) ? environment() : std::string_view("assert"),
            std::format("!({1} and {0}_set#[{0}_tin] != 0 and !({0}_gone and {0}_tin == {0}_tag))", n, enters[i]),
            label(std::format("tag_reuse.{}", pts[i].name)), at);
    } else {
      const int depth = t.depth(i);
      const auto suffix = pts.size() == 2 ? std::string{} : "." + pts[i].name;
      check(t.scope, arrives, std::format("(!{0}_valid or {0}_len != 0 or {1}) and !({0}_gone and {0}_len == 0 and !{2})", n, offered[i], enters[i]),
            label("order" + suffix), at);
      check(t.scope, "assert", std::format("!({1} and !{0}_gone and {0}_len == {2})", n, enters[i], depth),
            label((pair == "one" ? "one" : "capacity") + suffix), at);
    }
  }
}

// The state each hop starts the next cycle with. Last: the goals read this cycle.
static std::string body_of(const std::vector<std::string>& stmts) {
  std::string out = "{\n";
  for (const auto& s : stmts) {
    out += s + "\n";
  }
  return out + "}";
}

void Contract_goals::build() {
  const Ast* sig = kid(lambda_, Kind::function_definition_decl);
  code_ = const_cast<Ast*>(kid(lambda_, Field::f_code));
  if (sig == nullptr || code_ == nullptr) {
    return;
  }
  if (const Ast* name = kid(lambda_, Field::f_name)) {
    lambda_name_ = word(name);
  }
  const auto head = raw(lambda_);
  for (const auto* k : {"comb", "pipe", "mod", "fluid"}) {
    if (mentions(std::string_view(head).substr(0, sig->start_byte - lambda_->start_byte), k)) {
      lambda_kind_ = k;
      break;
    }
  }
  scope_parent_[nullptr] = nullptr;
  collect_ports(sig);
  std::vector<const Ast*> links;
  for (const Ast* c : sig->kids) {
    if (c->kind == Kind::token_declaration) {
      add_token(c, code_, true);
    } else if (c->kind == Kind::contract_clause) {
      add_claim(c, kid(c, Field::f_select), kid(c, Field::f_argument), nullptr, word(kid(c, Field::f_function)), "", false);
    } else if (c->kind == Kind::protocol_clause) {
      links.push_back(c);
    }
  }
  collect_scope(code_, nullptr);
  std::vector<Edit> wires;
  if (lambda_kind_ != "fluid") {
    for (const Ast* c : links) {
      try {
        expand_protocol(c);
      } catch (const Open& o) {
        const auto name = word(kid(c, Field::f_name));
        dead_links_.insert(name);
        std::erase_if(links_, [&](const auto& l) { return path_in(l.first, name); });
        open(c, "protocol." + word(kid(c, Field::f_name)), o.why);
      }
    }
    // The signature may claim something about a token of a protocol.
    for (auto& c : claims_) {
      c.token = linked(c.token);
    }
    wires.swap(edits_);
  }
  if (toks_.empty() && claims_.empty()) {
    return;  // no contract: its `formal` blocks stay independent tests
  }
  if (lambda_kind_ == "fluid") {
    for (const auto& t : toks_) {
      open(t.t.decl, "token." + t.t.name, "the body of a `fluid` lambda is not supported yet");
    }
    for (const auto& c : claims_) {
      open(c.node, c.name, "the body of a `fluid` lambda is not supported yet");
    }
    return;
  }
  for (auto& t : toks_) {  // `t[tag]`, `t.point[tag]`, `mem.tx[tag]`
    std::vector<std::string> names{t.t.name + "[", t.label + "["};
    for (const auto& q : t.t.points) {
      names.push_back("." + q.name + "[");
    }
    const auto indexes = [&](const std::string& text) {
      return std::ranges::any_of(names, [&](const auto& n) { return n.size() > 1 && text.contains(n); });
    };
    t.indexed = std::ranges::any_of(claims_, [&](const Claim& c) { return indexes(raw(c.cond)); });
    for (const auto& file : g_helpers) {
      std::ifstream f(file);
      std::stringstream ss;
      ss << f.rdbuf();
      t.indexed = t.indexed || indexes(ss.str());
    }
  }
  // One arbitrary tag is enough to prove a claim, not to use one: what is
  // assumed holds for every tag.
  for (const auto& c : claims_) {
    Tok* t = c.environment || c.kind == "assume" ? token_named(c.token) : nullptr;
    if (t == nullptr || t->indexed || t->assumed) {
      continue;
    }
    try {
      const Ast* scope = c.scope != nullptr ? c.scope : code_;
      Read m{.tok = t, .strict = true, .measure = true, .self = c.self, .scope = scope};
      (void)render(c.cond, m);
      Read r{.tok = t, .point = m.latest, .strict = true, .nested = scope != t->scope, .self = c.self, .scope = scope};
      guards_.clear();
      (void)render(c.cond, r);
      t->assumed = !guards_.empty();
    } catch (const Open&) {  // lower_claim reports it
    }
  }
  // Read every claim first: it decides what the tokens carry.
  std::vector<Edit> tokens;
  std::vector<Edit> goals;
  for (const auto& c : claims_) {
    lower_claim(c);
  }
  add_helpers();
  goals.swap(edits_);
  for (auto& t : toks_) {
    // Snapshots the token needs land in front like any other declaration.
    lower_token(t);
  }
  tokens.swap(edits_);
  std::set<std::string> dead;
  for (auto& t : toks_) {
    if (t.t.points.empty()) {
      dead.insert("__ct_" + t.t.name + "_");
    }
  }
  if (!dead.empty()) {
    std::erase_if(goals, [&](const Edit& e) {
      const auto text = raw(e.stmt);
      return std::any_of(dead.begin(), dead.end(), [&](const std::string& d) { return text.contains(d); });
    });
  }
  edits_ = std::move(wires);
  edits_.insert(edits_.end(), tokens.begin(), tokens.end());
  edits_.insert(edits_.end(), goals.begin(), goals.end());
  for (auto& t : toks_) {
    const auto& pts = t.t.points;
    for (size_t i = 0; i < pts.size(); ++i) {
      const auto n = pre(t, i);
      if (checks_stability(pts[i])) {
        add(t.scope, std::format("{0}_held = {0}_stable and {0}_here and !{0}_takes", n), t.t.decl);
        for (const auto* key : {"data", "tag"}) {
          if (pts[i].fields.contains(key)) {
            add(t.scope, std::format("{0}_{1}_was = {0}_{1}_now", n, key), t.t.decl);
          }
        }
      }
    }
    for (size_t i = 0; i < pts.size(); ++i) {
      if (pts[i].fields.contains("beats")) {
        const auto n = pre(t, i);
        std::vector<std::string> next{std::format("wrap {0}_left = {0}_todo - 1", n)};
        if (pts[i].fields.contains("tag")) {
          next.push_back(std::format("{0}_btag = {0}_tag", n));
        }
        add(t.scope, std::format("if {}_takes {}", n, body_of(next)), t.t.decl);
      }
    }
    // From the last hop back: each one reads what the previous still holds.
    for (size_t i = pts.size(); i-- > 1;) {
      const auto n = pre(t, i);
      std::vector<std::string> carried;
      std::string enter = std::format("{}_leaves", pre(t, i - 1));
      if (const auto w = pts[i].fields.find("when"); w != pts[i].fields.end()) {
        Read r{.tok = &t, .point = i - 1, .scope = t.scope};
        enter = std::format("({} and ({}))", enter, render(w->second, r));
      }
      std::vector<size_t> vals;
      for (size_t v = 0; v < t.values.size(); ++v) {
        if (t.values[v].at.contains(i)) {
          vals.push_back(v);
        }
      }
      add(t.scope, std::format("const {}_enter = {}", n, enter), t.t.decl);
      if (pts[i].pair == "stage") {
        std::vector<std::string> in{n + "_occ = true"};
        for (const auto v : vals) {
          in.push_back(std::format("{}_v{} = {}", n, v, value_at(t, v, i - 1)));
        }
        add(t.scope, std::format("if {}_enter {} elif {}_gone {{ {}_occ = false }}", n, body_of(in), n, n), t.t.decl);
      } else if (pts[i].pair == "tag") {
        std::vector<std::string> in{std::format("{0}_set#[{0}_tin] = 1", n)};
        std::vector<std::string> follow;
        for (const auto v : vals) {
          if (follows_one(t, i)) {
            follow.push_back(std::format("{0}_v{1} = {2}", n, v, value_at(t, v, i - 1)));
          } else if (packs(t, v, i)) {
            in.push_back(std::format("const {}_in{} = {}", n, v, value_at(t, v, i - 1)));
            in.push_back(std::format("{0}_v{1}#[{0}_tin*{0}_w{1}..+{0}_w{1}] = {0}_in{1}#[0..<{0}_w{1}]", n, v));
          } else {
            in.push_back(std::format("{0}_v{1}[{0}_tin] = {2}", n, v, value_at(t, v, i - 1)));
          }
        }
        if (!follow.empty()) {
          in.push_back(std::format("if {0}_tin == {0}_any {1}", n, body_of(follow)));
        }
        add(t.scope, std::format("const {0}_through = {0}_enter and {0}_gone and {0}_tin == {0}_tag and {0}_set#[{0}_tag] == 0", n), t.t.decl);
        add(t.scope, std::format("if {0}_gone {{ {0}_set#[{0}_tag] = 0 }}", n), t.t.decl);
        add(t.scope, std::format("if {0}_enter and !{0}_through {1}", n, body_of(in)), t.t.decl);
      } else {
        const int depth = t.depth(i);
        std::vector<std::string> out;
        for (const auto v : vals) {
          for (int e = 0; e + 1 < depth; ++e) {
            out.push_back(std::format("{0}_v{1}_{2} = {0}_v{1}_{3}", n, v, e, e + 1));
          }
        }
        out.push_back(std::format("wrap {0}_len = {0}_len - 1", n));
        std::vector<std::string> in;
        for (int e = 0; e < depth && !vals.empty(); ++e) {
          std::vector<std::string> slot;
          for (const auto v : vals) {
            slot.push_back(std::format("{}_v{}_{} = {}_in{}", n, v, e, n, v));
          }
          in.push_back(std::format("if {}_len == {} {}", n, e, body_of(slot)));
        }
        in.push_back(std::format("wrap {0}_len = {0}_len + 1", n));
        add(t.scope, std::format("const {0}_pop = {0}_gone and {0}_len != 0", n), t.t.decl);
        add(t.scope, std::format("const {0}_push = {0}_enter and !({0}_gone and {0}_len == 0)", n), t.t.decl);
        for (const auto v : vals) {
          add(t.scope, std::format("const {}_in{} = {}", n, v, value_at(t, v, i - 1)), t.t.decl);
        }
        add(t.scope, std::format("if {}_pop {}", n, body_of(out)), t.t.decl);
        add(t.scope, std::format("if {}_push {}", n, body_of(in)), t.t.decl);
      }
    }
  }
}

// `formal` blocks about this lambda, from the files given to the command. Its
// statements join the body, so they may read anything the body declares.
void Contract_goals::add_helpers() {
  for (const auto& file : g_helpers) {
    for (const auto& text : livehd::formal_blocks::helper_statements(file, p_.src_filename, lambda_name_)) {
      Ast* s = p_.parse_synth(text, lambda_, /*as_statement=*/true);
      add_helper_stmt(s);
    }
  }
}

void Contract_goals::add_helper_stmt(const Ast* s) {
  // The deepest scope that declares a name it reads.
  const Ast* best = code_;
  size_t best_depth = 0;
  const auto depth_of = [&](const Ast* scope) {
    size_t d = 0;
    for (; scope != nullptr; scope = scope_parent_.at(scope)) {
      ++d;
    }
    return d;
  };
  const auto walk = [&](const auto& self, const Ast* n) -> void {
    const Ast* id = n->kind == Kind::dot_expression && !n->kids.empty() ? n->kids.front() : n;
    if (id->kind == Kind::identifier) {
      if (const auto it = decls_.find(word(id)); it != decls_.end() && it->second.front().stmt != nullptr) {
        const auto d = depth_of(it->second.front().scope);
        if (d > best_depth) {
          best_depth = d;
          best = it->second.front().scope;
        }
      }
      return;
    }
    for (const Ast* k : n->kids) {
      self(self, k);
    }
  };
  walk(walk, s);
  try {
    Read r{.scope = best};
    add(best, render(s, r), lambda_);
  } catch (const Open& o) {
    open(s, "formal", o.why);
  }
}

void Contract_goals::apply() {
  std::map<const Ast*, std::vector<Ast*>> front;
  for (const auto& e : edits_) {
    auto* scope = const_cast<Ast*>(e.scope);
    if (e.front) {
      front[scope].push_back(e.stmt);
      continue;
    }
    if (e.after == nullptr && e.after_decl.empty()) {
      scope->kids.push_back(e.stmt);
      continue;
    }
    const auto pos = std::find_if(scope->kids.begin(), scope->kids.end(), [&](const Ast* k) {
      if (e.after != nullptr) {
        return k == e.after;
      }
      const Ast* lv = kid(k, Field::f_decl) != nullptr ? kid(k, Field::f_lvalue) : nullptr;
      const Ast* id = lv != nullptr && lv->kind == Kind::typed_identifier ? kid(lv, Field::f_identifier) : nullptr;
      return id != nullptr && word(id) == e.after_decl;
    });
    scope->kids.insert(pos == scope->kids.end() ? pos : pos + 1, e.stmt);
  }
  for (auto& [scope, stmts] : front) {
    auto& kids = const_cast<Ast*>(scope)->kids;
    const auto pos = std::find_if(kids.begin(), kids.end(), [](const Ast* k) { return k->field != Field::f_attributes; });
    kids.insert(pos, stmts.begin(), stmts.end());
  }
}

// Called by strip_lambda_contracts around the removal of the contract syntax.
std::shared_ptr<void> Prp2lnast::contract_goals_of(prpparse::Ast* lambda) {
  if (!g_goals) {
    return nullptr;
  }
  auto g = std::make_shared<Contract_goals>(*this, lambda);
  g->build();
  return g;
}

void Prp2lnast::add_contract_goals(const std::shared_ptr<void>& goals) {
  if (goals) {
    std::static_pointer_cast<Contract_goals>(goals)->apply();
  }
}
