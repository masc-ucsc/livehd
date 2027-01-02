// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "hhds/graph.hpp"
#include "lhd_tool_internal.hpp"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

// The state inventories of `lhd tool memory` and `lhd tool register`, and what
// `lhd tool diff --memory|--register` compares of them.
namespace lhd {

// One state element of the design: a memory or a logical register of one
// module instance.
struct State_record {
  std::string path, physical_path, module, name, src;
  std::string parent;  // logical path of the module instance
  int level = 0;       // named instances above it
  // Asked for by the comparison: the element's name inside each definition
  // around it, the innermost first.
  struct Scope {
    const hhds::Graph* graph = nullptr;
    std::string name;
  };
  std::vector<Scope> scopes;
};

inline constexpr std::string_view kInferred = "inferred-ram", kArray = "combinational-array", kPreloaded = "file-preloaded", kRegisters = "registers",
                                  kMacro = "bound-macro", kUnknown = "unknown";

struct Memory_address {
  int id = 0;
  std::string net;
  std::optional<std::string> constant;
  std::optional<bool> registered;
};

struct Memory_port {
  std::string_view kind;  // r | w | rw
  int index = 0;          // among the reads or among the writes
  std::string pin;        // of a macro: its data pins
  std::optional<Memory_address> address;
  std::string clock;
  std::optional<int> enable, din;  // value ids
  bool reset = false;              // a per-entry reset write, not an access
  bool shared_address = false;     // a read on the address net of a write: one physical port can serve both
  std::optional<std::vector<int>> lanes;
  std::optional<int> latency;
  std::optional<bool> data_registered;
  std::optional<bool> used;
  std::string ordering;
  std::vector<std::string> source;
  bool derived = false;
};

struct Write_group {
  int address = 0;
  std::vector<int> ports;
  std::vector<int> lanes;
  bool lanes_known = true, disjoint = true;
  size_t accesses = 0;
};

struct Memory_record : State_record {
  std::string array, group, macro;
  std::string_view realization = kUnknown;
  std::optional<int64_t> depth, width, lanes, latency;
  std::optional<bool> reads_all, writes_all;
  std::vector<std::string> reads_all_src, writes_all_src;
  std::string spec, reset, reset_net, initial, preload, ordering;
  std::vector<std::pair<std::string, std::string>> clocks;  // net, edge
  bool ports_known = true;
  std::vector<Memory_port> ports;  // the writes, then the reads
  std::vector<Write_group> write_groups;
  std::string declaration;  // the same for the copies and the fields of one array declaration; empty: its source is unknown
  std::string replica_key;  // empty: no replica can be proven
  std::string replica_group;
  size_t banks = 1, replicas = 1;

  [[nodiscard]] size_t count(bool write, bool reset_write = false) const {
    return static_cast<size_t>(
        std::ranges::count_if(ports, [&](const Memory_port& p) { return p.reset == reset_write && p.kind.contains(write ? 'w' : 'r'); }));
  }
  // Distinct address values among the accesses.
  [[nodiscard]] size_t addresses(bool reads, bool writes) const {
    std::set<int> ids;
    for (const auto& p : ports) {
      if (!p.reset && p.address && ((reads && p.kind.contains('r')) || (writes && p.kind.contains('w')))) {
        ids.insert(p.address->id);
      }
    }
    return ids.size();
  }
};

struct Register_record : State_record {
  std::string_view kind;  // flop | latch | fflop | clock-gate
  std::string cell;       // the library cell of a mapped register
  size_t cells = 1;       // one per bit after mapping
  std::optional<int64_t> width;
  std::optional<int64_t> stages;     // a pipeline of several
  std::string clock, edge;           // edge: posedge | negedge, of a latch the level that opens it: high | low
  std::string gate;                  // the clock gate in front of it; empty: none
  std::string reset, reset_net;      // none | sync | async | logic (no pin: its logic reads a reset)
  std::string reset_active;          // high | low
  std::string initial;               // the value, none or runtime; empty: unknown
  std::optional<bool> enable;        // it can hold its value on an edge
  std::vector<std::string> members;  // names of the mapped cells, in-definition of `scopes`
};

// The names of the instances below one root.
class Instance_names {
public:
  explicit Instance_names(const hhds::Graph* root = nullptr) : root_(root) {}

protected:
  using Steps = std::vector<hhds::Occurrence_step>;  // the instances from the root down
  struct Site {
    hhds::Node_class node;
    std::string logical, physical;
    uint64_t first_ordinal = 0;  // of the loop among the loops of its module, as the occurrence names count
  };

