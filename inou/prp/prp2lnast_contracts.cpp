// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// Formal contracts (docs pyrope/16-formal_contracts): the clauses of a
// signature, declared tokens, homes, claims per token and protocols.
//
// They are statements about a design, never hardware. This pass runs on the
// prpparse AST of each top-level construct before it lowers. It checks what
// needs no solver (names, points, movement rules, homes, the shape of a claim)
// and takes the contract syntax out of the tree, so the rest of the front-end,
// and the hardware, see the design as if it were not there.
//
//   * `token t(p0=(..), p1=(..), pair=..)`   removed; its points are recorded
//   * `requires`/`ensures`/`serves`/`uses`   removed from the signature
//   * `x:T@[t.p]`, `x@[t.p]`                 the home is removed; `@[N]` stays
//   * `assert[t](..)`, `assume[t](..)`       removed (a claim of token t)
//   * `const x ensures(..) = e`              becomes `const x = e`
//   * `[debug]` outputs                      become `[debug]` state of the body
//   * `protocol p(..) -> (..) clauses`       checked, lowers to nothing

#include <algorithm>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include "prp2lnast.hpp"
#include "str_tools.hpp"

using prpparse::Ast;
using prpparse::Field;
using prpparse::Kind;

namespace {

Ast* kid(const Ast* n, Field f) {
  for (Ast* k : n->kids) {
    if (k->field == f) {
      return k;
    }
  }
  return nullptr;
}

Ast* kid(const Ast* n, Kind kind) {
  for (Ast* k : n->kids) {
    if (k->kind == kind) {
      return k;
    }
  }
  return nullptr;
}

// The fields of a point (docs "Declared tokens").
bool is_point_field(std::string_view f) {
  return f == "valid" || f == "retry" || f == "drop" || f == "data" || f == "pair" || f == "tag" || f == "when" || f == "stable" || f == "beats"
         || f == "port" || f == "lanes" || f == "fork" || f == "join" || f == "early" || f == "commit";
}

bool is_pair_rule(std::string_view r) { return r == "stage" || r == "order" || r == "one" || r == "tag"; }

constexpr std::string_view k_point_fields
    = "a point has `valid`, `retry`, `drop`, `data`, `pair`, `tag`, `when`, `stable`, `beats`, `port`, `lanes`, `fork`, `join`, `early` and `commit`";
constexpr std::string_view k_pair_rules = "write `pair=stage`, `pair=order`, `pair=one` or `pair=tag`";

}  // namespace

const Prp2lnast::Contract_point* Prp2lnast::Contract_token::find(std::string_view point) const {
  for (const auto& p : points) {
    if (p.name == point) {
      return &p;
    }
  }
  return nullptr;
}

std::string Prp2lnast::contract_text(const Ast* n) const { return std::string(str_tools::canonical_escaped_ident(trim(get_text(TSNode{const_cast<Ast*>(n), prp_buf.get()})))); }

const Prp2lnast::Contract_token* Prp2lnast::find_contract_token(std::string_view name) const {
  for (auto it = contract_scopes_.rbegin(); it != contract_scopes_.rend(); ++it) {
    for (const auto& t : *it) {
      if (t.name == name) {
        return &t;
      }
    }
  }
  return nullptr;
}

