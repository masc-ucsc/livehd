// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pyrope_migration.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>

#include "diag.hpp"
#include "file_utils.hpp"
#include "lhd.hpp"
#include "prp_ast_facade.hpp"
#include "prp_library.hpp"
#include "prpparse/parser.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

namespace lhd {
namespace {
namespace fs = std::filesystem;
using Json = rapidjson::Writer<rapidjson::StringBuffer>;
void str(Json& w, std::string_view s) { w.String(s.data(), static_cast<rapidjson::SizeType>(s.size())); }

struct Port {
  std::string direction, name, type, fallback;
};
struct Signature {
  std::string unit, name, header;
  std::vector<Port> ports;
  bool generic = false;
};

TSNode field(TSNode n, std::string_view key) { return ts_node_child_by_field_name(n, key.data(), static_cast<uint32_t>(key.size())); }

// Get the spelling of types and defaults from their own syntax nodes. No
// evaluation here: two symbolic widths need to match as expressions.
std::vector<Signature> signatures(const Pyrope_source& source, Json* calls = nullptr) {
  std::vector<Signature> result;
  prpparse::Source_buffer input(source.path, source.bytes);
  prpparse::Parser parser(input);
  const auto text
      = [&](TSNode n) { return ts_node_is_null(n) ? std::string{} : source.bytes.substr(ts_node_start_byte(n), ts_node_end_byte(n) - ts_node_start_byte(n)); };
  const auto visit = [&](auto&& self, TSNode n) -> void {
    if (std::string_view(ts_node_type(n)) != "lambda") {
      for (auto child : ts_node_named_children(n)) {
        self(self, child);
      }
      return;
    }
    const auto name = text(field(n, "name"));
    const auto code = field(n, "code");
    if (name.empty() || ts_node_is_null(code)) {
      return;
    }
    const auto start = ts_node_start_byte(field(n, "func_type"));
    auto& sig = result.emplace_back(Signature{source.unit, name, source.bytes.substr(start, ts_node_start_byte(code) - start), {}});
    for (auto def : ts_node_named_children(n)) {
      if (std::string_view(ts_node_type(def)) != "function_definition_decl") {
        continue;
      }
      for (uint32_t i = 0; i < ts_node_child_count(def); ++i) {
        const auto* key = ts_node_field_name_for_child(def, i);
        if (!key) {
          continue;
        }
        const std::string dir(key);
        if (dir == "generic") {
          sig.generic = true;
        }
        if (dir != "input" && dir != "output") {
          continue;
        }
        const auto args = ts_node_child(def, i);
        const auto add = [&](TSNode id) {
          const auto type = field(id, "type");
          auto spelling = ts_node_is_null(type) ? std::string{} : text(field(type, "type"));
          sig.ports.push_back({dir, text(field(id, "identifier")), std::move(spelling), text(field(id, "definition"))});
        };
        if (std::string_view(ts_node_type(args)) == "typed_identifier") {
          add(args);
          continue;
        }
        const auto first = sig.ports.size();
        for (uint32_t j = 0; j < ts_node_child_count(args); ++j) {
          const auto child = ts_node_child(args, j);
          const auto* attr = ts_node_field_name_for_child(args, j);
          if (std::string_view(ts_node_type(child)) == "typed_identifier") {
            add(child);
          } else if (attr && std::string_view(attr) == "definition" && sig.ports.size() > first && ts_node_is_named(child)) {
            sig.ports.back().fallback = text(child);
          }
        }
      }
    }
    if (!calls) {
      return;
    }
    // Report the caller's own declared type where an actual is itself a
    // port. Keep expressions verbatim instead of inferring widths here.
    const auto scan = [&](auto&& recurse, TSNode expr) -> void {
      if (std::string_view(ts_node_type(expr)) == "lambda") {
        return;
      }
      if (std::string_view(ts_node_type(expr)) == "function_call_expression") {
        const auto args = field(expr, "argument");
        bool opened = false;
        for (auto arg : ts_node_named_children(args)) {
          if (std::string_view(ts_node_type(arg)) != "arg_assignment") {
            continue;
          }
          const auto port = text(field(arg, "lvalue"));
          if (port.find('_') == std::string::npos) {
            continue;
          }
          if (!opened) {
            calls->StartObject();
            calls->Key("unit");
            str(*calls, source.unit);
            calls->Key("caller");
            str(*calls, sig.name);
            calls->Key("callee");
            str(*calls, source.bytes.substr(ts_node_start_byte(expr), ts_node_start_byte(args) - ts_node_start_byte(expr)));
            calls->Key("line");
            calls->Uint(ts_node_start_point(expr).row + 1);
            calls->Key("arguments");
            calls->StartArray();
            opened = true;
          }
          const auto actual = text(field(arg, "rvalue"));
          calls->StartObject();
          calls->Key("port");
          str(*calls, port);
          calls->Key("value");
          str(*calls, actual);
          const auto found = std::find_if(sig.ports.begin(), sig.ports.end(), [&](const auto& p) { return p.name == actual; });
          if (found != sig.ports.end()) {
            calls->Key("type");
            str(*calls, found->type);
            calls->Key("direction");
            str(*calls, found->direction);
            calls->Key("default");
            str(*calls, found->fallback);
          }
          calls->EndObject();
        }
        if (opened) {
          calls->EndArray();
          calls->EndObject();
        }
      }
      for (const auto child : ts_node_named_children(expr)) {
        recurse(recurse, child);
      }
    };
    scan(scan, code);
  };
  while (auto* ast = parser.parse_next()) {
    visit(visit, TSNode{ast, &input});
  }
  return result;
}

void inspect(Json& w, const std::vector<std::string>& seeds) {
  auto closure = discover_pyrope(seeds);
  // The library inside the binary is not a source of the design.
  std::erase_if(closure.sources, [](const auto& src) { return livehd::prp_library::is_library_path(src.path); });
  w.Key("sources");
  w.StartArray();
  std::vector<Signature> modules;
  for (const auto& src : closure.sources) {
    w.StartObject();
    w.Key("unit");
    str(w, src.unit);
    w.Key("path");
    str(w, src.path);
    w.EndObject();
  }
  w.EndArray();
  w.Key("calls");
  w.StartArray();
  for (const auto& src : closure.sources) {
    for (auto& sig : signatures(src, &w)) {
      modules.push_back(std::move(sig));
    }
  }
  w.EndArray();
  std::map<std::string, std::set<std::string>> callers;
  w.Key("imports");
  w.StartArray();
  for (const auto& e : closure.edges) {
    w.StartObject();
    w.Key("from");
    str(w, e.importer);
    w.Key("import");
    str(w, e.spelling);
    w.Key("to");
    if (e.target.empty()) {
      w.Null();
    } else {
      str(w, e.target);
      callers[e.target].insert(e.importer);
    }
    w.EndObject();
  }
  w.EndArray();
  // Compare all underscore boundaries, rather than guessing one universal
  // bundle for every port on a module. Keep the importing units as evidence.
  using Fields = std::map<std::string, const Port*>;
  std::map<std::string, std::map<size_t, Fields>> groups;
  for (size_t i = 0; i < modules.size(); ++i) {
    for (const auto& port : modules[i].ports) {
      for (auto k = port.name.find('_'); k != std::string::npos; k = port.name.find('_', k + 1)) {
        if (k && k + 1 < port.name.size()) {
          groups[port.name.substr(0, k)][i][port.name.substr(k + 1)] = &port;
        }
      }
    }
  }
  w.Key("records");
  w.StartArray();
  for (const auto& [prefix, instances] : groups) {
    std::set<std::string> fields;
    size_t largest = 0;
    for (const auto& [index, ports] : instances) {
      largest = std::max(largest, ports.size());
      for (const auto& [f, p] : ports) {
        fields.insert(f);
      }
    }
    if (largest < 2 || (prefix == "io" && fields.size() > 2)) {
      continue;
    }
    w.StartObject();
    w.Key("prefix");
    str(w, prefix);
    w.Key("interfaces");
    w.StartArray();
    for (const auto& [index, ports] : instances) {
      const auto& m = modules[index];
      w.StartObject();
      w.Key("unit");
      str(w, m.unit);
      w.Key("name");
      str(w, m.name);
      w.Key("imported_by");
      w.StartArray();
      for (const auto& caller : callers[m.unit]) {
        str(w, caller);
      }
      w.EndArray();
      w.EndObject();
    }
    w.EndArray();
    bool compatible = true;
    w.Key("fields");
    w.StartArray();
    for (const auto& f : fields) {
      std::set<std::string> types, directions, defaults;
      bool optional = false;
      w.StartObject();
      w.Key("name");
      str(w, f);
      w.Key("variants");
      w.StartArray();
      for (const auto& [index, ports] : instances) {
        if (!ports.contains(f)) {
          w.Null();
          optional = true;
          continue;
        }
        const auto& p = *ports.at(f);
        types.insert(p.type);
        directions.insert(p.direction);
        defaults.insert(p.fallback);
        w.StartObject();
        w.Key("type");
        str(w, p.type);
        w.Key("direction");
        str(w, p.direction);
        w.Key("default");
        if (p.fallback.empty()) {
          w.Null();
        } else {
          str(w, p.fallback);
        }
        w.EndObject();
      }
      w.EndArray();
      w.Key("optional");
      w.Bool(optional);
      w.Key("type_conflict");
      w.Bool(types.size() > 1);
      w.Key("direction_conflict");
      w.Bool(directions.size() > 1);
      w.Key("default_conflict");
      w.Bool(defaults.size() > 1);
      w.EndObject();
      compatible &= !optional && types.size() == 1 && !types.contains("") && directions.size() == 1 && defaults.size() == 1;
    }
    w.EndArray();
    w.Key("suggest_shared_record");
    w.Bool(compatible && instances.size() > 1);
    w.EndObject();
  }
  w.EndArray();
}

std::string read(const std::string& path) {
  auto bytes = livehd::file_utils::read_file(path);
  if (!bytes) {
    throw std::runtime_error("cannot read " + path);
  }
  return std::move(*bytes);
}

bool identifier(std::string_view name) {
  return !name.empty() && !std::isdigit(static_cast<unsigned char>(name.front()))
         && std::all_of(name.begin(), name.end(), [](unsigned char c) { return c == '_' || std::isalnum(c); });
}

using Bindings = std::map<std::string, std::string>;
Bindings bindings(const rapidjson::Value& map, const char* name) {
  Bindings result;
  if (!map.HasMember(name)) {
    return result;
  }
  if (!map[name].IsObject()) {
    throw std::runtime_error(std::string(name) + " must be an object");
  }
  for (const auto& m : map[name].GetObject()) {
    const auto& value = m.value;
    std::string v;
    if (value.IsString()) {
      v = value.GetString();
    } else if (value.IsInt64()) {
      v = std::to_string(value.GetInt64());
    } else if (value.IsBool()) {
      v = value.GetBool() ? "true" : "false";
    } else {
      throw std::runtime_error("expected string, integer or boolean binding");
    }
    if (!identifier(m.name.GetString()) || !result.emplace(m.name.GetString(), v).second) {
      throw std::runtime_error(std::string("invalid or duplicate binding ") + m.name.GetString());
    }
  }
  return result;
}

std::string join(const std::vector<std::string>& args) {
  std::string s;
  for (const auto& arg : args) {
    if (!s.empty()) {
      s += ", ";
    }
    s += arg;
  }
  return s;
}

// Emit ordinary source so the existing LEC pipeline sees both complete
// interfaces, checks the adapter's types and keeps its normal proof semantics.
void adapt(Json& w, const Options& opts) {
  if (opts.files.size() != 4 || opts.fmt_output.empty()) {
    throw std::runtime_error("usage: lhd pyrope adapt REF.prp IMPL.prp MAP.json -o ADAPTER.prp");
  }
  const fs::path out = fs::absolute(opts.fmt_output).lexically_normal();
  for (size_t i = 1; i < 4; ++i) {
    if (fs::weakly_canonical(out) == fs::weakly_canonical(opts.files[i])) {
      throw std::runtime_error("adapter would overwrite an input");
    }
  }
  rapidjson::Document spec;
  spec.Parse(read(opts.files[3]).c_str());
  if (spec.HasParseError() || !spec.IsObject()) {
    throw std::runtime_error("invalid adapter JSON");
  }
  const auto top = [&](const char* key, const std::string& file) {
    if (spec.HasMember(key) && !spec[key].IsString()) {
      throw std::runtime_error("expected a top name");
    }
    std::string name = spec.HasMember(key) ? std::string(spec[key].GetString()) : fs::path(file).stem().string();
    for (auto& sig : signatures({file, file, read(file)})) {
      if (sig.name == name) {
        return sig;
      }
    }
    throw std::runtime_error("no declaration for " + name + " in " + file);
  };
  const auto ref = top("reference", opts.files[1]);
  const auto impl = top("implementation", opts.files[2]);
  if (ref.generic) {
    throw std::runtime_error("the reference interface must be concrete");
  }
  auto ports = bindings(spec, "ports");
  const auto records = bindings(spec, "records");
  std::vector<std::string> generics;
  for (const auto& [key, value] : bindings(spec, "generics")) {
    generics.push_back(key + "=" + value);
  }
  const auto path = fs::relative(fs::absolute(opts.files[2]), out.parent_path()).replace_extension().generic_string();
  std::string src = "const adapted = import(\"" + path + "\")\n\npub " + ref.header + "{\n";
  std::vector<std::string> args, outputs;
  std::set<std::string> used, roots;
  w.Key("reference");
  str(w, ref.name);
  w.Key("implementation");
  str(w, impl.name);
  w.Key("generics");
  str(w, join(generics));
  w.Key("ports");
  w.StartArray();
  for (const auto& p : ref.ports) {
    const auto target = ports.contains(p.name) ? ports.at(p.name) : p.name;
    ports.erase(p.name);
    if (!used.insert(target).second) {
      throw std::runtime_error("duplicate target " + target);
    }
    const auto dot = target.find('.');
    const auto root = target.substr(0, dot);
    for (size_t start = 0;;) {
      const auto end = target.find('.', start);
      if (!identifier(target.substr(start, end - start))) {
        throw std::runtime_error("invalid record path " + target);
      }
      if (end == std::string::npos) {
        break;
      }
      start = end + 1;
    }
    if (!std::any_of(impl.ports.begin(), impl.ports.end(), [&](const Port& q) { return q.name == root && q.direction == p.direction; })) {
      throw std::runtime_error("missing or wrong-direction " + p.direction + " " + root);
    }
    w.StartObject();
    w.Key("reference");
    str(w, p.name);
    w.Key("target");
    str(w, target);
    w.Key("direction");
    str(w, p.direction);
    w.Key("type");
    str(w, p.type);
    w.EndObject();
    if (p.direction == "input") {
      if (dot == std::string::npos) {
        if (!roots.insert(root).second) {
          throw std::runtime_error("overlapping input " + root);
        }
        args.push_back(root + "=" + p.name);
      } else {
        if (!records.contains(root) || used.contains(root)) {
          throw std::runtime_error("missing or overlapping record " + root);
        }
        if (roots.insert(root).second) {
          src += "  mut bind_" + root + ":" + records.at(root) + "\n";
          args.push_back(root + "=bind_" + root);
        }
        src += "  bind_" + target + " = " + p.name + "\n";
      }
    } else {
      outputs.push_back("  " + p.name + " = result_." + target + "\n");
    }
  }
  w.EndArray();
  if (!ports.empty()) {
    throw std::runtime_error("unknown reference port " + ports.begin()->first);
  }
  if (outputs.empty()) {
    throw std::runtime_error("empty output comparison");
  }
  for (const auto& p : impl.ports) {
    if (p.direction == "input" && !roots.contains(p.name) && p.fallback.empty()) {
      throw std::runtime_error("unmapped input " + p.name);
    }
  }
  src += "  const result_ = adapted." + impl.name + (generics.empty() ? "" : "<" + join(generics) + ">") + "(" + join(args) + ")\n";
  for (const auto& line : outputs) {
    src += line;
  }
  src += "}\n";
  (void)signatures({out.stem().string(), out.string(), src});
  std::ofstream file(out);
  if (!(file << src).flush()) {
    throw std::runtime_error("cannot write " + out.string());
  }
  w.Key("adapter");
  str(w, opts.fmt_output);
  for (const auto& kind : {"Clock", "Reset"}) {
    w.Key(kind);
    w.StartArray();
    for (const auto& port : ref.ports) {
      if (port.direction == "input" && port.type == kind) {
        str(w, port.name);
      }
    }
    w.EndArray();
  }
  w.Key("phase");
  str(w, "after_reset");
  w.Key("reset_cycles");
  w.Int(2);
  w.Key("lec_args");
  w.StartArray();
  for (const auto& arg : std::vector<std::string>{"--ref", opts.files[1], "--impl", opts.fmt_output, "--top", ref.name, "--set", "formal.effort=proof", "--set",
                                                  "formal.phase=after_reset", "--set", "formal.reset_cycles=2"}) {
    str(w, arg);
  }
  w.EndArray();
}
}  // namespace

int run_pyrope_migration(const Options& opts) {
  try {
    rapidjson::StringBuffer buffer;
    Json w(buffer);
    w.StartObject();
    w.Key("schema_version");
    w.Int(1);
    if (opts.files.front() == "adapt") {
      adapt(w, opts);
    } else {
      if (opts.files.size() < 2) {
        throw std::runtime_error("inspect requires at least one source");
      }
      inspect(w, {opts.files.begin() + 1, opts.files.end()});
    }
    w.EndObject();
    std::cout << buffer.GetString() << '\n';
    return 0;
  } catch (const Lhd_error& e) {
    livehd::diag::err("lhd.pyrope", "migration-failed", "io").msg("{}", e.msg).emit();
  } catch (const std::exception& e) {
    livehd::diag::err("lhd.pyrope", "migration-failed", "syntax").msg("{}", e.what()).emit();
  }
  return 1;
}
}  // namespace lhd
