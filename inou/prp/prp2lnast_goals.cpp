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
//   order, one   two counters, of the tokens that entered the hop and of the
//                ones that left it, and the values of one arbitrary token: the
//                k-th to enter, where k is a register that is never written,
//                so the proof covers every token however many are in flight
//                (`::[max=N]` claims at most N). A queue of at most `max`
//                entries, oldest first, when tokens may be killed, a `tag`
//                hop comes first, or `max` is at most 64
//   tag          one bit per tag, and the values of one arbitrary tag: a
//                register that is never written, so the proof covers them all
//                (every tag has its entry when a claim indexes the token or is
//                assumed)
//   lanes        `lanes=N` at a point: up to N tokens in one cycle, lane 0 the
//                oldest; the hops next to it are `order`, which count, or
//                `stage` lane to lane
//   fork, join   `fork=p.q` at the first point of a token: a child of token `p`
//                that starts at its point `q`; `join=(c, ..)` at a later point
//                of `p`: the parent waits there for those children, which keep
//                the order of the fork point
//   early        `early=s[i]` where a token writes the cell `i` of the array `s`
//                before it commits, `commit=m` where it commits through the map
//                `m`: one token, one cell and one map index are followed
//
// Everything is read at the end of the scope that declares the token, when each
// wire and variable has its final value. A register means the value the cycle
// started with, whatever the body wrote since.
//
// What cannot be expressed yet is an OPEN goal: a `contract-goal-open` warning
// with its name and reason. It is never counted as proven.

#include <fnmatch.h>

#include <algorithm>
#include <bit>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "diag.hpp"
#include "formal_blocks.hpp"
#include "hash_util.hpp"
#include "prp2lnast.hpp"
#include "prp_import.hpp"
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

constexpr int      k_default_max = 8;           // entries of a queue model; `::[max=N]` changes it
constexpr int      k_queue_max   = 64;          // more entries than a queue model may have
constexpr uint64_t k_count_max   = 4294967295;  // the tokens two 32-bit counters tell apart

bool g_goals = false;
std::string g_top;
std::string g_only;  // `formal.goal`: a glob over `Lambda.kind.name`; empty for all
bool g_walls = true;
std::vector<Prp2lnast::Contract_goal> g_list;
std::set<std::string> g_opt_outs;
std::string g_claim;
thread_local std::set<std::string> g_reading;  // files on this worker's import stack
std::vector<std::string> g_helpers;

// What the caller of a lambda may read of it: its outputs, and the models its
// contract is written with, which goals mode turns into extra outputs.
struct Callee {
  std::string kind;
  std::vector<std::string> visible;
  bool closed = false;                                                             // a caller sees its contract, and not its body: it calls `<name>__ct_wall`
  std::map<std::string, std::string> models;                                       // name -> type
  std::set<std::string> blank;                                                     // the models that start with no value (`= nil`)
  std::map<std::string, std::vector<std::pair<std::string, std::string>>> tokens;  // of the signature: point, and the rule that leads to it
  [[nodiscard]] bool grows() const { return kind == "mod" && (closed || !models.empty() || !tokens.empty()); }  // goals mode adds outputs
};
struct File_info {
  std::map<std::string, std::string> imports;  // name -> spec
  std::map<std::string, Callee> lambdas;
  std::map<std::string, std::vector<std::string>> tuples;  // type name -> its fields
};
std::map<std::string, File_info> g_files;
std::mutex g_files_mutex;
std::mutex g_records_mutex;  // g_list, g_opt_outs and g_claim: units are lowered in parallel

std::string_view bytes(std::string_view src, const Ast* n) { return src.substr(n->start_byte, n->end_byte - n->start_byte); }

std::string join_with(const std::vector<std::string>& items, std::string_view sep) {
  std::string out;
  for (const auto& i : items) {
    out += (out.empty() ? "" : std::string(sep)) + i;
  }
  return out;
}

// The field names of `(a:T, b:U)`; empty for anything else.
std::vector<std::string> tuple_fields(std::string_view type) {
  std::vector<std::string> out;
  if (type.size() < 2 || type.front() != '(' || type.back() != ')') {
    return out;
  }
  int depth = 0;
  size_t from = 1;
  for (size_t i = 1; i < type.size(); ++i) {
    if (depth == 0 && (type[i] == ',' || i + 1 == type.size())) {
      auto item = type.substr(from, i - from);
      item.remove_prefix(std::min(item.find_first_not_of(" \n\t"), item.size()));
      from = i + 1;
      if (item.empty()) {
        continue;
      }
      const auto end = item.find_first_of(":= ");
      if (end == 0 || end == std::string_view::npos || item[end] == ' ') {
        return {};
      }
      out.emplace_back(item.substr(0, end));
    } else if (std::string_view("([<").contains(type[i])) {
      ++depth;
    } else if (std::string_view(")]>").contains(type[i])) {
      --depth;
    }
  }
  return out;
}

// A closed unit seen from a caller. `X__ct_wall` has the ports and the clauses of
// `X`: its outputs are any values that keep the `ensures`, and its `requires`
// are goals. Beside them `X` itself runs on any inputs that keep the
// `requires`, so its own goals are proven once per specialization and do not
// depend on the caller. The two `mod`s of free values have no body (tolg).
constexpr std::string_view k_wall = "__ct_wall";

std::string wall_of(std::string_view file, std::string_view src, const Ast* lambda) {
  const Ast* sig = kid(lambda, Kind::function_definition_decl);
  const Ast* code = kid(lambda, Field::f_code);
  const Ast* name = kid(lambda, Field::f_name);
  const Ast* kind = kid(lambda, Field::f_func_type);
  if (sig == nullptr || code == nullptr || name == nullptr || kind == nullptr || kind->kind != Kind::mod_lambda) {
    return {};
  }
  std::string clauses;
  std::set<std::string> said;
  bool promises = false;
  const auto names = [&](const auto& self, const Ast* n, std::set<std::string>& out) -> void {
    if (n->kind == Kind::identifier) {
      out.insert(std::string(bytes(src, n)));
    }
    for (const Ast* k : n->kids) {
      self(self, k, out);
    }
  };
  for (const Ast* c : sig->kids) {
    if (c->kind == Kind::protocol_clause) {
      return {};  // its goals are split between the two sides already
    }
    if (c->kind == Kind::contract_clause || c->kind == Kind::token_declaration) {
      promises |= c->kind == Kind::token_declaration || !bytes(src, c).starts_with("requires");
      clauses += "  " + std::string(bytes(src, c)) + "\n";
      names(names, c, said);
    }
  }
  if (!promises) {
    return {};
  }
  // A clause may read a register of the body: then the body is needed.
  bool reads_body = false;
  const auto body = [&](const auto& self, const Ast* n) -> void {
    if (n->kind == Kind::typed_identifier && kid(n, Field::f_identifier) != nullptr) {
      reads_body |= said.contains(std::string(bytes(src, kid(n, Field::f_identifier))));
    }
    if (n->kind == Kind::lambda) {
      return;
    }
    for (const Ast* k : n->kids) {
      self(self, k);
    }
  };
  std::string generics;
  std::string given;
  if (const Ast* g = kid(sig, Field::f_generic)) {
    generics = "<" + std::string(bytes(src, g)) + ">";
    const auto each = [&](const auto& self, const Ast* n) -> void {
      if (n->kind == Kind::typed_identifier) {
        const auto id = bytes(src, kid(n, Field::f_identifier));
        given += std::format("{}{}={}", given.empty() ? "" : ", ", id, id);
        return;
      }
      for (const Ast* k : n->kids) {
        self(self, k);
      }
    };
    each(each, g);
    given = "<" + given + ">";
  }
  struct Port {
    std::string name;
    std::string type;
    std::string timing;
  };
  bool plain = true;
  std::set<std::string> ports;
  const auto read = [&](const Ast* list) {
    std::vector<Port> out;
    if (list == nullptr || list->kind != Kind::arg_list) {
      plain &= list == nullptr;
      return out;
    }
    for (const Ast* k : list->kids) {
      if (k->field == Field::f_mod) {
        plain &= bytes(src, k) == "reg";  // a `ref` or a rest argument is not a value
      }
      if (k->kind != Kind::typed_identifier) {
        continue;
      }
      Port q{.name = std::string(bytes(src, kid(k, Field::f_identifier)))};
      const Ast* cast = kid(k, Field::f_type);
      const Ast* type = cast == nullptr ? nullptr : kid(cast, Field::f_type);
      if (type == nullptr || kid(cast, Field::f_attribute) != nullptr) {
        plain = false;  // no type to declare, or a `debug` model, which lives in the body
        return out;
      }
      q.type = bytes(src, type);
      const Ast* slot = kid(k, Field::f_timing) != nullptr ? kid(k, Field::f_timing) : kid(cast, Field::f_timing);
      q.timing = slot == nullptr ? std::string{} : "@" + std::string(bytes(src, slot));
      ports.insert(q.name);
      out.push_back(std::move(q));
    }
    return out;
  };
  const auto ins = read(kid(sig, Field::f_input));
  const auto outs = read(kid(sig, Field::f_output));
  for (const auto& o : outs) {
    plain &= o.type != "Clock" && o.type != "Reset";
  }
  for (const auto& q : ports) {
    said.erase(q);
  }
  body(body, code);
  if (!plain || reads_body || outs.empty()) {
    return {};
  }
  const std::string x(bytes(src, name));
  if (x == g_top || g_top == std::filesystem::path(file).stem().string() + "." + x) {
    return {};  // it has no caller
  }
  const auto through = [](const Port& q) { return q.type == "Clock" || q.type == "Reset"; };
  const auto list = [](const std::vector<std::string>& items) {
    std::string out;
    for (const auto& i : items) {
      out += (out.empty() ? "" : ", ") + i;
    }
    return "(" + out + ")";
  };
  const auto free_unit = [&](std::string_view which, const std::vector<Port>& qs) {
    std::vector<std::string> decls;
    std::string regs;
    std::string stores;
    for (const auto& q : qs) {
      decls.push_back(std::format("{}:{}@[]", q.name, q.type));
      regs += std::format("  reg __ct_r_{}:{} = nil; ", q.name, q.type);
      stores += std::format("  {0} = __ct_r_{0}; ", q.name);
    }
    return std::format("mod {}{}{}::[timecheck=false]() -> {} {{\n{}{}}}\n", x, which, generics, list(decls), regs, stores);
  };
  std::vector<Port> free_ins;
  std::vector<std::string> in_decls;
  std::vector<std::string> args;
  for (const auto& q : ins) {
    in_decls.push_back(std::format("{}:{}{}", q.name, q.type, q.timing));
    args.push_back(through(q) ? std::format("{0}={0}", q.name) : std::format("{0}=__ct_any.{0}", q.name));
    if (!through(q)) {
      free_ins.push_back(q);
    }
  }
  std::vector<std::string> out_decls;
  std::string stores;
  for (const auto& q : outs) {
    out_decls.push_back(std::format("{}:{}{}", q.name, q.type, q.timing));
    stores += std::format("  {0} = __ct_some.{0}; ", q.name);
  }
  // An instance nobody reads is dropped, with its goals.
  const auto flat = std::find_if(outs.begin(), outs.end(), [](const Port& q) {
    return q.type == "Bool" || q.type.starts_with("Unsigned") || q.type.starts_with("Signed")
           || (q.type.size() > 1 && (q.type[0] == 'U' || q.type[0] == 'S') && q.type.find_first_not_of("0123456789", 1) == std::string::npos);
  });
  if (flat == outs.end()) {
    return {};
  }
  out_decls.push_back("__ctm_unit:Bool@[]");
  std::string text = "\n" + free_unit("__ct_out", outs);
  if (!free_ins.empty()) {
    text += free_unit("__ct_in", free_ins);
  }
  text += std::format("pub mod {}{}{}::[timecheck=false]{} -> {}\n{}{{\n", x, k_wall, generics, list(in_decls), list(out_decls), clauses);
  text += std::format("  const __ct_some = {}__ct_out{}(); {}", x, given, stores);
  if (!free_ins.empty()) {
    text += std::format("  const __ct_any = {}__ct_in{}(); ", x, given);
  }
  return text + std::format("  const __ct_unit = {0}{1}{2}; __ctm_unit = __ct_unit.{3} == __ct_some.{3}\n}}\n", x, given, list(args), flat->name);
}

const File_info& file_info(const std::string& file, std::string_view given) {
  {
    const std::lock_guard lock(g_files_mutex);
    if (const auto it = g_files.find(file); it != g_files.end()) {
      return it->second;
    }
  }
  // Imports can re-enter file_info. Build privately, then publish a complete
  // entry. Map references stay valid until the workers finish the compile.
  std::string src(given);
  if (src.empty()) {
    src = Prp2lnast::contract_walls(file, livehd::prp_import::read_unit(file).value_or(std::string{}));
  }
  File_info info;
  const auto name_of = [&](const Ast* n) { return std::string(str_tools::canonical_escaped_ident(bytes(src, n))); };
  try {
    prpparse::Source_buffer buf(file, src);
    prpparse::Parser parser(buf);
    while (const Ast* top = parser.parse_next()) {
      if (top->kind == Kind::lambda) {
        const Ast* name = kid(top, Field::f_name);
        const Ast* sig = kid(top, Kind::function_definition_decl);
        if (name == nullptr || sig == nullptr) {
          continue;
        }
        auto& c = info.lambdas[name_of(name)];
        const auto head = std::string(src.substr(top->start_byte, name->start_byte - top->start_byte));
        for (const auto* k : {"comb", "pipe", "mod", "fluid"}) {
          if (head.contains(k)) {
            c.kind = k;
          }
        }
        const auto tokens = [&](const auto& self, const Ast* n) -> void {
          if (n->kind != Kind::token_declaration) {
            for (const Ast* k : n->kids) {
              self(self, k);
            }
            return;
          }
          const Ast* args = kid(n, Field::f_argument);
          std::string all;
          std::vector<std::pair<std::string, std::string>> points;
          for (const Ast* item : args == nullptr ? std::vector<Ast*>{} : args->kids) {
            if (item->kind != Kind::arg_assignment) {
              points.emplace_back(std::string(bytes(src, item)), "");
              continue;
            }
            const auto id = name_of(kid(item, Field::f_lvalue));
            const Ast* value = kid(item, Field::f_rvalue);
            if (id == "pair") {
              all = bytes(src, value);
            } else if (id != "kill") {
              std::string pair;
              for (const Ast* f : value->kids) {
                if (kid(f, Field::f_lvalue) != nullptr && bytes(src, kid(f, Field::f_lvalue)) == "pair") {
                  pair = bytes(src, kid(f, Field::f_rvalue));
                }
              }
              points.emplace_back(id, pair);
            }
          }
          for (auto& [point, pair] : points) {
            pair = pair.empty() ? all : pair;
          }
          c.tokens[name_of(kid(n, Field::f_name))] = std::move(points);
        };
        tokens(tokens, sig);
        const Ast* outs = kid(sig, Field::f_output);
        for (const Ast* port : outs == nullptr ? std::vector<Ast*>{} : outs->kids) {
          if (port->kind != Kind::typed_identifier) {
            continue;
          }
          const auto id = name_of(kid(port, Field::f_identifier));
          const Ast* cast = kid(port, Field::f_type);
          const Ast* attrs = cast == nullptr ? nullptr : kid(cast, Field::f_attribute);
          const bool debug = attrs != nullptr && std::any_of(attrs->kids.begin(), attrs->kids.end(), [&](const Ast* a) { return bytes(src, a) == "debug"; });
          if (id.starts_with("__ctm_")) {
            continue;
          }
          if (debug) {
            const Ast* type = kid(cast, Field::f_type);
            c.models[id] = type == nullptr ? std::string{} : std::string(bytes(src, type));
            const auto rest = src.substr(port->end_byte, 16);
            const auto eq = rest.find_first_not_of(" \n");
            if (eq != std::string::npos && rest.substr(eq).starts_with("= nil")) {
              c.blank.insert(id);
            }
          } else {
            c.visible.push_back(id);
          }
        }
        continue;
      }
      if (top->kind == Kind::type_statement) {
        const auto whole = bytes(src, top);
        const auto eq = whole.find('=', kid(top, Field::f_name) == nullptr ? 0 : kid(top, Field::f_name)->end_byte - top->start_byte);
        auto body = eq == std::string_view::npos ? std::string_view{} : whole.substr(eq + 1);
        body.remove_prefix(std::min(body.find_first_not_of(" \n\t"), body.size()));
        if (auto fields = tuple_fields(body); !fields.empty() && kid(top, Field::f_name) != nullptr) {
          auto name = name_of(kid(top, Field::f_name));
          info.tuples[name.substr(0, name.find('<'))] = std::move(fields);
        }
        continue;
      }
      const Ast* lv = kid(top, Field::f_lvalue);
      const Ast* rv = kid(top, Field::f_rvalue);
      if (lv == nullptr || rv == nullptr) {
        continue;
      }
      const auto text = bytes(src, rv);
      const auto a = text.find_first_of("\"'");
      const auto b = a == std::string_view::npos ? a : text.find(text[a], a + 1);
      if (text.starts_with("import(") && b != std::string_view::npos) {
        info.imports[name_of(lv)] = std::string(text.substr(a + 1, b - a - 1));
      }
    }
  } catch (const prpparse::Parse_error&) {  // its own compile reports it
  }
  for (auto& [name, c] : info.lambdas) {
    c.closed = info.lambdas.contains(name + std::string(k_wall));
  }
  const std::lock_guard lock(g_files_mutex);
  return g_files.try_emplace(file, std::move(info)).first->second;
}

}  // namespace

static std::string one_line(std::string_view text);

// All that a lambda of `file` may be made of: the file and what it imports,
// without comments or layout.
static std::string reached_text(const std::string& file, std::string_view source) {
  std::string out;
  std::set<std::string> seen{file};
  const auto take = [&](const auto& self, const std::string& path, std::string_view given) -> void {
    std::string text(given);
    if (given.empty()) {
      text = livehd::prp_import::read_unit(path).value_or(std::string{});
    }
    for (const char ch : one_line(text)) {
      if (ch != ' ' && ch != '\t') {
        out += ch;
      }
    }
    for (const auto& [name, spec] : file_info(path, given).imports) {
      const auto from = livehd::formal_blocks::resolve_import(path, spec).first;
      if (!from.empty() && seen.insert(from).second) {
        self(self, from, {});
      }
    }
  };
  take(take, file, source);
  return out;
}

void Prp2lnast::set_contract_goals(bool on, std::string_view top, std::vector<std::string> helper_files, std::string_view only, bool closed) {
  g_walls = closed && !top.empty();  // with no name given, the design is a single module
  if (on) {                          // the account of the last run outlives it
    g_list.clear();
    g_opt_outs.clear();
    g_claim.clear();
  }
  g_only = only;
  g_goals = on;
  {
    const std::lock_guard lock(g_files_mutex);
    g_files.clear();
  }
  g_top = top;
  g_helpers = std::move(helper_files);
}
bool Prp2lnast::contract_goals() { return g_goals; }
const std::vector<Prp2lnast::Contract_goal>& Prp2lnast::contract_goal_list() { return g_list; }
const std::set<std::string>& Prp2lnast::contract_opt_outs() { return g_opt_outs; }
std::string Prp2lnast::contract_claim_digest() { return g_claim.empty() ? std::string{} : std::format("{:016x}", livehd::hash_util::fnv1a64(g_claim)); }

// On one line and without comments, so no line of the source moves.
static std::string one_line(std::string_view text) {
  std::string out;
  char quote = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (quote != 0) {
      quote = c == quote ? 0 : quote;
    } else if (c == '"' || c == '\'') {
      quote = c;
    } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
      i = std::min(text.find('\n', i), text.size()) - 1;
      continue;
    } else if (c == '\n') {
      out += ' ';
      continue;
    }
    out += c;
  }
  return out;
}

// A source with the walls of its closed units, each right after its unit.
std::string Prp2lnast::contract_walls(std::string_view file, std::string_view source) {
  std::string out(source);
  if (!g_goals || !g_walls) {
    return out;
  }
  size_t moved = 0;
  try {
    prpparse::Source_buffer buf{std::string(file), std::string(source)};
    prpparse::Parser parser(buf);
    while (const Ast* top = parser.parse_next()) {
      if (top->kind == Kind::lambda) {
        const auto wall = one_line(wall_of(file, source, top));
        out.insert(top->end_byte + moved, wall);
        moved += wall.size();
        continue;
      }
      // `const Queue = import("Queue.Queue")` of a closed unit
      const Ast* lv = kid(top, Field::f_lvalue);
      const Ast* rv = kid(top, Field::f_rvalue);
      const auto text = rv == nullptr ? std::string_view{} : bytes(source, rv);
      const auto a = text.find_first_of("\"'");
      const auto b = a == std::string_view::npos ? a : text.find(text[a], a + 1);
      if (lv == nullptr || !text.starts_with("import(") || b == std::string_view::npos) {
        continue;
      }
      const auto spec = std::string(text.substr(a + 1, b - a - 1));
      const auto [from, unit] = livehd::formal_blocks::resolve_import(std::string(file), spec);
      if (from.empty() || unit.empty() || !g_reading.insert(from).second) {
        continue;
      }
      const auto& there = file_info(from, {}).lambdas;
      g_reading.erase(from);
      if (const auto it = there.find(unit); it != there.end() && it->second.closed) {
        const auto more = std::format("; const {0}{1} = import(\"{2}{1}\")", bytes(source, lv), k_wall, spec);
        out.insert(top->end_byte + moved, more);
        moved += more.size();
      }
    }
  } catch (const prpparse::Parse_error&) {  // its own compile reports it
    return std::string(source);
  }
  return out;
}

