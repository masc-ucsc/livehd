// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <memory>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hhds/graph.hpp"

// What the `lhd tool` verbs share: the filter syntax over a record's columns,
// the lg: loader and the row cap.
namespace lhd {
struct Options;
struct Result;

// One AND-combined filter term, `field:value` (or a bare token: numeric=>id,
// text=>name). Numeric fields support comparisons/ranges + `nil`; string
// fields default to substring, `~`=regex, `=`=exact.
struct Tool_filter {
  enum class Kind { sub, re, eq, num_eq, num_gt, num_lt, num_ge, num_le, num_range, is_nil, any_sub };
  std::string field;
  Kind kind = Kind::sub;
  std::string sval;
  std::regex re;
  long n1 = 0;
  long n2 = 0;
  bool floating = false;
  double r1 = 0, r2 = 0;
};

// The columns one verb filters on. A token whose head is not one of these is a
// bare match-everything term.
struct Tool_fields {
  bool (*known)(std::string_view);
  bool (*numeric)(std::string_view);
};
extern const Tool_fields kTool_node_fields;

// A flattened inspector record. `cols` carries every filterable+displayable
// field (value "nil" = unset); `ident` is the always-shown identity.
struct Tool_record {
  char type = 'n';  // n|p|e
  std::string ident;
  std::vector<std::pair<std::string, std::string>> cols;
};

Tool_filter parse_tool_filter(const std::string& tok, const Tool_fields& fields = kTool_node_fields);
bool tool_match_all(const Tool_record& r, const std::vector<Tool_filter>& filters);
// "lg" / "ln" / "src" (.prp/.v/.sv) / "" (a filter term).
std::string tool_input_kind(const std::string& t);
size_t tool_budget(const Options& opts);
std::vector<std::shared_ptr<hhds::Graph>> tool_select_graphs(const std::string& dir, const Options& opts);

// `lhd tool memory` (lhd_tool_memory.cpp). `args` are the positionals after the verb.
void tool_memory(Options& opts, Result& res, const std::vector<std::string>& args);
void tool_pipe(Options& opts, Result& res);
}  // namespace lhd