  static Steps steps_of(const hhds::Occurrence_path& path);
  // The instances around an instance: its own path without the last step.
  static Steps around(const hhds::Occurrence_node& node);
  const Site& site_of(const hhds::Occurrence_step& step);
  // The logical and the physical path of an instance, below the root name. The
  // wrappers synthesis inserts appear in the physical one only.
  std::pair<std::string, std::string> path_name(const Steps& steps);
  [[nodiscard]] std::string in_root(std::string_view below) const;
  std::string net_name(const hhds::Occurrence_pin& pin);
  [[nodiscard]] std::vector<State_record::Scope> scopes_of(const Steps& steps, const hhds::Graph* innermost, const std::string& name);
  int level_of(const Steps& steps);
  // The value a loop hands to its occurrence as the index.
  std::optional<int64_t> loop_index(const hhds::Occurrence_pin& pin);

  const hhds::Graph* root_ = nullptr;

private:
  std::map<std::pair<hhds::Gid, uint64_t>, Site> sites_;
};

using Tool_graphs = std::vector<std::shared_ptr<hhds::Graph>>;

// `scopes` fills State_record::scopes.
std::vector<Memory_record> memory_inventory(const Options& opts, const Tool_graphs& roots, bool scopes);
// `models`: the graph libraries of --lib.
std::vector<Register_record> register_inventory(const Options& opts, const Tool_graphs& roots, const Tool_graphs& models, bool scopes);
Tool_graphs load_cell_models(const Options& opts);

// A memory implementation module hides its internal registers.
bool is_memory_instance(const hhds::Node_class& site);

// The definitions nobody instantiates.
Tool_graphs tool_roots(const Tool_graphs& graphs);

// The verb's one input: an lg: library or sources to compile in memory.
struct Tool_input {
  Tool_graphs roots;
  std::vector<Tool_filter> filters;
};
Tool_input tool_inventory_input(Options& opts, Result& res, const std::vector<std::string>& args, std::string_view verb, const Tool_fields& fields);

extern const Tool_fields kTool_memory_fields, kTool_register_fields;
Tool_record memory_filter_record(const Memory_record& r);
Tool_record register_filter_record(const Register_record& r);

// `lhd tool register`, and `lhd tool diff --memory|--register`.
void tool_register(Options& opts, Result& res, const std::vector<std::string>& args);
void tool_state_diff(Options& opts, Result& res, const std::vector<std::string>& args);

// ---- output ---------------------------------------------------------------

std::string site_text(const std::string& file, uint64_t line, uint64_t column);
std::string span_text(const hhds::Source_span& span);
// `bank__li2` before `bank__li10`.
bool before_in_path(std::string_view a, std::string_view b);
// The first row is the header. `align` has '<' or '>' per column; `details` follow their row.
std::string tool_table(const std::vector<std::vector<std::string>>& rows, std::string_view align, const std::vector<std::string>& details = {});

struct Tool_json {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> w{buffer};

  void key(std::string_view name) { w.Key(name.data(), static_cast<rapidjson::SizeType>(name.size())); }
  void value(std::string_view text) { w.String(text.data(), static_cast<rapidjson::SizeType>(text.size())); }
  void field(std::string_view name, std::string_view text) {  // empty: unknown or none
    key(name);
    text.empty() ? static_cast<void>(w.Null()) : value(text);
  }
  void field(std::string_view name, const std::optional<bool>& flag) {
    key(name);
    flag ? w.Bool(*flag) : w.Null();
  }
  template <typename Int>
    requires std::is_integral_v<Int>
  void field(std::string_view name, const std::optional<Int>& number) {
    key(name);
    number ? w.Int64(static_cast<int64_t>(*number)) : w.Null();
  }
  void number(std::string_view name, size_t n) {
    key(name);
    w.Uint64(n);
  }
  template <typename List>
  void list(std::string_view name, const List& items) {
    key(name);
    w.StartArray();
    for (const auto& item : items) {
      if constexpr (std::is_integral_v<std::decay_t<decltype(item)>>) {
        w.Int64(item);
      } else {
        value(item);
      }
    }
    w.EndArray();
  }
};

template <typename Number>
std::string text_of(const std::optional<Number>& number, std::string_view missing = "?") {
  return number ? std::to_string(*number) : std::string{missing};
}

}  // namespace lhd