std::string Prp2lnast::contract_goals_key() {
  if (!g_goals) {
    return {};
  }
  std::string key = std::format("contract_goals|{}|{}|{}", g_top, g_only, g_walls);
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
  void read_children();
  void call_wall(Ast* call);
  [[nodiscard]] std::vector<std::pair<std::string, std::string>> token_ports();
  [[nodiscard]] const auto& ports() const { return ports_; }
  void apply();
  [[nodiscard]] bool fluid() const { return lambda_kind_ == "fluid" && !edits_.empty(); }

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
    bool has_clause = false;                                // `ensures(..)` on the declaration
    std::vector<std::pair<const Ast*, const Ast*>> values;  // what is assigned to it, and in which scope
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
    uint64_t max = k_default_max;
    bool max_given = false;  // `::[max=N]`: a claim about the design
    std::vector<Value> values;
    bool indexed = false;  // some claim reads `t[tag]`
    bool aged = false;     // tokens are numbered: they may be killed, or finish out of order and leave in order
    bool assumed = false;  // some claim about it is used as a fact
    bool counted = false;  // its `order` and `one` hops count tokens and follow one of them, not a queue
    bool mapped = false;   // its `order` hops after a `tag` hop keep a map by tag, with each token's age
    bool reads_len = false;  // some claim reads `t.len()`
    std::vector<int> lanes;     // `lanes=N` of each point: the tokens it holds in one cycle
    int parent = -1;  // `fork=p.q` at its first point: a child of token `p` (its index), started at its point `q`
    size_t fork = 0;
    std::string why_open;  // what makes its goals open, found before they are written

    [[nodiscard]] int lanes_at(size_t point) const { return point < lanes.size() ? lanes[point] : 1; }
    // A hop next to a point with lanes: no token crosses it in the cycle it enters.
    [[nodiscard]] bool wide(size_t point) const { return lanes_at(point) > 1 || (point > 0 && lanes_at(point - 1) > 1); }
    [[nodiscard]] int depth(size_t point) const { return t.points[point].pair == "one" ? 1 : static_cast<int>(std::min<uint64_t>(max, k_queue_max)); }
    [[nodiscard]] bool counts(size_t point) const { return counted && point > 0 && t.points[point].pair != "stage" && t.points[point].pair != "tag"; }
    // An `order` hop after a `tag` hop that keeps a map by tag.
    [[nodiscard]] bool keyed(size_t point) const {
      return mapped && point > 0 && point < t.points.size() && t.points[point].pair == "order"
             && std::any_of(t.points.begin() + 1, t.points.begin() + static_cast<long>(point), [](const Point& q) { return q.pair == "tag"; });
    }
    // The `tag` point whose tag a keyed hop keeps: the last one before it.
    [[nodiscard]] size_t tag_point(size_t point) const {
      size_t q = point;
      while (q-- > 0) {
        if (t.points[q].pair == "tag") {
          return q;
        }
      }
      return 0;
    }
    // A hop that counts comes at or before `point`: what the point holds is
    // known for the followed token only.
    [[nodiscard]] bool follows(size_t point) const {
      for (size_t q = 1; q <= point && q < t.points.size(); ++q) {
        if (counts(q)) {
          return true;
        }
      }
      return false;
    }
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
  // One claim that carries values of its own through the stages of the token.
  struct Local {
    std::string expr;
    size_t home = 0;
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
  struct Side {  // one claim of a wall
    std::string name;
    std::string cond;
    std::string goal;
    bool fact = false;  // the unit's side, else its caller's
    const Ast* at = nullptr;
  };
  std::vector<Side> sides_;

  Prp2lnast& p_;
  Ast* lambda_;
  Ast* code_ = nullptr;
  std::string lambda_name_;
  std::string lambda_kind_;
  std::set<std::string> own_bits_;  // `req.[retry]`: what a fluid stage computes
  std::map<std::string, std::vector<Decl>> decls_;
  std::map<const Ast*, const Ast*> scope_parent_;
  std::vector<Tok> toks_;
  std::vector<Claim> claims_;
  std::vector<Edit> edits_;
  std::vector<std::pair<const Ast*, Ast*>> instances_;
  std::map<std::string, std::string> only_;  // instance whose name holds its one output -> that output
  std::set<std::string> snapshots_;
  std::map<std::string, int> unnamed_;
  int claim_ids_ = 0;
  bool wall_ = false;                                       // this lambda is the `__ct_wall` of a unit
  bool closed_ = false;                                     // this unit runs inside its wall
  std::map<const Ast*, const Callee*> walled_;              // calls that go to the wall of their callee
  std::vector<std::pair<std::string, std::string>> ports_;  // `name:type`, value
  std::set<std::string> pipe_delays_;
  std::map<const Tok*, std::vector<std::pair<std::string, std::string>>> held_;  // `stable` payloads: register, value
  std::map<const Tok*, std::vector<std::string>> early_next_;                    // what the followed token of `early` state keeps
  std::set<const Tok*> statused_;                                                // tokens whose identities `lower_status` follows
  std::vector<std::pair<std::string, const Tok*>> owners_;                       // what a claim declares, and its token
  std::map<const Ast*, const Ast*> loops_;                                       // body of a `for` -> the statement
  std::set<std::string> followed_;
  std::vector<std::function<void()>> late_front_;
  std::set<std::string> guards_;              // when the values just rendered are the followed tag's
  std::set<std::string> dead_links_;          // protocol uses that could not be expanded
  std::map<std::string, std::string> links_;  // `mem.tx` -> the token of that use of the protocol

  [[nodiscard]] std::string raw(const Ast* n) const { return std::string(p_.get_text(TSNode{const_cast<Ast*>(n), p_.prp_buf.get()})); }
  [[nodiscard]] std::string word(const Ast* n) const { return p_.contract_text(n); }

  void list_goal(const std::string& unit, const std::string& name, const Ast* at, std::string_view why = {}) {
    const auto& src = p_.prp_file;
    const auto end = src.begin() + static_cast<long>(std::min<size_t>(at == nullptr ? 0 : at->start_byte, src.size()));
    Prp2lnast::Contract_goal goal{.unit = unit,
                                  .name = name,
                                  .file = std::filesystem::path(p_.src_filename).filename().string(),
                                  .line = 1 + static_cast<size_t>(std::count(src.begin(), end, '\n')),
                                  .open = !why.empty(),
                                  .why = std::string(why),
                                  .text = why.empty() ? std::string{} : reached_text(p_.src_filename, src)};
    const std::lock_guard lock(g_records_mutex);
    g_list.push_back(std::move(goal));
  }
  void open(const Ast* at, const std::string& name, std::string_view why) {
    if (wall_) {
      return;  // the unit says it
    }
    list_goal(lambda_name_, name, at, why);
    livehd::diag::warn("inou.prp", "contract-goal-open", "unsupported").msg("open goal: `{}.{}` is not checked: {}", lambda_name_, name, why).emit();
  }

  void collect_ports(const Ast* sig);
  void resolve_forks();
  void lower_joins();
  void lower_status(Tok& t);
  void candidates(Tok& t);
  void lower_early(Tok& t);
  void collect_values(const Ast* scope);
  void collect_scope(const Ast* scope, const Ast* parent);
  void collect_stmt(const Ast* s, const Ast* scope);
  void fluid_point(Point& q, const Ast* at);
  [[nodiscard]] static std::string own_bit(const std::string& port, std::string_view bit) { return std::format("__ct_{}_of_{}", bit, port); }
  void bind_own_bits();
  void add_token(const Ast* decl, const Ast* scope, bool signature);
  void add_claim(const Ast* call, const Ast* select, const Ast* args, const Ast* scope, std::string kind, std::string self, bool on_decl);
  void expand_protocol(const Ast* clause);
  std::string substitute(const Ast* n, Link& l);
  std::string port_field(Link& l, const std::string& port, const std::string& field);
  [[nodiscard]] std::pair<const File_info*, std::string> declared_in(const std::string& path) const;
  [[nodiscard]] std::vector<std::string> fields_of(const std::string& type) const;
  [[nodiscard]] const Callee* callee_of(const Ast* call) const;
  [[nodiscard]] std::optional<std::string> child_token(const std::string& path, std::string_view what, const Ast* scope) const;
  [[nodiscard]] bool starts_blank(const std::string& path, const Ast* scope) const;
  [[nodiscard]] std::optional<std::string> child_model(const std::string& path, const Ast* scope) const;
  [[nodiscard]] size_t write_point(const std::string& state, const Tok& t, size_t finish) const;
  static std::string event(const Tok& t, size_t point, std::string_view name) { return std::format("{}_{}", pre(t, point), name); }
  // The statements of one claim, in the scope of its token or in a loop there.
  struct Emit {
    Contract_goals* goals = nullptr;
    const Ast* scope = nullptr;
    const Ast* at = nullptr;
    const Ast* loop = nullptr;
    std::string header;
    std::vector<std::string> lines;
    std::vector<std::function<void()>> after;
    void say(const std::string& text) {
      if (loop != nullptr) {
        lines.push_back(text);
      } else {
        goals->add(scope, text, at);
      }
    }
    void flush();
  };
  Emit emit_for(const Claim& c, const Tok& t, const Ast* scope);
  std::string lift(const std::string& root, const Decl& d, const Ast* scope);
  static void carry_locals(const Tok& t, const std::vector<Local>& locals, const std::string& id, size_t to, Emit& out, bool update);
  void finish_claim(Emit& out, const Tok& t, const std::vector<std::pair<std::string, std::string>>& goals, std::string_view verb, const Ast* at);
  void add_helpers();
  void add_helper_stmt(const Ast* s);
  void lower_token(Tok& t);
  std::string kill_of(Tok& t, const std::function<std::string(size_t)>& value);
  // A `kill` that takes a token only with every younger one: terms joined by
  // `or`, each a condition that reads no token, with at most one
  // `self.after(p)` beside it by `and`.
  struct Kill_term {
    std::vector<const Ast*> conds;
    std::string after;  // the point of `self.after(p)`, or empty
  };
  [[nodiscard]] std::optional<std::vector<Kill_term>> age_kill(const Tok& t) const;
  std::string term_cond(const Tok& t, const Kill_term& k);
  // Whether lane `p` of the point before `i` enters the hop to `i`, and how
  // many lanes before it do.
  [[nodiscard]] static std::string enter_lane(const Tok& t, size_t i, int p) {
    return t.lanes_at(i - 1) > 1 ? std::format("{}_enter{}", pre(t, i), p) : pre(t, i) + "_enter";
  }
  [[nodiscard]] static std::string entered_before(const Tok& t, size_t i, int p) {
    std::string out = "0";
    for (int q = 0; q < p; ++q) {
      out += std::format(" + (if {} {{ 1 }} else {{ 0 }})", enter_lane(t, i, q));
    }
    return out;
  }
  [[nodiscard]] static std::string label_of(const Tok& t, std::string_view rule) { return std::format("token.{}.{}", t.label.empty() ? t.t.name : t.label, rule); }
  [[nodiscard]] static size_t point_index(const Tok& t, const std::string& name) {
    for (size_t i = 0; i < t.t.points.size(); ++i) {
      if (t.t.points[i].name == name) {
        return i;
      }
    }
    throw Open{std::format("`self.after({})` names no point of `{}`", name, t.t.name)};
  }
  void out_of_order(Tok& t, size_t point, const std::string& name, const Ast* at);
  void keep_alive(Tok& t, size_t i, const std::vector<size_t>& vals, int depth);
  [[nodiscard]] bool decides(const Ast* n, const Ast* scope) const;
  void data_homes(const Ast* n, const Ast* scope, const Tok& t, std::map<size_t, std::string>& out, std::set<const Decl*>& seen) const;
  void check_homes();
  void lower_claim(const Claim& c);
  void lower_pipe_clause(const Claim& c, std::string_view verb);
  [[nodiscard]] std::map<std::string, int> output_stages() const;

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
    Tok* tok = nullptr;    // per token: null for one cycle
    size_t point = 0;      // the point the claim is checked at
    bool strict = false;   // an operand with no home is an error of the claim
    bool measure = false;  // first pass: find the latest point
    size_t latest = 0;
    bool any_home = false;
    std::vector<Local>* locals = nullptr;                       // inside a loop: values carried beside the claim
    std::string id;                                             // names what the claim declares
    const std::map<std::string, std::string>* names = nullptr;  // a clause of a `pipe`: a port, at the stage of the claim
    bool lifts = false;                                         // read after the loop the claim stands in
    bool atomic = false;                                        // it may read state, as each older token leaves it
    std::set<std::string> state;                                // the state it read
    std::string cell;                                           // replaces every read `state[i]`, when `i` is the followed cell
    std::string* index = nullptr;                               // receives that `i`
    std::function<std::string(size_t)> self_value;              // the condition of `kill`: a value of the token `self` names
    std::string self;
    const Ast* scope = nullptr;
    int lane = 0;  // at a point with lanes: the token of this lane
  };
  std::string render(const Ast* n, Read& r);
  void lower_atomic(const Claim& c, Tok& t, const Read& measured);
  std::string operand(const Ast* n, const std::string& path, Read& r, const std::string& element = {});
  [[nodiscard]] std::optional<std::string> dotted(const Ast* n) const;
  [[nodiscard]] std::string current(const std::string& path, const Ast* scope, bool lifts = false);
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
  // The value `v` of the token at `point`. Past a hop that counts, it is the
  // followed token's only when that point is `_sure`: a claim that reads it is
  // judged for that token, and an arbitrary one stands for all of them.
  // At a point with lanes, `lane` says which token.
  std::string value_at(Tok& t, size_t v, size_t point, int lane = 0) {
    auto out = value_in(t, v, point, lane);
    if (point > t.values[v].home && t.follows(point)) {
      guards_.insert(std::format("!{}_sure{}", pre(t, point), t.lanes_at(point) > 1 ? std::to_string(lane) : std::string{}));
    }
    return out;
  }
  std::string value_in(Tok& t, size_t v, size_t point, int lane = 0) {
    auto& val = t.values[v];
    for (size_t q = val.home + 1; q <= point; ++q) {
      val.at.insert(q);
    }
    if (point == val.home) {
      return std::format("{}_v{}{}", pre(t), v, t.lanes_at(point) > 1 ? std::format("[{}]", lane) : std::string{});
    }
    if (t.counts(point) && t.wide(point)) {  // lane `lane`: a token of the hop, or one that enters and leaves at once
      std::string thru = std::format("{}_v{}", pre(t, point), v);
      for (int p = t.lanes_at(point - 1); p-- > 0;) {
        thru = std::format("if {} and ({}) == {} - {}_len {{ {} }} else {{ {} }}", enter_lane(t, point, p), entered_before(t, point, p), lane, pre(t, point),
                           value_in(t, v, point - 1, p), thru);
      }
      return std::format("(if {0}_len > {1} {{ {0}_v{2} }} else {{ {3} }})", pre(t, point), lane, v, thru);
    }
    const auto& pair = t.t.points[point].pair;
    const auto here = std::format("{}_v{}", pre(t, point), v);
    if (pair == "stage") {
      return t.lanes_at(point) > 1 ? std::format("{}_l{}", here, lane) : here;
    }
    if (pair == "tag") {
      if (follows_one(t, point)) {
        guards_.insert(std::format("{0}_tag != {0}_any", pre(t, point)));
        return std::format("(if {}_set#[{}_tag] != 0 {{ {} }} else {{ {} }})", pre(t, point), pre(t, point), here, value_in(t, v, point - 1));
      }
      if (packs(t, v, point)) {
        return std::format("(if {0}_set#[{0}_tag] != 0 {{ {0}_r{1} }} else {{ {2} }})", pre(t, point), v, value_in(t, v, point - 1));
      }
      return std::format("(if {0}_set#[{0}_tag] != 0 {{ {1}[{0}_tag] }} else {{ {2} }})", pre(t, point), here, value_in(t, v, point - 1));
    }
    // A token in the hop is the oldest one when the hop counts: its values are
    // the followed token's, recorded as it entered.
    if (t.keyed(point)) {  // the oldest token of the map, or one that passes through
      return std::format("(if {0}_some {{ {1}[{0}_old] }} else {{ {2} }})", pre(t, point), here, value_in(t, v, point - 1));
    }
    return std::format("(if {}_len != 0 {{ {}{} }} else {{ {} }})", pre(t, point), here, t.counts(point) ? "" : "_0", value_in(t, v, point - 1));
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

  // Tokens are numbered as they leave the first point: the number is a token's
  // identity, and its generation is how often the 32-bit count wrapped.
  static std::string age(const Tok& t) { return pre(t) + "_age"; }
  // Fewer than 2^31 tokens are in flight, so the difference of two numbers tells.
  static std::string younger(const std::string& a, const std::string& b) {
    const auto d = std::format("({} - {})#[0..<32]", a, b);
    return std::format("({0} != 0 and {0} < 2147483648)", d);
  }
  [[nodiscard]] static bool sorted(const Tok& t, size_t point) {  // an `order` hop after a `tag` hop
    return t.t.points[point].pair == "order"
           && std::any_of(t.t.points.begin(), t.t.points.begin() + static_cast<long>(point), [](const Point& q) { return q.pair == "tag"; });
  }
  static std::string pre(const Tok& t) { return "__ct_" + t.t.name; }
  static std::string pre(const Tok& t, size_t point) { return "__ct_" + t.t.name + "_" + t.t.points[point].name; }

  // ── statements ───────────────────────────────────────────────────────────
  void add(const Ast* scope, const std::string& text, const Ast* at, const Ast* after = nullptr, bool front = false) {
    Ast* s = p_.parse_synth(text, at, /*as_statement=*/true);
    edits_.push_back(Edit{.scope = scope, .after = after, .stmt = s, .front = front});
  }
  void check(const Ast* scope, std::string_view verb, const std::string& cond, const std::string& name, const Ast* at) {
    if (wall_) {  // the caller owes what the unit assumes, and may use what the unit owes
      verb = verb == "assert" ? "assume_nocheck" : "assert";
      // The unit owes it only while its caller keeps its side: a fact counts in
      // the cycles where every `requires` holds, or it would prove them itself.
      const auto side = std::format("__ct_{}{}", verb == "assert" ? "need" : "fact", sides_.size());
      add(scope, std::format("const {}:Bool = {}", side, cond), at);
      sides_.push_back({.name = side, .cond = cond, .goal = name, .fact = verb != "assert", .at = at});
      if (verb != "assert") {
        return;
      }
    }
    const auto unit = wall_ ? lambda_name_.substr(0, lambda_name_.size() - k_wall.size()) : lambda_name_;
    if (verb == "assert" && !g_only.empty() && fnmatch(g_only.c_str(), (unit + "." + name).c_str(), 0) != 0) {
      return;
    }
    if (verb == "assert") {
      list_goal(unit, name, at);
    }
    const auto* mark = verb == "assume_nocheck" && (wall_ || closed_) ? "wall." : "";
    add(scope, std::format("{}({}, \"{}{}\")", verb, cond, mark, name), at);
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
  [[nodiscard]] bool at_top() {
    if (!top_) {
      top_ = is_top();
    }
    return *top_;
  }
  [[nodiscard]] std::string_view environment() { return closed_ || wall_ || at_top() ? "assume_nocheck" : "assume"; }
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
        output |= (d != nullptr && !d->is_input) || word(n).starts_with("__ct_");  // a bit this unit computes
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
          decls_[name].back().has_clause = true;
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
    loops_[body] = s;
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
        t.max = digits && v.size() <= 10 ? std::stoull(v) : 0;
        t.max_given = true;
        if (t.max < 1 || t.max >= k_count_max) {
          p_.report_error(TSNode{const_cast<Ast*>(a), p_.prp_buf.get()}, "token-max", "type",
                          std::format("`max` of a token is a number from 1 to {}", k_count_max - 1),
                          "it claims the most tokens the design holds between two points");
        }
      } else {
        t.attrs += (t.attrs.empty() ? "" : ", ") + raw(a);
      }
    }
  }
  for (auto& q : t.t.points) {
    fluid_point(q, decl);
    int n = 1;
    if (const auto it = q.fields.find("lanes"); it != q.fields.end()) {
      const auto v = raw(it->second);
      const bool digits = !v.empty() && v.size() <= 2 && std::all_of(v.begin(), v.end(), [](char c) { return c >= '0' && c <= '9'; });
      n = digits ? std::stoi(v) : 0;
      if (n < 1 || n > 16) {
        p_.report_error(TSNode{const_cast<Ast*>(it->second), p_.prp_buf.get()}, "token-lanes", "type", "`lanes` of a point is a number from 1 to 16",
                        "it is how many tokens the point holds in one cycle");
      }
    }
    t.lanes.push_back(n);
  }
  toks_.push_back(std::move(t));
}

