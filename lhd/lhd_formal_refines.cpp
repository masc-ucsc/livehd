// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "lhd_formal_refines.hpp"

#include <algorithm>
#include <bit>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>

#include "formal_blocks.hpp"
#include "lhd.hpp"
#include "prpparse/ast.hpp"
#include "prpparse/parser.hpp"
#include "prpparse/prp_diag.hpp"
#include "prpparse/source_buffer.hpp"
#include "str_tools.hpp"

namespace lhd {

namespace {

namespace fs = std::filesystem;
using prpparse::Ast;
using prpparse::Field;
using prpparse::Kind;

constexpr int k_default_max = 8;  // tokens a model keeps, as the goals of a token (`::[max=N]`)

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

// An expression of a point, with the names it reads (offsets into `text`).
struct Expr {
  std::string text;
  std::vector<std::pair<size_t, std::string>> names;  // offset, identifier
  bool plain = false;                                 // one name, or a tuple of names
  std::vector<std::string> parts;                     // the names of a plain expression
};

struct Point {
  std::string name;
  std::map<std::string, Expr> fields;
};

struct Token {
  std::string name;
  std::vector<Point> points;
  bool by_tag = false;
  int max = k_default_max;
  bool channel = false;  // a fluid port no token names: its stream, on its own
};
constexpr int k_channel_max = 4;  // tokens a fluid port's own channel keeps

struct Port {
  std::string name;
  std::string type;    // `U4`, `Bool`, `(a:U2, b:U1)`
  std::string timing;  // `@[]`, empty for an input
};

struct Lambda {
  std::string file;
  std::string name;
  std::vector<Port> ins;
  std::vector<Port> outs;
  std::vector<Token> tokens;
  bool fluid = false;  // a `fluid` lambda: every port carries its handshake
  // The file's type declarations before the lambda: name, the type, the
  // statement (the product declares them too, for its ports and queues).
  std::vector<std::tuple<std::string, std::string, std::string>> types;
};

// An expression of one name, or a tuple of names, written by the product.
Expr names_expr(const std::vector<std::string>& names) {
  Expr e;
  e.plain = !names.empty();
  e.parts = names;
  if (names.size() == 1) {
    e.text = names.front();
    e.names.emplace_back(0, names.front());
    return e;
  }
  e.text = "(";
  for (const auto& n : names) {
    if (e.text.size() > 1) {
      e.text += ", ";
    }
    e.names.emplace_back(e.text.size(), n);
    e.text += n;
  }
  e.text += ")";
  return e;
}

// The fields of a tuple type `(a:U8, b:U3)`; empty for any other type.
std::vector<std::pair<std::string, std::string>> tuple_fields(std::string_view type) {
  std::vector<std::pair<std::string, std::string>> out;
  if (type.size() < 2 || type.front() != '(' || type.back() != ')') {
    return out;
  }
  int depth = 0;
  size_t from = 1;
  for (size_t i = 1; i < type.size(); ++i) {
    const char c = type[i];
    if (c == '(' || c == '[' || c == '<') {
      ++depth;
    } else if ((c == ')' || c == ']' || c == '>') && depth > 0) {
      --depth;
    } else if (depth == 0 && (c == ',' || i + 1 == type.size())) {
      auto item = std::string(type.substr(from, i - from));
      from = i + 1;
      item.erase(0, item.find_first_not_of(" \n\t"));
      item.erase(item.find_last_not_of(" \n\t") + 1);
      const auto colon = item.find(':');
      if (colon == std::string::npos) {
        return {};
      }
      out.emplace_back(item.substr(0, colon), item.substr(colon + 1));
    }
  }
  return out;
}

std::string read_file(const std::string& path) {
  std::ifstream in(path);
  if (!in) {
    throw Lhd_error{"missing_file", std::format("formal.refines: cannot read '{}'", path), ""};
  }
  return {std::istreambuf_iterator<char>(in), {}};
}

std::string bytes(std::string_view src, const Ast* n) { return std::string(src.substr(n->start_byte, n->end_byte - n->start_byte)); }

Expr expr_of(std::string_view src, const Ast* n) {
  Expr e;
  e.text = bytes(src, n);
  const auto walk = [&](const auto& self, const Ast* k) -> void {
    if (k->kind == Kind::identifier) {
      e.names.emplace_back(k->start_byte - n->start_byte, bytes(src, k));
      return;
    }
    if (k->kind == Kind::dot_expression && !k->kids.empty()) {  // `a.size` reads `a`
      self(self, k->kids.front());
      return;
    }
    for (const Ast* c : k->kids) {
      self(self, c);
    }
  };
  walk(walk, n);
  if (n->kind == Kind::identifier) {
    e.plain = true;
    e.parts.push_back(e.text);
  } else if (n->kind == Kind::tuple && std::ranges::all_of(n->kids, [](const Ast* k) { return k->kind == Kind::identifier; })) {
    e.plain = !n->kids.empty();
    for (const Ast* k : n->kids) {
      e.parts.push_back(bytes(src, k));
    }
  }
  return e;
}

Lambda read_lambda(const std::string& file, const std::string& name) {
  const auto src = read_file(file);
  Lambda out;
  out.file = file;
  out.name = name;
  try {
    prpparse::Source_buffer buf(file, src);
    prpparse::Parser parser(buf);
    while (const Ast* top = parser.parse_next()) {
      if (top->kind == Kind::type_statement && kid(top, Field::f_generic) == nullptr) {
        const Ast* nm = kid(top, Field::f_name);
        const Ast* al = kid(top, Field::f_alias);
        if (nm != nullptr && al != nullptr) {
          out.types.emplace_back(bytes(src, nm), bytes(src, al), bytes(src, top));
        }
        continue;
      }
      const Ast* id = top->kind == Kind::lambda ? kid(top, Field::f_name) : nullptr;
      if (id == nullptr || str_tools::canonical_escaped_ident(bytes(src, id)) != name) {
        continue;
      }
      const Ast* sig = kid(top, Kind::function_definition_decl);
      const Ast* kind = kid(top, Field::f_func_type);
      if (sig == nullptr || kind == nullptr || (kind->kind != Kind::mod_lambda && kind->kind != Kind::fluid_lambda)) {
        throw Lhd_error{"usage", std::format("formal.refines: '{}' in {} is not a `mod` or a `fluid`", name, file),
                        "refinement compares two versions of a `mod` or of a `fluid`"};
      }
      out.fluid = kind->kind == Kind::fluid_lambda;
      if (kid(sig, Field::f_generic) != nullptr) {
        throw Lhd_error{"usage", std::format("formal.refines: '{}' is generic", name), "check one specialization: give it a wrapper with fixed arguments"};
      }
      for (const auto side : {Field::f_input, Field::f_output}) {
        const Ast* list = kid(sig, side);
        if (list == nullptr) {
          continue;
        }
        for (const Ast* k : list->kids) {
          if (k->field == Field::f_mod) {
            throw Lhd_error{"usage", std::format("formal.refines: '{}' has a `{}` argument", name, bytes(src, k)), "ports are values here"};
          }
          if (k->kind != Kind::typed_identifier) {
            continue;
          }
          Port p{.name = std::string(str_tools::canonical_escaped_ident(bytes(src, kid(k, Field::f_identifier)))), .type = {}, .timing = {}};
          const Ast* cast = kid(k, Field::f_type);
          const Ast* type = cast == nullptr ? nullptr : kid(cast, Field::f_type);
          if (type == nullptr) {
            throw Lhd_error{"usage", std::format("formal.refines: port '{}' of '{}' has no type", p.name, name), "give every port a type"};
          }
          p.type = bytes(src, type);
          const Ast* slot = kid(k, Field::f_timing) != nullptr ? kid(k, Field::f_timing) : kid(cast, Field::f_timing);
          p.timing = slot == nullptr ? std::string{} : "@" + bytes(src, slot);
          (side == Field::f_input ? out.ins : out.outs).push_back(std::move(p));
        }
      }
      for (const Ast* c : sig->kids) {
        if (c->kind != Kind::token_declaration) {
          continue;
        }
        Token t;
        t.name = bytes(src, kid(c, Field::f_name));
        if (const Ast* attrs = kid(c, Field::f_attribute)) {
          for (const Ast* a : attrs->kids) {
            const Ast* lv = kid(a, Field::f_lvalue);
            if (lv != nullptr && bytes(src, lv) == "max") {
              t.max = std::clamp(str_tools::to_i(bytes(src, kid(a, Field::f_rvalue))), 1, 64);
            }
          }
        }
        std::string pair;
        for (const Ast* item : kid(c, Field::f_argument)->kids) {
          if (item->kind != Kind::arg_assignment) {  // `token op(req, resp)`: a fluid port is a point as it stands
            if (item->kind != Kind::identifier) {
              throw Lhd_error{"unsupported", std::format("formal.refines: token '{}' has a point that is not `name=(…)` or a fluid port", t.name), ""};
            }
            Point p{.name = bytes(src, item), .fields = {}};
            p.fields.emplace("port", expr_of(src, item));
            t.points.push_back(std::move(p));
            continue;
          }
          const auto pname = bytes(src, kid(item, Field::f_lvalue));
          const Ast* value = kid(item, Field::f_rvalue);
          if (pname == "pair") {
            pair = bytes(src, value);
            continue;
          }
          if (pname == "kill") {
            continue;  // a killed token is not delivered by either version
          }
          Point p{.name = pname, .fields = {}};
          if (value->kind == Kind::tuple) {
            for (const Ast* f : value->kids) {
              if (f->kind == Kind::assignment && kid(f, Field::f_lvalue) != nullptr && kid(f, Field::f_rvalue) != nullptr) {
                const auto fname = bytes(src, kid(f, Field::f_lvalue));
                p.fields.emplace(fname, expr_of(src, kid(f, Field::f_rvalue)));
                if (fname == "pair" && bytes(src, kid(f, Field::f_rvalue)) == "tag") {
                  t.by_tag = true;
                }
              }
            }
          }
          t.points.push_back(std::move(p));
        }
        t.by_tag |= pair == "tag";
        out.tokens.push_back(std::move(t));
      }
      return out;
    }
  } catch (const prpparse::Parse_error&) {
    throw Lhd_error{"usage", std::format("formal.refines: {} does not parse", file), "compile it alone to see the error"};
  }
  throw Lhd_error{"usage", std::format("formal.refines: no lambda '{}' in {}", name, file), "name the old version's file or lambda"};
}

// `e` with each name `rename` maps replaced; others stay.
std::string rewrite(const Expr& e, const std::map<std::string, std::string>& rename) {
  std::string out;
  size_t pos = 0;
  for (const auto& [at, name] : e.names) {
    const auto it = rename.find(name);
    if (it == rename.end()) {
      continue;
    }
    out += e.text.substr(pos, at - pos) + it->second;
    pos = at + name.size();
  }
  return "(" + out + e.text.substr(pos) + ")";
}

std::string import_path(const fs::path& from_dir, const std::string& file) {
  auto rel = fs::relative(fs::absolute(file).lexically_normal(), fs::absolute(from_dir).lexically_normal()).string();
  return rel.ends_with(".prp") ? rel.substr(0, rel.size() - 4) : rel;
}

// Where the old version is: its file (a copy when its name is the new file's)
// and its lambda.
std::pair<std::string, std::string> old_source(const std::string& new_file, const std::string& top, const std::string& old, const std::string& dir) {
  if (!old.ends_with(".prp")) {
    if (old == top) {
      throw Lhd_error{"usage", "formal.refines names the top itself", "give the old version: another lambda, or a .prp file"};
    }
    return {new_file, old};
  }
  std::error_code ec;
  if (fs::equivalent(old, new_file, ec)) {
    throw Lhd_error{"usage", "formal.refines names the design file itself", "give the file of the old version"};
  }
  // Two files with one name would give two units of one name: the old one is
  // read from a copy with another.
  if (fs::path(old).stem() == fs::path(new_file).stem()) {
    const auto copy = (fs::path(dir) / (fs::path(old).stem().string() + "_old.prp")).string();
    fs::copy_file(old, copy, fs::copy_options::overwrite_existing);
    return {copy, top};
  }
  return {old, top};
}

// How a point is seen from outside the unit.
enum class Side { input, output, internal };

}  // namespace

std::string write_refines_context(const std::string& new_file, const std::string& caller, const std::string& unit, const std::string& old,
                                  const std::string& dir) {
  fs::create_directories(dir);
  const auto [old_file, old_name] = old_source(new_file, unit, old, dir);
  const auto src = read_file(new_file);
  std::string caller_text;
  std::set<std::string> lambdas;
  std::vector<std::pair<std::string, std::string>> imports;  // name, spec
  try {
    prpparse::Source_buffer buf(new_file, src);
    prpparse::Parser parser(buf);
    while (const Ast* top = parser.parse_next()) {
      if (const Ast* id = top->kind == Kind::lambda ? kid(top, Field::f_name) : nullptr; id != nullptr) {
        const std::string name(str_tools::canonical_escaped_ident(bytes(src, id)));
        lambdas.insert(name);
        if (name == caller) {
          caller_text = bytes(src, top);
        }
        continue;
      }
      // `const name = import("spec")`
      const auto text = bytes(src, top);
      const auto eq = text.find('=');
      const auto imp = text.find("import(\"");
      if (eq == std::string::npos || imp == std::string::npos || imp < eq) {
        continue;
      }
      auto lhs = text.substr(0, eq);
      for (const auto* kw : {"pub ", "const ", "let "}) {
        if (const auto at = lhs.find(kw); at != std::string::npos) {
          lhs = lhs.substr(at + std::string_view(kw).size());
        }
      }
      lhs.erase(std::remove_if(lhs.begin(), lhs.end(), [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }), lhs.end());
      const auto from = imp + 8;
      const auto to = text.find('"', from);
      if (!lhs.empty() && to != std::string::npos) {
        imports.emplace_back(lhs, text.substr(from, to - from));
      }
    }
  } catch (const prpparse::Parse_error&) {
    throw Lhd_error{"usage", std::format("formal.refines_context: {} does not parse", new_file), "compile it alone to see the error"};
  }
  if (caller_text.empty()) {
    throw Lhd_error{"usage", std::format("formal.refines_context: no lambda '{}' in {}", caller, new_file),
                    "name a lambda of the design file that calls the unit"};
  }
  const auto mentions = [&](const std::string& name) {
    const auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
    for (size_t i = caller_text.find(name); i != std::string::npos; i = caller_text.find(name, i + 1)) {
      if ((i == 0 || !word(caller_text[i - 1])) && (i + name.size() == caller_text.size() || !word(caller_text[i + name.size()]))) {
        return true;
      }
    }
    return false;
  };
  std::string head;
  bool bound = false;
  for (const auto& [name, spec] : imports) {
    if (!mentions(name)) {
      continue;
    }
    if (name == unit) {
      head += std::format("const {} = import(\"{}.{}\")\n", name, import_path(dir, old_file), old_name);
      bound = true;
      continue;
    }
    const auto [file, lambda] = livehd::formal_blocks::resolve_import(new_file, spec);
    if (file.empty()) {
      throw Lhd_error{"usage", std::format("formal.refines_context: the import `{}` of {} does not resolve", spec, new_file), ""};
    }
    head += std::format("const {} = import(\"{}.{}\")\n", name, import_path(dir, file), lambda);
  }
  for (const auto& name : lambdas) {
    if (name == caller || !mentions(name)) {
      continue;
    }
    if (name == unit) {
      head += std::format("const {} = import(\"{}.{}\")\n", name, import_path(dir, old_file), old_name);
      bound = true;
    } else {
      head += std::format("const {} = import(\"{}.{}\")\n", name, import_path(dir, new_file), name);
    }
  }
  if (!bound) {
    throw Lhd_error{"usage", std::format("formal.refines_context: '{}' does not call '{}'", caller, unit), "name the caller of the unit"};
  }
  const auto path = (fs::path(dir) / std::format("ctx_{}_old.prp", caller)).string();
  std::ofstream f(path);
  f << std::format("// Generated by `lhd formal verify --set formal.refines_context`: `{}` of {} with the old `{}`.\n{}\n{}\n", caller,
                   fs::path(new_file).filename().string(), unit, head, caller_text);
  if (!f) {
    throw Lhd_error{"config", std::format("could not write {}", path), ""};
  }
  return path;
}

Refines_product write_refines_product(const std::string& new_file, const std::string& top, const std::string& old, const std::string& dir, int within) {
  fs::create_directories(dir);
  const auto now = read_lambda(new_file, top);
  const auto [old_file, old_name] = old_source(new_file, top, old, dir);
  const auto was = read_lambda(old_file, old_name);
  const auto ports = [](const std::vector<Port>& ps) {
    std::string out;
    for (const auto& p : ps) {
      out += std::format("{}{}:{}", out.empty() ? "" : ", ", p.name, p.type);
    }
    return out;
  };
  if (now.fluid != was.fluid) {
    throw Lhd_error{"usage", "formal.refines: one version is a `fluid` and the other a `mod`", "compare two versions of one kind of lambda"};
  }
  if (ports(now.ins) != ports(was.ins) || ports(now.outs) != ports(was.outs)) {
    throw Lhd_error{"usage",
                    std::format("formal.refines: the two versions have other ports: ({}) -> ({}) and ({}) -> ({})", ports(was.ins), ports(was.outs),
                                ports(now.ins), ports(now.outs)),
                    "refinement compares two versions of one interface"};
  }
  if (now.tokens.empty() && !now.fluid) {
    throw Lhd_error{"usage", std::format("formal.refines: '{}' declares no token", top),
                    "declare the unit's tokens (`token t(in=(valid=…, retry=…, data=…), out=(…), pair=order)`): the relation is on their streams"};
  }

  // The ports as the relation sees them. Each fluid input P and fluid output Q
  // of a `fluid` unit carries its handshake: the product drives P_valid and P,
  // and Q_retry; it reads P's retry and Q's valid and data from each version.
  // A port that no token names is a channel of its own: P's tokens come in on
  // it, and Q's stream is compared.
  auto tokens = now.tokens;
  std::vector<Port> ins = now.ins;
  std::vector<Port> outs = now.outs;
  std::vector<std::string> fins;
  std::vector<std::string> fouts;
  std::map<std::string, std::vector<std::pair<std::string, std::string>>> fout_fields;  // Q -> its fields, or Q itself
  if (now.fluid) {
    if (now.ins.empty() || now.outs.empty()) {
      throw Lhd_error{"unsupported", std::format("formal.refines: the fluid '{}' has {} input(s) and {} output(s)", top, now.ins.size(), now.outs.size()),
                      "a fluid unit is compared through its fluid inputs and outputs: it needs one of each at least"};
    }
    ins.clear();
    outs.clear();
    std::map<std::string, std::vector<std::string>> qdata;
    for (const auto& p : now.ins) {
      fins.push_back(p.name);
      ins.push_back(Port{.name = p.name + "_valid", .type = "Bool", .timing = {}});
      ins.push_back(Port{.name = p.name, .type = p.type, .timing = {}});
      outs.push_back(Port{.name = p.name + "__retry", .type = "Bool", .timing = "@[]"});
    }
    for (const auto& q : now.outs) {
      fouts.push_back(q.name);
      ins.push_back(Port{.name = q.name + "_retry", .type = "Bool", .timing = {}});
      outs.push_back(Port{.name = q.name + "__valid", .type = "Bool", .timing = "@[]"});
      auto out_type = q.type;
      for (int depth = 0; depth < 8; ++depth) {  // a named type: its tuple
        const auto it = std::ranges::find_if(now.types, [&](const auto& t) { return std::get<0>(t) == out_type; });
        if (it == now.types.end()) {
          break;
        }
        out_type = std::get<1>(*it);
      }
      auto& ff = fout_fields[q.name];
      ff = tuple_fields(out_type);
      if (ff.empty()) {
        ff.emplace_back("", q.type);
      }
      for (const auto& [f, type] : ff) {
        outs.push_back(Port{.name = q.name + "__" + (f.empty() ? std::string{"v"} : f), .type = type, .timing = "@[]"});
        qdata[q.name].push_back(outs.back().name);
      }
    }
    std::set<std::string> named;
    for (auto& t : tokens) {
      for (size_t i = 0; i < t.points.size(); ++i) {
        auto& p = t.points[i];
        const auto port = p.fields.find("port");
        if (port == p.fields.end()) {
          continue;
        }
        const auto x = port->second.text;
        p.fields.erase(port);
        if (std::ranges::find(fins, x) != fins.end()) {
          if (i != 0) {
            throw Lhd_error{"unsupported", std::format("formal.refines: fluid input `{}` is point `{}` of token '{}' but not its first", x, p.name, t.name),
                            "a token comes in at its first point; name a fluid input there"};
          }
          p.fields["valid"] = names_expr({x + "_valid"});
          p.fields["data"] = names_expr({x});
          p.fields["retry"] = names_expr({x + "__retry"});
        } else if (std::ranges::find(fouts, x) != fouts.end()) {
          p.fields["valid"] = names_expr({x + "__valid"});
          p.fields["data"] = names_expr(qdata.at(x));
          p.fields["retry"] = names_expr({x + "_retry"});
        } else {
          throw Lhd_error{"unsupported", std::format("formal.refines: point `{}` of token '{}' names `{}`, which is not a port", p.name, t.name, x), ""};
        }
        named.insert(x);
      }
    }
    for (const auto& x : fins) {
      if (!named.contains(x)) {
        Point p{.name = x, .fields = {}};
        p.fields["valid"] = names_expr({x + "_valid"});
        p.fields["data"] = names_expr({x});
        p.fields["retry"] = names_expr({x + "__retry"});
        tokens.push_back(Token{.name = x, .points = {std::move(p)}, .by_tag = false, .max = k_channel_max, .channel = true});
      }
    }
    for (const auto& x : fouts) {
      if (!named.contains(x)) {
        Point p{.name = x, .fields = {}};
        p.fields["valid"] = names_expr({x + "__valid"});
        p.fields["data"] = names_expr(qdata.at(x));
        p.fields["retry"] = names_expr({x + "_retry"});
        tokens.push_back(Token{.name = x, .points = {std::move(p)}, .by_tag = false, .max = k_channel_max, .channel = true});
      }
    }
  }
  std::set<std::string> in_names;
  std::set<std::string> out_names;
  std::map<std::string, std::string> type_of;
  for (const auto& p : ins) {
    in_names.insert(p.name);
    type_of[p.name] = p.type;
  }
  for (const auto& p : outs) {
    out_names.insert(p.name);
    type_of[p.name] = p.type;
  }
  const auto fail_point = [](const Token& t, const Point& p, const std::string& why, const std::string& hint) {
    throw Lhd_error{"unsupported", std::format("formal.refines: point `{}` of token '{}' {}", p.name, t.name, why), hint};
  };
  const auto reads = [&](const Point& p, const char* f, const std::set<std::string>& side) {
    const auto it = p.fields.find(f);
    return it != p.fields.end() && std::ranges::any_of(it->second.names, [&](const auto& n) { return side.contains(n.second); });
  };
  const auto parts = [](const Point& p, const char* f) {
    const auto it = p.fields.find(f);
    return it == p.fields.end() ? std::vector<std::string>{} : it->second.parts;
  };
  // Each point is where tokens come in (the first point, its valid one input
  // port and its data inputs), a point both versions show (it reads a port:
  // each version's view of it is compared, inputs as that version sees them),
  // or inside the unit (no port at all).
  std::map<std::string, std::vector<Side>> sides;
  std::map<std::string, std::string> stream_port;  // input -> its token
  for (const auto& t : tokens) {
    if (t.points.size() < 2 && !t.channel) {
      throw Lhd_error{"usage", std::format("formal.refines: token '{}' has fewer than two points", t.name), ""};
    }
    auto& sv = sides[t.name];
    for (size_t i = 0; i < t.points.size(); ++i) {
      const auto& p = t.points[i];
      if (p.fields.contains("port")) {
        fail_point(t, p, "is a fluid port of a unit that is not a `fluid`", "write the point as `name=(valid=…, retry=…, data=…)`");
      }
      if (!p.fields.contains("valid")) {
        fail_point(t, p, "has no `valid`", "");
      }
      const auto& v = p.fields.at("valid");
      const bool any_port = std::ranges::any_of(p.fields, [&](const auto& f) { return reads(p, f.first.c_str(), in_names) || reads(p, f.first.c_str(), out_names); });
      Side s = Side::internal;
      if (i == 0 && v.plain && v.parts.size() == 1 && in_names.contains(v.parts.front()) && !reads(p, "data", out_names) && !reads(p, "tag", out_names)) {
        s = Side::input;
        if (p.fields.contains("drop")) {
          fail_point(t, p, "drops a token where it comes in",
                     "the environment offers a token until each version takes it; a token withdrawn at one cycle would be taken by one version "
                     "and not the other");
        }
      } else if (any_port) {
        s = Side::output;
        if (t.by_tag && parts(p, "tag").size() != 1) {
          fail_point(t, p, "leaves by tag and has no `tag` port", "a token that leaves by tag names its tag: `tag=port`");
        }
      }
      if (s != Side::internal) {
        for (const auto* f : {"data", "tag"}) {
          if (const auto it = p.fields.find(f); it != p.fields.end() && !it->second.plain) {
            fail_point(t, p, std::format("has a `{}` that is not a port or a tuple of ports", f), "name the ports the token carries");
          }
          for (const auto& n : parts(p, f)) {
            if (!type_of.contains(n)) {
              fail_point(t, p, std::format("carries `{}`, which is not a port", n), "name the ports the token carries");
            }
          }
        }
      }
      sv.push_back(s);
    }
    if (!t.channel && std::ranges::none_of(sv, [](Side s) { return s == Side::output; })) {
      throw Lhd_error{"unsupported", std::format("formal.refines: token '{}' is never seen outside the unit after it comes in", t.name),
                      "the relation compares what the versions show: one point after the first reads a port"};
    }
    if (sv.front() == Side::input) {
      const auto& first = t.points.front();
      for (const auto& n : std::vector<std::string>{first.fields.at("valid").parts.front()}) {
        stream_port[n] = t.name;
      }
      for (const auto* f : {"data", "tag"}) {
        for (const auto& n : parts(first, f)) {
          if (const auto [it, fresh] = stream_port.emplace(n, t.name); !fresh && it->second != t.name) {
            throw Lhd_error{"unsupported", std::format("formal.refines: input '{}' belongs to tokens '{}' and '{}'", n, it->second, t.name),
                            "each input stream belongs to one token"};
          }
        }
      }
    }
  }

  // The product's ports: a token's arrival and data once, every other input
  // once, and both versions' outputs.
  const auto prod = "refines_" + top;
  std::string sig_in;
  std::string sig_out;
  std::set<std::string> taken;
  const auto add_port = [&](std::string& sig, const std::string& name, const std::string& type) {
    if (!taken.insert(name).second) {
      throw Lhd_error{"unsupported", std::format("formal.refines: two ports of the product would be named '{}'", name), "rename the port"};
    }
    sig += std::format("{}{}:{}", sig.empty() ? "" : ", ", name, type);
  };
  std::map<std::string, std::string> side_old;  // what the old version reads for each port
  std::map<std::string, std::string> side_new;
  for (const auto& p : ins) {
    add_port(sig_in, p.name, p.type);
    const auto s = stream_port.find(p.name);
    if (s == stream_port.end()) {
      side_old[p.name] = p.name;
      side_new[p.name] = p.name;
    } else if (std::ranges::find_if(tokens, [&](const Token& k) { return k.name == s->second; })->points.front().fields.at("valid").parts.front()
               == p.name) {
      side_old[p.name] = std::format("rf_{}_ov", s->second);  // a token arrives
      side_new[p.name] = std::format("rf_{}_nv", s->second);
    } else {
      side_old[p.name] = std::format("rf_old_{}", p.name);  // the data of the arriving token
      side_new[p.name] = std::format("rf_new_{}", p.name);
    }
  }
  // A version's fluid output: the call's binding when it has one output, else
  // that output of the binding.
  const auto fref = [&](const std::string& v, const std::string& q) {
    return fouts.size() == 1 ? std::format("rf_{}_{}", v, q) : std::format("rf_{}.{}", v, q);
  };
  if (now.fluid) {
    // Each version's handshakes and data, by the names of the view.
    for (const auto& [v, side] : {std::pair{std::string{"o"}, &side_old}, std::pair{std::string{"n"}, &side_new}}) {
      for (const auto& p : fins) {
        (*side)[p + "__retry"] = std::format("rf_{}_{}.[retry]", v, p);
      }
      for (const auto& q : fouts) {
        (*side)[q + "__valid"] = fref(v, q) + ".[valid]";
        for (const auto& [f, type] : fout_fields.at(q)) {
          (*side)[q + "__" + (f.empty() ? std::string{"v"} : f)] = f.empty() ? fref(v, q) : fref(v, q) + "." + f;
        }
      }
    }
    for (const auto& q : now.outs) {
      add_port(sig_out, "old_" + q.name, q.type + "@[]");
      add_port(sig_out, "new_" + q.name, q.type + "@[]");
      add_port(sig_out, "old_" + q.name + "_valid", "Bool@[]");
      add_port(sig_out, "new_" + q.name + "_valid", "Bool@[]");
    }
  } else {
    for (const auto& p : outs) {
      add_port(sig_out, "old_" + p.name, p.type + (p.timing.empty() ? "@[]" : p.timing));
      add_port(sig_out, "new_" + p.name, p.type + (p.timing.empty() ? "@[]" : p.timing));
      side_old[p.name] = "rf_o." + p.name;
      side_new[p.name] = "rf_n." + p.name;
    }
  }

  std::string body;
  const auto say = [&](const std::string& line) { body += "  " + line + "\n"; };
  std::vector<std::string> writes;  // register updates, after every read
  std::vector<std::string> goals;
  const auto field = [](const Point& p, const char* f, const std::map<std::string, std::string>& side, const char* none) {
    const auto it = p.fields.find(f);
    return it == p.fields.end() ? std::string(none) : rewrite(it->second, side);
  };
  const auto pick = [](const std::string& index, int n, const std::function<std::string(int)>& entry) {
    if (n == 1) {
      return entry(0);
    }
    std::string arms;
    for (int e = 0; e + 1 < n; ++e) {
      arms += std::format("== {} {{ {} }} ", e, entry(e));
    }
    return std::format("match {} {{ {}else {{ {} }} }}", index, arms, entry(n - 1));
  };
  // Each queue is a ring of `max` entries: `_h` is the oldest, `_l` how many.
  const auto index_bits = [](int max) { return std::max(1, static_cast<int>(std::bit_width(static_cast<unsigned>(max - 1)))); };
  const auto ring = [&](const std::string& q, const std::string& offset, int max, const std::string& name) {
    const int ib = index_bits(max);
    say(std::format("const {0}_s = {1}_h + {2}", name, q, offset));
    say(std::format("const {0} = if {0}_s >= {1} {{ ({0}_s - {1})#[0..<{2}] }} else {{ {0}_s#[0..<{2}] }}", name, max, ib));
  };

  // The input side: the tokens that arrived and that a version did not take
  // yet, oldest first; each version reads the oldest it did not take.
  for (const auto& t : tokens) {
    if (sides[t.name].front() != Side::input) {
      continue;
    }
    const auto n = "rf_" + t.name;
    const int bits = std::bit_width(static_cast<unsigned>(t.max));
    const auto& first = t.points.front();
    const auto arrive = first.fields.at("valid").parts.front();
    auto data = parts(first, "data");
    for (const auto& g : parts(first, "tag")) {
      if (std::ranges::find(data, g) == data.end()) {
        data.push_back(g);
      }
    }
    say(std::format("// token `{}`: what arrived at `{}` and is not taken by both versions, oldest first", t.name, first.name));
    say(std::format("reg {}_i_h:Unsigned(bits={}) = 0", n, index_bits(t.max)));
    say(std::format("reg {}_il:Unsigned(bits={}) = 0", n, bits));
    say(std::format("reg {}_io:Unsigned(bits={}) = 0  // taken by the old version", n, bits));
    say(std::format("reg {}_in:Unsigned(bits={}) = 0  // taken by the new version", n, bits));
    for (int e = 0; e < t.max; ++e) {
      for (const auto& d : data) {
        say(std::format("reg {}_i{}_{}:{} = nil", n, e, d, type_of.at(d)));
      }
    }
    say(std::format("const {0}_ov = {0}_io < {0}_il or {1}", n, arrive));
    say(std::format("const {0}_nv = {0}_in < {0}_il or {1}", n, arrive));
    if (!data.empty()) {
      ring(n + "_i", n + "_io", t.max, n + "_xo");
      ring(n + "_i", n + "_in", t.max, n + "_xn");
    }
    for (const auto& d : data) {
      say(std::format("const rf_old_{1} = if {0}_io < {0}_il {{ {2} }} else {{ {1} }}", n, d,
                      pick(n + "_xo", t.max, [&](int e) { return std::format("{}_i{}_{}", n, e, d); })));
      say(std::format("const rf_new_{1} = if {0}_in < {0}_il {{ {2} }} else {{ {1} }}", n, d,
                      pick(n + "_xn", t.max, [&](int e) { return std::format("{}_i{}_{}", n, e, d); })));
    }
    say("// the environment holds at most `max` tokens a version did not take");
    say(std::format("assume_nocheck(!({0}_il == {1} and {2}), \"refines.{3}.arrive\")", n, t.max, arrive, t.name));

    // The queue moves after every read: an arrival goes in after the newest;
    // the oldest leaves once both versions took it.
    const auto& retry_old = field(first, "retry", side_old, "false");
    const auto& retry_new = field(first, "retry", side_new, "false");
    writes.push_back(std::format("const {0}_ot = {0}_ov and !{1}", n, retry_old));
    writes.push_back(std::format("const {0}_nt = {0}_nv and !{1}", n, retry_new));
    writes.push_back(std::format("const {0}_io1 = {0}_io + (if {0}_ot {{ 1 }} else {{ 0 }})", n));
    writes.push_back(std::format("const {0}_in1 = {0}_in + (if {0}_nt {{ 1 }} else {{ 0 }})", n));
    writes.push_back(std::format("const {0}_ipop = {0}_io1 != 0 and {0}_in1 != 0", n));
    writes.push_back(std::format("const {0}_ipush = {1} and !({0}_ipop and {0}_il == 0)  // both took it as it arrived: never stored", n, arrive));
    if (!data.empty()) {
      writes.push_back(std::format("const {0}_iw_s = {0}_i_h + {0}_il", n));
      writes.push_back(
          std::format("const {0}_iw = if {0}_iw_s >= {1} {{ ({0}_iw_s - {1})#[0..<{2}] }} else {{ {0}_iw_s#[0..<{2}] }}", n, t.max, index_bits(t.max)));
      std::string push;
      for (int e = 0; e < t.max; ++e) {
        std::string slot;
        for (const auto& d : data) {
          slot += std::format("{}{}_i{}_{} = {}", slot.empty() ? " " : "; ", n, e, d, d);
        }
        push += std::format("    if {}_iw == {} {{{} }}\n", n, e, slot);
      }
      writes.push_back(std::format("if {}_ipush {{\n{}  }}", n, push));
    }
    writes.push_back(std::format("const {0}_inext_s = {0}_i_h + 1", n));
    writes.push_back(std::format("const {0}_inext = if {0}_inext_s >= {1} {{ ({0}_inext_s - {1})#[0..<{2}] }} else {{ {0}_inext_s#[0..<{2}] }}", n, t.max,
                                 index_bits(t.max)));
    writes.push_back(std::format("if {0}_ipop and {0}_il != 0 {{ {0}_i_h = {0}_inext }}", n));
    writes.push_back(
        std::format("{0}_il = ({0}_il + (if {0}_ipush {{ 1 }} else {{ 0 }}) - (if {0}_ipop and {0}_il != 0 {{ 1 }} else {{ 0 }}))#[0..<{1}]", n, bits));
    writes.push_back(std::format("{0}_io = if {0}_ipop {{ ({0}_io1 - 1)#[0..<{1}] }} else {{ {0}_io1#[0..<{1}] }}", n, bits));
    writes.push_back(std::format("{0}_in = if {0}_ipop {{ ({0}_in1 - 1)#[0..<{1}] }} else {{ {0}_in1#[0..<{1}] }}", n, bits));
  }

  say("// the two versions");
  if (now.fluid) {
    // A fluid argument is valid when it is given a value; each output of the
    // call is valid when the version delivers there, and the product drives
    // its retry.
    for (const auto& [v, side, lambda] : {std::tuple{std::string{"o"}, &side_old, std::string{"rf_old"}}, std::tuple{std::string{"n"}, &side_new, std::string{"rf_new"}}}) {
      std::string args;
      for (const auto& p : now.ins) {
        say(std::format("fluid mut rf_{}_{}:{} = nil", v, p.name, p.type));
        say(std::format("if {} {{ rf_{}_{} = {} }}", side->at(p.name + "_valid"), v, p.name, side->at(p.name)));
        args += std::format("{}{}=rf_{}_{}", args.empty() ? "" : ", ", p.name, v, p.name);
      }
      say(fouts.size() == 1 ? std::format("fluid rf_{}_{} = {}({})", v, fouts.front(), lambda, args) : std::format("fluid rf_{} = {}({})", v, lambda, args));
      for (const auto& q : fouts) {
        const auto who = v == "o" ? "old" : "new";
        say(std::format("{}.[retry] = {}_retry", fref(v, q), q));
        say(std::format("{}_{} = {}", who, q, fref(v, q)));
        say(std::format("{}_{}_valid = {}.[valid]", who, q, fref(v, q)));
      }
    }
  } else {
    std::string args_old;
    std::string args_new;
    for (const auto& p : ins) {
      args_old += std::format("{}{}={}", args_old.empty() ? "" : ", ", p.name, side_old.at(p.name));
      args_new += std::format("{}{}={}", args_new.empty() ? "" : ", ", p.name, side_new.at(p.name));
    }
    say(std::format("const rf_o = rf_old({})", args_old));
    say(std::format("const rf_n = rf_new({})", args_new));
    for (const auto& p : outs) {
      say(std::format("old_{0} = rf_o.{0}", p.name));
      say(std::format("new_{0} = rf_n.{0}", p.name));
    }
  }

  // The output side: per point a token leaves at, the queue of what one
  // version delivered there and the other did not yet.
  for (const auto& t : tokens) {
    if (t.by_tag) {
      const auto& out = *std::ranges::find_if(t.points, [&](const Point& p) { return sides[t.name][&p - t.points.data()] == Side::output; });
      const auto tag = parts(out, "tag").front();
      say(std::format("// token `{}` leaves by tag: one arbitrary tag, never written, stands for every tag", t.name));
      say(std::format("reg rf_{}_g:{} = nil", t.name, type_of.at(tag)));
    }
    for (size_t pi = 0; pi < t.points.size(); ++pi) {
      if (sides[t.name][pi] != Side::output) {
        continue;
      }
      const auto& p = t.points[pi];
      const auto n = std::format("rf_{}_{}", t.name, p.name);
      const int bits = std::bit_width(static_cast<unsigned>(t.max));
      const int ib = index_bits(t.max);
      const bool drops = p.fields.contains("drop");
      const bool beats = p.fields.contains("beats");
      const auto data = parts(p, "data");
      say(std::format("// token `{}` at `{}`: each version's event is a delivery{}{}", t.name, p.name, drops ? " or a drop" : "",
                      beats ? ", one per beat" : ""));
      for (const auto& [v, side] : {
               std::pair{std::string{"o"}, &side_old},
               std::pair{std::string{"n"}, &side_new}
      }) {
        const auto valid = field(p, "valid", *side, "false");
        const auto retry = field(p, "retry", *side, "false");
        const auto drop = field(p, "drop", *side, "false");
        say(std::format("const {}_{}d = {} and ({} or !{})", n, v, valid, drop, retry));
        if (t.by_tag) {
          say(std::format("const {0}_{1}e = {0}_{1}d and {2} == rf_{3}_g", n, v, rewrite(p.fields.at("tag"), *side), t.name));
        } else {
          say(std::format("const {0}_{1}e = {0}_{1}d", n, v));
        }
        if (drops) {
          say(std::format("const {}_{}_drop = {}", n, v, drop));
        }
        if (beats) {
          // A burst is one token: its beats in order, the last one marked.
          say(std::format("reg {}_{}bc:U16 = 0", n, v));
          say(std::format("const {0}_{1}_last = ({0}_{1}bc + 1) == {2}", n, v, field(p, "beats", *side, "1")));
          writes.push_back(std::format("if {0}_{1}d {{ {0}_{1}bc = if {0}_{1}_last {{ 0 }} else {{ ({0}_{1}bc + 1)#[0..<16] }} }}", n, v));
        }
      }
      // The values an event carries, by version.
      std::vector<std::pair<std::string, std::string>> carried;  // name, type
      for (const auto& d : data) {
        carried.emplace_back(d, type_of.at(d));
      }
      if (drops) {
        carried.emplace_back("_drop", "Bool");
      }
      if (beats) {
        carried.emplace_back("_last", "Bool");
      }
      const auto cur = [&](const std::string& v, const std::string& c) {
        return c.starts_with("_") ? std::format("{}_{}{}", n, v, c) : (v == "o" ? side_old : side_new).at(c);
      };
      const auto slot = [&](int e, const std::string& c) { return std::format("{}_q{}{}", n, e, c.starts_with("_") ? c : "_" + c); };
      say(std::format("reg {}_q_h:Unsigned(bits={}) = 0", n, ib));
      say(std::format("reg {}_ql:Unsigned(bits={}) = 0", n, bits));
      if (t.by_tag) {
        say(std::format("reg {}_qn:Bool = false  // the queue holds the new version's events", n));
      }
      for (int e = 0; e < t.max; ++e) {
        for (const auto& [c, type] : carried) {
          say(std::format("reg {}:{} = nil", slot(e, c), type));
        }
      }
      std::string eq_head_o;
      std::string eq_head_n;
      std::string eq_both;
      for (const auto& [c, type] : carried) {
        const auto head = pick(n + "_q_h", t.max, [&](int e) { return slot(e, c); });
        eq_head_o += std::format(" and {} == {}", cur("o", c), head);
        eq_head_n += std::format(" and {} == {}", cur("n", c), head);
        eq_both += std::format(" and {} == {}", cur("n", c), cur("o", c));
      }
      const auto qn = t.by_tag ? n + "_qn" : std::string{"false"};
      if (t.by_tag) {
        say("// an event of the version that is behind is the oldest one of the other, for the followed tag");
        say(
            std::format("const {0}_same = (!({0}_oe and {0}_ql != 0 and {1}) or (true{2})) and (!({0}_ne and {0}_ql != 0 and !{1}) or (true{3}))"
                        " and (!({0}_oe and {0}_ne and {0}_ql == 0) or (true{4}))",
                        n, qn, eq_head_o, eq_head_n, eq_both));
      } else {
        say("// the new version's event is the one the old version had first, never before it");
        say(std::format("const {0}_same = !{0}_ne or ({0}_ql != 0{1}) or ({0}_ql == 0 and {0}_oe{2})", n, eq_head_n, eq_both));
      }
      const auto goal = std::format("refines.{}{}", t.name, pi + 1 == t.points.size() ? std::string{} : "." + p.name);
      say(std::format("assert({}_same, \"{}\")", n, goal));
      goals.push_back(goal);
      say(std::format("const {0}_pop = ({0}_ne and {0}_ql != 0 and !{1}) or ({0}_oe and {0}_ql != 0 and {1})", n, qn));
      say(std::format("const {0}_push = if {0}_ql == 0 {{ {0}_oe != {0}_ne }} else {{ ({0}_oe and !{1}) or ({0}_ne and {1}) }}", n, qn));
      say(std::format("const {0}_pn = if {0}_ql == 0 {{ {0}_ne }} else {{ {1} }}  // the pushed event is the new version's", n, qn));
      say(std::format("assert(!({0}_ql == {1} and {0}_push and !{0}_pop), \"{2}.lag\")", n, t.max, goal));
      goals.push_back(goal + ".lag");
      if (within >= 0) {
        // Bounded response: an event of the old version is matched within
        // `within` cycles in which the point's retry is low.
        const int kb = static_cast<int>(std::bit_width(static_cast<unsigned>(within + 1))) + 1;
        say(std::format("reg {}_rc:Unsigned(bits={}) = 0  // the cycles the point's retry was low", n, kb));
        say(std::format("const {}_ready = !{}", n, field(p, "retry", side_old, "false")));
        say(std::format("const {0}_rc1 = ({0}_rc + (if {0}_ready {{ 1 }} else {{ 0 }}))#[0..<{1}]", n, kb));
        for (int e = 0; e < t.max; ++e) {
          say(std::format("reg {}:Unsigned(bits={}) = nil", slot(e, "_stamp"), kb));
        }
        const auto stamp = pick(n + "_q_h", t.max, [&](int e) { return slot(e, "_stamp"); });
        if (within == 0) {
          say(std::format("assert(!({0}_push and !{0}_pn), \"{1}.within\")", n, goal));
        } else {
          say(std::format("const {0}_age = ({0}_rc1 - {1})#[0..<{2}]", n, stamp, kb));
          say(std::format("assert(!({0}_ready and {0}_ql != 0 and !{1} and {0}_age >= {2} and !{0}_pop), \"{3}.within\")", n, qn, within, goal));
        }
        goals.push_back(goal + ".within");
        writes.push_back(std::format("{0}_rc = {0}_rc1", n));
      }
      say(std::format("const {0}_qw_s = {0}_q_h + {0}_ql", n));
      say(std::format("const {0}_qw = if {0}_qw_s >= {1} {{ ({0}_qw_s - {1})#[0..<{2}] }} else {{ {0}_qw_s#[0..<{2}] }}", n, t.max, ib));
      say(std::format("const {0}_qnext_s = {0}_q_h + 1", n));
      say(std::format("const {0}_qnext = if {0}_qnext_s >= {1} {{ ({0}_qnext_s - {1})#[0..<{2}] }} else {{ {0}_qnext_s#[0..<{2}] }}", n, t.max, ib));
      std::string push;
      for (int e = 0; e < t.max; ++e) {
        std::string s;
        for (const auto& [c, type] : carried) {
          s += std::format("{}{} = if {}_pn {{ {} }} else {{ {} }}", s.empty() ? " " : "; ", slot(e, c), n, cur("n", c), cur("o", c));
        }
        if (within >= 0) {
          s += std::format("{}{} = {}_rc1", s.empty() ? " " : "; ", slot(e, "_stamp"), n);
        }
        push += std::format("    if {}_qw == {} {{{} }}\n", n, e, s);
      }
      writes.push_back(std::format("if {}_push {{\n{}  }}", n, push));
      writes.push_back(std::format("if {0}_pop {{ {0}_q_h = {0}_qnext }}", n));
      writes.push_back(std::format("{0}_ql = ({0}_ql + (if {0}_push {{ 1 }} else {{ 0 }}) - (if {0}_pop {{ 1 }} else {{ 0 }}))#[0..<{1}]", n, bits));
      if (t.by_tag) {
        writes.push_back(std::format("{0}_qn = {0}_pn", n));
      }
    }
  }
  say("// the queues move, after every read");
  for (const auto& w : writes) {
    say(w);
  }

  // The coupling, in words.
  std::string arrivals;
  std::string shared;
  for (const auto& t : tokens) {
    if (sides[t.name].front() != Side::input) {
      arrivals += std::format("{}`{}` {}", arrivals.empty() ? "" : "; ", t.name, t.channel ? "is compared as its own stream" : "starts inside the unit");
      continue;
    }
    const auto& first = t.points.front();
    arrivals += std::format("{}`{}` arrives when {} is 1, with {}", arrivals.empty() ? "" : "; ", t.name, first.fields.at("valid").parts.front(),
                            parts(first, "data").empty() ? std::string{"no data"} : first.fields.at("data").text);
  }
  for (const auto& p : ins) {
    if (!stream_port.contains(p.name)) {
      shared += (shared.empty() ? "" : ", ") + p.name;
    }
  }
  Refines_product out;
  out.top = prod;
  out.file = (fs::path(dir) / (prod + ".prp")).string();
  out.old_unit = std::format("{}.{}", fs::path(old_file).stem().string(), old_name);
  out.goals = goals;
  out.coupling = std::format("{}; each version takes it when its own retry allows; the same {} for both, cycle by cycle", arrivals,
                             shared.empty() ? std::string{"nothing else"} : shared);
  if (within >= 0) {
    out.coupling += std::format(
        "; each token the old version delivers, the new one delivers within {} cycle(s) in which the point's retry is low (cycles the receiver "
        "holds retry high do not count)",
        within);
  }
  std::string types;  // the new file's type declarations, for the ports and queues
  for (const auto& t : now.types) {
    types += std::get<2>(t) + "\n";
  }
  std::ofstream f(out.file);
  f << std::format(
      "/*\n  Generated by `lhd formal verify --set formal.refines`: does `{0}` of {1} refine\n  `{2}` of {3}? Both versions see the same environment: {4}.\n"
      "  The new version must deliver the tokens the old one delivers, in order (per tag for a token that leaves by tag), never before it.\n*/\n"
      "const rf_old = import(\"{5}.{2}\")\nconst rf_new = import(\"{6}.{0}\")\n{11}\n"
      "pub mod {7}({8}) -> ({9}) {{\n{10}}}\n",
      top, fs::path(new_file).filename().string(), old_name, fs::path(old_file).filename().string(), out.coupling, import_path(dir, old_file),
      import_path(dir, new_file), prod, sig_in, sig_out, body, types);
  if (!f) {
    throw Lhd_error{"config", std::format("could not write {}", out.file), ""};
  }
  return out;
}

}  // namespace lhd