// Check one `token` declaration and record its points.
Prp2lnast::Contract_token Prp2lnast::read_contract_token(const Ast* decl) {
  const auto at = [&](const Ast* n) { return TSNode{const_cast<Ast*>(n), prp_buf.get()}; };
  Contract_token tok;
  tok.decl = decl;
  tok.name = contract_text(kid(decl, Field::f_name));
  if (find_contract_token(tok.name) != nullptr) {
    report_error(at(kid(decl, Field::f_name)), "token-redeclared", "name", std::format("token `{}` is already declared in this lambda", tok.name),
                 "give each token of a lambda its own name");
  }
  std::string default_pair;
  const auto rule_of = [&](const Ast* value) {
    auto rule = contract_text(value);
    if (!is_pair_rule(rule)) {
      report_error(at(value), "token-pair", "type", std::format("`{}` is not a way for a token to reach a point", rule), k_pair_rules);
    }
    return rule;
  };
  for (const Ast* item : kid(decl, Field::f_argument)->kids) {
    Contract_point p;
    p.decl = item;
    if (item->kind != Kind::arg_assignment) {  // `token op(req, resp)`: a fluid port is a point as it stands
      if (item->kind != Kind::identifier) {
        report_error(at(item), "token-point", "type", "a point is `name=(valid=…, …)` or the name of a fluid port", k_point_fields);
      }
      p.name = contract_text(item);
      p.fields.emplace("port", item);
    } else {
      const Ast* value = kid(item, Field::f_rvalue);
      p.name = contract_text(kid(item, Field::f_lvalue));
      if (p.name == "pair") {
        default_pair = rule_of(value);
        continue;
      }
      if (p.name == "kill") {
        tok.kill = value;
        continue;
      }
      if (value->kind != Kind::tuple) {
        report_error(at(value), "token-point", "type", std::format("point `{}` is not a tuple of fields", p.name),
                     std::format("write `{}=(valid=…)`; {}", p.name, k_point_fields));
      }
      for (const Ast* f : value->kids) {
        if (f->kind != Kind::assignment || kid(f, Field::f_lvalue) == nullptr) {
          report_error(at(f), "token-point-field", "type", std::format("point `{}` takes named fields only", p.name), k_point_fields);
        }
        const auto field = contract_text(kid(f, Field::f_lvalue));
        if (!is_point_field(field)) {
          report_error(at(kid(f, Field::f_lvalue)), "token-point-field", "type", std::format("a point has no field `{}`", field), k_point_fields);
        }
        if (!p.fields.emplace(field, kid(f, Field::f_rvalue)).second) {
          report_error(at(f), "token-point-field", "type", std::format("point `{}` sets `{}` twice", p.name, field), "keep one of them");
        }
      }
    }
    if (tok.find(p.name) != nullptr) {
      report_error(at(item), "token-point-redeclared", "name", std::format("token `{}` has two points named `{}`", tok.name, p.name),
                   "a token visits each point once: name each point differently");
    }
    tok.points.push_back(std::move(p));
  }
  if (tok.points.size() < 2) {
    report_error(at(decl), "token-points", "type", std::format("token `{}` needs at least two points", tok.name),
                 "list the points a token visits, in order: `token t(req=(…), resp=(…), pair=order)`");
  }
  for (size_t i = 0; i < tok.points.size(); ++i) {
    auto& p = tok.points[i];
    const auto pair = p.fields.find("pair");
    if (i == 0) {
      if (pair != p.fields.end()) {
        report_error(at(pair->second), "token-pair", "type", std::format("`{}` is the first point of token `{}`: nothing leads to it", p.name, tok.name),
                     "`pair` says how a token gets to a point from the previous one");
      }
    } else {
      p.pair = pair != p.fields.end() ? rule_of(pair->second) : default_pair;
      if (p.pair.empty()) {
        report_error(at(p.decl), "token-pair", "type",
                     std::format("token `{}` does not say how it gets from `{}` to `{}`", tok.name, tok.points[i - 1].name, p.name), k_pair_rules);
      }
    }
    // A port supplies its valid; a stage point derives it from the movement.
    // A forked point is the parent's point, valid with it.
    if (!p.fields.contains("valid") && !p.fields.contains("port") && !p.fields.contains("fork") && p.pair != "stage") {
      report_error(at(p.decl), "token-valid", "type", std::format("point `{}` of token `{}` has no `valid`", p.name, tok.name),
                   "only a point reached with `pair=stage` can leave it out: elsewhere say when a token is there");
    }
    if (p.pair == "tag") {
      const bool here = p.fields.contains("tag") || p.fields.contains("port");
      const bool tagged_before = std::any_of(tok.points.begin(), tok.points.begin() + static_cast<std::ptrdiff_t>(i),
                                             [](const Contract_point& q) { return q.fields.contains("tag") || q.fields.contains("port"); });
      if (!here || !tagged_before) {
        report_error(at(p.decl), "token-tag", "type",
                     std::format("`pair=tag` recognizes a token of `{}` at `{}` by its tag, but {} gives one", tok.name, p.name,
                                 here ? "no earlier point" : "the point does not"),
                     "set `tag=…` at the point and at an earlier one");
      }
    }
  }
  return tok;
}