// A fluid port as a point: its handshake, its payload, and a retried payload
// stays. A bit this stage computes is a name bound where its value is known.
void Contract_goals::fluid_point(Point& q, const Ast* at) {
  const auto it = q.fields.find("port");
  if (it == q.fields.end()) {
    return;
  }
  const Ast* port = it->second;
  q.fields.erase(it);
  const auto path = dotted(port);
  if (!path) {
    p_.report_error(TSNode{const_cast<Ast*>(port), p_.prp_buf.get()}, "token-port", "type", "`port` of a point names a fluid port or variable",
                    "give the fields one by one: `(valid=…, retry=…, data=…)`");
  }
  const auto expression
      = [&](const std::string& text) { return kid(p_.parse_synth("assert(" + text + ")", at, /*as_statement=*/true), Field::f_argument)->kids.front(); };
  const auto* d = lookup(*path, nullptr);
  const bool own = lambda_kind_ == "fluid" && d != nullptr;
  for (const auto* bit : {"valid", "retry"}) {
    const bool computed = own && d->is_input == (std::string_view(bit) == "retry");
    if (computed) {
      own_bits_.insert(*path + ".[" + bit + "]");
    }
    q.fields.try_emplace(bit, expression(computed ? own_bit(*path, bit) : std::format("{}.[{}]", *path, bit)));
  }
  q.fields.try_emplace("data", port);
  q.fields.try_emplace("stable", expression("true"));
}

// In a `fluid` body the handshake exists once desugar_fluid ran: bind the bits
// it computes, just before it writes them.
void Contract_goals::bind_own_bits() {
  for (const auto& name : own_bits_) {
    const auto dot = name.find(".[");
    const auto port = name.substr(0, dot);
    const auto bit = name.substr(dot + 2, name.size() - dot - 3);
    std::string value = bit == "valid" ? "false" : "true";
    auto pos = code_->kids.end();
    for (auto s = code_->kids.begin(); s != code_->kids.end(); ++s) {
      const Ast* lv = (*s)->kind == Kind::assignment ? kid(*s, Field::f_lvalue) : nullptr;
      if (lv != nullptr && raw(lv) == name) {
        value = raw(kid(*s, Field::f_rvalue));
        pos = s;
      }
    }
    code_->kids.insert(pos, p_.parse_synth(std::format("const {} = {}", own_bit(port, bit), value), code_, /*as_statement=*/true));
  }
}

