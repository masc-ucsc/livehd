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
};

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
};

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
      const Ast* id = top->kind == Kind::lambda ? kid(top, Field::f_name) : nullptr;
      if (id == nullptr || str_tools::canonical_escaped_ident(bytes(src, id)) != name) {
        continue;
      }
      const Ast* sig = kid(top, Kind::function_definition_decl);
      const Ast* kind = kid(top, Field::f_func_type);
      if (sig == nullptr || kind == nullptr || kind->kind != Kind::mod_lambda) {
        throw Lhd_error{"usage", std::format("formal.refines: '{}' in {} is not a `mod`", name, file), "refinement compares two versions of a `mod`"};
      }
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
          if (item->kind != Kind::arg_assignment) {
            throw Lhd_error{"unsupported", std::format("formal.refines: token '{}' names a fluid port as a point", t.name),
                            "write the point as `name=(valid=…, retry=…, data=…)`"};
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

}  // namespace

Refines_product write_refines_product(const std::string& new_file, const std::string& top, const std::string& old, const std::string& dir) {
  fs::create_directories(dir);
  const auto now = read_lambda(new_file, top);
  std::string old_file = new_file;
  std::string old_name = old;
  if (old.ends_with(".prp")) {
    old_file = old;
    old_name = top;
    std::error_code ec;
    if (fs::equivalent(old_file, new_file, ec)) {
      throw Lhd_error{"usage", "formal.refines names the design file itself", "give the file of the old version"};
    }
    // Two files with one name would give two units of one name: the old one is
    // read from a copy with another.
    if (fs::path(old_file).stem() == fs::path(new_file).stem()) {
      const auto copy = (fs::path(dir) / (fs::path(old_file).stem().string() + "_old.prp")).string();
      fs::copy_file(old_file, copy, fs::copy_options::overwrite_existing);
      old_file = copy;
    }
  } else if (old_name == top) {
    throw Lhd_error{"usage", "formal.refines names the top itself", "give the old version: another lambda, or a .prp file"};
  }
  const auto was = read_lambda(old_file, old_name);
  const auto ports = [](const std::vector<Port>& ps) {
    std::string out;
    for (const auto& p : ps) {
      out += std::format("{}{}:{}", out.empty() ? "" : ", ", p.name, p.type);
    }
    return out;
  };
  if (ports(now.ins) != ports(was.ins) || ports(now.outs) != ports(was.outs)) {
    throw Lhd_error{"usage",
                    std::format("formal.refines: the two versions have other ports: ({}) -> ({}) and ({}) -> ({})", ports(was.ins), ports(was.outs),
                                ports(now.ins), ports(now.outs)),
                    "refinement compares two versions of one interface"};
  }
  if (now.tokens.empty()) {
    throw Lhd_error{"usage", std::format("formal.refines: '{}' declares no token", top),
                    "declare the unit's tokens (`token t(in=(valid=…, retry=…, data=…), out=(…), pair=order)`): the relation is on their streams"};
  }

  std::set<std::string> in_names;
  std::set<std::string> out_names;
  std::map<std::string, std::string> type_of;
  for (const auto& p : now.ins) {
    in_names.insert(p.name);
    type_of[p.name] = p.type;
  }
  for (const auto& p : now.outs) {
    out_names.insert(p.name);
    type_of[p.name] = p.type;
  }
  const auto only = [&](const Token& t, const Point& p, std::string_view field, const std::set<std::string>& side, std::string_view what) {
    const auto it = p.fields.find(std::string(field));
    if (it == p.fields.end()) {
      return;
    }
    for (const auto& [at, n] : it->second.names) {
      if (!side.contains(n) && (in_names.contains(n) || out_names.contains(n))) {
        throw Lhd_error{"unsupported", std::format("formal.refines: `{}` of point `{}` of token '{}' reads {}, not {}", field, p.name, t.name, n, what),
                        "the first point of a token is where it comes in: valid and data are inputs, retry reads outputs; the last point is where "
                        "it leaves: valid and data are outputs, retry reads inputs"};
      }
    }
  };
  // An input that is a token's `valid` or `data` at its first point belongs to
  // the token's stream; every other input is the same for both versions.
  std::map<std::string, std::string> stream_port;  // input -> its token
  const auto claim = [&](const std::string& port, const std::string& tok) {
    if (!in_names.contains(port)) {
      return;
    }
    if (const auto [it, fresh] = stream_port.emplace(port, tok); !fresh) {
      throw Lhd_error{"unsupported", std::format("formal.refines: input '{}' belongs to tokens '{}' and '{}'", port, it->second, tok),
                      "each input stream belongs to one token"};
    }
  };
  for (const auto& t : now.tokens) {
    if (t.by_tag) {
      throw Lhd_error{"unsupported", std::format("formal.refines: token '{}' leaves by tag, in any order", t.name),
                      "the relation is on streams in order; a `tag` token is not covered"};
    }
    if (t.points.size() < 2) {
      throw Lhd_error{"usage", std::format("formal.refines: token '{}' has fewer than two points", t.name), ""};
    }
    const auto& first = t.points.front();
    const auto& last = t.points.back();
    for (const auto* p : {&first, &last}) {
      for (const auto* f : {"drop", "beats", "tag", "when", "port"}) {
        if (p->fields.contains(f)) {
          throw Lhd_error{"unsupported", std::format("formal.refines: point `{}` of token '{}' has `{}`", p->name, t.name, f),
                          "a point of the relation has valid, retry and data only"};
        }
      }
      if (!p->fields.contains("valid")) {
        throw Lhd_error{"unsupported", std::format("formal.refines: point `{}` of token '{}' has no `valid`", p->name, t.name), ""};
      }
      if (const auto it = p->fields.find("data"); it != p->fields.end() && !it->second.plain) {
        throw Lhd_error{"unsupported", std::format("formal.refines: `data` of point `{}` of token '{}' is not a port or a tuple of ports", p->name, t.name),
                        "name the ports the token carries: `data=x` or `data=(x, y)`"};
      }
    }
    const auto& valid = first.fields.at("valid");
    if (!valid.plain || valid.parts.size() != 1 || !in_names.contains(valid.parts.front())) {
      throw Lhd_error{"unsupported", std::format("formal.refines: `valid` of point `{}` of token '{}' is not an input", first.name, t.name),
                      "the first point of a token is where it comes in: its valid is an input port"};
    }
    only(t, first, "data", in_names, "an input");
    only(t, first, "retry", out_names, "an output");
    only(t, last, "valid", out_names, "an output");
    only(t, last, "data", out_names, "an output");
    only(t, last, "retry", in_names, "an input");
    claim(valid.parts.front(), t.name);
    if (const auto it = first.fields.find("data"); it != first.fields.end()) {
      for (const auto& d : it->second.parts) {
        claim(d, t.name);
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
  for (const auto& p : now.ins) {
    const auto s = stream_port.find(p.name);
    if (s == stream_port.end()) {
      add_port(sig_in, p.name, p.type);
      side_old[p.name] = p.name;
      side_new[p.name] = p.name;
      continue;
    }
    const auto& t = *std::ranges::find_if(now.tokens, [&](const Token& k) { return k.name == s->second; });
    if (t.points.front().fields.at("valid").parts.front() == p.name) {
      add_port(sig_in, p.name, p.type);  // a token arrives
      side_old[p.name] = std::format("rf_{}_ov", t.name);
      side_new[p.name] = std::format("rf_{}_nv", t.name);
    } else {
      add_port(sig_in, p.name, p.type);  // the data of the arriving token
      side_old[p.name] = std::format("rf_old_{}", p.name);
      side_new[p.name] = std::format("rf_new_{}", p.name);
    }
  }
  for (const auto& p : now.outs) {
    add_port(sig_out, "old_" + p.name, p.type + (p.timing.empty() ? "@[]" : p.timing));
    add_port(sig_out, "new_" + p.name, p.type + (p.timing.empty() ? "@[]" : p.timing));
    side_old[p.name] = "rf_o." + p.name;
    side_new[p.name] = "rf_n." + p.name;
  }

  std::string body;
  const auto say = [&](const std::string& line) { body += "  " + line + "\n"; };
  std::vector<std::string> writes;  // register updates, after every read
  std::vector<std::string> goals;
  const auto field = [](const Point& p, const char* f, const std::map<std::string, std::string>& side, const char* none) {
    const auto it = p.fields.find(f);
    return it == p.fields.end() ? std::string(none) : rewrite(it->second, side);
  };
  const auto parts = [](const Point& p, const char* f) {
    const auto it = p.fields.find(f);
    return it == p.fields.end() ? std::vector<std::string>{} : it->second.parts;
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
  // Each queue is a ring of `max` entries: `h` is the oldest, `l` how many.
  // `ring(q, offset)` names the entry `offset` places after the oldest.
  const auto index_bits = [](int max) { return std::max(1, static_cast<int>(std::bit_width(static_cast<unsigned>(max - 1)))); };
  const auto ring = [&](const std::string& q, const std::string& offset, int max, const std::string& name) {
    const int ib = index_bits(max);
    say(std::format("const {0}_s = {1}_h + {2}", name, q, offset));
    say(std::format("const {0} = if {0}_s >= {1} {{ ({0}_s - {1})#[0..<{2}] }} else {{ {0}_s#[0..<{2}] }}", name, max, ib));
  };
  // The input side: the tokens that arrived and that a version did not take
  // yet, oldest first; each version reads the oldest it did not take.
  for (const auto& t : now.tokens) {
    const auto n = "rf_" + t.name;
    const int bits = std::bit_width(static_cast<unsigned>(t.max));
    const auto& first = t.points.front();
    const auto arrive = first.fields.at("valid").parts.front();
    const auto data = parts(first, "data");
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
  }
  std::string args_old;
  std::string args_new;
  for (const auto& p : now.ins) {
    args_old += std::format("{}{}={}", args_old.empty() ? "" : ", ", p.name, side_old.at(p.name));
    args_new += std::format("{}{}={}", args_new.empty() ? "" : ", ", p.name, side_new.at(p.name));
  }
  say("// the two versions");
  say(std::format("const rf_o = rf_old({})", args_old));
  say(std::format("const rf_n = rf_new({})", args_new));
  for (const auto& p : now.outs) {
    say(std::format("old_{0} = rf_o.{0}", p.name));
    say(std::format("new_{0} = rf_n.{0}", p.name));
  }
  for (const auto& t : now.tokens) {
    const auto n = "rf_" + t.name;
    const int bits = std::bit_width(static_cast<unsigned>(t.max));
    const int ib = index_bits(t.max);
    const auto& first = t.points.front();
    const auto& last = t.points.back();
    const auto arrive = first.fields.at("valid").parts.front();
    const auto in_data = parts(first, "data");
    const auto out_data = parts(last, "data");
    say(std::format("// token `{}`: each version takes at `{}` and delivers at `{}`", t.name, first.name, last.name));
    say(std::format("const {0}_ot = {0}_ov and !{1}", n, field(first, "retry", side_old, "false")));
    say(std::format("const {0}_nt = {0}_nv and !{1}", n, field(first, "retry", side_new, "false")));
    say(std::format("const {}_od = {} and !{}", n, field(last, "valid", side_old, "false"), field(last, "retry", side_old, "false")));
    say(std::format("const {}_nd = {} and !{}", n, field(last, "valid", side_new, "false"), field(last, "retry", side_new, "false")));
    say(std::format("// what the old version delivered at `{}` and the new one did not yet, oldest first", last.name));
    say(std::format("reg {}_o_h:Unsigned(bits={}) = 0", n, ib));
    say(std::format("reg {}_ol:Unsigned(bits={}) = 0", n, bits));
    for (int e = 0; e < t.max; ++e) {
      for (const auto& d : out_data) {
        say(std::format("reg {}_o{}_{}:{} = nil", n, e, d, type_of.at(d)));
      }
    }
    std::string head;
    std::string now_both;
    for (const auto& d : out_data) {
      head += std::format(" and rf_n.{1} == {2}", n, d, pick(n + "_o_h", t.max, [&](int e) { return std::format("{}_o{}_{}", n, e, d); }));
      now_both += std::format(" and rf_n.{0} == rf_o.{0}", d);
    }
    say("// the new version delivers the token the old one delivered first, never before it");
    say(std::format("const {0}_same = !{0}_nd or ({0}_ol != 0{1}) or ({0}_ol == 0 and {0}_od{2})", n, head, now_both));
    say(std::format("assert({}_same, \"refines.{}\")", n, t.name));
    say(std::format("assert(!({0}_ol == {1} and {0}_od and !{0}_nd), \"refines.{2}.lag\")", n, t.max, t.name));
    goals.push_back(std::format("refines.{}", t.name));
    goals.push_back(std::format("refines.{}.lag", t.name));

    // The input queue: an arrival goes in after the newest; the oldest leaves
    // once both versions took it.
    say(std::format("const {0}_io1 = {0}_io + (if {0}_ot {{ 1 }} else {{ 0 }})", n));
    say(std::format("const {0}_in1 = {0}_in + (if {0}_nt {{ 1 }} else {{ 0 }})", n));
    say(std::format("const {0}_ipop = {0}_io1 != 0 and {0}_in1 != 0", n));
    say(std::format("const {0}_ipush = {1} and !({0}_ipop and {0}_il == 0)  // both took it as it arrived: never stored", n, arrive));
    if (!in_data.empty()) {
      ring(n + "_i", n + "_il", t.max, n + "_iw");
      std::string push;
      for (int e = 0; e < t.max; ++e) {
        std::string slot;
        for (const auto& d : in_data) {
          slot += std::format(" {0}_i{1}_{2} = {2}", n, e, d);
        }
        push += std::format("    if {}_iw == {} {{{} }}\n", n, e, slot);
      }
      writes.push_back(std::format("if {}_ipush {{\n{}  }}", n, push));
    }
    ring(n + "_i", "1", t.max, n + "_inext");
    writes.push_back(std::format("if {0}_ipop and {0}_il != 0 {{ {0}_i_h = {0}_inext }}", n));
    writes.push_back(
        std::format("{0}_il = ({0}_il + (if {0}_ipush {{ 1 }} else {{ 0 }}) - (if {0}_ipop and {0}_il != 0 {{ 1 }} else {{ 0 }}))#[0..<{1}]", n, bits));
    writes.push_back(std::format("{0}_io = if {0}_ipop {{ ({0}_io1 - 1)#[0..<{1}] }} else {{ {0}_io1#[0..<{1}] }}", n, bits));
    writes.push_back(std::format("{0}_in = if {0}_ipop {{ ({0}_in1 - 1)#[0..<{1}] }} else {{ {0}_in1#[0..<{1}] }}", n, bits));
    // The output queue: what the old version delivers goes in, what the new one
    // delivers comes out.
    say(std::format("const {0}_opop = {0}_nd and {0}_ol != 0", n));
    say(std::format("const {0}_opush = {0}_od and !({0}_nd and {0}_ol == 0)", n));
    if (!out_data.empty()) {
      ring(n + "_o", n + "_ol", t.max, n + "_ow");
      std::string push;
      for (int e = 0; e < t.max; ++e) {
        std::string slot;
        for (const auto& d : out_data) {
          slot += std::format(" {0}_o{1}_{2} = rf_o.{2}", n, e, d);
        }
        push += std::format("    if {}_ow == {} {{{} }}\n", n, e, slot);
      }
      writes.push_back(std::format("if {}_opush {{\n{}  }}", n, push));
    }
    ring(n + "_o", "1", t.max, n + "_onext");
    writes.push_back(std::format("if {0}_opop {{ {0}_o_h = {0}_onext }}", n));
    writes.push_back(std::format("{0}_ol = ({0}_ol + (if {0}_opush {{ 1 }} else {{ 0 }}) - (if {0}_opop {{ 1 }} else {{ 0 }}))#[0..<{1}]", n, bits));
  }
  say("// the queues move, after every read");
  for (const auto& w : writes) {
    say(w);
  }

  // The coupling, in words.
  std::string arrivals;
  std::string shared;
  for (const auto& t : now.tokens) {
    arrivals += std::format("{}`{}` arrives when {} is 1, with {}", arrivals.empty() ? "" : "; ", t.name, t.points.front().fields.at("valid").parts.front(),
                            parts(t.points.front(), "data").empty() ? std::string{"no data"} : t.points.front().fields.at("data").text);
  }
  for (const auto& p : now.ins) {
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
  std::ofstream f(out.file);
  f << std::format(
      "/*\n  Generated by `lhd formal verify --set formal.refines`: does `{0}` of {1} refine\n  `{2}` of {3}? Both versions see the same environment: {4}.\n"
      "  The new version must deliver the tokens the old one delivers, in order, never before it.\n*/\n"
      "const rf_old = import(\"{5}.{2}\")\nconst rf_new = import(\"{6}.{0}\")\n\n"
      "pub mod {7}({8}) -> ({9}) {{\n{10}}}\n",
      top, fs::path(new_file).filename().string(), old_name, fs::path(old_file).filename().string(), out.coupling, import_path(dir, old_file),
      import_path(dir, new_file), prod, sig_in, sig_out, body);
  if (!f) {
    throw Lhd_error{"config", std::format("could not write {}", out.file), ""};
  }
  return out;
}

}  // namespace lhd
