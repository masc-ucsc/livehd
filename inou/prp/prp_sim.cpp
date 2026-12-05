//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// Source declaration lookup for lhd sim --list-tests.

#include "prp_sim.hpp"
#include "json_util.hpp"

#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "prp_ast_facade.hpp"
#include "prpparse/lexer.hpp"
#include "prpparse/parser.hpp"
#include "prpparse/source_buffer.hpp"
#include "str_tools.hpp"

namespace prp_sim {

namespace {

TSNode field(TSNode n, const char* name) { return ts_node_child_by_field_name(n, name, static_cast<uint32_t>(std::char_traits<char>::length(name))); }
std::string_view ntype(TSNode n) { return ts_node_type(n); }

std::string text_of(const std::string& src, TSNode n) {
  const auto s = ts_node_start_byte(n);
  const auto e = ts_node_end_byte(n);
  if (ts_node_is_null(n) || e > src.size() || s > e) {
    return {};
  }
  return std::string(str_tools::canonical_escaped_ident(std::string_view(src).substr(s, e - s)));
}

std::string slurp(const std::string& path) {
  std::ifstream      ifs(path, std::ios::binary);
  std::ostringstream ss;
  ss << ifs.rdbuf();
  return ss.str();
}

// Parse `file` and invoke `on_test(test_node, dotted_name)` for each `test_statement` whose name matches `test_sel`
// (empty = all). Returns the match count, or -1 on a read/parse error (with `err` set).
int for_each_test(const std::string& file, const std::string& test_sel, std::string& src_out, std::string& err,
                  const std::function<void(TSNode, const std::string&)>& on_test) {
  src_out = slurp(file);
  if (src_out.empty()) {
    err = "could not read source file: " + file;
    return -1;
  }
  prpparse::Source_buffer buf(file, src_out);
  prpparse::Parser        parser(buf);
  prpparse::Ast*          root = nullptr;
  try {
    root = parser.parse_ast();
  } catch (...) {
    err = "parse error in " + file;
    return -1;
  }
  TSNode root_node{root, &buf};
  int    matched = 0;
  for (TSNode c : ts_node_named_children(root_node)) {
    if (ntype(c) != "test_statement") {
      continue;
    }
    TSNode name_node = field(c, "name");
    if (ts_node_is_null(name_node)) {
      continue;
    }
    // `cnt`.`basic` and cnt.basic are the same test, however either side spells it.
    const std::string name = str_tools::canonical_escaped_path(text_of(src_out, name_node));
    if (!test_sel.empty() && name != str_tools::canonical_escaped_path(test_sel)) {
      continue;
    }
    on_test(c, name);
    ++matched;
  }
  return matched;
}

std::vector<Param_info> list_parameters(const std::string& source, TSNode test) {
  std::vector<Param_info> parameters;
  const auto input = field(test, "input");
  if (ts_node_is_null(input)) {
    return parameters;
  }
  for (const auto item : ts_node_named_children(input)) {
    if (ntype(item) == "typed_identifier") {
      parameters.push_back({text_of(source, field(item, "identifier")), true, {}});
    } else if (!parameters.empty()) {
      auto& parameter = parameters.back();
      auto spelling = text_of(source, item);
      parameter.required = spelling == "nil";
      parameter.default_text = parameter.required ? std::string{} : std::move(spelling);
    }
  }
  return parameters;
}

}  // namespace

std::string tests_to_json(const std::string& file, const std::vector<Test_info>& tests) {
  std::string j  = "{\"file\":\"";
  j              += livehd::json_util::escape(file);
  j             += "\",\"tests\":[";
  for (size_t ti = 0; ti < tests.size(); ++ti) {
    const auto& t  = tests[ti];
    j             += (ti != 0 ? ",{\"name\":\"" : "{\"name\":\"");
    j              += livehd::json_util::escape(t.name);
    j             += "\",\"params\":[";
    for (size_t pi = 0; pi < t.params.size(); ++pi) {
      const auto& p  = t.params[pi];
      j             += (pi != 0 ? ",{\"name\":\"" : "{\"name\":\"");
      j              += livehd::json_util::escape(p.name);
      j             += "\",\"required\":";
      j             += (p.required ? "true" : "false");
      if (!p.required) {
        j += ",\"default\":\"";
        j += livehd::json_util::escape(p.default_text);
        j += "\"";
      }
      j += "}";
    }
    j += "]}";
  }
  j += "]}";
  return j;
}

int list_tests(const std::string& file, const std::string& test_sel, std::vector<Test_info>& tests, std::string& err) {
  std::string src;
  const int   matched = for_each_test(file, test_sel, src, err, [&](TSNode test, const std::string& name) {
    tests.push_back({name, list_parameters(src, test)});
  });
  if (matched < 0) {
    return 1;  // err set
  }
  if (matched == 0) {
    err = test_sel.empty() ? ("no test blocks found in " + file) : ("no test named '" + test_sel + "' in " + file);
    return 1;
  }
  return 0;
}

}  // namespace prp_sim