void Contract_goals::add_claim(const Ast* node, const Ast* select, const Ast* args, const Ast* scope, std::string kind, std::string self, bool on_decl) {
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
std::string Contract_goals::current(const std::string& path, const Ast* scope, bool lifts) {
  const auto dot = path.find('.');
  const auto root = path.substr(0, dot);
  const auto* d = lookup(root, scope);
  if (lifts && d != nullptr && d->scope == scope && !d->comptime) {
    return lift(root, *d, scope) + (dot == std::string::npos ? std::string{} : path.substr(dot));
  }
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

// `element` is a constant `[i]` that belongs to the operand: only that is carried.
std::string Contract_goals::operand(const Ast* n, const std::string& path, Read& r, const std::string& element) {
  auto root = path.substr(0, path.find('.'));
  auto full = path;
  if (root == "self" && !r.self.empty()) {
    full = r.self + path.substr(4);
    root = r.self;
  }
  if (r.self_value && root == "self") {
    const auto own = path.substr(std::min<size_t>(5, path.size()));
    if (lookup(own.substr(0, own.find('.')), r.scope) == nullptr || home_of(*r.tok, own, r.scope) != std::optional<size_t>{0}) {
      throw Open{std::format("`{}` is not a value of the first point of `{}`", path, r.tok->t.name)};
    }
    return r.self_value(value_index(*r.tok, current(own, r.scope), 0, type_of(own, r.scope)));
  }
  const auto* d = lookup(root, r.scope);
  if (d == nullptr || d->comptime) {
    return full;  // a generic, a constant, an import, a loop variable
  }
  if (r.names != nullptr) {
    if (const auto it = r.names->find(root); it != r.names->end()) {
      return it->second + full.substr(root.size());
    }
  }
  if (r.tok == nullptr) {
    return current(full, r.scope, r.lifts);
  }
  const auto home = home_of(*r.tok, full, r.scope);
  if (!home) {
    if (const auto model = child_model(full, r.scope); model && r.atomic) {
      r.state.insert(root + "." + full.substr(root.size() + 1));
      return *model;
    }
    if (d->is_reg && r.atomic) {
      r.state.insert(full);
      return current(full, r.scope, r.lifts);
    }
    if (r.strict) {
      p_.report_error(
          TSNode{const_cast<Ast*>(n), p_.prp_buf.get()}, "claim-home", "type", std::format("`{}` belongs to no point of token `{}`", full, r.tok->t.name),
          std::format("give its declaration a home, `{}@[{}.{}]`, or name it in the `data` of a point", root, r.tok->t.name, r.tok->t.points.front().name));
    }
    return current(full, r.scope, r.lifts);
  }
  r.any_home = true;
  if (r.measure) {
    r.latest = std::max(r.latest, *home);
    return full;
  }
  if (*home >= r.point) {
    const bool lanes = r.tok->lanes_at(*home) > 1;
    if (lanes && (full != root || !element.empty())) {
      throw Open{std::format("`{}` belongs to `{}`, which has lanes: name a whole array", full, r.tok->t.points[*home].name)};
    }
    return current(full, r.scope, r.lifts) + element + (lanes ? std::format("[{}]", r.lane) : std::string{});
  }
  if (r.locals != nullptr) {
    for (size_t q = *home + 1; q <= r.point; ++q) {
      if (r.tok->t.points[q].pair != "stage") {
        throw Open{std::format("inside a loop it reads a value of `{}` across a hop that is not a `stage`", r.tok->t.name)};
      }
    }
    const auto text = current(full, r.scope, r.lifts) + element;
    size_t i = 0;
    while (i < r.locals->size() && ((*r.locals)[i].expr != text || (*r.locals)[i].home != *home)) {
      ++i;
    }
    if (i == r.locals->size()) {
      r.locals->push_back(Local{.expr = text, .home = *home});
    }
    return std::format("{}_l{}_{}", r.id, i, r.tok->t.points[r.point].name);
  }
  const auto v = value_index(*r.tok, current(full, r.scope, r.lifts) + element, *home, element.empty() ? type_of(full, r.scope) : std::string{});
  return value_at(*r.tok, v, r.point, r.lane);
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
  (void)value_in(*t, *v, *point);
  if (tag) {
    return std::format("{}_v{}[{}]", name, *v, index);
  }
  if (t->keyed(*point)) {
    throw Open{std::format("`{}` keeps its tokens by tag: read it by `len()`, not by position", path)};
  }
  if (t->counts(*point)) {  // only the followed token's entry is known: the claim is judged for it
    guards_.insert(std::format("!({0}_ok and {0}_fk < {0}_len and {0}_fk == ({1}))", name, index));
    return std::format("{}_v{}", name, *v);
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
    if (r.self_value && path == std::optional<std::string>{"self.after"}) {
      const Ast* args = kid(n, Field::f_argument);
      const auto name = args == nullptr || args->kids.size() != 1 ? std::string{} : raw(args->kids.front());
      const auto& pts = r.tok->t.points;
      const auto at = std::find_if(pts.begin(), pts.end(), [&](const Point& q) { return q.name == name; });
      if (at == pts.end()) {
        throw Open{std::format("`self.after({})` names no point of `{}`", name, r.tok->t.name)};
      }
      const auto q = static_cast<size_t>(at - pts.begin());
      const auto v = value_index(*r.tok, age(*r.tok), 0, "U32");
      return std::format("({}_valid and {})", pre(*r.tok, q), younger(r.self_value(v), value_at(*r.tok, v, q)));
    }
    if (path && path->ends_with(".len")) {
      if (const auto m = model(path->substr(0, path->size() - 4), "len", "", r)) {
        return *m;
      }
      if (const auto m = child_token(path->substr(0, path->size() - 4), "len", r.scope)) {
        return *m;
      }
    }
    // A statement of a `formal` block that reads the entry of a followed token
    // is about that token alone.
    const Ast* args = kid(n, Field::f_argument);
    if (r.tok == nullptr && (path == std::optional<std::string>{"assert"} || path == std::optional<std::string>{"assume"}) && args != nullptr
        && !args->kids.empty()) {
      const auto outer = std::exchange(guards_, {});
      for (const Ast* k : args->kids) {
        auto text = render(k, r);
        if (k == args->kids.front()) {
          for (const auto& g : guards_) {
            text = std::format("{} or ({})", g, text);
          }
        }
        parts.emplace_back(k, text);
      }
      guards_ = outer;
      return splice();
    }
    for (const Ast* k : n->kids) {
      if (k != f && k->kind != Kind::generic_type_list) {
        parts.emplace_back(k, render(k, r));
      }
    }
    return splice();
  }
  if (n->kind == Kind::member_selection && n->kids.size() == 2 && r.tok != nullptr && !r.measure) {
    const auto path = dotted(n->kids[0]);
    const Ast* index = kid(n->kids[1], Field::f_index);
    const auto fixed = [&](const auto& self, const Ast* k) -> bool {
      if (k->kind == Kind::identifier) {
        const auto* d = lookup(word(k), r.scope);
        return d == nullptr || d->comptime;
      }
      return std::all_of(k->kids.begin(), k->kids.end(), [&](const Ast* c) { return self(self, c); });
    };
    if (path && index != nullptr && index->kind != Kind::selection_range && raw(n->kids[1]).front() == '[' && !names_token(*path)
        && lookup(path->substr(0, path->find('.')), r.scope) != nullptr && fixed(fixed, index) && home_of(*r.tok, *path, r.scope)) {
      return operand(n->kids[0], *path, r, raw(n->kids[1]));
    }
  }
  if (n->kind == Kind::member_selection && n->kids.size() == 2 && r.atomic && !r.measure) {
    if (const auto path = dotted(n->kids[0])) {
      const auto before = r.state;
      r.state.clear();
      const auto whole = operand(n->kids[0], *path, r);
      const bool state = !r.state.empty();
      r.state.insert(before.begin(), before.end());
      const Ast* index = kid(n->kids[1], Field::f_index);
      if (state && index != nullptr) {
        const auto at = render(index, r);
        if (r.index != nullptr) {
          if (!r.index->empty() && *r.index != at) {
            throw Open{"it reads two cells of the state"};
          }
          *r.index = at;
        }
        const auto read = std::format("{}[{}]", whole, at);
        return r.cell.empty() ? read : std::format("(if {} == {}_a {{ {} }} else {{ {} }})", at, r.id, r.cell, read);
      }
    }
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
    } else if (path) {
      if (const auto m = child_token(*path, "set", r.scope)) {
        return std::format("({}#[{}] != 0)", *m, render(n->kids[0], r));
      }
    }
  }
  if (n->kind == Kind::attribute_read) {  // an event: `items.req.[fire]`
    const Ast* arg = kid(n, Field::f_argument);
    const auto path = arg == nullptr ? std::nullopt : dotted(arg);
    const auto text = raw(n);
    const std::string what = text.ends_with(".[fire]") ? "fire" : text.ends_with(".[valid]") ? "valid" : "";
    if (path && !what.empty()) {
      const auto full = linked(*path);
      const auto dot = full.find('.');
      Tok* t = dot == std::string::npos ? nullptr : token_named(full.substr(0, dot));
      for (size_t i = 0; t != nullptr && i < t->t.points.size(); ++i) {
        if (t->t.points[i].name == full.substr(dot + 1)) {
          return pre(*t, i) + (what == "fire" ? "_takes" : "_here");
        }
      }
      if (t != nullptr) {
        throw Open{std::format("`{}` is no point of `{}`", *path, t->t.name)};
      }
      if (const auto m = child_token(*path, what, r.scope)) {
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
    if ((k->field == Field::f_lvalue && (n->kind == Kind::arg_assignment || n->kind == Kind::assignment)) || (n->kind == Kind::dot_expression && i > 0)) {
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
  const auto in = [](std::string_view src, const Ast* n) {
    return std::string(str_tools::canonical_escaped_ident(src.substr(n->start_byte, n->end_byte - n->start_byte)));
  };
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
    src = livehd::prp_import::read_unit(l.file).value_or(std::string{});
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
    if (at_top()) {
      const std::lock_guard lock(g_records_mutex);
      g_claim += one_line(in(src, top)) + "\n";
    }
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

static std::string body_of(const std::vector<std::string>& stmts) {
  std::string out = "{\n";
  for (const auto& s : stmts) {
    out += s + "\n";
  }
  return out + "}";
}

// ── goals ───────────────────────────────────────────────────────────────────

// The stage of a `pipe` body each output is computed in: inputs are at 0, a
// flop read before this cycle's write is one later than what it was given.
std::map<std::string, int> Contract_goals::output_stages() const {
  std::map<std::string, int> written;  // register -> stage of its input
  std::map<std::string, int> now;
  std::function<std::optional<int>(const Ast*)> stage = [&](const Ast* n) -> std::optional<int> {
    if (n->kind == Kind::identifier) {
      const auto it = now.find(word(n));
      return it == now.end() ? std::nullopt : std::optional<int>{it->second};
    }
    int extra = 0;
    if (n->kind == Kind::function_call_expression) {
      const Ast* f = kid(n, Field::f_function);
      const auto text = f == nullptr ? std::string{} : raw(f);
      if (text.starts_with("past[") || text.starts_with("delay[")) {
        const auto from = text.find('[') + 1;
        extra = std::atoi(text.c_str() + from);
        if (text.substr(from) != std::to_string(extra) + "]") {
          throw Open{std::format("`{}` is not a constant delay", text)};
        }
      }
    }
    std::optional<int> out;
    for (const Ast* k : n->kids) {
      if (k->field == Field::f_function || k->field == Field::f_lvalue || k->field == Field::f_type || k->field == Field::f_attribute) {
        continue;
      }
      if (const auto s = stage(k)) {
        out = std::max(out.value_or(0), *s);
      }
    }
    return out ? std::optional<int>{*out + extra} : std::nullopt;
  };
  const auto walk = [&](const auto& self, const Ast* scope) -> void {
    for (const Ast* s : scope->kids) {
      if (s->kind == Kind::assignment) {
        const Ast* lv = kid(s, Field::f_lvalue);
        const Ast* slot = nullptr;
        const auto find_slot = [&](const auto& me, const Ast* n) -> void {
          slot = n->kind == Kind::timing_slot ? n : slot;
          for (const Ast* k : n->kids) {
            me(me, k);
          }
        };
        find_slot(find_slot, lv);
        while (lv->kind != Kind::identifier && !lv->kids.empty()) {
          lv = lv->kids.front();
        }
        const auto name = word(lv);
        const Ast* rv = kid(s, Field::f_rvalue);
        const auto* d = lookup(name, code_);
        if (kid(s, Field::f_decl) != nullptr && d != nullptr && d->is_reg) {
          continue;  // its value here is the initial one
        }
        if (const auto at = rv == nullptr ? std::nullopt : stage(rv)) {
          now[name] = kid(s, Field::f_decl) == nullptr && now.contains(name) && !(d != nullptr && d->is_reg) ? std::max(now[name], *at) : *at;
          if (d != nullptr && d->is_reg) {
            written[name] = *at;
          }
        }
        continue;
      }
      const auto nested = [&](const auto& me, const Ast* n) -> void {
        for (const Ast* k : n->kids) {
          if (k->kind == Kind::scope_statement) {
            self(self, k);
          } else {
            me(me, k);
          }
        }
      };
      nested(nested, s);
    }
  };
  for (int pass = 0;; ++pass) {
    const auto before = written;
    now.clear();
    for (const auto& [name, list] : decls_) {
      if (list.front().is_input) {
        now[name] = 0;
      }
    }
    for (const auto& [name, at] : before) {
      now[name] = at + 1;
    }
    walk(walk, code_);
    if (written == before) {
      break;
    }
    if (pass > 64) {
      throw Open{"a register of the `pipe` feeds itself"};
    }
  }
  std::map<std::string, int> out;
  for (const auto& [name, list] : decls_) {
    if (list.front().is_output && now.contains(name)) {
      out[name] = now[name];
    }
  }
  return out;
}

// A clause of a `pipe` speaks of one call: its inputs, and the outputs they
// give some stages later. A `requires` is judged as the call starts.
void Contract_goals::lower_pipe_clause(const Claim& c, std::string_view verb) {
  const auto outs = output_stages();
  std::set<std::string> ports;
  const auto collect = [&](const auto& self, const Ast* n) -> void {
    if (n->kind == Kind::identifier) {
      if (const auto it = decls_.find(word(n)); it != decls_.end() && (it->second.front().is_input || it->second.front().is_output)) {
        ports.insert(word(n));
      }
    }
    for (const Ast* k : n->kids) {
      self(self, k);
    }
  };
  collect(collect, c.cond);
  int last = 0;
  for (const auto& name : ports) {
    if (const auto it = outs.find(name); it != outs.end()) {
      last = std::max(last, it->second);
    }
  }
  std::vector<std::string> after;
  const auto delayed = [&](const std::string& name, int from) {
    if (from == last) {
      return name;
    }
    if (!pipe_delays_.insert(std::format("{}_{}", name, last)).second) {
      return std::format("__ct_d_{}_{}", name, last);
    }
    std::string source = name;
    for (int k = from + 1; k <= last; ++k) {
      const auto here = k == last ? std::format("__ct_d_{}_{}", name, last) : std::format("__ct_d_{}_{}_{}", name, last, k);
      const auto type = decls_.contains(name) ? decls_.at(name).front().type : "Bool";
      add(code_, std::format("reg {}_q:{} = {}", here, type, type == "Bool" ? "false" : "nil"), c.node);
      add(code_, std::format("const {0} = {0}_q", here), c.node);
      after.push_back(std::format("{}_q = {}", here, source));
      source = here;
    }
    return source;
  };
  // Only a call with valid operands is a token.
  if (!pipe_delays_.contains("valid")) {
    pipe_delays_.insert("valid");
    std::string all;
    for (const auto& [name, list] : decls_) {
      if (list.front().is_input && list.front().type != "Clock" && list.front().type != "Reset") {
        all += (all.empty() ? "" : " and ") + name + ".[valid]";
      }
    }
    add(code_, std::format("const __ct_call:Bool = {}", all.empty() ? "true" : all), c.node);
  }
  std::map<std::string, std::string> names;
  for (const auto& name : ports) {
    const auto it = outs.find(name);
    if (it == outs.end() && !decls_.at(name).front().is_input) {
      throw Open{std::format("the stage of `{}` is not clear", name)};
    }
    names[name] = delayed(name, it == outs.end() ? 0 : it->second);
  }
  const auto call = delayed("__ct_call", 0);
  Read r{.names = &names, .self = c.self, .scope = code_};
  check(code_, verb, std::format("!{} or ({})", call, render(c.cond, r)), c.name, c.node);
  for (const auto& s : after) {
    add(code_, s, c.node);
  }
}

void Contract_goals::lower_claim(const Claim& c) {
  try {
    const std::string verb(c.environment ? environment() : c.kind == "assume" ? "assume" : "assert");
    const Ast* scope = c.scope != nullptr ? c.scope : code_;
    if (c.token.empty()) {
      if (lambda_kind_ == "pipe" && !c.on_decl && c.scope == nullptr) {
        lower_pipe_clause(c, verb);
        return;
      }
      Read r{.self = c.self, .scope = scope};
      guards_.clear();
      auto cond = render(c.cond, r);
      for (const auto& g : guards_) {  // it reads the entry of a followed token
        cond = std::format("{} or ({})", g, cond);
      }
      check(scope, verb, cond, c.name, c.node);
      return;
    }
    Tok* t = token_named(c.token);
    if (t == nullptr) {
      throw Open{std::format("token `{}` comes from a protocol or an instance", c.token)};
    }
    Read m{.tok = t, .strict = true, .measure = true, .atomic = true, .self = c.self, .scope = scope};
    (void)render(c.cond, m);
    if (!m.state.empty()) {
      if (verb != "assert") {
        throw Open{"a fact about state is not one token's to give"};
      }
      lower_atomic(c, *t, m);
      return;
    }
    const bool nested = scope != t->scope;
    std::vector<Local> locals;
    const auto size_edits = edits_.size();
    const auto id = std::format("__ct_c{}", ++claim_ids_);
    owners_.emplace_back(id, t);
    if (const int lanes = t->lanes_at(m.latest); lanes > 1) {  // judged for the token of each lane
      if (nested) {
        throw Open{std::format("it stands in a loop or a branch, and is judged at `{}`, which has lanes", t->t.points[m.latest].name)};
      }
      std::vector<std::string> each;
      for (int j = 0; j < lanes; ++j) {
        Read rl{.tok = t, .point = m.latest, .strict = true, .id = id, .self = c.self, .scope = scope, .lane = j};
        guards_.clear();
        auto one = render(c.cond, rl);
        for (const auto& g : guards_) {
          one = std::format("{} or ({})", g, one);
        }
        each.push_back(std::format("(!{}_here{} or ({}))", pre(*t, m.latest), j, one));
      }
      check(scope, verb, join_with(each, " and "), c.name, c.node);
      return;
    }
    Read r{.tok = t, .point = m.latest, .strict = true, .locals = nested ? &locals : nullptr, .id = id, .self = c.self, .scope = scope};
    guards_.clear();
    auto cond = render(c.cond, r);
    for (const auto& g : guards_) {
      cond = std::format("{} or ({})", g, cond);
    }
    const auto here = pre(*t, m.latest) + "_here";
    if (!nested) {
      check(scope, verb, std::format("!{} or ({})", here, cond), c.name, c.node);
      return;
    }
    if (locals.empty()) {
      // In a loop or a branch: note a violation, and judge it at the end.
      const auto flag = std::format("__ct_ok{}", ++claim_ids_);
      add(t->scope, std::format("mut {} = true", flag), c.node, nullptr, true);
      add(scope, std::format("if !({}) {{ {} = false }}", cond, flag), c.node);
      check(t->scope, verb, std::format("!{} or {}", here, flag), c.name, c.node);
      return;
    }
    edits_.resize(size_edits);
    auto out = emit_for(c, *t, scope);
    locals.clear();
    r.lifts = true;
    cond = render(c.cond, r);
    carry_locals(*t, locals, id, m.latest, out, false);
    finish_claim(out, *t,
                 {
                     {c.name, std::format("!{} or ({})", here, cond)}
    },
                 verb, c.node);
    carry_locals(*t, locals, id, m.latest, out, true);
    out.flush();
  } catch (const Open& o) {
    open(c.node, c.name, o.why);
  }
}

// The registers that take the values of one claim along with the token, when
// the claim stands in a loop: every iteration has its own.
void Contract_goals::carry_locals(const Tok& t, const std::vector<Local>& locals, const std::string& id, size_t to, Emit& out, bool update) {
  const auto name = [&](size_t i, size_t q) { return std::format("{}_l{}_{}", id, i, t.t.points[q].name); };
  for (size_t i = 0; i < locals.size(); ++i) {
    const auto& l = locals[i];
    if (!update) {
      out.say(std::format("const {} = {}", name(i, l.home), l.expr));
      for (size_t q = l.home + 1; q <= to; ++q) {
        out.say(std::format("reg {}:{}{} = nil", name(i, q), name(i, l.home), t.attrs.empty() ? "" : ":[" + t.attrs + "]"));
      }
      continue;
    }
    for (size_t q = to; q > l.home; --q) {
      out.say(std::format("if {} {{ {} = {} }}", event(t, q, "enter"), name(i, q), name(i, q - 1)));
    }
  }
}

// A claim in a loop is judged after everything else in the scope of its token:
// in a loop over the same range, one result for all iterations.
void Contract_goals::finish_claim(Emit& out, const Tok& t, const std::vector<std::pair<std::string, std::string>>& goals, std::string_view verb,
                                  const Ast* at) {
  for (const auto& [name, ok] : goals) {
    if (out.loop == nullptr) {
      check(t.scope, verb, ok, name, at);
      continue;
    }
    const auto flag = std::format("__ct_ok{}", ++claim_ids_);
    add(t.scope, std::format("mut {} = true", flag), at);
    out.say(std::format("if !({}) {{ {} = false }}", ok, flag));
    out.after.push_back([this, &t, v = std::string(verb), flag, name, at] { check(t.scope, v, flag, name, at); });
  }
}

void Contract_goals::Emit::flush() {
  if (loop != nullptr) {
    std::string body;
    for (const auto& line : lines) {
      body += line + "\n";
    }
    goals->add(scope, header + "{\n" + body + "}", at);
  }
  for (const auto& f : after) {
    f();
  }
}

// Where the statements of a claim go.
Contract_goals::Emit Contract_goals::emit_for(const Claim& c, const Tok& t, const Ast* scope) {
  Emit out{.goals = this, .scope = t.scope, .at = c.node};
  if (scope == t.scope) {
    return out;
  }
  const auto it = loops_.find(scope);
  if (it == loops_.end() || scope_parent_.at(scope) != t.scope) {
    throw Open{"it compares two points, or reads state, in a block that is not a loop of the scope of its token"};
  }
  out.loop = scope;
  out.header = std::string(p_.source_bytes(it->second->start_byte, scope->start_byte));
  return out;
}

// A name of a loop body, read after the loop: an array with one entry for each
// iteration.
std::string Contract_goals::lift(const std::string& root, const Decl& d, const Ast* scope) {
  const Ast* loop = loops_.at(scope);
  const auto index = raw(kid(loop, Field::f_index));
  auto range = raw(kid(loop, Field::f_data));
  std::erase(range, ' ');
  if (!range.starts_with("0..<")) {
    throw Open{"it stands in a loop that is not over `0..<N`"};
  }
  if (d.type.empty()) {
    throw Open{std::format("`{}` is declared in a loop and has no type", root)};
  }
  const auto up = "__ct_up_" + root;
  if (snapshots_.insert(up).second) {
    add(scope_parent_.at(scope), std::format("mut {}:[{}]{} = nil", up, range.substr(4), d.type), loop, nullptr, true);
    add(scope, std::format("{}[{}] = {}", up, index, d.is_reg && !d.reads_old ? current(root, scope) : root), d.stmt);
  }
  return std::format("{}[{}]", up, index);
}

// The point whose token writes a state element: where the address, or else the
// value, of its writes is homed. A write no home explains belongs to the point
// that finishes a token.
size_t Contract_goals::write_point(const std::string& state, const Tok& t, size_t finish) const {
  std::optional<size_t> found;
  const auto homes = [&](const Ast* n, const Ast* scope) {
    std::optional<size_t> last;
    const auto walk = [&](const auto& self, const Ast* k) -> void {
      if (const auto path = dotted(k)) {
        if (lookup(path->substr(0, path->find('.')), scope) != nullptr) {
          if (const auto h = home_of(t, *path, scope)) {
            last = std::max(last.value_or(0), *h);
          }
        }
        return;
      }
      for (const Ast* c : k->kids) {
        self(self, c);
      }
    };
    walk(walk, n);
    return last;
  };
  const auto visit = [&](const auto& self, const Ast* n, const Ast* scope) -> void {
    const Ast* lv = n->kind == Kind::assignment && kid(n, Field::f_decl) == nullptr ? kid(n, Field::f_lvalue) : nullptr;
    const Ast* root = lv;
    while (root != nullptr && root->kind != Kind::identifier && !root->kids.empty()) {
      root = root->kids.front();
    }
    if (root != nullptr && root->kind == Kind::identifier && word(root) == state.substr(0, state.find('.'))) {
      std::optional<size_t> h;
      if (lv->kind == Kind::member_selection) {
        h = homes(lv->kids[1], scope);
      }
      if (!h) {
        h = homes(kid(n, Field::f_rvalue), scope);
      }
      if (h && *h <= finish) {
        if (found && *found != *h) {
          throw Open{std::format("`{}` is written at two points of `{}`", state, t.t.name)};
        }
        found = h;
      }
    }
    for (const Ast* k : n->kids) {
      if (k->kind != Kind::lambda) {
        self(self, k, k->kind == Kind::scope_statement ? k : scope);
      }
    }
  };
  visit(visit, code_, code_);
  return found.value_or(finish);
}

// Whether a state element is declared `= nil`.
bool Contract_goals::starts_blank(const std::string& path, const Ast* scope) const {
  const auto dot = path.find('.');
  const auto* d = lookup(path.substr(0, dot), scope);
  if (d == nullptr || d->stmt == nullptr) {
    return false;
  }
  const Ast* value = kid(d->stmt, Field::f_rvalue);
  if (d->is_reg) {
    return value != nullptr && raw(value) == "nil";
  }
  const auto* callee = callee_of(value);
  return callee != nullptr && dot != std::string::npos && callee->blank.contains(path.substr(dot + 1, path.find('.', dot + 1) - dot - 1));
}

// Token-atomic state. In an in-order stream the state holds the writes of every
// older token when a token reaches the point that writes it, so the claim is
// judged there, with the operands the token brings along. It is owed by the
// tokens that finish.
//
// A token that finished may still write later (a `when` hop). Then one cell,
// one value for it and one late token are followed, all arbitrary: a claim that
// would be false with that value must not see an older late token write it.
void Contract_goals::lower_atomic(const Claim& c, Tok& t, const Read& m) {
  const auto& pts = t.t.points;
  const Ast* scope = c.scope != nullptr ? c.scope : code_;
  size_t finish = 0;
  std::vector<size_t> pending;
  for (size_t i = 1; i < pts.size(); ++i) {
    if (pts[i].fields.contains("when")) {
      pending.push_back(i);
    } else {
      finish = i;
    }
  }
  for (size_t i = 0; i < pts.size(); ++i) {
    if (pts[i].fields.contains("beats")) {
      throw Open{"it reads state, and a point of the token has `beats`"};
    }
    if (i <= finish && (pts[i].pair == "tag" || (!pending.empty() && pending.front() < finish && i == pending.front()))) {
      throw Open{std::format("it reads state, and `{}` finishes tokens out of order", pts[i].name)};
    }
  }
  if (m.state.size() != 1) {
    throw Open{"it reads more than one state element"};
  }
  const auto& state = *m.state.begin();
  const size_t judge = write_point(state, t, finish);
  if (judge < m.latest) {
    throw Open{std::format("`{}` is written at `{}`, before the claim has all its operands", state, pts[judge].name)};
  }
  for (const auto i : pending) {
    if (pts[i].pair != "tag" || judge != finish) {
      throw Open{std::format("the state may still be written at `{}`", pts[i].name)};
    }
  }
  const bool nested = scope != t.scope;
  auto out = emit_for(c, t, scope);
  const auto id = std::format("__ct_c{}", ++claim_ids_);
  owners_.emplace_back(id, &t);
  const auto attrs = t.attrs.empty() ? std::string{} : ":[" + t.attrs + "]";
  std::vector<Local> locals;
  std::string index;
  Read r{
      .tok = &t, .point = judge, .strict = true, .locals = &locals, .id = id, .lifts = nested, .atomic = true, .index = &index, .self = c.self, .scope = scope};
  const auto cond = render(c.cond, r);
  Read rx{.tok = &t,
          .point = judge,
          .strict = true,
          .locals = &locals,
          .id = id,
          .lifts = nested,
          .atomic = true,
          .cell = id + "_x",
          .self = c.self,
          .scope = scope};
  const auto cond_x = pending.empty() ? std::string{} : render(c.cond, rx);
  std::string whole = state;
  if (const auto model = child_model(state, scope)) {
    whole = *model;
  } else {
    whole = current(state, scope);
  }
  // A cell that starts with `nil` has no value before its first write: until
  // then the claim takes it to be what the token read.
  std::string cond_blank;
  if (c.on_decl && !c.self.empty() && starts_blank(state, scope)) {
    Read rs{.tok = &t, .point = judge, .strict = true, .locals = &locals, .id = id, .lifts = nested, .atomic = true, .self = c.self, .scope = scope};
    rs.cell = operand(c.cond, c.self, rs);
    cond_blank = render(c.cond, rs);
    if (!wall_) {
      const std::lock_guard lock(g_records_mutex);
      g_opt_outs.insert(
          std::format("a cell of `{}` in `{}` that nothing wrote yet: `{}` takes what the token read for its value", state, lambda_name_, c.name));
    }
  }
  const auto say = [&](const std::string& text) { out.say(text); };
  carry_locals(t, locals, id, judge, out, false);
  if (!index.empty()) {
    say(std::format("const {}_i = {}", id, index));
    say(std::format("reg {0}_a:{0}_i{1} = nil", id, attrs));
    say(std::format("const {0}_v = {1}[{0}_a]", id, whole));
  } else {
    say(std::format("const {}_v = {}", id, whole));
  }
  say(std::format("reg {}_live:Bool{} = false", id, attrs));
  say(std::format("reg {0}_before:{0}_v{1} = nil", id, attrs));
  say(std::format("const {0}_changed = {0}_live and {0}_v != {0}_before", id));
  const auto other = index.empty() ? std::string{} : std::format("{0}_i != {0}_a or ", id);  // one arbitrary cell stands for all
  if (cond_blank.empty()) {
    say(std::format("const {}_c = {}", id, cond));
  } else {
    say(std::format("reg {}_set:Bool{} = false", id, attrs));
    say(std::format("const {0}_has = {0}_set or {0}_changed", id));
    say(std::format("const {0}_c = {1}({2}) or (!{0}_has and ({3}))", id, other, cond, cond_blank));
  }
  const auto here = event(t, judge, "here");
  const auto takes = event(t, judge, "takes");
  // With all operands older than the point, the state of its first cycle there
  // counts: the token may write it before it leaves.
  const bool first = m.latest < judge && pts[judge].fields.contains("retry");
  if (first && !pending.empty()) {
    throw Open{std::format("a token may wait at `{}`, and older ones may still write", pts[judge].name)};
  }
  if (first) {
    say(std::format("reg {}_stay:Bool{} = false", id, attrs));
    say(std::format("reg {}_was:Bool{} = false", id, attrs));
    say(std::format("const {0}_k = if {0}_stay {{ {0}_was }} else {{ {0}_c }}", id));
  } else {
    say(std::format("const {0}_k = {0}_c", id));
  }
  std::vector<std::pair<std::string, std::string>> goals;  // name, condition
  std::vector<std::string> updates;
  for (size_t q = judge + 1; q <= finish; ++q) {
    if (pts[q].pair != "stage") {
      throw Open{std::format("the state is written before `{}`, which is not a `stage`", pts[q].name)};
    }
    say(std::format("reg {}_k{}:Bool{} = true", id, q, attrs));
  }
  goals.emplace_back(c.name, std::format("!{} or {}", event(t, finish, "takes"), finish == judge ? id + "_k" : std::format("{}_k{}", id, finish)));
  // Every write belongs to a token that is not killed.
  say(std::format("reg {}_mine:Bool{} = false", id, attrs));
  std::string owner = here;
  for (const auto i : pending) {
    owner += " or " + event(t, i, "here");
  }
  goals.emplace_back(c.name + ".writer", std::format("!{0}_changed or {0}_mine", id));
  for (size_t q = judge + 1; q <= finish; ++q) {
    say(std::format("reg {}_w{}:Bool{} = false", id, q, attrs));
    goals.emplace_back(std::format("{}.killed.{}", c.name, pts[q].name),
                       std::format("!({0} and !{1} and {2}_w{3})", event(t, q, "valid"), event(t, q, "here"), id, q));
  }
  if (!pending.empty()) {
    say(std::format("reg {0}_x:{0}_v{1} = nil", id, attrs));
    say(std::format("const {0}_cx = {1}({2})", id, cond_blank.empty() ? "" : other, cond_x));
    for (const auto i : pending) {
      const auto n = pre(t, i);
      if (followed_.insert(n).second) {
        late_front_.push_back([this, &t, n] {
          ghost_reg(t, n + "_one", std::format("Unsigned(bits={}_nb)", n), "nil", t.t.decl, true);
          add(t.scope, std::format("const {0}_owed = {0}_set#[{0}_one] != 0", n), t.t.decl);
          add(t.scope, std::format("const {0}_done = {0}_gone and {0}_tag == {0}_one", n), t.t.decl);
        });
      }
      const auto owed = event(t, i, "owed");
      const auto done = event(t, i, "done");
      const auto a = std::format("{}_{}", id, pts[i].name);
      say(std::format("reg {}_armed:Bool{} = false", a, attrs));  // an older token still owes, and must not write `x`
      say(std::format("reg {}_hit:Bool{} = false", a, attrs));
      goals.emplace_back(std::format("{}.{}", c.name, pts[i].name), std::format("!({}_hit and {}_changed and {}_v == {}_x)", a, id, id, id));
      // The token of this cycle relies on the cell; so does one that wrote it.
      const auto wrote = std::format("({0}_changed and {0}_wrote and {0}_v != {0}_x)", id);
      const auto arm = std::format("({0}_armed or ({1} and {2} and {3}_c and !{3}_cx) or ({1} and {4}))", a, owed, takes, id, wrote);
      updates.push_back(std::format("const {}_now = {}", a, arm));
      updates.push_back(std::format("{0}_hit = {0}_now and {1}", a, done));
      updates.push_back(std::format("{0}_armed = {0}_now and !{1}", a, done));
    }
    std::string busy;
    for (const auto i : pending) {
      busy += " and !" + event(t, i, "here");
    }
    say(std::format("reg {}_wrote:Bool{} = false", id, attrs));
    updates.push_back(std::format("{}_wrote = {}{}", id, takes, busy));
  }
  finish_claim(out, t, goals, "assert", c.node);
  for (const auto& u : updates) {
    say(u);
  }
  for (size_t q = finish; q > judge; --q) {
    const auto from = q - 1 == judge ? id + "_k" : std::format("{}_k{}", id, q - 1);
    const auto wrote = q - 1 == judge ? std::format("({0}_next != {0}_v)", id) : std::format("{}_w{}", id, q - 1);
    if (q - 1 == judge) {  // this body's own state: a child's is written at the finish
      say(std::format("const {}_next = {}{}", id, state, index.empty() ? "" : std::format("[{}_a]", id)));
    }
    say(std::format("if {} {{\n{}_k{} = {}\n{}_w{} = {}\n}}", event(t, q, "enter"), id, q, from, id, q, wrote));
  }
  say(std::format("{}_live = true", id));
  say(std::format("{}_mine = {}", id, owner));
  say(std::format("{0}_before = {0}_v", id));
  if (!cond_blank.empty()) {
    say(std::format("{0}_set = {0}_has", id));
  }
  if (first) {
    say(std::format("{0}_was = {0}_k", id));
    say(std::format("{}_stay = {} and !{}", id, here, takes));
  }
  carry_locals(t, locals, id, judge, out, true);
  out.flush();
}

// The condition of `kill` for one token in flight, whose values `value` gives.
// The operands of `n` when its operators are all `op`; else `n` alone. A
// parenthesized expression is its content.
static void operands_of(const Ast* n, Kind op, std::vector<const Ast*>& out) {
  while (n->kind == Kind::tuple && n->kids.size() == 1 && n->kids.front()->kind != Kind::arg_assignment) {
    n = n->kids.front();
  }
  if (n->kind == Kind::expression_item && n->kids.size() >= 3 && n->kids.size() % 2 == 1) {
    bool all = true;
    for (size_t i = 1; i < n->kids.size(); i += 2) {
      all = all && kid(n->kids[i], op) != nullptr;
    }
    if (all) {
      for (size_t i = 0; i < n->kids.size(); i += 2) {
        operands_of(n->kids[i], op, out);
      }
      return;
    }
  }
  out.push_back(n);
}

std::optional<std::vector<Contract_goals::Kill_term>> Contract_goals::age_kill(const Tok& t) const {
  if (t.t.kill == nullptr) {
    return std::vector<Kill_term>{};
  }
  const auto reads_self = [&](const auto& self, const Ast* n) -> bool {
    if (n->kind == Kind::identifier && word(n) == "self") {
      return true;
    }
    return std::any_of(n->kids.begin(), n->kids.end(), [&](const Ast* k) { return self(self, k); });
  };
  std::vector<const Ast*> terms;
  operands_of(t.t.kill, Kind::op_log_or, terms);
  std::vector<Kill_term> out;
  for (const Ast* term : terms) {
    std::vector<const Ast*> factors;
    operands_of(term, Kind::op_log_and, factors);
    Kill_term k;
    for (const Ast* f : factors) {
      const Ast* fn = f->kind == Kind::function_call_expression ? kid(f, Field::f_function) : nullptr;
      const Ast* args = f->kind == Kind::function_call_expression ? kid(f, Field::f_argument) : nullptr;
      if (fn != nullptr && dotted(fn) == std::optional<std::string>{"self.after"} && args != nullptr && args->kids.size() == 1 && k.after.empty()) {
        k.after = raw(args->kids.front());
      } else if (reads_self(reads_self, f)) {
        return std::nullopt;
      } else {
        k.conds.push_back(f);
      }
    }
    out.push_back(std::move(k));
  }
  return out;
}

// The conditions of one term of a `kill`, which read no token.
std::string Contract_goals::term_cond(const Tok& t, const Kill_term& k) {
  std::string c = "true";
  for (const Ast* f : k.conds) {
    Read r{.scope = t.scope};
    c += " and (" + render(f, r) + ")";
  }
  return c;
}

std::string Contract_goals::kill_of(Tok& t, const std::function<std::string(size_t)>& value) {
  Read r{.tok = &t, .self_value = value, .scope = t.scope};
  return "(" + render(t.t.kill, r) + ")";
}

// The next state of a queue whose tokens may be killed anywhere in it: the ones
// that stay close ranks.
void Contract_goals::keep_alive(Tok& t, size_t i, const std::vector<size_t>& vals, int depth) {
  const auto n = pre(t, i);
  const auto say = [&](const std::string& text) { add(t.scope, text, t.t.decl); };
  for (int e = 0; e < depth; ++e) {
    for (const auto v : vals) {
      say(std::format("const {0}_o{1}_{2} = {0}_v{1}_{2}", n, v, e));
    }
    const auto kill = t.t.kill == nullptr ? std::string{"false"} : kill_of(t, [&](size_t v) { return std::format("{}_o{}_{}", n, v, e); });
    say(std::format("const {0}_keep{1} = {0}_len > {1} and !{2}{3}", n, e, kill, e == 0 ? std::format(" and !{}_gone", n) : ""));
  }
  const auto width = std::bit_width(static_cast<unsigned>(depth));
  const auto place = [&](const std::string& from) {
    std::string out;
    for (int e = 0; e < depth && !vals.empty(); ++e) {
      std::vector<std::string> slot;
      for (const auto v : vals) {
        slot.push_back(std::format("{}_v{}_{} = {}", n, v, e, std::vformat(from, std::make_format_args(n, v))));
      }
      out += std::format("if {}_at == {} {}\n", n, e, body_of(slot));
    }
    return out;
  };
  say(std::format("const {0}_push = {0}_enter and !({0}_gone and {0}_len == 0)", n));
  say(std::format("mut {}_at:Unsigned(bits={}) = 0", n, width));
  if (sorted(t, i)) {  // the one that enters goes before the younger ones
    const auto v = value_index(t, age(t), 0, "U32");
    say(std::format("mut {}_in = false", n));
    for (int e = 0; e < depth; ++e) {
      say(std::format("if {0}_push and {0}_keep{1} and !{0}_in and {2} {{\n{3}{0}_in = true\nwrap {0}_at += 1\n}}", n, e,
                      younger(std::format("{}_o{}_{}", n, v, e), std::format("{}_in{}", n, v)), place("{}_in{}")));
      say(std::format("if {0}_keep{1} {{\n{2}wrap {0}_at += 1\n}}", n, e, place("{}_o{}_" + std::to_string(e))));
    }
    say(std::format("if {0}_push and !{0}_in {{\n{1}wrap {0}_at += 1\n}}", n, place("{}_in{}")));
  } else {
    for (int e = 0; e < depth; ++e) {
      say(std::format("if {0}_keep{1} {{\n{2}wrap {0}_at += 1\n}}", n, e, place("{}_o{}_" + std::to_string(e))));
    }
    say(std::format("if {0}_push {{\n{1}wrap {0}_at += 1\n}}", n, place("{}_in{}")));
  }
  say(std::format("{0}_len = {0}_at", n));
}

// An `order` hop after a `tag` hop: no token leaves while an older one is still
// on its way there.
void Contract_goals::out_of_order(Tok& t, size_t point, const std::string& name, const Ast* at) {
  const auto v = value_index(t, age(t), 0, "U32");
  const auto n = pre(t, point);
  const auto mine = n + "_mine";
  add(t.scope, std::format("const {} = {}", mine, value_at(t, v, point)), at);
  add(t.scope, std::format("mut {}_first = true", n), at);
  const auto older
      = [&](const std::string& there, const std::string& its) { return std::format("if {} and {} {{ {}_first = false }}", there, younger(mine, its), n); };
  for (size_t q = 1; q < point; ++q) {
    const auto m = pre(t, q);
    if (t.t.points[q].pair == "stage") {
      add(t.scope, older(m + "_occ", std::format("{}_v{}", m, v)), at);
    } else if (t.t.points[q].pair == "tag") {
      const auto its = packs(t, v, q) ? std::format("{0}_v{1}#[__ct_g*{0}_w{1}..+{0}_w{1}]", m, v) : std::format("{}_v{}[__ct_g]", m, v);
      add(t.scope, std::format("for __ct_g in 0..<(1 << {}_nb) {{\n{}\n}}", m, older(m + "_set#[__ct_g] != 0", its)), at);
    } else if (t.keyed(q)) {
      add(t.scope, std::format("for __ct_g in 0..<(1 << {0}_nb) {{\n{1}\n}}", m, older(m + "_set#[__ct_g] != 0", std::format("{}_v{}[__ct_g]", m, v))), at);
    } else {
      for (int e = 0; e < t.depth(q); ++e) {
        add(t.scope, older(std::format("{}_len > {}", m, e), std::format("{}_v{}_{}", m, v, e)), at);
      }
    }
  }
  check(t.scope, "assert", std::format("!{0}_gone or {0}_first", n), name, at);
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
    if (!t.why_open.empty()) {
      throw Open{t.why_open};
    }
    for (const auto& q : pts) {
      if (q.fields.contains("port")) {
        throw Open{"a fluid port as a point is not supported yet"};
      }
      if (q.fields.contains("beats") && (q.fields.contains("drop") || t.t.kill != nullptr)) {
        throw Open{"a point with `beats` and `drop` or `kill` is not supported yet"};
      }
      if (&q != &pts.front() && q.pair == "order" && !t.counted && !t.keyed(static_cast<size_t>(&q - pts.data())) && t.max > k_queue_max) {
        throw Open{std::format("its tokens are kept one by one, and `max` is more than {}", k_queue_max)};
      }
    }
    std::vector<std::string> killed(pts.size(), "false");
    if (t.aged) {
      const auto v = value_index(t, age(t), 0, "U32");
      for (size_t i = 0; i < pts.size(); ++i) {
        (void)value_at(t, v, i);
      }
      ghost_reg(t, age(t), "U32", "0", at, false);
    }
    if (t.t.kill != nullptr && t.counted) {
      // Tokens upstream of a point are younger than the token there: a token is
      // killed by its position, not by values only the followed token keeps.
      const auto kills = age_kill(t);
      for (size_t i = 0; i < pts.size(); ++i) {
        std::vector<std::string> any;
        for (const auto& k : *kills) {
          auto c = term_cond(t, k);
          if (!k.after.empty()) {
            const auto p = point_index(t, k.after);
            c += i < p ? std::format(" and {}_valid", pre(t, p)) : std::string{" and false"};
          }
          any.push_back("(" + c + ")");
        }
        killed[i] = "(" + join_with(any, " or ") + ")";
      }
    } else if (t.t.kill != nullptr) {
      for (size_t i = 0; i < pts.size(); ++i) {
        guards_.clear();
        killed[i] = kill_of(t, [&](size_t v) { return value_at(t, v, i); });
      }
    }
    // Which values each hop carries is known once every tag and `when` is read.
    for (size_t i = 0; i < pts.size(); ++i) {
      if (t.keyed(i)) {  // the tag it had at the last `tag` point
        const size_t q = t.tag_point(i);
        Read r{.tok = &t, .point = q, .scope = t.scope};
        tag_in[i] = value_at(t, value_index(t, render(pts[q].fields.at("tag"), r), q, ""), i - 1);
      }
      if (i > 0 && pts[i].pair == "tag") {
        size_t q = i - 1;
        while (q > 0 && !pts[q].fields.contains("tag")) {
          --q;
        }
        if (!pts[q].fields.contains("tag") || !pts[i].fields.contains("tag")) {
          throw Open{std::format("the way to `{}` is by tag, and a point names none", pts[i].name)};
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
      if (pts[i].pair == "stage" && t.lanes_at(i) > 1) {  // one stage per lane, lane to lane
        for (int j = 0; j < t.lanes_at(i); ++j) {
          ghost_reg(t, std::format("{}_occ{}", n, j), "Bool", "false", at, false);
          if (t.follows(i)) {
            ghost_reg(t, std::format("{}_s{}", n, j), "Bool", "false", at, false);
          }
        }
      } else if (pts[i].pair == "stage") {
        ghost_reg(t, n + "_occ", "Bool", "false", at, false);
        if (t.follows(i)) {
          ghost_reg(t, n + "_s", "Bool", "false", at, false);  // it holds the followed token
        }
      } else if (t.counts(i)) {
        ghost_reg(t, n + "_acc", "U32", "0", at, false);  // tokens that entered the hop
        ghost_reg(t, n + "_del", "U32", "0", at, false);  // tokens that left it
        ghost_reg(t, n + "_k", "U32", "nil", at, false);  // never written: the followed token is the k-th to enter
        if (t.follows(i - 1)) {
          ghost_reg(t, n + "_ok", "Bool", "false", at, false);  // its values were known when it entered
        }
      } else if (pts[i].pair != "tag" && !t.keyed(i)) {
        ghost_reg(t, n + "_len", std::format("Unsigned(bits={})", std::bit_width(static_cast<unsigned>(depth))), "0", at, false);
      }
    }
    // Where the followed token is. The tokens in a hop that counts are the
    // ones numbered from `_del` to `_acc`, oldest first; the followed one is
    // `_fk` places behind the oldest. A point is `_sure` when the values read
    // there are the followed token's.
    for (size_t i = 1; i < pts.size(); ++i) {
      const auto n = pre(t, i);
      if (t.counts(i)) {
        add(t.scope, std::format("const {0}_len:U32 = ({0}_acc - {0}_del)#[0..<32]", n), at);
        add(t.scope, std::format("const {0}_fk:U32 = ({0}_k - {0}_del)#[0..<32]", n), at);
        if (!t.follows(i - 1)) {
          add(t.scope, std::format("const {}_ok = true", n), at);
        }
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
      if (t.keyed(i)) {
        add(t.scope, std::format("const {}_tin = {}", n, tag_in[i]), at);
        add(t.scope, std::format("comptime const {}_nb = {}_nb", n, pre(t, t.tag_point(i))), at);
        ghost_reg(t, n + "_set", std::format("Unsigned(bits=1 << {}_nb)", n), "0", at, true);
        add(t.scope, std::format("const {0}_len = {0}_set#+[..]", n), at);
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
        if (pts[i].pair == "stage" && t.lanes_at(i) > 1) {
          if (!val.type.starts_with("[") || !val.type.contains(']')) {
            throw Open{std::format("a value of `{}`, which has lanes, needs a declared array type `[N]T`", pts[val.home].name)};
          }
          for (int j = 0; j < t.lanes_at(i); ++j) {
            ghost_reg(t, std::format("{}_l{}", name, j), val.type.substr(val.type.find(']') + 1), "nil", at, false);
          }
        } else if (pts[i].pair == "stage") {
          ghost_reg(t, name, type, "nil", at, val.type.empty());
        } else if (tag && follows_one(t, i)) {
          ghost_reg(t, name, type, "nil", at, val.type.empty());
        } else if (tag && packs(t, v, i)) {
          add(t.scope, std::format("comptime const {}_w{} = {}_v{}.[bits]", n, v, pre(t), v), at);
          ghost_reg(t, name, std::format("Unsigned(bits=(1 << {0}_nb)*{0}_w{1})", n, v), "0", at, true);
          add(t.scope, std::format("wrap const {0}_r{1}:{2} = {0}_v{1}#[{0}_tag*{0}_w{1}..+{0}_w{1}]", n, v, type), at);
        } else if (tag || t.keyed(i)) {
          ghost_reg(t, name, std::format("[1 << {}_nb]{}", n, type), "nil", at, true);
        } else if (t.counts(i) && t.lanes_at(val.home) > 1) {  // one lane's value
          if (!val.type.starts_with("[") || !val.type.contains(']')) {
            throw Open{std::format("a value of `{}`, which has lanes, needs a declared array type `[N]T`", pts[val.home].name)};
          }
          ghost_reg(t, name, val.type.substr(val.type.find(']') + 1), "nil", at, false);
        } else if (t.counts(i)) {
          ghost_reg(t, name, type, "nil", at, val.type.empty());  // the followed token's
        } else {
          for (int e = 0; e < t.depth(i); ++e) {
            ghost_reg(t, std::format("{}_{}", name, e), type, "nil", at, val.type.empty());
          }
        }
      }
      if (t.keyed(i)) {  // the oldest token the map holds is the one at the point
        const auto va = std::format("{}_v{}", n, value_index(t, age(t), 0, "U32"));
        add(t.scope, std::format("mut {0}_old:Unsigned(bits={0}_nb) = 0", n), at);
        add(t.scope, std::format("mut {}_some = false", n), at);
        add(t.scope,
            std::format("for __ct_g in 0..<(1 << {0}_nb) {{\nif {0}_set#[__ct_g] != 0 and (!{0}_some or {1}) {{\n{0}_old = __ct_g\n{0}_some = true\n}}\n}}", n,
                        younger(std::format("{}[{}_old]", va, n), va + "[__ct_g]")),
            at);
      }
      if (t.lanes_at(i) == 1) {
        add(t.scope, std::format("const {}_valid = {}", n, field(t, i, "valid", n + "_occ")), at);
        continue;
      }
      const auto valid = field(t, i, "valid", "");
      std::vector<std::string> any;
      for (int j = 0; j < t.lanes_at(i); ++j) {
        add(t.scope, valid.empty() ? std::format("const {0}_valid{1} = {0}_occ{1}", n, j) : std::format("const {}_valid{} = {}[{}]", n, j, valid, j), at);
        any.push_back(std::format("{}_valid{}", n, j));
      }
      add(t.scope, std::format("const {}_valid = {}", n, join_with(any, " or ")), at);
    }
    for (size_t i = 0; i < pts.size(); ++i) {
      const auto n = pre(t, i);
      const auto count = [&](std::string_view event, int lanes) {
        std::vector<std::string> ones;
        for (int j = 0; j < lanes; ++j) {
          ones.push_back(std::format("(if {}{} {{ 1 }} else {{ 0 }})", event, lanes == 1 ? "" : std::to_string(j)));
        }
        return join_with(ones, " + ");
      };
      if (i > 0 && t.lanes_at(i - 1) > 1) {  // tokens enter in lane order
        std::vector<std::string> any;
        const auto when = pts[i].fields.find("when");
        for (int j = 0; j < t.lanes_at(i - 1); ++j) {
          std::string w;
          if (when != pts[i].fields.end()) {  // the condition of the token of each lane
            Read r{.tok = &t, .point = i - 1, .scope = t.scope, .lane = j};
            w = " and (" + render(when->second, r) + ")";
          }
          add(t.scope, std::format("const {}_enter{} = {}_leaves{}{}", n, j, pre(t, i - 1), j, w), at);
          any.push_back(std::format("{}_enter{}", n, j));
        }
        add(t.scope, std::format("const {}_enter = {}", n, join_with(any, " or ")), at);
        add(t.scope, std::format("const {}_nenter = {}", n, count(n + "_enter", t.lanes_at(i - 1))), at);
        enters[i] = n + "_enter";
      } else if (i > 0) {
        add(t.scope, std::format("const {}_enter = {}", n, enters[i]), at);
        enters[i] = n + "_enter";
        if (t.counts(i) && t.wide(i)) {
          add(t.scope, std::format("const {}_nenter = {}", n, count(n + "_enter", 1)), at);
        }
      }
      if (t.lanes_at(i) > 1) {  // one token per lane
        const auto lane = [&](std::string_view key, std::string_view missing, int j) {
          const auto f = field(t, i, key, "");
          return f.empty() ? std::string(missing) : std::format("{}[{}]", f, j);
        };
        const int lanes = t.lanes_at(i);
        std::map<std::string, std::vector<std::string>> any;
        for (int j = 0; j < lanes; ++j) {
          add(t.scope, std::format("const {}_drop{} = {}", n, j, lane("drop", "false", j)), at);
          add(t.scope, std::format("const {0}_here{1} = {0}_valid{1} and !{0}_drop{1}", n, j), at);
          add(t.scope, std::format("const {0}_takes{1} = {0}_here{1} and !{2}", n, j, lane("retry", "false", j)), at);
          add(t.scope, std::format("const {0}_leaves{1} = {0}_takes{1}", n, j), at);
          add(t.scope, std::format("const {0}_gone{1} = {0}_takes{1} or ({0}_valid{1} and {0}_drop{1})", n, j), at);
          for (const auto* e : {"drop", "here", "takes", "leaves", "gone"}) {
            any[e].push_back(std::format("{}_{}{}", n, e, j));
          }
        }
        for (const auto& [e, list] : any) {
          add(t.scope, std::format("const {}_{} = {}", n, e, join_with(list, " or ")), at);
        }
        add(t.scope, std::format("const {}_ngone = {}", n, count(n + "_gone", lanes)), at);
        if (checks_stability(pts[i])) {
          add(t.scope, std::format("const {}_stable = {}", n, field(t, i, "stable", "false")), at);
        }
        continue;
      }
      add(t.scope, std::format("const {}_drop = {}{}", n, field(t, i, "drop", "false"), t.t.kill == nullptr ? "" : " or " + killed[i]), at);
      add(t.scope, std::format("const {0}_here = {0}_valid and !{0}_drop", n), at);
      add(t.scope, std::format("const {0}_takes = {0}_here and !{1}", n, field(t, i, "retry", "false")), at);
      if (checks_stability(pts[i])) {
        add(t.scope, std::format("const {}_stable = {}", n, field(t, i, "stable", "false")), at);
      }
      if (!pts[i].fields.contains("beats")) {
        add(t.scope, std::format("const {0}_leaves = {0}_takes", n), at);
        add(t.scope, std::format("const {0}_gone = {0}_takes or ({0}_valid and {0}_drop)", n), at);
        if (t.counts(i) && t.wide(i)) {
          add(t.scope, std::format("const {}_ngone = {}", n, count(n + "_gone", 1)), at);
        }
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
    // Whether the values read at a point are the followed token's (`_sure`).
    // Lane `j` of a point past a hop that counts shows the j-th oldest token of
    // the hop, or, past the hop's tokens, one that enters and leaves at once:
    // the one of the lane before it that enters as the (j - len)-th.
    for (size_t i = 1; i < pts.size(); ++i) {
      const auto n = pre(t, i);
      const auto prev_sure = [&](int p) {
        if (!t.follows(i - 1)) {
          return std::string{"true"};
        }
        return t.lanes_at(i - 1) > 1 ? std::format("{}_sure{}", pre(t, i - 1), p) : pre(t, i - 1) + "_sure";
      };
      if (t.counts(i) && t.wide(i)) {
        for (int j = 0; j < t.lanes_at(i); ++j) {
          std::string thru = "false";
          for (int p = t.lanes_at(i - 1); p-- > 0;) {
            thru = std::format("if {} and ({}) == {} - {}_len {{ {} }} else {{ {} }}", enter_lane(t, i, p), entered_before(t, i, p), j, n, prev_sure(p), thru);
          }
          add(t.scope, std::format("const {0}_sure{1} = if {0}_len > {1} {{ {0}_ok and {0}_fk == {1} }} else {{ {2} }}", n, j, thru), at);
        }
        if (t.lanes_at(i) == 1) {
          add(t.scope, std::format("const {0}_sure = {0}_sure0", n), at);
        }
      } else if (t.counts(i)) {
        add(t.scope, std::format("const {0}_sure = if {0}_len != 0 {{ {0}_ok and {0}_fk == 0 }} else {{ {1} }}", n, prev_sure(0)), at);
      } else if (t.follows(i) && t.lanes_at(i) > 1) {
        for (int j = 0; j < t.lanes_at(i); ++j) {
          add(t.scope, std::format("const {0}_sure{1} = {0}_s{1}", n, j), at);
        }
      } else if (t.follows(i)) {
        add(t.scope, std::format("const {0}_sure = {0}_s", n), at);
      }
    }
    // How many tokens a `kill` takes from a hop that counts, besides the one
    // that leaves its point: the tokens upstream of the token at `p` are the
    // younger ones, so a hop before `p` loses all, the hop of `p` all but that
    // token, and a hop after it none.
    for (size_t q = 1; t.t.kill != nullptr && q < pts.size(); ++q) {
      if (!t.counts(q)) {
        continue;
      }
      if (t.wide(q)) {
        throw Open{"a token with lanes that `kill` takes is not supported yet"};
      }
      const auto n = pre(t, q);
      add(t.scope, std::format("const {0}_rest:U32 = if {0}_gone and {0}_len != 0 {{ ({0}_len - 1)#[0..<32] }} else {{ {0}_len }}", n), at);
      add(t.scope, std::format("mut {}_cut:U32 = 0", n), at);
      const auto kills = age_kill(t);
      for (const auto& k : *kills) {
        auto c = term_cond(t, k);
        std::string cnt = n + "_rest";
        if (!k.after.empty()) {
          const auto p = point_index(t, k.after);
          if (p < q) {
            continue;
          }
          c += std::format(" and {}_valid", pre(t, p));
          if (p == q) {
            cnt = std::format("(if {0}_gone or {0}_rest == 0 {{ {0}_rest }} else {{ ({0}_rest - 1)#[0..<32] }})", n);
          }
        }
        add(t.scope, std::format("if {0} {{ if {1} > {2}_cut {{ {2}_cut = {1} }} }}", c, cnt, n), at);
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
    if (checks_stability(pts[i]) && t.lanes_at(i) > 1) {  // each lane keeps its token's payload
      const std::string verb(from_environment(t, i) ? environment() : "assert");
      const auto d = pts[i].fields.find("data");
      std::string value;
      std::string elem;
      if (d != pts[i].fields.end()) {
        Read r{.scope = t.scope};
        value = render(d->second, r);
        const auto path = dotted(d->second);
        const auto type = path ? type_of(*path, t.scope) : std::string{};
        elem = type.starts_with("[") && type.contains(']') ? type.substr(type.find(']') + 1) : std::string{};
      }
      std::vector<std::string> each;
      for (int j = 0; j < t.lanes_at(i); ++j) {
        ghost_reg(t, std::format("{}_held{}", n, j), "Bool", "false", at, false);
        std::string same;
        if (!value.empty() && !elem.empty()) {
          const auto was = std::format("{}_data_was{}", n, j);
          ghost_reg(t, was, elem, "nil", at, false);
          same = std::format(" and ({})[{}] == {}", value, j, was);
          held_[&t].emplace_back(was, std::format("({})[{}]", value, j));
        }
        each.push_back(std::format("(!{0}_held{1} or ({0}_valid{1}{2}))", n, j, same));
      }
      check(t.scope, verb, join_with(each, " and "), label(std::format("stable.{}", pts[i].name)), at);
    } else if (checks_stability(pts[i])) {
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
        const auto value = render(d->second, r);
        std::vector<std::string> parts = d->second->kind == Kind::tuple ? std::vector<std::string>{} : fields_of(type);
        const bool whole = parts.empty();
        if (whole) {
          parts.emplace_back();
        }
        for (const auto& f : parts) {
          const auto base = n + "_" + key + (whole ? "" : "_" + f);
          const auto now = base + "_now";
          const auto was = base + "_was";
          add(t.scope, std::format("const {} = {}{}", now, value, whole ? "" : "." + f), at);
          ghost_reg(t, was, whole && !type.empty() ? type : now, "nil", at, !whole || type.empty());
          same += std::format(" and {} == {}", now, was);
          held_[&t].emplace_back(was, now);
        }
      }
      check(t.scope, verb, std::format("!{0}_held or ({0}_valid{1})", n, same), label(std::format("stable.{}", pts[i].name)), at);
    }
    if (pts[i].fields.contains("beats") && pts[i].fields.contains("tag")) {
      check(t.scope, from_environment(t, i) ? environment() : std::string_view("assert"), std::format("!{0}_valid or {0}_first or {0}_tag == {0}_btag", n),
            label(std::format("burst.{}", pts[i].name)), at);
    }
    if (i == 0) {
      continue;
    }
    const auto& pair = pts[i].pair;
    const std::string arrives(from_environment(t, i) ? environment() : "assert");
    if (pair == "stage" && t.lanes_at(i) > 1) {
      std::vector<std::string> same;
      std::vector<std::string> kept;
      for (int j = 0; j < t.lanes_at(i); ++j) {
        same.push_back(std::format("{0}_valid{1} == {0}_occ{1}", n, j));
        kept.push_back(std::format("!({0}_enter{1} and {0}_valid{1} and !{0}_gone{1})", n, j));
      }
      if (pts[i].fields.contains("valid")) {
        check(t.scope, "assert", join_with(same, " and "), label(std::format("stage.{}", pts[i].name)), at);
      }
      check(t.scope, "assert", join_with(kept, " and "), label(std::format("overwritten.{}", pts[i].name)), at);
    } else if (pair == "stage") {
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
    } else if (t.keyed(i)) {
      // A map by tag: a token is presented only when one is held or offered, and
      // none is over when none is held and none enters. A tag stays the token's
      // until it leaves: no token enters with a tag the map still holds.
      const auto suffix = pts.size() == 2 ? std::string{} : "." + pts[i].name;
      check(t.scope, arrives, std::format("(!{0}_valid or {0}_some or {1}) and !({0}_gone and !{0}_some and !{2})", n, offered[i], enters[i]),
            label("order" + suffix), at);
      out_of_order(t, i, label("program_order" + suffix), at);
      const auto q = pre(t, t.tag_point(i));
      const auto freed = [&](const std::string& tg) { return std::format("({0}_gone and {0}_some and {0}_old == {1})", n, tg); };
      check(t.scope, "assert",
            std::format("!({0}_enter and {1}_set#[{0}_tin] != 0 and !{2}) and !({3}_enter and {1}_set#[{3}_tin] != 0 and !{4})", n, n, freed(n + "_tin"), q,
                        freed(q + "_tin")),
            label(std::format("tag_reuse.{}", pts[i].name)), at);
      if (t.max_given) {
        check(t.scope, "assert", std::format("!({1} and !{0}_gone and {0}_len >= {2})", n, enters[i], t.max), label("capacity" + suffix), at);
      }
    } else if (t.wide(i)) {
      // Lane `j` shows the j-th oldest token of the hop, or past the hop's
      // tokens one that enters now; lanes fill from lane 0 and let tokens go
      // oldest first.
      const auto suffix = pts.size() == 2 ? std::string{} : "." + pts[i].name;
      const int lanes = t.lanes_at(i);
      std::vector<std::string> owed;
      std::vector<std::string> first;
      for (int j = 0; j < lanes; ++j) {
        const auto l = lanes == 1 ? std::string{} : std::to_string(j);
        owed.push_back(std::format("(!{0}_valid{1} or {0}_len + {0}_nenter > {2}) and !({0}_gone{1} and {0}_len + {0}_nenter <= {2})", n, l, j));
        if (j > 0) {
          first.push_back(std::format("!({0}_valid{1} and !{0}_valid{2}) and !({0}_gone{1} and !{0}_gone{2})", n, j, j - 1));
        }
      }
      check(t.scope, arrives, join_with(owed, " and "), label("order" + suffix), at);
      if (!first.empty()) {
        check(t.scope, arrives, join_with(first, " and "), label(std::format("lanes.{}", pts[i].name)), at);
      }
      const auto most = pair == "one" ? uint64_t{1} : t.max_given ? t.max : k_count_max;
      check(t.scope, "assert", std::format("{0}_len + {0}_nenter <= {1} + {0}_ngone", n, most), label((pair == "one" ? "one" : "capacity") + suffix), at);
    } else {
      const int depth = t.depth(i);
      const auto suffix = pts.size() == 2 ? std::string{} : "." + pts[i].name;
      check(t.scope, arrives, std::format("(!{0}_valid or {0}_len != 0 or {1}) and !({0}_gone and {0}_len == 0 and !{2})", n, offered[i], enters[i]),
            label("order" + suffix), at);
      if (sorted(t, i)) {
        out_of_order(t, i, label("program_order" + suffix), at);
      }
      // A hop that counts holds as many tokens as the design does: `max` is a
      // claim then, or the most the counters tell apart.
      const auto most = !t.counts(i) || pair == "one" ? static_cast<uint64_t>(depth) : t.max_given ? t.max : k_count_max;
      if (t.counts(i) && t.t.kill != nullptr) {  // a kill frees room in the same cycle
        check(t.scope, "assert",
              std::format("{0}_len + (if {1} {{ 1 }} else {{ 0 }}) <= {2} + (if {0}_gone {{ 1 }} else {{ 0 }}) + {0}_cut", n, enters[i], most),
              label((pair == "one" ? "one" : "capacity") + suffix), at);
      } else {
        check(t.scope, "assert", std::format("!({1} and !{0}_gone and {0}_len == {2})", n, enters[i], most),
              label((pair == "one" ? "one" : "capacity") + suffix), at);
      }
    }
  }
  candidates(t);
  lower_status(t);
  lower_early(t);
}

// Helper facts a proof of a hop that counts may need, found by the tool: the
// tokens in the hop are as many as one register of the design holds, or as
// many of its valid bits as are set. Each is a `candidate.` assumption: the
// solver keeps the ones it proves for every cycle and uses them, and drops
// the others without a verdict on the run.
void Contract_goals::candidates(Tok& t) {
  if (wall_ || !t.counted) {
    return;
  }
  std::vector<std::string> ints;
  std::vector<std::pair<std::string, int>> sized;  // the integer registers and their widths
  std::vector<std::string> bits;
  for (const auto& [name, list] : decls_) {
    for (const auto& d : list) {
      if (!d.is_reg || d.comptime || d.stmt == nullptr || d.scope != t.scope || name.starts_with("__ct_")) {
        continue;
      }
      const auto& type = d.type;
      const auto width = [](std::string_view ty) -> int {
        if (ty.size() > 1 && ty[0] == 'U' && std::all_of(ty.begin() + 1, ty.end(), [](char c) { return c >= '0' && c <= '9'; })) {
          return std::stoi(std::string(ty.substr(1)));
        }
        if (ty.starts_with("Unsigned(bits=") && ty.ends_with(")")) {
          const auto n = ty.substr(14, ty.size() - 15);
          return std::all_of(n.begin(), n.end(), [](char c) { return c >= '0' && c <= '9'; }) && !n.empty() ? std::stoi(std::string(n)) : 0;
        }
        return 0;
      };
      if (type == "Bool") {
        bits.push_back(current(name, t.scope));
      } else if (const int w = width(type); w > 0 && w <= 16) {
        ints.push_back(current(name, t.scope));
        sized.emplace_back(current(name, t.scope), w);
      } else if (type.starts_with("[") && type.ends_with("]Bool")) {
        const auto n = type.substr(1, type.find(']') - 1);
        if (!n.empty() && n.size() <= 2 && std::all_of(n.begin(), n.end(), [](char c) { return c >= '0' && c <= '9'; })) {
          for (int j = 0; j < std::stoi(n) && j < 8; ++j) {
            bits.push_back(std::format("{}[{}]", current(name, t.scope), j));
          }
        }
      }
    }
  }
  const auto one = [](const std::string& b) { return std::format("(if {} {{ 1 }} else {{ 0 }})", b); };
  for (size_t q = 1; q < t.t.points.size(); ++q) {
    if (!t.counts(q)) {
      continue;
    }
    const auto n = pre(t, q);
    std::vector<std::string> sums;
    for (const auto& r : ints) {
      sums.push_back(r);
    }
    for (const auto& [a, wa] : sized) {  // a write pointer less a read pointer
      for (const auto& [b, wb] : sized) {
        if (a != b && wa == wb && sized.size() <= 6) {
          sums.push_back(std::format("({} - {})#[0..<{}]", a, b, wa));
        }
      }
    }
    for (size_t a = 0; a < bits.size(); ++a) {
      sums.push_back(one(bits[a]));
      for (size_t b = a + 1; b < bits.size() && bits.size() <= 5; ++b) {
        sums.push_back(one(bits[a]) + " + " + one(bits[b]));
      }
    }
    if (bits.size() > 2 && bits.size() <= 8) {
      std::vector<std::string> all;
      for (const auto& b : bits) {
        all.push_back(one(b));
      }
      sums.push_back(join_with(all, " + "));
    }
    for (size_t i = 0; i < sums.size() && i < 24; ++i) {
      check(t.scope, "assume", std::format("{}_len == {}", n, sums[i]), std::format("candidate.{}.{}", label_of(t, t.t.points[q].name), i), t.t.decl);
    }
  }
}

// The status of one token identity (its number as it left the first point),
// for a token whose age is known at every point and whose `kill` takes a
// token with every younger one: unborn, live, delivered (it left the last
// point) or cancelled (killed, or dropped at a point). A status only moves
// forward, so `token.<t>.status` is refuted by a token seen at a point after
// it was delivered or cancelled, or delivered twice, or by a number given
// again while its token is still live.
void Contract_goals::lower_status(Tok& t) {
  const auto& pts = t.t.points;
  if (!t.aged || t.counted || pts.empty() || !age_kill(t)) {
    return;
  }
  const Ast* at = t.t.decl;
  const auto x = pre(t) + "_s";
  const auto v = value_index(t, age(t), 0, "U32");
  const auto say = [&](const std::string& text) { add(t.scope, text, at); };
  ghost_reg(t, x + "_k", "U32", "nil", at, false);  // never written: the followed identity
  ghost_reg(t, x + "_st", "U2", "0", at, false);    // 0 unborn, 1 live, 2 delivered, 3 cancelled
  std::vector<std::string> later;
  for (size_t q = 0; q < pts.size(); ++q) {
    guards_.clear();
    const auto a = value_at(t, v, q);
    std::string sure = guards_.empty() ? std::string{"true"} : "!(" + join_with({guards_.begin(), guards_.end()}, " or ") + ")";
    say(std::format("const {0}_at{1} = {2} and {3}_valid and ({4}) == {0}_k", x, q, sure, pre(t, q), a));
    if (q > 0) {
      later.push_back(std::format("{}_at{}", x, q));
    }
  }
  guards_.clear();
  const auto killed = t.t.kill == nullptr ? std::string{"false"} : kill_of(t, [&](size_t w) { return w == v ? x + "_k" : std::string{"0"}; });
  std::vector<std::string> cancel{std::format("{}_killed", x)};
  for (size_t q = 1; q < pts.size(); ++q) {
    cancel.push_back(std::format("({}_at{} and {}_drop)", x, q, pre(t, q)));
  }
  say(std::format("const {}_killed = {}", x, killed));
  say(std::format("const {0}_alloc = {1}_leaves and {0}_at0", x, pre(t, 0)));
  say(std::format("const {}_cancel = {}", x, join_with(cancel, " or ")));
  say(std::format("const {0}_deliver = {0}_at{1} and {2}_takes", x, pts.size() - 1, pre(t, pts.size() - 1)));
  check(t.scope, "assert", std::format("!(({1}) and {0}_st != 1) and !({0}_alloc and {0}_st == 1)", x, later.empty() ? "false" : join_with(later, " or ")),
        label_of(t, "status"), at);
  early_next_[&t].push_back(
      std::format("{0}_st = if {0}_alloc {{ 1 }} elif {0}_st == 1 and {0}_cancel {{ 3 }} elif {0}_st == 1 and {0}_deliver {{ 2 }} else {{ {0}_st }}", x));
  statused_.insert(&t);
}

// State written early, rolled back. `early=s[i]` at a point: the token there
// writes the cell `i` of the array `s` before it commits; a tuple names several
// cells, and several points may write. `commit=m` at the point where a token
// commits: `m` is the committed map, so the committed view is `s[m[a]]`; a
// tuple names several maps, the k-th of the k-th array written early (or all of
// the one array). One token, by its identity, and for each array one cell and
// for each map one index are followed, all arbitrary:
//   status    a token is unborn, live, delivered (it left the last point) or
//             cancelled (killed or dropped), and only moves forward
//   owner     every change of `s` is a write of a token at an `early` point;
//             no token writes a cell a committed map names, nor a cell a live
//             token wrote last
//   commit    a map changes only when a token commits, to a cell it wrote last
//   rollback  a map never names a cell a cancelled token wrote last
void Contract_goals::lower_early(Tok& t) {
  const auto& pts = t.t.points;
  std::vector<std::pair<size_t, const Ast*>> writes;  // point, `s[i]`
  std::optional<size_t> c;
  for (size_t i = 0; i < pts.size(); ++i) {
    if (const auto it = pts[i].fields.find("early"); it != pts[i].fields.end()) {
      if (it->second->kind == Kind::tuple) {
        for (const Ast* k : it->second->kids) {
          writes.emplace_back(i, k);
        }
      } else {
        writes.emplace_back(i, it->second);
      }
    }
    if (pts[i].fields.contains("commit")) {
      c = c.has_value() ? pts.size() : i;  // two of them: not supported
    }
  }
  if (writes.empty() && !c) {
    return;
  }
  const Ast* at = t.t.decl;
  const auto label = [&](std::string_view rule) { return std::format("token.{}.{}", t.label.empty() ? t.t.name : t.label, rule); };
  const auto size_edits = edits_.size();
  try {
    if (writes.empty() || !c || *c >= pts.size() || std::any_of(writes.begin(), writes.end(), [&](const auto& w) { return w.first > *c; })) {
      throw Open{"a token writes early at points with `early`, and commits at one point with `commit`, not before"};
    }
    if (!statused_.contains(&t)) {
      throw Open{"state written early needs each token's age at every point, and a `kill` that takes a token with every younger one"};
    }
    const auto array = [&](std::string_view key, const Ast* f) {
      const auto path = dotted(f);
      const auto* d = path ? lookup(*path, t.scope) : nullptr;
      const auto& type = d == nullptr ? std::string{} : d->type;
      const auto end = type.find(']');
      const auto n = type.starts_with("[") && end != std::string::npos ? type.substr(1, end - 1) : std::string{};
      if (d == nullptr || !d->is_reg || n.empty() || !std::all_of(n.begin(), n.end(), [](char ch) { return ch >= '0' && ch <= '9'; }) || n.size() > 4) {
        throw Open{std::format("`{}` names a register array declared `[N]T`: `early=s[i]`, `commit=m`", key)};
      }
      return std::pair{*path, std::max(1, static_cast<int>(std::bit_width(static_cast<unsigned>(std::stoi(n) - 1))))};
    };
    // The arrays written early, and per array the writes: point and cell.
    std::vector<std::string> arrays;
    std::map<std::string, int> bits;
    std::map<std::string, std::vector<std::pair<size_t, std::string>>> cells;
    for (const auto& [e, w] : writes) {
      const Ast* index = w->kind == Kind::member_selection && w->kids.size() == 2 ? kid(w->kids[1], Field::f_index) : nullptr;
      if (index == nullptr) {
        throw Open{"`early` names the cells the token writes: `early=s[i]` or `early=(s[i], s[j])`"};
      }
      const auto [s, sbits] = array("early", w->kids[0]);
      if (!bits.contains(s)) {
        arrays.push_back(s);
        bits[s] = sbits;
      }
      Read ri{.tok = &t, .point = e, .scope = t.scope};
      cells[s].emplace_back(e, render(index, ri));
    }
    std::vector<const Ast*> maps;
    if (const Ast* m = pts[*c].fields.at("commit"); m->kind == Kind::tuple) {
      maps.assign(m->kids.begin(), m->kids.end());
    } else {
      maps.push_back(m);
    }
    if (arrays.size() > 1 && maps.size() != arrays.size()) {
      throw Open{"with several arrays written early, `commit` names one map per array, in the same order"};
    }
    const auto x = pre(t) + "_e";
    const auto f = pre(t) + "_s";  // the followed identity (`lower_status`)
    const auto say = [&](const std::string& text) { add(t.scope, text, at); };
    say(std::format("const {0}_deliver = {1}_takes and {2}_at{3}", x, pre(t, *c), f, *c));
    std::vector<std::string> owner;
    std::vector<std::string> commit;
    std::vector<std::string> rollback;
    std::map<std::string, std::vector<std::string>> named;  // array -> its maps' old entries
    std::vector<std::pair<std::string, std::string>> mapped;  // map name, array
    for (size_t k = 0; k < maps.size(); ++k) {
      const auto [m, mbits] = array("commit", maps[k]);
      mapped.emplace_back(m, arrays.size() == 1 ? arrays.front() : arrays[k]);
      (void)mbits;
    }
    for (size_t ai = 0; ai < arrays.size(); ++ai) {
      const auto& s = arrays[ai];
      const auto a = std::format("{}{}", x, ai);
      ghost_reg(t, a + "_c", std::format("Unsigned(bits={})", bits[s]), "nil", at, false);  // never written: the followed cell
      ghost_reg(t, a + "_own", "Bool", "false", at, false);  // the followed token wrote the followed cell last
      say(std::format("const {0}_old = {1}[{0}_c]", a, current(s, t.scope)));
      say(std::format("const {0}_new = {1}[{0}_c]", a, s));
      say(std::format("const {0}_w = {0}_new != {0}_old", a));
      std::vector<std::string> wc;
      std::vector<std::string> mine;
      for (const auto& [e, cell] : cells[s]) {
        wc.push_back(std::format("({}_valid and ({}) == {}_c)", pre(t, e), cell, a));
        mine.push_back(std::format("({}_valid and ({}) == {}_c and {}_at{})", pre(t, e), cell, a, f, e));
      }
      say(std::format("const {}_wc = {}", a, join_with(wc, " or ")));  // a token at an `early` point writes the cell
      say(std::format("const {}_mine = {}", a, join_with(mine, " or ")));
      say(std::format("const {0}_own2 = if {0}_wc {{ {0}_mine }} else {{ {0}_own }}", a));
      early_next_[&t].push_back(std::format("{0}_own = if {1}_alloc {{ false }} else {{ {0}_own2 }}", a, f));
      for (size_t k = 0; k < mapped.size(); ++k) {
        if (mapped[k].second != s) {
          continue;
        }
        const auto& m = mapped[k].first;
        const auto mb = std::format("{}{}m{}", x, ai, k);
        const auto mbits = array("commit", maps[k]).second;
        ghost_reg(t, mb + "_b", std::format("Unsigned(bits={})", mbits), "nil", at, false);  // never written: the followed index
        say(std::format("const {0}_mold = {1}[{0}_b]", mb, current(m, t.scope)));
        say(std::format("const {0}_mnew = {1}[{0}_b]", mb, m));
        named[s].push_back(std::format("{0}_mold == {1}_c", mb, a));
        commit.push_back(std::format("!({0}_mnew != {0}_mold and !{1}_takes) and !({0}_mnew != {0}_mold and {2}_deliver and {0}_mnew == {3}_c and !{3}_own2)",
                                     mb, pre(t, *c), x, a));
        rollback.push_back(std::format("!({0}_st == 3 and {1}_own and {2}_mold == {1}_c)", f, a, mb));
      }
      const auto any_named = named[s].empty() ? std::string{"false"} : "(" + join_with(named[s], " or ") + ")";
      owner.push_back(std::format("!({0}_w and !{0}_wc) and !({0}_wc and ({1} or ({0}_own and {2}_st == 1 and !{0}_mine)))", a, any_named, f));
    }
    check(t.scope, "assert", join_with(owner, " and "), label("owner"), at);
    check(t.scope, "assert", commit.empty() ? std::string{"true"} : join_with(commit, " and "), label("commit"), at);
    check(t.scope, "assert", rollback.empty() ? std::string{"true"} : join_with(rollback, " and "), label("rollback"), at);
  } catch (const Open& o) {
    edits_.resize(size_edits);
    open(at, label("early"), o.why);
  }
}

// The state each hop starts the next cycle with. Last: the goals read this cycle.

// `fork=p.q` at the first point of a token: the token is a child of `p`, one
// for each token of `p` that leaves its point `q`. Its first point is that point,
// valid with it and carrying what it carries there.
void Contract_goals::resolve_forks() {
  for (size_t c = 0; c < toks_.size(); ++c) {
    auto& t = toks_[c];
    for (size_t i = 1; i < t.t.points.size(); ++i) {
      if (t.t.points[i].fields.contains("fork")) {
        t.why_open = "only the first point of a token starts it with `fork`";
      }
    }
    if (t.t.points.empty() || !t.t.points.front().fields.contains("fork")) {
      continue;
    }
    auto& first = t.t.points.front();
    const auto path = dotted(first.fields.at("fork"));
    const auto dot = path ? path->find('.') : std::string::npos;
    size_t pi = 0;
    while (dot != std::string::npos && pi < c && !(toks_[pi].t.name == path->substr(0, dot) && toks_[pi].scope == t.scope)) {
      ++pi;
    }
    if (dot == std::string::npos || pi == c) {
      t.why_open = "`fork` names a point of a token declared before it in the same scope: `fork=t.p`";
      continue;
    }
    const auto& pts = toks_[pi].t.points;
    const auto q = std::find_if(pts.begin(), pts.end(), [&](const Point& x) { return x.name == path->substr(dot + 1); });
    if (q == pts.end()) {
      t.why_open = std::format("`{}` is no point of `{}`", path->substr(dot + 1), toks_[pi].t.name);
      continue;
    }
    if (first.fields.size() > 1) {
      t.why_open = "a point with `fork` takes its fields from the parent's point";
      continue;
    }
    t.parent = static_cast<int>(pi);
    t.fork = static_cast<size_t>(q - pts.begin());
    for (const auto& [key, value] : q->fields) {
      if (key != "pair" && key != "join" && key != "when") {
        first.fields.emplace(key, value);
      }
    }
    t.lanes.front() = toks_[pi].lanes_at(t.fork);
  }
}

// `join=(c, ..)` at a point of a parent: the parent reaches it only when its
// children finished. Tokens keep their order from the fork point on: the m-th
// token to leave the fork point has the m-th child of each kind, and is the
// m-th to reach the join point. So the token at the join point (lane `l`) is
// numbered by the tokens that left that point before it, and its child is owed
// while that number is among the children started and not finished, this
// cycle's moves counted.
void Contract_goals::lower_joins() {
  std::set<const Tok*> counting;
  const auto moved = [&](const Tok& t, size_t q, std::string_view event) {
    if (t.lanes_at(q) == 1) {
      return std::format("(if {}_{} {{ 1 }} else {{ 0 }})", pre(t, q), event);
    }
    std::vector<std::string> ones;
    for (int l = 0; l < t.lanes_at(q); ++l) {
      ones.push_back(std::format("(if {}_{}{} {{ 1 }} else {{ 0 }})", pre(t, q), event, l));
    }
    return "(" + join_with(ones, " + ") + ")";
  };
  for (size_t pi = 0; pi < toks_.size(); ++pi) {
    auto& p = toks_[pi];
    const auto& pts = p.t.points;
    for (size_t j = 0; j < pts.size(); ++j) {
      const auto it = pts[j].fields.find("join");
      if (it == pts[j].fields.end()) {
        continue;
      }
      const auto label = std::format("token.{}.join.{}", p.label.empty() ? p.t.name : p.label, pts[j].name);
      std::vector<const Ast*> items{it->second};
      if (it->second->kind == Kind::tuple) {
        items.assign(it->second->kids.begin(), it->second->kids.end());
      }
      try {
        std::vector<const Tok*> kids;
        size_t first = j;
        for (const Ast* item : items) {
          const auto name = dotted(item);
          const Tok* c = name ? token_named(*name) : nullptr;
          if (c == nullptr || c->parent != static_cast<int>(pi) || c->fork >= j || c->t.points.empty()) {
            throw Open{std::format("`{}` is no token that `{}` starts with `fork` at a point before `{}`", raw(item), p.t.name, pts[j].name)};
          }
          kids.push_back(c);
          first = std::min(first, c->fork);
        }
        for (size_t q = first + 1; q <= j; ++q) {
          const auto& f = pts[q].fields;
          if (pts[q].pair == "tag" || f.contains("drop") || f.contains("when") || f.contains("beats") || p.t.kill != nullptr) {
            throw Open{std::format("the parent keeps its order from the fork point to `{}`: `{}` has a `tag` hop, `drop`, `when`, `beats` or `kill`",
                                   pts[j].name, pts[q].name)};
          }
        }
        const auto num = pre(p, j) + "_num";
        ghost_reg(p, num, "U32", "0", p.t.decl, false);
        early_next_[&p].push_back(std::format("{0} = ({0} + {1})#[0..<32]", num, moved(p, j, "gone")));
        std::vector<std::pair<std::string, std::string>> windows;  // per child: started, finished, this cycle's moves counted
        for (const Tok* c : kids) {
          const auto born = pre(*c) + "_born";
          const auto done = pre(*c) + "_done";
          const size_t last = c->t.points.size() - 1;
          if (counting.insert(c).second) {
            ghost_reg(*c, born, "U32", "0", c->t.decl, false);
            ghost_reg(*c, done, "U32", "0", c->t.decl, false);
            add(c->scope, std::format("const {0}2:U32 = ({0} + {1})#[0..<32]", born, moved(*c, 0, "leaves")), c->t.decl);
            add(c->scope, std::format("const {0}2:U32 = ({0} + {1})#[0..<32]", done, moved(*c, last, "gone")), c->t.decl);
            early_next_[c].push_back(std::format("{0} = {0}2", born));
            early_next_[c].push_back(std::format("{0} = {0}2", done));
          }
          windows.emplace_back(born + "2", done + "2");
        }
        std::vector<std::string> lanes;
        for (int l = 0; l < p.lanes_at(j); ++l) {
          const auto here = p.lanes_at(j) == 1 ? pre(p, j) + "_here" : std::format("{}_here{}", pre(p, j), l);
          std::vector<std::string> owed;
          std::string ahead = "0";  // the tokens of the lanes before it, which are older
          for (int m = 0; m < l; ++m) {
            ahead += std::format(" + (if {}_here{} {{ 1 }} else {{ 0 }})", pre(p, j), m);
          }
          for (const auto& [born, done] : windows) {
            owed.push_back(std::format("({0} + {1} - {2})#[0..<32] < ({3} - {2})#[0..<32]", num, ahead, done, born));
          }
          lanes.push_back(std::format("!({} and ({}))", here, join_with(owed, " or ")));
        }
        check(p.scope, "assert", join_with(lanes, " and "), label, p.t.decl);
      } catch (const Open& o) {
        open(p.t.decl, label, o.why);
      }
    }
  }
}

// Every value given to a name, once all names are known.
void Contract_goals::collect_values(const Ast* scope) {
  const auto visit = [&](const auto& self, const Ast* n) -> void {
    if (n->kind == Kind::lambda) {
      return;
    }
    if (n->kind == Kind::scope_statement && n != scope) {
      collect_values(n);
      return;
    }
    if (n->kind == Kind::assignment) {
      const Ast* lv = kid(n, Field::f_lvalue);
      const Ast* rv = kid(n, Field::f_rvalue);
      while (lv != nullptr && lv->kind != Kind::identifier && lv->kind != Kind::lvalue_list && !lv->kids.empty()) {
        lv = lv->kids.front();
      }
      if (lv != nullptr && rv != nullptr && lv->kind == Kind::identifier) {
        if (auto* d = const_cast<Decl*>(lookup(word(lv), scope)); d != nullptr && !(d->is_reg && kid(n, Field::f_decl) != nullptr)) {
          d->values.emplace_back(rv, scope);
        }
      }
    }
    for (const Ast* k : n->kids) {
      self(self, k);
    }
  };
  visit(visit, scope);
}

void Contract_goals::build() {
  const Ast* sig = kid(lambda_, Kind::function_definition_decl);
  code_ = const_cast<Ast*>(kid(lambda_, Field::f_code));
  if (sig == nullptr || code_ == nullptr) {
    code_ = nullptr;
    return;
  }
  if (const Ast* name = kid(lambda_, Field::f_name)) {
    lambda_name_ = word(name);
  }
  if (g_goals && g_walls) {
    const auto& own = file_info(p_.src_filename, p_.prp_file).lambdas;
    const auto it = own.find(lambda_name_);
    wall_ = lambda_name_.ends_with(k_wall);
    closed_ = !wall_ && !at_top() && it != own.end() && it->second.closed;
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
  if (g_goals && !wall_) {
    const std::lock_guard lock(g_records_mutex);
    for (const auto* off : {"timecheck=false", "validcheck=false", "fluidcheck=false"}) {
      if (std::string_view(head).substr(0, code_->start_byte - lambda_->start_byte).contains(off) && !lambda_name_.contains("__ct_")) {
        g_opt_outs.insert(std::format("{} in `{}`", off, lambda_name_));
      }
    }
    if (at_top()) {
      for (const Ast* c : sig->kids) {
        if (c->kind == Kind::contract_clause || c->kind == Kind::token_declaration || c->kind == Kind::protocol_clause) {
          for (const char ch : one_line(raw(c))) {
            if (ch != ' ' && ch != '\t') {
              g_claim += ch;  // layout does not change a claim
            }
          }
          g_claim += '\n';
        }
      }
    }
  }
  collect_scope(code_, nullptr);
  resolve_forks();
  if (!toks_.empty() && lambda_kind_ != "fluid") {
    collect_values(code_);
    check_homes();
  }
  if (!g_goals) {
    return;
  }
  std::vector<Edit> wires;
  {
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
  for (auto& t : toks_) {  // `t[tag]`, `t.point[tag]`, `mem.tx[tag]`
    std::vector<std::string> names{t.t.name + "[", t.label + "["};
    for (const auto& q : t.t.points) {
      names.push_back("." + q.name + "[");
    }
    const auto indexes = [&](const std::string& text) { return std::ranges::any_of(names, [&](const auto& n) { return n.size() > 1 && text.contains(n); }); };
    std::vector<std::string> lens{t.t.name + ".len(", t.label + ".len("};
    for (const auto& q : t.t.points) {
      lens.push_back("." + q.name + ".len(");
    }
    const auto counts_len = [&](const std::string& text) { return std::ranges::any_of(lens, [&](const auto& n) { return n.size() > 5 && text.contains(n); }); };
    for (size_t i = 0; i < t.t.points.size(); ++i) {
      const auto& f = t.t.points[i].fields;
      t.aged = t.aged || t.t.kill != nullptr || sorted(t, i) || f.contains("early") || f.contains("commit");  // tokens by age
    }
    t.assumed = t.aged;  // which tags die, or are older, depends on the values of each
    t.indexed = std::ranges::any_of(claims_, [&](const Claim& c) { return indexes(raw(c.cond)); });
    t.reads_len = std::ranges::any_of(claims_, [&](const Claim& c) { return counts_len(raw(c.cond)); });
    for (const auto& file : g_helpers) {
      std::ifstream f(file);
      std::stringstream ss;
      ss << f.rdbuf();
      t.indexed = t.indexed || indexes(ss.str());
      t.reads_len = t.reads_len || counts_len(ss.str());
    }
  }
  // An `order` hop counts its tokens, and follows one arbitrary token; after a
  // `tag` hop it keeps a map by tag, each token with its age. Each token in
  // flight is kept in a queue only when `max` is at most 64 and a claim, a
  // `formal` block or a caller reads the model (`t[i]`, `t.len()`), or when a
  // `kill` may take a token without the younger ones.
  for (auto& t : toks_) {
    const auto& pts = t.t.points;
    const auto is = [&](std::string_view pair) {
      return std::any_of(pts.begin() + (pts.empty() ? 0 : 1), pts.end(), [&](const Point& q) { return q.pair == pair; });
    };
    const bool joins = std::any_of(pts.begin(), pts.end(), [](const Point& q) { return q.fields.contains("join"); });
    const bool early = std::any_of(pts.begin(), pts.end(), [](const Point& q) { return q.fields.contains("early") || q.fields.contains("commit"); });
    const bool queue = (t.max_given && t.max <= k_queue_max && (t.indexed || t.reads_len)) || !age_kill(t);
    t.counted = (is("order") || t.parent >= 0 || joins) && !is("tag") && !early && !queue;
    t.mapped = is("tag") && !queue;
    // What moves a token past a hop that counts cannot depend on what it
    // carried: only the followed token's values are known there.
    for (size_t i = 0; t.counted && i < pts.size(); ++i) {
      for (const auto& [key, value] : pts[i].fields) {
        const size_t point = key == "when" && i > 0 ? i - 1 : i;
        if (key == "data" || key == "port" || key == "fork" || key == "join" || key == "lanes" || !t.follows(point)) {
          continue;
        }
        guards_.clear();
        try {
          Read r{.tok = &t, .point = point, .scope = t.scope};
          (void)render(value, r);
        } catch (const Open&) {  // lower_token reports it
        }
        t.counted = t.counted && guards_.empty();
      }
    }
  }
  // Lanes and fork/join need identities: a token that counts.
  for (auto& t : toks_) {
    const auto& pts = t.t.points;
    for (size_t i = 0; i < pts.size() && t.why_open.empty(); ++i) {
      if (t.lanes_at(i) == 1) {
        continue;
      }
      // A hop next to a point with lanes is `order`, which counts, or `stage`
      // between points of as many lanes, which moves each lane to the same lane.
      for (const size_t h : {i, i + 1}) {
        if (h == 0 || h >= pts.size() || !t.why_open.empty()) {
          continue;
        }
        const bool stage = pts[h].pair == "stage" && t.lanes_at(h) == t.lanes_at(h - 1);
        if (!stage && !(pts[h].pair == "order" && t.counted)) {
          t.why_open = std::format("a hop next to `{}`, which has lanes, is neither an `order` hop of a token that counts its tokens nor a `stage` "
                                   "between points of as many lanes",
                                   pts[i].name);
        }
      }
      if (t.why_open.empty() && (pts[i].fields.contains("beats") || pts[i].fields.contains("tag"))) {
        t.why_open = std::format("`{}` has lanes, with `beats` or `tag`", pts[i].name);
      }
    }
    if (t.parent < 0 || !t.why_open.empty()) {
      continue;
    }
    // Children finish in the order they started: a child's number is its
    // order among the children of its kind, and a parent's the order it left
    // the fork point.
    for (size_t i = 1; i < pts.size() && t.why_open.empty(); ++i) {
      const auto& f = pts[i].fields;
      if (pts[i].pair == "tag" || f.contains("drop") || f.contains("when") || f.contains("beats")) {
        t.why_open = std::format("a forked token finishes in the order it started: `{}` has a `tag` hop, `drop`, `when` or `beats`", pts[i].name);
      }
    }
    if (t.why_open.empty() && (!t.counted || t.t.kill != nullptr || toks_[static_cast<size_t>(t.parent)].t.kill != nullptr)) {
      t.why_open = "a forked token, and its parent, count their tokens, and no `kill` takes them";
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
      if (scope != t->scope) {
        continue;
      }
      Read m{.tok = t, .strict = true, .measure = true, .atomic = true, .self = c.self, .scope = scope};
      (void)render(c.cond, m);
      if (!m.state.empty()) {
        continue;
      }
      Read r{.tok = t, .point = m.latest, .strict = true, .self = c.self, .scope = scope};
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
  lower_joins();
  tokens.swap(edits_);
  for (size_t i = 0; i < toks_.size(); ++i) {
    if (toks_[i].t.points.empty()) {
      late_front_.clear();
      break;
    }
  }
  for (const auto& f : late_front_) {
    f();
  }
  const auto followed = std::exchange(edits_, {});
  edits_ = std::move(wires);
  edits_.insert(edits_.end(), tokens.begin(), tokens.end());
  edits_.insert(edits_.end(), followed.begin(), followed.end());
  edits_.insert(edits_.end(), goals.begin(), goals.end());
  // What a caller reads is the state this cycle starts with.
  ports_ = token_ports();
  for (auto& [port, value] : ports_) {
    const auto name = std::format("__ct_port_{}", port.substr(0, port.find(':')));
    add(code_, std::format("const {} = {}", name, value), lambda_);
    value = name;
  }
  for (auto& t : toks_) {
    const auto& pts = t.t.points;
    for (const auto& [was, now] : held_[&t]) {
      add(t.scope, std::format("{} = {}", was, now), t.t.decl);
    }
    for (const auto& text : early_next_[&t]) {
      add(t.scope, text, t.t.decl);
    }
    for (size_t i = 0; i < pts.size(); ++i) {
      const auto n = pre(t, i);
      if (checks_stability(pts[i]) && t.lanes_at(i) > 1) {
        for (int j = 0; j < t.lanes_at(i); ++j) {
          add(t.scope, std::format("{0}_held{1} = {0}_stable and {0}_here{1} and !{0}_takes{1}", n, j), t.t.decl);
        }
      } else if (checks_stability(pts[i])) {
        add(t.scope, std::format("{0}_held = {0}_stable and {0}_here and !{0}_takes", n), t.t.decl);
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
    if (t.aged && !pts.empty()) {
      add(t.scope, std::format("if {}_leaves {{ wrap {} += 1 }}", pre(t, 0), age(t)), t.t.decl);
    }
    // From the last hop back: each one reads what the previous still holds.
    for (size_t i = pts.size(); i-- > 1;) {
      const auto n = pre(t, i);
      std::vector<std::string> carried;
      std::vector<size_t> vals;
      for (size_t v = 0; v < t.values.size(); ++v) {
        if (t.values[v].at.contains(i)) {
          vals.push_back(v);
        }
      }
      if (pts[i].pair == "stage" && t.lanes_at(i) > 1) {
        for (int j = 0; j < t.lanes_at(i); ++j) {
          std::vector<std::string> in{std::format("{}_occ{} = true", n, j)};
          for (const auto v : vals) {
            in.push_back(std::format("{}_v{}_l{} = {}", n, v, j, value_in(t, v, i - 1, j)));
          }
          if (t.follows(i)) {
            in.push_back(std::format("{}_s{} = {}", n, j, t.follows(i - 1) ? std::format("{}_sure{}", pre(t, i - 1), j) : std::string{"true"}));
          }
          add(t.scope, std::format("if {0}_enter{1} {2} elif {0}_gone{1} {{ {0}_occ{1} = false }}", n, j, body_of(in)), t.t.decl);
        }
      } else if (pts[i].pair == "stage") {
        std::vector<std::string> in{n + "_occ = true"};
        for (const auto v : vals) {
          in.push_back(std::format("{}_v{} = {}", n, v, value_in(t, v, i - 1)));
        }
        if (t.follows(i)) {
          in.push_back(std::format("{}_s = {}_sure", n, pre(t, i - 1)));
        }
        add(t.scope, std::format("if {}_enter {} elif {}_gone {{ {}_occ = false }}", n, body_of(in), n, n), t.t.decl);
      } else if (t.counts(i) && t.wide(i)) {
        // Tokens enter in lane order: the one of lane `j` is numbered after the
        // ones of the lanes before it. Killed tokens are the youngest: their
        // numbers are given again (`_cut`).
        const auto cut = t.t.kill == nullptr ? std::string{"0"} : n + "_cut";
        const int lanes = t.lanes_at(i - 1);
        std::string before = "0";
        for (int j = 0; j < lanes; ++j) {
          const auto enter = lanes > 1 ? std::format("{}_enter{}", n, j) : n + "_enter";
          std::vector<std::string> in;
          for (const auto v : vals) {
            in.push_back(std::format("{}_v{} = {}", n, v, value_in(t, v, i - 1, j)));
          }
          if (t.follows(i - 1)) {
            in.push_back(std::format("{}_ok = {}_sure{}", n, pre(t, i - 1), lanes > 1 ? std::to_string(j) : std::string{}));
          }
          if (!in.empty()) {
            add(t.scope, std::format("if {0} and ({1}_acc - {4} + {2})#[0..<32] == {1}_k {3}", enter, n, before, body_of(in), cut), t.t.decl);
          }
          before += std::format(" + (if {} {{ 1 }} else {{ 0 }})", enter);
        }
        add(t.scope, std::format("{0}_acc = ({0}_acc + {0}_nenter - {1})#[0..<32]", n, cut), t.t.decl);
        add(t.scope, std::format("{0}_del = ({0}_del + {0}_ngone)#[0..<32]", n), t.t.decl);
      } else if (t.counts(i)) {
        // The k-th token to enter is followed: what it carries is kept until it
        // leaves. The counters wrap; `capacity` keeps them apart.
        std::vector<std::string> in;
        for (const auto v : vals) {
          in.push_back(std::format("{}_v{} = {}", n, v, value_in(t, v, i - 1)));
        }
        if (t.follows(i - 1)) {
          in.push_back(std::format("{}_ok = {}_sure", n, pre(t, i - 1)));
        }
        if (t.t.kill != nullptr) {  // killed tokens are the youngest: their numbers are given again
          if (!in.empty()) {
            add(t.scope, std::format("if {0}_enter and ({0}_acc - {0}_cut)#[0..<32] == {0}_k {1}", n, body_of(in)), t.t.decl);
          }
          add(t.scope, std::format("{0}_acc = ({0}_acc + (if {0}_enter {{ 1 }} else {{ 0 }}) - {0}_cut)#[0..<32]", n), t.t.decl);
        } else {
          if (!in.empty()) {
            add(t.scope, std::format("if {0}_enter and {0}_acc == {0}_k {1}", n, body_of(in)), t.t.decl);
          }
          add(t.scope, std::format("if {0}_enter {{ wrap {0}_acc += 1 }}", n), t.t.decl);
        }
        add(t.scope, std::format("if {0}_gone {{ wrap {0}_del += 1 }}", n), t.t.decl);
      } else if (t.keyed(i)) {
        // The oldest token leaves; a killed one is taken from the map; the one
        // that enters is kept under its tag, unless it leaves at once.
        add(t.scope, std::format("const {0}_thru = {0}_enter and {0}_gone and !{0}_some", n), t.t.decl);
        add(t.scope, std::format("if {0}_gone and {0}_some {{ {0}_set#[{0}_old] = 0 }}", n), t.t.decl);
        if (t.t.kill != nullptr) {
          const auto kill = kill_of(t, [&](size_t v) { return std::format("{}_v{}[__ct_g]", n, v); });
          add(t.scope, std::format("for __ct_g in 0..<(1 << {0}_nb) {{\nif {1} {{ {0}_set#[__ct_g] = 0 }}\n}}", n, kill), t.t.decl);
        }
        std::vector<std::string> in{std::format("{0}_set#[{0}_tin] = 1", n)};
        for (const auto v : vals) {
          in.push_back(std::format("{0}_v{1}[{0}_tin] = {2}", n, v, value_in(t, v, i - 1)));
        }
        add(t.scope, std::format("if {0}_enter and !{0}_thru {1}", n, body_of(in)), t.t.decl);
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
        if (t.t.kill != nullptr) {
          const auto kill = kill_of(
              t, [&](size_t v) { return packs(t, v, i) ? std::format("{0}_v{1}#[__ct_g*{0}_w{1}..+{0}_w{1}]", n, v) : std::format("{}_v{}[__ct_g]", n, v); });
          add(t.scope, std::format("for __ct_g in 0..<(1 << {0}_nb) {{\nif {1} {{ {0}_set#[__ct_g] = 0 }}\n}}", n, kill), t.t.decl);
        }
        add(t.scope, std::format("if {0}_gone {{ {0}_set#[{0}_tag] = 0 }}", n), t.t.decl);
        add(t.scope, std::format("if {0}_enter and !{0}_through {1}", n, body_of(in)), t.t.decl);
      } else {
        const int depth = t.depth(i);
        if (t.t.kill != nullptr || sorted(t, i)) {
          for (const auto v : vals) {
            add(t.scope, std::format("const {}_in{} = {}", n, v, value_at(t, v, i - 1)), t.t.decl);
          }
          keep_alive(t, i, vals, depth);
          continue;
        }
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
  // A token that turned out open takes everything said about it along.
  const auto dead = [&](const std::string& text) {
    for (size_t pos = text.find("__ct_"); pos != std::string::npos; pos = text.find("__ct_", pos + 1)) {
      const auto rest = std::string_view{text}.substr(pos);
      const Tok* owner = nullptr;  // `t` and `t_b` may both be tokens: the longest name counts
      for (const auto& t : toks_) {
        if (rest.starts_with(pre(t) + "_") && (owner == nullptr || t.t.name.size() > owner->t.name.size())) {
          owner = &t;
        }
      }
      for (const auto& [id, t] : owners_) {
        if (rest.starts_with(id + "_")) {
          owner = t;
        }
      }
      if (owner != nullptr && owner->t.points.empty()) {
        return true;
      }
    }
    return false;
  };
  std::string kept;
  for (const auto& s : sides_) {
    if (!s.fact && !dead(s.cond)) {
      kept += (kept.empty() ? "" : " and ") + s.name;
    }
  }
  if (!kept.empty()) {
    add(code_, std::format("const __ct_kept:Bool = {}", kept), lambda_);
  }
  for (const auto& s : sides_) {
    if (s.fact && !dead(s.cond)) {
      add(code_, std::format("assume_nocheck({}{}, \"wall.{}\")", kept.empty() ? "" : "!__ct_kept or ", s.name, s.goal), s.at);
    }
  }
  if (std::ranges::any_of(toks_, [](const Tok& t) { return t.t.points.empty(); })) {
    std::erase_if(edits_, [&](const Edit& e) { return dead(raw(e.stmt)); });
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

// The file that declares `path` (`X`, or `alias.X`), and its name there.
std::pair<const File_info*, std::string> Contract_goals::declared_in(const std::string& path) const {
  const auto& own = file_info(p_.src_filename, p_.prp_file);
  const auto dot = path.find('.');
  const auto spec = own.imports.find(path.substr(0, dot));
  if (spec == own.imports.end()) {
    return {&own, path};
  }
  const auto [file, target] = livehd::formal_blocks::resolve_import(p_.src_filename, dot == std::string::npos ? spec->second : spec->second + path.substr(dot));
  if (file.empty()) {
    return {nullptr, {}};
  }
  return {&file_info(file, {}), target};
}

// The fields of a declared type, written out or behind a name.
std::vector<std::string> Contract_goals::fields_of(const std::string& type) const {
  if (auto fields = tuple_fields(type); !fields.empty()) {
    return fields;
  }
  const auto [info, name] = declared_in(type.substr(0, type.find('<')));
  const auto it = info == nullptr ? std::map<std::string, std::vector<std::string>>::const_iterator{} : info->tuples.find(name);
  return info == nullptr || it == info->tuples.end() ? std::vector<std::string>{} : it->second;
}

// The lambda a call names, when its source is at hand.
const Callee* Contract_goals::callee_of(const Ast* call) const {
  if (const auto it = walled_.find(call); it != walled_.end()) {
    return it->second;
  }
  const Ast* f = call == nullptr || call->kind != Kind::function_call_expression ? nullptr : kid(call, Field::f_function);
  const auto path = f == nullptr ? std::nullopt : dotted(f);
  if (!path) {
    return nullptr;
  }
  const auto [info, name] = declared_in(*path);
  if (info == nullptr) {
    return nullptr;
  }
  const auto it = info->lambdas.find(name);
  return it == info->lambdas.end() ? nullptr : &it->second;
}

// `rf.regs`: the model `regs` of the instance `rf`, where the caller reads it.
std::optional<std::string> Contract_goals::child_model(const std::string& path, const Ast* scope) const {
  const auto dot = path.find('.');
  const auto* d = dot == std::string::npos ? nullptr : lookup(path.substr(0, dot), scope);
  const auto* callee = d == nullptr || d->stmt == nullptr ? nullptr : callee_of(kid(d->stmt, Field::f_rvalue));
  if (callee == nullptr || callee->kind != "mod") {
    return std::nullopt;
  }
  const auto name = path.substr(dot + 1, path.find('.', dot + 1) - dot - 1);
  if (!callee->models.contains(name)) {
    return std::nullopt;
  }
  return std::format("{}{}.__ctm_{}", callee->visible.size() == 1 ? "__ct_inst_" : "", path.substr(0, dot), path.substr(dot + 1));
}

// `div.op.req.[fire]`, `div.op.len()`, `t in div.op`: a token in the signature of
// the instance `div`.
std::optional<std::string> Contract_goals::child_token(const std::string& path, std::string_view what, const Ast* scope) const {
  const auto dot = path.find('.');
  const auto* d = dot == std::string::npos ? nullptr : lookup(path.substr(0, dot), scope);
  const auto* callee = d == nullptr || d->stmt == nullptr ? nullptr : callee_of(kid(d->stmt, Field::f_rvalue));
  if (callee == nullptr || callee->kind != "mod") {
    return std::nullopt;
  }
  const auto next = path.find('.', dot + 1);
  const auto it = callee->tokens.find(path.substr(dot + 1, next == std::string::npos ? next : next - dot - 1));
  if (it == callee->tokens.end()) {
    return std::nullopt;
  }
  const auto& points = it->second;
  const bool event = what == "fire" || what == "valid";
  size_t at = next == std::string::npos ? (points.size() == 2 && !event ? 1 : points.size()) : 0;
  while (next != std::string::npos && at < points.size() && points[at].first != path.substr(next + 1)) {
    ++at;
  }
  if (at >= points.size() || (!event && (at == 0 || points[at].second == "stage"))) {
    throw Open{std::format("`{}` has no {}", path, event ? "such point" : "model")};
  }
  if (what == "set" && points[at].second != "tag") {
    throw Open{std::format("`{}` is a sequence, not a map", path)};
  }
  return std::format("{}{}.__ctm_{}_{}_{}", callee->visible.size() == 1 ? "__ct_inst_" : "", path.substr(0, dot), it->first, points[at].first, what);
}

// What a caller can read of the tokens in this signature.
std::vector<std::pair<std::string, std::string>> Contract_goals::token_ports() {
  std::vector<std::pair<std::string, std::string>> out;
  for (auto& t : toks_) {
    if (!t.signature || t.scope != code_) {
      continue;
    }
    for (size_t i = 0; i < t.t.points.size(); ++i) {
      const auto& q = t.t.points[i];
      const auto n = pre(t, i);
      const auto port = std::format("{}_{}", t.t.name, q.name);
      const auto give = [&](std::string_view what, const std::string& type, const std::string& value) {
        out.emplace_back(std::format("{}_{}:{}", port, what, type), value);
      };
      give("fire", "Bool", n + "_takes");
      give("valid", "Bool", n + "_here");
      if (i == 0 || q.pair == "stage") {
        continue;
      }
      if (q.pair != "tag") {
        give("len", t.counts(i) ? "U32" : "U16", n + "_len");
        continue;
      }
      give("len", "U16", n + "_set#+[..]");
      const auto path = q.fields.contains("tag") ? dotted(q.fields.at("tag")) : std::nullopt;
      const auto type = path ? type_of(*path, t.scope) : std::string{};
      if (type.size() > 1 && type[0] == 'U' && type.find_first_not_of("0123456789", 1) == std::string::npos) {
        give("set", std::format("Unsigned(bits=1 << {})", type.substr(1)), n + "_set");
      } else if (type.starts_with("Unsigned(bits=") && type.ends_with(")")) {
        give("set", std::format("Unsigned(bits=1 << ({}))", type.substr(14, type.size() - 15)), n + "_set");
      }
    }
  }
  return out;
}

// `Queue<T>(..)` of a closed unit goes to `Queue__ct_wall<T>(..)`.
void Contract_goals::call_wall(Ast* call) {
  const Ast* f = kid(call, Field::f_function);
  const auto path = *dotted(f);
  const auto name = path + std::string(k_wall);  // an import of the unit itself has one of its wall next to it
  const Ast* s = p_.parse_synth(std::format("const __ct_x = {}()", name), call, /*as_statement=*/true);
  auto* to = const_cast<Ast*>(kid(kid(s, Field::f_rvalue), Field::f_function));
  const auto swap = [&](const auto& self, Ast* n) -> bool {
    for (auto*& k : n->kids) {
      if (k == f || (k->start_byte == f->start_byte && k->end_byte == f->end_byte && k->kind == f->kind)) {
        to->field = k->field;
        k = to;
        return true;
      }
      if (self(self, k)) {
        return true;
      }
    }
    return false;
  };
  swap(swap, call);
}

// A child with models has more outputs than its author wrote: a call whose value
// was its one output names that output now.
void Contract_goals::read_children() {
  const auto field_of = [&](Ast* call, const std::string& field) {
    Ast* s = p_.parse_synth(std::format("const __ct_x = __ct_y.{}", field), call, /*as_statement=*/true);
    auto* sel = const_cast<Ast*>(kid(s, Field::f_rvalue));
    call->field = sel->kids.front()->field;
    sel->kids.front() = call;
    return sel;
  };
  const auto visit = [&](const auto& self, Ast* n) -> void {
    for (size_t i = 0; i < n->kids.size(); ++i) {
      Ast* k = n->kids[i];
      if (k->kind == Kind::lambda) {
        continue;
      }
      self(self, k);
      const auto* callee = callee_of(k);
      if (callee != nullptr && callee->closed && !wall_) {
        call_wall(k);
        walled_[k] = callee;
      }
      if (callee == nullptr || !callee->grows() || callee->visible.size() != 1) {
        continue;
      }
      const auto as = k->field;
      const Ast* lv = kid(n, Field::f_decl) != nullptr && as == Field::f_rvalue ? kid(n, Field::f_lvalue) : nullptr;
      while (lv != nullptr && lv->kind != Kind::identifier && lv->kind != Kind::lvalue_list && !lv->kids.empty()) {
        lv = lv->kids.front();
      }
      if (lv != nullptr && lv->kind == Kind::identifier && word(lv) == "__ct_unit") {
        continue;  // a wall reads its unit by output name
      }
      if (lv != nullptr && lv->kind == Kind::identifier) {
        const auto name = "__ct_inst_" + word(lv);
        only_[word(lv)] = callee->visible.front();
        Ast* s = p_.parse_synth(std::format("const {} = 0", name), k, /*as_statement=*/true);
        auto* zero = const_cast<Ast*>(kid(s, Field::f_rvalue));
        std::replace(s->kids.begin(), s->kids.end(), zero, k);
        instances_.emplace_back(n, s);
        Ast* read = p_.parse_synth(std::format("const __ct_x = {}.{}", name, callee->visible.front()), k, /*as_statement=*/true);
        n->kids[i] = const_cast<Ast*>(kid(read, Field::f_rvalue));
      } else {
        n->kids[i] = field_of(k, callee->visible.front());
      }
      n->kids[i]->field = as;
    }
    for (const auto& [stmt, inst] : instances_) {
      if (const auto it = std::find(n->kids.begin(), n->kids.end(), stmt); it != n->kids.end()) {
        n->kids.insert(it, inst);
      }
    }
  };
  if (code_ == nullptr) {
    return;
  }
  visit(visit, code_);
  // `m.o` with `o` the one output of `m`: the name holds that output now.
  const auto rename = [&](const auto& self, Ast* n) -> void {
    for (auto*& k : n->kids) {
      self(self, k);
      if (k->kind != Kind::dot_expression || k->kids.size() < 2 || k->kids[0]->kind != Kind::identifier || k->kids[1]->kind != Kind::identifier) {
        continue;
      }
      const auto it = only_.find(word(k->kids[0]));
      if (it == only_.end() || word(k->kids[1]) != it->second) {
        continue;
      }
      if (k->kids.size() == 2) {
        k->kids[0]->field = k->field;
        k = k->kids[0];
      } else {
        k->kids.erase(k->kids.begin() + 1);
      }
    }
  };
  if (!only_.empty()) {
    rename(rename, code_);
    for (const auto& e : edits_) {
      rename(rename, e.stmt);
    }
  }
}

// ── homes ───────────────────────────────────────────────────────────────────

// Whether an expression decides instead of carrying data. A decision compares
// stages on purpose, so it has no home.
bool Contract_goals::decides(const Ast* n, const Ast* scope) const {
  if (n->kind == Kind::expression_item || n->kind == Kind::unary_expression) {
    for (const Ast* k : n->kids) {
      const auto t = raw(k);
      for (const auto* op : {"==", "!=", "<", "<=", ">", ">=", "and", "or", "implies", "in", "!", "not", "has", "does"}) {
        if (t == op) {
          return true;
        }
      }
    }
    return false;
  }
  if (const auto path = dotted(n)) {
    return type_of(*path, scope) == "Bool";
  }
  return n->kind == Kind::attribute_read;
}

// The points the data of an expression belongs to, through names without a home
// of their own.
void Contract_goals::data_homes(const Ast* n, const Ast* scope, const Tok& t, std::map<size_t, std::string>& out, std::set<const Decl*>& seen) const {
  if (decides(n, scope)) {
    return;
  }
  if (const auto path = dotted(n)) {
    const auto root = path->substr(0, path->find('.'));
    const auto* d = lookup(root, scope);
    if (d == nullptr || d->comptime) {
      return;
    }
    std::optional<size_t> home;
    try {
      home = home_of(t, *path, scope);
    } catch (const Open&) {
      return;  // of two points: it serves both
    }
    if (home) {
      out.emplace(*home, *path);
      return;
    }
    if (d->is_reg || d->is_input || !seen.insert(d).second) {
      return;
    }
    for (const auto& [value, at] : d->values) {
      std::map<size_t, std::string> through;
      data_homes(value, at, t, through, seen);
      for (const auto& [h, name] : through) {
        out.emplace(h, name);
      }
    }
    return;
  }
  // Only a cast or a `comb` hands on the data of one token: the outputs of an
  // instance serve many.
  if (n->kind == Kind::function_call_expression) {
    const auto* callee = callee_of(n);
    const Ast* f = kid(n, Field::f_function);
    const auto name = f == nullptr ? std::string{} : raw(f);
    const bool cast = name.starts_with("Unsigned") || name.starts_with("Signed")
                      || (name.size() > 1 && (name[0] == 'U' || name[0] == 'S') && name.find_first_not_of("0123456789", 1) == std::string::npos);
    if (callee == nullptr ? !cast : callee->kind != "comb") {
      return;
    }
  }
  for (const Ast* k : n->kids) {
    if (k->field == Field::f_condition || k->field == Field::f_function || k->field == Field::f_type
        || (k->field == Field::f_lvalue && n->kind == Kind::arg_assignment)) {
      continue;
    }
    data_homes(k, scope, t, out, seen);
  }
}

// A value that mixes two homes does not go into a declaration or a port that
// belongs to one point. The register of a `stage` point takes a value of the
// point before it, or its own.
void Contract_goals::check_homes() {
  for (const auto& [name, list] : decls_) {
    for (const auto& d : list) {
      for (const auto& t : toks_) {
        const bool homed = d.home_token == t.t.name;
        std::optional<size_t> home;
        if (homed || (d.is_output && d.scope == nullptr)) {
          try {
            home = home_of(t, name, d.scope);
          } catch (const Open&) {
            continue;
          }
        }
        if (!home || d.has_clause || d.type == "Bool") {
          continue;
        }
        for (const auto& [value, scope] : d.values) {
          std::map<size_t, std::string> from;
          std::set<const Decl*> seen{&d};
          data_homes(value, scope, t, from, seen);
          if (from.empty()) {
            continue;
          }
          const auto& pts = t.t.points;
          const auto point = [&](size_t i) { return std::format("`{}.{}`", t.t.name, pts[i].name); };
          const bool staged = d.is_reg && pts[*home].pair == "stage";
          // A token may pass an `order`, `one` or `tag` hop in one cycle; a
          // `stage` in between means that two tokens are there.
          const auto apart = [&](size_t a, size_t b) {
            return std::any_of(pts.begin() + static_cast<long>(std::min(a, b)) + 1, pts.begin() + static_cast<long>(std::max(a, b)) + 1,
                               [](const Point& q) { return q.pair == "stage"; });
          };
          const auto bad = std::find_if(from.begin(), from.end(), [&](const auto& f) { return apart(f.first, *home) && !(staged && f.first + 1 == *home); });
          std::string what;
          if (bad != from.end()) {
            what = std::format("`{}` belongs to {}, and gets `{}` of {}", name, point(*home), bad->second, point(bad->first));
          } else if (!staged && apart(from.begin()->first, from.rbegin()->first)) {
            what = std::format("`{}` mixes `{}` of {} and `{}` of {}", name, from.begin()->second, point(from.begin()->first), from.rbegin()->second,
                               point(from.rbegin()->first));
          } else {
            continue;
          }
          p_.report_error(TSNode{const_cast<Ast*>(value), p_.prp_buf.get()}, "home-mix", "type", what,
                          staged ? "a stage register takes values of the point before it, or its own; a bypass is stated with `ensures[t](self == …)` "
                                   "on the declaration of the value"
                                 : "carry the value to that point in a register, or state why the mix is right with `ensures[t](self == …)` on the "
                                   "declaration");
        }
      }
    }
  }
}

void Contract_goals::apply() {
  if (lambda_kind_ == "fluid") {
    bind_own_bits();
  }
  std::map<const Ast*, std::vector<Ast*>> front;
  const auto holder = [&](const auto& self, Ast* n, const Ast* stmt) -> Ast* {
    if (std::find(n->kids.begin(), n->kids.end(), stmt) != n->kids.end()) {
      return n;
    }
    for (Ast* k : n->kids) {
      if (Ast* found = self(self, k, stmt)) {
        return found;
      }
    }
    return nullptr;
  };
  for (const auto& e : edits_) {
    auto* scope = const_cast<Ast*>(e.scope);
    if (e.after != nullptr && lambda_kind_ == "fluid") {  // its stage may be a scope of its own now
      Ast* in = holder(holder, code_, e.after);
      scope = in != nullptr ? in : scope;
    }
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
  auto g = std::make_shared<Contract_goals>(*this, lambda);
  g->build();
  if (!g_goals) {
    return nullptr;  // only the structural checks
  }
  g->read_children();
  return g;
}

// The body of a `fluid` lambda is rewritten first (desugar_fluid): its goals
// read the handshake the rewrite makes explicit.
void Prp2lnast::add_fluid_contract_goals() {
  for (const auto& g : std::exchange(fluid_goals_, {})) {
    std::static_pointer_cast<Contract_goals>(g)->apply();
  }
}

void Prp2lnast::add_contract_goals(const std::shared_ptr<void>& goals) {
  if (goals && std::static_pointer_cast<Contract_goals>(goals)->fluid()) {
    fluid_goals_.push_back(goals);
    return;
  }
  if (goals) {
    std::static_pointer_cast<Contract_goals>(goals)->apply();
  }
}

// The same for its tokens: `name:type`, and what the port shows.
void Prp2lnast::expose_tokens(Ast* outs, Ast* code, const std::shared_ptr<void>& goals) {
  for (const auto& [port, value] : std::static_pointer_cast<Contract_goals>(goals)->ports()) {
    const Ast* sig = kid(parse_synth(std::format("mod __ct_x() -> (__ctm_{}@[]) {{}}", port), outs, /*as_statement=*/true), Kind::function_definition_decl);
    outs->kids.push_back(kid(sig, Field::f_output)->kids.front());
    code->kids.push_back(parse_synth(std::format("__ctm_{} = {}", port.substr(0, port.find(':')), value), outs, /*as_statement=*/true));
  }
}

// Goals mode: the caller's claims may read the models of an instance.
void Prp2lnast::expose_models(Ast* outs, Ast* code, const std::vector<std::pair<std::string, std::string>>& models) {
  for (const auto& [name, type] : models) {
    const auto port = std::format("mod __ct_x() -> (__ctm_{}:{}@[]) {{}}", name, type);
    const Ast* sig = kid(parse_synth(port, outs, /*as_statement=*/true), Kind::function_definition_decl);
    outs->kids.push_back(kid(sig, Field::f_output)->kids.front());
    const auto decl = std::find_if(code->kids.begin(), code->kids.end(), [&](const Ast* k) {
      const Ast* lv = kid(k, Field::f_decl) != nullptr ? kid(k, Field::f_lvalue) : nullptr;
      const Ast* id = lv != nullptr && lv->kind == Kind::typed_identifier ? kid(lv, Field::f_identifier) : nullptr;
      return id != nullptr && contract_text(id) == name;
    });
    const bool reg = decl != code->kids.end() && contract_text(kid(*decl, Field::f_decl)).contains("reg");
    Ast* store = parse_synth(std::format("__ctm_{0} = {0}", name), outs, /*as_statement=*/true);
    code->kids.insert(reg ? decl + 1 : code->kids.end(), store);  // a register: the value the cycle starts with
  }
}