// `[t]` of a claim, or the root of a home `@[t.p]`.
const Prp2lnast::Contract_token& Prp2lnast::contract_token_at(const Ast* name) {
  const auto text = contract_text(name);
  if (const auto* t = find_contract_token(text)) {
    return *t;
  }
  report_error(TSNode{const_cast<Ast*>(name), prp_buf.get()}, "unknown-token", "name", std::format("no token `{}` is declared here", text),
               "declare it with `token name(…)`, in the signature or in this body");
}

// The claim of `requires`/`ensures`/`assert`/`assume`: one condition and an
// optional label.
void Prp2lnast::check_contract_claim(const Ast* claim, const Ast* select, const Ast* args) {
  const TSNode at{const_cast<Ast*>(claim), prp_buf.get()};
  if (args == nullptr || args->kids.empty() || args->kids.size() > 2 || args->kids.front()->kind == Kind::arg_assignment) {
    report_error(at, "claim-arguments", "type", "a claim takes one condition and an optional label", "write `ensures(condition, \"label\")`");
  }
  if (args->kids.size() == 2 && kid(args->kids[1], Kind::interpolated_string_literal) == nullptr && kid(args->kids[1], Kind::string_literal) == nullptr) {
    report_error(TSNode{args->kids[1], prp_buf.get()}, "claim-arguments", "type", "the label of a claim is a string", "write `ensures(condition, \"label\")`");
  }
  if (select != nullptr) {
    const Ast* index = kid(select, Field::f_index);
    if (index == nullptr) {
      report_error(at, "unknown-token", "name", "a claim names one token in its bracket", "write `ensures[t](condition)`");
    }
    // `mem.tx`: a token of the protocol instance `mem`.
    if (index->kind == Kind::dot_expression && !index->kids.empty() && contract_links_.contains(contract_text(index->kids.front()))) {
      return;
    }
    (void)contract_token_at(index);
  }
}

// Whether a timing slot is the home `t.p` of a declared token. A slot over a
// constant (`@[2]`, `@[C.LAT]`) is a landing cycle and is not ours.
bool Prp2lnast::is_contract_home(const Ast* slot) {
  const Ast* index = kid(slot, Field::f_index);
  if (index == nullptr || index->kind != Kind::dot_expression || index->kids.size() != 2) {
    return false;
  }
  const auto* tok = find_contract_token(contract_text(index->kids[0]));
  if (tok == nullptr) {
    return false;
  }
  const auto point = contract_text(index->kids[1]);
  if (tok->find(point) == nullptr) {
    std::string names;
    for (const auto& p : tok->points) {
      names += std::format("{}`{}`", names.empty() ? "" : ", ", p.name);
    }
    report_error(TSNode{index->kids[1], prp_buf.get()}, "unknown-point", "name", std::format("token `{}` has no point `{}`", tok->name, point),
                 std::format("its points are {}", names));
  }
  return true;
}

void Prp2lnast::strip_contracts(Ast* n) {
  if (n->kind == Kind::lambda) {
    strip_lambda_contracts(n);
    return;
  }
  // Both speak about the finished cycle, so a claim may name a token that is
  // declared further down in the same scope.
  const bool scope = n->kind == Kind::scope_statement;
  if (scope) {
    contract_scopes_.emplace_back();
    for (const Ast* k : n->kids) {
      if (k->kind == Kind::token_declaration) {
        contract_scopes_.back().push_back(read_contract_token(k));
      }
    }
  }
  std::erase_if(n->kids, [&](Ast* k) {
    if (k->kind == Kind::token_declaration) {
      return true;
    }
    if (k->kind == Kind::contract_clause) {  // on a declaration
      check_contract_claim(k, kid(k, Field::f_select), kid(k, Field::f_argument));
      return true;
    }
    if (k->kind == Kind::timing_slot && is_contract_home(k)) {
      return true;
    }
    if (k->kind == Kind::function_call_expression && !k->kids.empty() && k->kids.front()->kind == Kind::member_selection) {
      const Ast* sel = k->kids.front();
      const auto name = contract_text(sel->kids.front());
      if (sel->kids.size() == 2 && (name == "assert" || name == "assume")) {
        check_contract_claim(k, sel->kids[1], kid(k, Field::f_argument));
        return true;
      }
    }
    return false;
  });
  for (Ast* k : n->kids) {
    strip_contracts(k);
  }
  if (scope) {
    contract_scopes_.pop_back();
  }
  // `const x@[t.p] = e` without its home is the plain `const x = e`.
  if (n->kind == Kind::assignment || n->kind == Kind::declaration_statement) {
    for (Ast*& k : n->kids) {
      if (k->field == Field::f_lvalue && (k->kind == Kind::timed_identifier || (k->kind == Kind::typed_identifier && n->kind == Kind::assignment))
          && k->kids.size() == 1) {
        k = k->kids.front();
        k->field = Field::f_lvalue;
      }
    }
  }
}

void Prp2lnast::strip_lambda_contracts(Ast* lambda) {
  Ast* sig = kid(lambda, Kind::function_definition_decl);
  if (sig == nullptr) {
    return;
  }
  const auto goals = contract_goals_of(lambda);
  contract_scopes_.emplace_back();
  const auto links = contract_links_;
  read_signature_contracts(sig);
  Ast* code = kid(lambda, Field::f_code);
  std::vector<std::string> models;
  std::map<std::string, std::string> types;
  if (const Ast* outs = kid(sig, Field::f_output); outs != nullptr && goals) {
    for (const Ast* port : outs->kids) {
      const Ast* cast = port->kind == Kind::typed_identifier ? kid(port, Field::f_type) : nullptr;
      if (const Ast* type = cast != nullptr ? kid(cast, Field::f_type) : nullptr) {
        types[contract_text(kid(port, Field::f_identifier))] = std::string(source_bytes(type->start_byte, type->end_byte));
      }
    }
  }
  if (Ast* outs = kid(sig, Field::f_output); outs != nullptr && outs->kind == Kind::arg_list && code != nullptr) {
    models = move_debug_outputs(outs, code);
  }
  for (Ast* k : lambda->kids) {
    strip_contracts(k);
  }
  contract_links_ = links;
  contract_scopes_.pop_back();
  if (goals) {
    add_contract_goals(goals);
    Ast* outs = kid(sig, Field::f_output);
    const Ast* name = kid(lambda, Field::f_name);
    if (outs != nullptr && code != nullptr && name != nullptr
        && std::string_view(source_bytes(lambda->start_byte, name->start_byte)).contains("mod")) {
      std::vector<std::pair<std::string, std::string>> exposed;
      for (const auto& m : models) {
        exposed.emplace_back(m, types[m]);
      }
      expose_models(outs, code, exposed);
      expose_tokens(outs, code, goals);
    }
  } else if (code != nullptr) {
    drop_unread_models(code, std::move(models));
  }
}

// The clauses of a signature: declare its tokens and protocol instances, check
// its claims, and leave the plain signature.
void Prp2lnast::read_signature_contracts(Ast* sig) {
  for (const Ast* c : sig->kids) {
    if (c->kind == Kind::token_declaration) {
      contract_scopes_.back().push_back(read_contract_token(c));
    } else if (c->kind == Kind::protocol_clause) {
      const auto name = contract_text(kid(c, Field::f_name));
      if (!contract_links_.insert(name).second || find_contract_token(name) != nullptr) {
        report_error(TSNode{kid(c, Field::f_name), prp_buf.get()}, "protocol-redeclared", "name", std::format("`{}` is already declared in this signature", name),
                     "give each protocol instance its own name");
      }
    } else if (c->kind == Kind::contract_clause) {
      check_contract_claim(c, kid(c, Field::f_select), kid(c, Field::f_argument));
    }
  }
  std::erase_if(sig->kids, [](const Ast* c) { return c->field == Field::f_constraint; });
}

// A `[debug]` output is a model the contract reads, not a port: declare it as
// state of the body.
std::vector<std::string> Prp2lnast::move_debug_outputs(Ast* outs, Ast* code) {
  const auto is_debug = [&](const Ast* port) {
    const Ast* cast = port->kind == Kind::typed_identifier ? kid(port, Field::f_type) : nullptr;
    const Ast* attrs = cast != nullptr ? kid(cast, Field::f_attribute) : nullptr;
    return attrs != nullptr && std::any_of(attrs->kids.begin(), attrs->kids.end(), [&](const Ast* a) { return contract_text(a) == "debug"; });
  };
  std::vector<Ast*> kept;
  std::vector<Ast*> moved;
  std::vector<std::string> names;
  for (size_t i = 0; i < outs->kids.size();) {
    // [mod] typed_identifier [definition]
    Ast* mod = outs->kids[i]->field == Field::f_mod ? outs->kids[i++] : nullptr;
    Ast* port = outs->kids[i++];
    Ast* init = i < outs->kids.size() && outs->kids[i]->field == Field::f_definition ? outs->kids[i++] : nullptr;
    if (!is_debug(port)) {
      for (Ast* k : {mod, port, init}) {
        if (k != nullptr) {
          kept.push_back(k);
        }
      }
      continue;
    }
    const auto text = [&](const Ast* k) { return std::string(get_text(TSNode{const_cast<Ast*>(k), prp_buf.get()})); };
    // The body declaration has no landing cycle.
    Ast* cast = kid(port, Field::f_type);
    auto type = text(cast);
    if (const Ast* slot = kid(cast, Field::f_timing)) {
      const auto from = slot->start_byte - cast->start_byte;
      const auto sign = type.rfind('@', from);
      type.erase(sign, slot->end_byte - cast->start_byte - sign);
    }
    names.push_back(contract_text(kid(port, Field::f_identifier)));
    moved.push_back(parse_synth(std::format("{} {}{} = {}", mod != nullptr ? "reg" : "mut", text(kid(port, Field::f_identifier)), type,
                                            init != nullptr ? text(init) : "nil"),
                                port, /*as_statement=*/true));
  }
  if (moved.empty()) {
    return {};
  }
  outs->kids = std::move(kept);
  auto pos = std::find_if(code->kids.begin(), code->kids.end(), [](const Ast* k) { return k->field != Field::f_attributes; });
  code->kids.insert(pos, moved.begin(), moved.end());
  return names;
}

// A model only the contract read is not hardware: with the contract gone, its
// declaration and its writes go too. One that the body still reads (a plain
// `assert`, a printout) stays.
void Prp2lnast::drop_unread_models(Ast* code, std::vector<std::string> models) {
  // The name a statement writes, if all it does is write one variable.
  const auto written = [&](const Ast* s) -> std::string {
    const Ast* lv = s->kind == Kind::assignment ? kid(s, Field::f_lvalue) : nullptr;
    while (lv != nullptr && lv->kind != Kind::identifier) {
      if (lv->kind == Kind::lvalue_list || lv->kids.empty()) {
        return {};
      }
      lv = lv->kids.front();
    }
    return lv != nullptr ? contract_text(lv) : std::string{};
  };
  for (bool again = true; again;) {  // one model may feed another
    again = false;
    for (auto it = models.begin(); it != models.end();) {
      const auto& name = *it;
      const auto reads = [&](const auto& self, const Ast* n) -> bool {
        if (n->kind == Kind::identifier && contract_text(n) == name) {
          return true;
        }
        return std::any_of(n->kids.begin(), n->kids.end(), [&](const Ast* k) { return written(k) != name && self(self, k); });
      };
      if (reads(reads, code)) {
        ++it;
        continue;
      }
      const auto drop = [&](const auto& self, Ast* n) -> void {
        std::erase_if(n->kids, [&](const Ast* k) { return written(k) == name; });
        for (Ast* k : n->kids) {
          self(self, k);
        }
      };
      drop(drop, code);
      it = models.erase(it);
      again = true;
    }
  }
}

// `protocol p<G>(a) -> (d) clauses`: the contract of a connection.
void Prp2lnast::check_protocol(Ast* protocol) {
  Ast* sig = kid(protocol, Kind::function_definition_decl);
  if (kid(protocol, Field::f_pub) != nullptr) {
    lnast->add_pub(contract_text(kid(protocol, Field::f_name)), "protocol", mint_src(TSNode{kid(protocol, Field::f_name), prp_buf.get()}));
  }
  contract_scopes_.emplace_back();
  read_signature_contracts(sig);
  if (contract_scopes_.back().empty()) {
    report_error(TSNode{protocol, prp_buf.get()}, "protocol-token", "type",
                 std::format("protocol `{}` declares no token", contract_text(kid(protocol, Field::f_name))),
                 "a protocol says how requests and responses pair up: `token tx(req=(port=a), resp=(port=d), pair=tag)`");
  }
  contract_scopes_.pop_back();
}
