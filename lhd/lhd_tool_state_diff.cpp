// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// `lhd tool diff A B --memory|--register`: how the state of two designs
// corresponds and where it does not.
//
// pass/semdiff decides which state is the same; this file joins its decisions
// to the records of `lhd tool memory` and `lhd tool register` and compares
// them. What semdiff leaves unpaired gets candidates, which are guesses by
// name, place and shape and are always labelled so. Every step is a hash join
// over the unpaired state, never all against all.

#include <cstdio>
#include <filesystem>
#include <format>
#include <print>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "encode.hpp"
#include "lhd_kernel_internal.hpp"
#include "lhd_semdiff.hpp"
#include "lhd_tool_inventory.hpp"
#include "node_util.hpp"
#include "semdiff.hpp"
#include "state_match.hpp"
#include "state_names.hpp"

namespace lhd {
namespace {
namespace fs = std::filesystem;
namespace gu = livehd::graph_util;
using livehd::semdiff::Match_result;
using livehd::semdiff::State_decision;
using Match = State_decision::Match;

// ---- names -------------------------------------------------------------------

// Reader quoting and the wrapper of an emitted memory are not part of a name.
std::string spelled(std::string_view raw) {
  auto name = gu::logical_hier_name(livehd::state_match::undecorated_name(raw));
  if (auto storage = livehd::state_match::memory_storage_key(name)) {
    return *storage;
  }
  if (auto below = livehd::bus_name::decode_memory_instance(name)) {
    return *below;
  }
  return name;
}

// One component of a path with the generated index spellings (`x__li3`, `x[3]`, `x_3`) made one.
std::string component_key(std::string_view text) {
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text.substr(i).starts_with("__li") && i + 4 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 4])) != 0) {
      i += 3;
      out += '_';
    } else if (text[i] == '[' || text[i] == '_') {
      out += out.ends_with('_') ? "" : "_";
    } else if (text[i] != ']') {
      out += text[i];
    }
  }
  return out;
}

std::vector<std::string> components(std::string_view path) {
  std::vector<std::string> out;
  for (size_t begin = 0; begin <= path.size();) {
    const auto end = std::min(path.find('.', begin), path.size());
    out.push_back(component_key(path.substr(begin, end - begin)));
    begin = end + 1;
  }
  return out;
}

std::string join(const std::vector<std::string>& parts, std::string_view separator) {
  std::string out;
  for (const auto& part : parts) {
    out += out.empty() ? "" : separator;
    out += part;
  }
  return out;
}

// Pairs the paths of two lists that agree once the components only one list
// has are left out: a wrapper level added, removed or renamed. Only 1:1.
std::vector<std::pair<uint32_t, uint32_t>> pair_paths(const std::vector<std::vector<std::string>>& a, const std::vector<std::vector<std::string>>& b,
                                                      const std::vector<std::string>& a_salt, const std::vector<std::string>& b_salt) {
  absl::flat_hash_set<std::string> words[2];
  for (const int side : {0, 1}) {
    for (const auto& path : side == 0 ? a : b) {
      words[side].insert(path.begin(), path.end());
    }
  }
  struct Bucket {
    std::vector<uint32_t> a, b;
  };
  std::map<std::string, Bucket> buckets;
  const auto place = [&](const auto& paths, const auto& salt, const auto& other, auto member) {
    for (uint32_t i = 0; i < paths.size(); ++i) {
      std::string key = salt[i];
      for (const auto& part : paths[i]) {
        if (other.contains(part)) {
          key += '\n' + part;
        }
      }
      (buckets[key].*member).push_back(i);
    }
  };
  place(a, a_salt, words[1], &Bucket::a);
  place(b, b_salt, words[0], &Bucket::b);
  std::vector<std::pair<uint32_t, uint32_t>> out;
  for (const auto& [key, bucket] : buckets) {
    if (bucket.a.size() == 1 && bucket.b.size() == 1) {
      out.emplace_back(bucket.a.front(), bucket.b.front());
    }
  }
  return out;
}

// ---- what is compared --------------------------------------------------------

struct Field {
  std::string_view name;
  std::string value;  // empty: the design does not establish it
  bool note = false;  // an implementation choice: shown, not a difference
};

std::string_view yes_no(bool flag) { return flag ? "yes" : "no"; }

std::vector<Field> fields_of(const Memory_record& r) {
  const auto number = [](const auto& value) { return text_of(value, ""); };
  const auto count = [&](size_t n) { return r.ports_known ? std::to_string(n) : std::string{}; };
  const auto flag = [](const std::optional<bool>& value) { return value ? std::string{yes_no(*value)} : std::string{}; };
  // Writing every entry while the reset is active is one spelling of a synchronous reset.
  std::set<std::string> cleared;
  for (const auto& p : r.ports) {
    if (p.reset && p.address && p.address->constant) {
      cleared.insert(*p.address->constant);
    }
  }
  const auto reset = r.reset == "entry-writes" && r.depth && static_cast<int64_t>(cleared.size()) == *r.depth ? std::string{"sync"} : r.reset;
  // The value those writes leave is not in the record.
  const auto initial = r.initial == "none" && reset != "none" ? std::string{} : r.initial;
  std::set<std::string> edges;
  for (const auto& [net, edge] : r.clocks) {
    if (!edge.empty()) {
      edges.insert(edge);
    }
  }
  return {
      {"realization", std::string{r.realization}, true},
      {"depth", number(r.depth)},
      {"width", number(r.width)},
      {"lanes", number(r.lanes)},
      {"reads", count(r.count(false))},
      {"writes", count(r.count(true))},
      {"latency", number(r.latency)},
      {"ordering", r.ordering == "unknown" ? std::string{} : r.ordering},
      {"edge", edges.empty()       ? std::string{}
               : edges.size() == 1 ? *edges.begin()
                                   : "mixed"},
      {"reset", reset},
      {"initial", initial},
      {"preload", r.preload.empty() ? std::string{} : fs::path{r.preload}.filename().string()},
      {"whole_array_read", flag(r.reads_all)},
      {"whole_array_write", flag(r.writes_all)},
  };
}

std::vector<Field> fields_of(const Register_record& r) {
  const bool reset = r.reset == "sync" || r.reset == "async";
  auto initial = r.initial.contains('?') ? std::string{"none"} : r.initial;
  if (initial == "none" && !reset && r.reset != "none") {
    initial.clear();  // the data logic may hold the reset value
  }
  return {
      {"kind", std::string{r.kind}},
      {"width", text_of(r.width, "")},
      {"stages", text_of(r.stages, "1")},
      {"edge", r.edge},
      // Logic that reads a reset may or may not be one.
      {"reset", r.reset == "logic" ? std::string{} : r.reset},
      {"reset_active", reset ? r.reset_active : std::string{}},
      {"initial", std::move(initial)},
      // A gated clock and an enable both hold the value.
      {"enable", !r.gate.empty() ? "yes"
                 : r.enable      ? std::string{yes_no(*r.enable)}
                                 : std::string{}},
      {"clock_gate", std::string{yes_no(!r.gate.empty())}, true},
  };
}

struct Difference {
  std::string_view name;
  std::string a, b;
  bool note = false;
  bool operator==(const Difference&) const = default;
};

std::vector<Difference> compare(const std::vector<Field>& a, const std::vector<Field>& b) {
  std::vector<Difference> out;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].value != b[i].value && (!a[i].value.empty() || !b[i].value.empty())) {
      // Unknown against known says nothing.
      const bool unknown = a[i].value.empty() || b[i].value.empty();
      out.push_back({a[i].name, unknown && a[i].value.empty() ? "?" : a[i].value, unknown && b[i].value.empty() ? "?" : b[i].value, a[i].note || unknown});
    }
  }
  return out;
}
bool differs(const std::vector<Difference>& all) {
  return std::ranges::any_of(all, [](const auto& d) { return !d.note; });
}

// The declared shape two elements must share to be alike.
std::string shape_of(const Memory_record& r) { return std::format("{}x{}", text_of(r.depth), text_of(r.width)); }
std::string shape_of(const Register_record& r) { return std::format("{}:{}", r.kind, text_of(r.width)); }
std::string_view kind_of(const Memory_record&) { return "memory"; }
std::string_view kind_of(const Register_record& r) { return r.kind; }
std::string size_of(const Memory_record& r) { return shape_of(r); }
std::string size_of(const Register_record& r) { return text_of(r.width); }
std::optional<int64_t> bits_of(const Memory_record& r) { return r.depth && r.width ? std::optional{*r.depth * *r.width} : std::nullopt; }
std::optional<int64_t> bits_of(const Register_record& r) { return r.width; }
bool telling_shape(const Memory_record& r) { return r.depth && r.width; }
bool telling_shape(const Register_record& r) { return r.width.value_or(1) > 1; }

std::string_view not_state(const Memory_record& r) {
  return r.realization == kArray       ? "a combinational array, not state"
         : r.realization == kRegisters ? "an array of registers"
         : r.realization == kMacro     ? "a macro without a body"
                                       : "";
}
std::string_view not_state(const Register_record&) { return ""; }
bool is_array(const Memory_record& r) { return r.realization == kArray; }
bool is_array(const Register_record&) { return false; }
bool is_clock_gate(const Memory_record&) { return false; }
bool is_clock_gate(const Register_record& r) { return r.kind == "clock-gate"; }
bool is_mapped(const Memory_record&) { return false; }
bool is_mapped(const Register_record& r) { return !r.cell.empty(); }
const std::vector<std::string>* members_of(const Memory_record&) { return nullptr; }
const std::vector<std::string>* members_of(const Register_record& r) { return r.members.empty() ? nullptr : &r.members; }

// The ports of the side with more of them that no port of the other side
// matches by the net of its address.
std::vector<std::string> extra_ports(const Memory_record& a, const Memory_record& b) {
  std::vector<std::string> out;
  if (!a.ports_known || !b.ports_known) {
    return out;
  }
  for (const bool write : {true, false}) {
    const auto na = a.count(write), nb = b.count(write);
    if (na == nb) {
      continue;
    }
    const auto& more = na > nb ? a : b;
    const auto& less = na > nb ? b : a;
    const auto leaf = [](const Memory_port& port) {
      const auto net = port.address ? port.address->net : std::string{};
      return component_key(std::string_view{net}.substr(net.rfind('.') + 1));
    };
    const auto access = [&](const Memory_port& port) { return !port.reset && port.kind.contains(write ? 'w' : 'r'); };
    std::multiset<std::string> known;
    for (const auto& port : less.ports) {
      if (access(port)) {
        known.insert(leaf(port));
      }
    }
    for (const auto& port : more.ports) {
      if (!access(port)) {
        continue;
      }
      if (const auto it = known.find(leaf(port)); it != known.end()) {
        known.erase(it);
        continue;
      }
      out.push_back(std::format("{} {}{} addr {}{}", na > nb ? "a" : "b", port.kind, port.index, port.address ? port.address->net : "?",
                                port.source.empty() ? std::string{} : std::format(" {} {}", port.derived ? "near" : "src", join(port.source, " "))));
    }
  }
  return out;
}
std::vector<std::string> extra_ports(const Register_record&, const Register_record&) { return {}; }

// ---- semdiff -----------------------------------------------------------------

// The state cells of one side of one definition pair, by name.
struct Cell_index {
  const std::vector<State_decision>* cells = nullptr;
  absl::flat_hash_map<std::string, std::vector<uint32_t>> exact, flat, owner;
  std::vector<uint8_t> joined;

  void build(const std::vector<State_decision>& all, bool mapped) {
    cells = &all;
    joined.resize(all.size());
    for (uint32_t i = 0; i < all.size(); ++i) {
      auto name = spelled(all[i].name);
      flat[livehd::lec::canon_flop_name(name)].push_back(i);
      if (const auto dot = name.rfind('.'); mapped && dot != std::string::npos) {
        owner[name.substr(0, dot)].push_back(i);  // the register inside a cell model
      }
      exact[std::move(name)].push_back(i);
    }
  }
  void find(const std::string& raw, bool cell, bool memory, std::vector<uint32_t>& out) const {
    const auto name = spelled(raw);
    const auto take = [&](const auto& map, const std::string& key) {
      const auto it = map.find(key);
      bool any = false;
      if (it != map.end()) {
        for (const auto i : it->second) {
          if ((*cells)[i].is_mem == memory) {
            out.push_back(i);
            any = true;
          }
        }
      }
      return any;
    };
    if (!take(exact, name) && !(cell && take(owner, name))) {
      take(flat, livehd::lec::canon_flop_name(name));
    }
  }
};

struct Definition {
  std::string name[2];
  Match_result match;
  Cell_index index[2];
};

struct Correspondence {
  std::vector<std::unique_ptr<Definition>> definitions;
  absl::flat_hash_map<const hhds::Graph*, int> of[2];
  absl::flat_hash_set<const hhds::Graph*> alone;  // the counterpart is not below the other top
};

using Definitions = absl::flat_hash_set<const hhds::Graph*>;

// The definitions at and below the roots.
Definitions definitions_below(const Tool_graphs& roots) {
  Definitions found;
  std::vector<const hhds::Graph*> pending;
  const auto add = [&](const hhds::Graph* graph) {
    if (graph != nullptr && found.insert(graph).second) {
      pending.push_back(graph);
    }
  };
  for (const auto& root : roots) {
    add(root.get());
  }
  while (!pending.empty()) {
    const auto* graph = pending.back();
    pending.pop_back();
    for (const auto node : graph->body().nodes()) {
      add(node.get_subnode_graph().get());
    }
  }
  return found;
}

Correspondence match_state(const Semdiff_pairing& pairing, const Definitions (&below)[2], bool mapped) {
  livehd::semdiff::Semdiff_options options;
  options.matching_names = true;
  options.state_pairing = true;
  options.project_state_bits = true;
  options.list_state = true;
  options.stamp_matches = false;
  Correspondence out;
  for (const auto& pair : pairing.definitions) {
    if (pair.impl == nullptr) {
      continue;
    }
    if (const bool a = below[0].contains(pair.ref), b = below[1].contains(pair.impl); !a || !b) {
      out.alone.insert(a ? pair.ref : pair.impl);
      continue;
    }
    const auto id = static_cast<int>(out.definitions.size());
    auto& def = *out.definitions.emplace_back(std::make_unique<Definition>());
    def.name[0] = pair.ref->get_name();
    def.name[1] = pair.impl->get_name();
    def.match = livehd::semdiff::structural_match(pair.ref, pair.impl, options);
    def.index[0].build(def.match.a_cells, mapped);
    def.index[1].build(def.match.b_cells, mapped);
    out.of[0].emplace(pair.ref, id);
    out.of[1].emplace(pair.impl, id);
  }
  return out;
}

std::string_view reason_text(Match match) {
  switch (match) {
    case Match::ambiguous : return "several candidates have the same connections";
    case Match::kind      : return "the same connections, but another shape, initial value or kind";
    case Match::bank_bit  : return "a storage bit of a memory";
    case Match::lowered   : return "a memory kept as registers";
    case Match::clock_gate: return "a clock gate synthesis inserted";
    case Match::none      : return "no counterpart";
    default               : return "";
  }
}

// ---- the comparison ----------------------------------------------------------

struct Row {
  bool instances = false;   // of a module, else state
  std::string_view status;  // paired | candidate | group | only_a | only_b | unlisted
  std::string_view how;     // name | structure | storage | path | hierarchy | similar-name | shape | only-left
  std::string reason;       // semdiff's
  std::string module;       // of the instances
  struct Side {
    std::vector<std::string> paths;  // a few when they are many
    size_t count = 0;                // elements, or instances of the module
    bool more = false;               // not all of them are in `paths`
    std::string module, src;
  } side[2];
  size_t instances_compared = 0, instances_different = 0;
  std::vector<Difference> fields;
  std::vector<std::string> ports;

  [[nodiscard]] const std::string& key() const { return side[side[0].paths.empty() ? 1 : 0].paths.front(); }
};

struct Summary {
  size_t total[2] = {0, 0}, only[2] = {0, 0}, grouped[2] = {0, 0}, unlisted[2] = {0, 0}, arrays[2] = {0, 0}, storage[2] = {0, 0}, gates[2] = {0, 0};
  size_t name = 0, structure = 0, banks = 0, candidates = 0, different = 0;
};

template <typename Record>
class Comparison {
public:
  Comparison(std::vector<Record> a, std::vector<Record> b, Correspondence& same, const Options& opts, const std::vector<Tool_filter>& filters,
             Tool_record (*columns)(const Record&))
      : same_(same), opts_(opts), filters_(filters), columns_(columns) {
    records_[0] = std::move(a);
    records_[1] = std::move(b);
  }

  // Finds semdiff's decisions about the records.
  void join_decisions() {
    for (const int side : {0, 1}) {
      several_roots_ |= roots(side) > 1;
      for (uint32_t i = 0; i < records_[side].size(); ++i) {
        place(side, i);
      }
    }
  }

  // What this kind of state has for some of semdiff's pairs in a definition.
  struct Counterpart {
    typename Row::Side side;
    std::string_view kind;
    std::string shape;
    int64_t bits = 0;
  };
  std::optional<Counterpart> counterpart(int side, int definition, const std::set<uint64_t>& pairs) const {
    std::vector<uint32_t> found;
    for (uint32_t u = 0; u < units_[side].size(); ++u) {
      const auto& unit = units_[side][u];
      if (unit.definition == definition && std::ranges::any_of(unit.cells, [&](auto c) { return pairs.contains(decision(side, unit, c).pair); })) {
        found.push_back(u);
      }
    }
    if (found.empty()) {
      return std::nullopt;
    }
    Counterpart out{.side = side_of(side, found), .kind = kind_of(first(side, found.front())), .shape = {}};
    for (const auto u : found) {
      out.shape += (out.shape.empty() ? "" : "+") + size_of(first(side, u));
      out.bits += bits_of(first(side, u)).value_or(0);
    }
    return out;
  }

  // `other`: the same designs, the other kind of state.
  template <typename Other>
  void run(const Other& other) {
    pair_units(other);
    storage_banks();
    match_instances();
    compare_pairs();
    propose();
    leftovers();
    std::ranges::stable_sort(rows, [](const Row& x, const Row& y) { return before_in_path(x.key(), y.key()); });
  }

  std::vector<Row> rows;
  Summary summary;

private:
  // One element of one definition with all its instances.
  struct Unit {
    int definition = -1;
    std::string name;  // inside the definition
    std::vector<uint32_t> records;
    std::vector<std::string> at;  // the instances of the definition, one per record
    std::vector<uint32_t> cells;  // semdiff's
    std::string why;              // it has none
    bool lost = false;            // a gap of the comparison, not a difference
    bool done = false;
  };
  struct Pair {
    std::vector<uint32_t> units[2];
    bool structure = false;
  };

  std::vector<Record> records_[2];
  std::vector<Unit> units_[2];
  std::map<std::pair<const void*, std::string>, uint32_t> by_name_[2];
  std::vector<Pair> pairs_;
  bool several_roots_ = false;
  // Per definition: the instance of b an instance of a is.
  std::vector<absl::flat_hash_map<std::string, std::string>> instance_of_;
  Correspondence& same_;
  const Options& opts_;
  const std::vector<Tool_filter>& filters_;
  Tool_record (*columns_)(const Record&);

  const Record& first(int side, uint32_t unit) const { return records_[side][units_[side][unit].records.front()]; }

  size_t roots(int side) const {
    absl::flat_hash_set<const hhds::Graph*> seen;
    for (const auto& r : records_[side]) {
      seen.insert(r.scopes.back().graph);
    }
    return seen.size();
  }

  // The path below the root: two roots need not have one name.
  std::string below(const Record& r) const {
    const auto& path = r.scopes.back().name;
    if (!several_roots_) {
      return path;
    }
    const std::string_view root = r.scopes.back().graph->get_name();
    return std::format("{}.{}", root.substr(root.rfind('.') + 1), path);
  }

  bool selected(int side, uint32_t unit) const {
    const auto& r = first(side, unit);
    return (opts_.tool_hier < 0 || r.level <= opts_.tool_hier) && (filters_.empty() || tool_match_all(columns_(r), filters_) != opts_.tool_invert);
  }
  bool selected(const Pair& pair) const {
    return std::ranges::any_of(pair.units[0], [&](auto u) { return selected(0, u); })
           || std::ranges::any_of(pair.units[1], [&](auto u) { return selected(1, u); });
  }

  // ---- joining the inventory to semdiff ---------------------------------------

  void place(int side, uint32_t index) {
    const auto& r = records_[side][index];
    Unit unit;
    const State_record::Scope* scope = &r.scopes.front();
    const State_record::Scope* paired = nullptr;
    for (const auto& s : r.scopes) {
      const auto it = same_.of[side].find(s.graph);
      if (paired == nullptr && same_.alone.contains(s.graph)) {
        break;
      }
      if (it == same_.of[side].end()) {
        continue;
      }
      paired = paired == nullptr ? &s : paired;
      const auto& cells = same_.definitions[static_cast<size_t>(it->second)]->index[side];
      constexpr bool memory = std::is_same_v<Record, Memory_record>;
      if (const auto* members = members_of(r)) {
        const auto prefix = s.name.substr(0, s.name.size() - std::min(r.name.size(), s.name.size()));
        for (const auto& member : *members) {
          cells.find(prefix + member, is_mapped(r), memory, unit.cells);
        }
      } else {
        cells.find(s.name, false, memory, unit.cells);
      }
      if (!unit.cells.empty()) {
        unit.definition = it->second;
        scope = &s;
        break;
      }
    }
    if (unit.cells.empty()) {
      unit.why = not_state(r);
      if (unit.why.empty()) {
        // Without its module on the other side it is no gap of the comparison.
        unit.lost = paired == scope;
        unit.why = unit.lost ? "not in its list of the state" : std::format("no instance of its module in {}", side == 0 ? "b" : "a");
      }
      if (paired != nullptr) {
        scope = paired;
        unit.definition = same_.of[side].at(paired->graph);
      }
    }
    unit.name = scope->name;
    const auto [it, fresh] = by_name_[side].try_emplace({scope->graph, scope->name}, static_cast<uint32_t>(units_[side].size()));
    if (fresh) {
      units_[side].push_back(std::move(unit));
    }
    auto& at = units_[side][it->second];
    at.records.push_back(index);
    const auto whole = below(r);
    at.at.push_back(whole.ends_with(scope->name) ? whole.substr(0, whole.size() - std::min(whole.size(), scope->name.size() + 1)) : whole);
    if (fresh && at.definition >= 0) {
      auto& joined = same_.definitions[static_cast<size_t>(at.definition)]->index[side].joined;
      for (const auto cell : at.cells) {
        joined[cell] = 1;
      }
    }
  }

  const State_decision& decision(int side, const Unit& unit, uint32_t cell) const {
    const auto& match = same_.definitions[static_cast<size_t>(unit.definition)]->match;
    return (side == 0 ? match.a_cells : match.b_cells)[cell];
  }

  template <typename Other>
  void pair_units(const Other& other) {
    std::map<std::pair<int, uint64_t>, std::vector<uint32_t>> by_id;  // units of a, then those of b
    const auto na = static_cast<uint32_t>(units_[0].size());
    std::vector<uint32_t> parent(na + units_[1].size());
    for (uint32_t i = 0; i < parent.size(); ++i) {
      parent[i] = i;
    }
    const auto root = [&](uint32_t i) {
      while (parent[i] != i) {
        i = parent[i] = parent[parent[i]];
      }
      return i;
    };
    for (const int side : {0, 1}) {
      for (uint32_t u = 0; u < units_[side].size(); ++u) {
        const auto& unit = units_[side][u];
        for (const auto cell : unit.cells) {
          if (const auto& d = decision(side, unit, cell); d.pair != 0) {
            auto& same = by_id[{unit.definition, d.pair}];
            same.push_back(u + (side == 0 ? 0 : na));
            parent[root(same.back())] = root(same.front());
          }
        }
      }
    }
    std::map<uint32_t, Pair> joined;
    for (uint32_t i = 0; i < parent.size(); ++i) {
      const int side = i < na ? 0 : 1;
      const auto u = side == 0 ? i : i - na;
      const auto& unit = units_[side][u];
      bool paired = false, structure = false;
      for (const auto cell : unit.cells) {
        const auto& d = decision(side, unit, cell);
        paired |= d.pair != 0;
        structure |= d.match == Match::structure;
      }
      if (paired) {
        auto& pair = joined[root(i)];
        pair.units[side].push_back(u);
        pair.structure |= structure;
      }
    }
    for (auto& [key, pair] : joined) {
      if ((pair.units[0].empty() || pair.units[1].empty()) && other_kind(pair, other)) {
        continue;
      }
      if (pair.units[0].empty() || pair.units[1].empty()) {
        // Its counterpart is not in the other inventory.
        for (const int side : {0, 1}) {
          for (const auto u : pair.units[side]) {
            units_[side][u].why = "paired with state the other inventory does not list";
            units_[side][u].lost = true;
          }
        }
        continue;
      }
      for (const int side : {0, 1}) {
        for (const auto u : pair.units[side]) {
          units_[side][u].done = true;
        }
      }
      pairs_.push_back(std::move(pair));
    }
  }

  // A memory that semdiff pairs with a register.
  template <typename Other>
  bool other_kind(const Pair& pair, const Other& other) {
    const int side = pair.units[0].empty() ? 1 : 0;
    const auto& units = pair.units[side];
    std::set<uint64_t> pairs;
    int64_t bits = 0;
    std::string shape;
    for (const auto u : units) {
      for (const auto cell : units_[side][u].cells) {
        if (const auto id = decision(side, units_[side][u], cell).pair; id != 0) {
          pairs.insert(id);
        }
      }
      bits += bits_of(first(side, u)).value_or(0);
      shape += (shape.empty() ? "" : "+") + size_of(first(side, u));
    }
    const auto match = other.counterpart(1 - side, units_[side][units.front()].definition, pairs);
    if (!match) {
      return false;
    }
    for (const auto u : units) {
      units_[side][u].done = true;
    }
    if (std::ranges::none_of(units, [&](auto u) { return selected(side, u); })) {
      return true;
    }
    Row row{.status = "paired", .how = pair.structure ? "structure" : "name", .reason = "a memory in one design, a register in the other"};
    row.side[side] = side_of(side, units);
    row.side[1 - side] = match->side;
    const auto field = [&](std::string_view name, std::string own, std::string its, bool note) {
      if (own != its) {
        row.fields.push_back(side == 0 ? Difference{name, std::move(own), std::move(its), note} : Difference{name, std::move(its), std::move(own), note});
      }
    };
    field("kind", std::string{kind_of(first(side, units.front()))}, std::string{match->kind}, true);
    field("shape", shape, match->shape, true);
    field("bits", std::to_string(bits), std::to_string(match->bits), false);
    const auto n = row.side[side].count;
    (pair.structure ? summary.structure : summary.name) += n;
    summary.total[side] += n;
    summary.total[1 - side] += row.side[1 - side].count;
    summary.different += differs(row.fields) ? n : 0;
    rows.push_back(std::move(row));
    return true;
  }

  // ---- memories lowered to registers ------------------------------------------

  void storage_banks() {
    if constexpr (std::is_same_v<Record, Memory_record>) {
      absl::flat_hash_map<std::pair<int, std::string>, uint32_t> units[2];
      for (const int side : {0, 1}) {
        for (uint32_t u = 0; u < units_[side].size(); ++u) {
          units[side].emplace(std::pair{units_[side][u].definition, spelled(units_[side][u].name)}, u);
        }
      }
      for (int d = 0; d < static_cast<int>(same_.definitions.size()); ++d) {
        const auto& match = same_.definitions[static_cast<size_t>(d)]->match;
        for (const auto* list : {&match.memory_projections, &match.memory_partial_projections}) {
          for (const auto& bank : *list) {
            const int side = bank.memory_in_impl ? 1 : 0;
            const auto name = spelled(bank.memory_key);
            const auto it = units[side].find({d, name});
            if (it == units[side].end() || units_[side][it->second].done || !selected(side, it->second)) {
              continue;
            }
            auto& unit = units_[side][it->second];
            unit.done = true;
            summary.banks += unit.records.size();
            summary.total[side] += unit.records.size();
            const auto removed = bank.removed_bits != 0
                                     ? std::format("its storage bits are registers of {}, {} of them removed", side == 0 ? "b" : "a", bank.removed_bits)
                                     : std::format("its storage bits are registers of {}", side == 0 ? "b" : "a");
            const auto other = units[1 - side].find({d, name});
            const bool listed = other != units[1 - side].end() && !units_[1 - side][other->second].done;
            Row row{.status = "paired", .how = "storage", .reason = removed};
            row.side[side] = side_of(side, {it->second});
            if (listed) {
              units_[1 - side][other->second].done = true;
              row.side[1 - side] = side_of(1 - side, {other->second});
              summary.total[1 - side] += row.side[1 - side].count;
              const auto& a = side == 0 ? it->second : other->second;
              const auto& b = side == 0 ? other->second : it->second;
              row.fields = compare(fields_of(first(0, a)), fields_of(first(1, b)));
              row.ports = extra_ports(first(0, a), first(1, b));
              summary.different += differs(row.fields);
            }
            rows.push_back(std::move(row));
          }
        }
      }
    }
  }

  // ---- instances of a module --------------------------------------------------

  void match_instances() {
    std::vector<std::map<std::string, size_t>> at[2];
    instance_of_.resize(same_.definitions.size());
    for (auto& side : at) {
      side.resize(same_.definitions.size());
    }
    for (const auto& pair : pairs_) {
      for (const int side : {0, 1}) {
        for (const auto u : pair.units[side]) {
          const auto& unit = units_[side][u];
          for (const auto& where : unit.at) {
            ++at[side][static_cast<size_t>(unit.definition)][where];
          }
        }
      }
    }
    std::vector<std::pair<std::string, std::string>> moved;
    struct Change {
      size_t definition;
      std::vector<std::string> a, b;
    };
    std::vector<Change> changes;
    for (size_t d = 0; d < same_.definitions.size(); ++d) {
      Change left{.definition = d, .a = {}, .b = {}};
      for (const auto& [path, count] : at[0][d]) {
        if (at[1][d].contains(path)) {
          instance_of_[d].emplace(path, path);
        } else {
          left.a.push_back(path);
        }
      }
      for (const auto& [path, count] : at[1][d]) {
        if (!at[0][d].contains(path)) {
          left.b.push_back(path);
        }
      }
      if (left.a.empty() && left.b.empty()) {
        continue;
      }
      std::vector<std::vector<std::string>> parts[2];
      for (const auto& path : left.a) {
        parts[0].push_back(components(path));
      }
      for (const auto& path : left.b) {
        parts[1].push_back(components(path));
      }
      absl::flat_hash_set<std::string> taken;
      const auto bind = [&](const std::string& a, const std::string& b) {
        instance_of_[d].emplace(a, b);
        taken.insert(a);
        taken.insert(b);
        if (join(components(a), ".") != join(components(b), ".")) {
          changes.push_back({.definition = d, .a = {a}, .b = {b}});
        }
      };
      for (const auto& [a, b] : pair_paths(parts[0], parts[1], std::vector<std::string>(left.a.size()), std::vector<std::string>(left.b.size()))) {
        bind(left.a[a], left.b[b]);
      }
      std::erase_if(left.a, [&](const auto& path) { return taken.contains(path); });
      std::erase_if(left.b, [&](const auto& path) { return taken.contains(path); });
      std::ranges::sort(left.a, before_in_path);
      std::ranges::sort(left.b, before_in_path);
      if (left.a.size() == 1 && left.b.size() == 1) {
        const auto a = left.a.front(), b = left.b.front();
        bind(a, b);
        continue;
      }
      for (size_t i = 0; i < std::min(left.a.size(), left.b.size()); ++i) {  // equally good
        instance_of_[d].emplace(left.a[i], left.b[i]);
      }
      if (!left.a.empty() || !left.b.empty()) {
        changes.push_back(std::move(left));
      }
    }
    // An instance below a moved one moved with it.
    std::ranges::stable_sort(changes, {}, [](const Change& c) { return c.a.empty() ? c.b.front().size() : c.a.front().size(); });
    for (const auto& change : changes) {
      const bool one = change.a.size() == 1 && change.b.size() == 1;
      if (one) {
        const auto& a = change.a.front();
        const auto& b = change.b.front();
        if (std::ranges::any_of(moved, [&](const auto& up) {
              const auto below = [](std::string_view path, std::string_view above) -> std::string_view {  // empty: it is not
                return above.empty() ? path : path.starts_with(above) && path.substr(above.size()).starts_with('.') ? path.substr(above.size() + 1) : "";
              };
              return !below(a, up.first).empty() && below(a, up.first) == below(b, up.second);
            })) {
          continue;
        }
        if (moved.size() < 256) {
          moved.emplace_back(a, b);
        }
      }
      if (!filters_.empty() || opts_.tool_hier >= 0) {
        continue;  // about modules, not about the selected state
      }
      Row row{.instances = true, .status = one ? "paired" : "group", .how = "hierarchy", .module = same_.definitions[change.definition]->name[0]};
      for (const int side : {0, 1}) {
        const auto& paths = side == 0 ? change.a : change.b;
        row.side[side].count = paths.size();
        for (size_t i = 0; i < std::min<size_t>(paths.size(), kListed); ++i) {
          row.side[side].paths.push_back(paths[i].empty() ? "(top)" : paths[i]);
        }
        row.side[side].more = paths.size() > kListed;
      }
      rows.push_back(std::move(row));
    }
  }

  // ---- fields -------------------------------------------------------------------

  static constexpr size_t kListed = 8;

  typename Row::Side side_of(int side, const std::vector<uint32_t>& units) const {
    Row::Side out;
    for (const auto u : units) {
      out.count += units_[side][u].records.size();
      if (out.paths.size() < kListed) {
        out.paths.push_back(first(side, u).path);
      }
    }
    out.more = out.count > out.paths.size() && out.paths.size() > 1;
    out.module = first(side, units.front()).module;
    out.src = first(side, units.front()).src;
    return out;
  }

  // The record of a unit in one instance of its definition.
  uint32_t record_at(int side, uint32_t u, const std::string& where) const {
    const auto& unit = units_[side][u];
    const auto it = std::ranges::lower_bound(unit.at, where);
    return unit.records[it != unit.at.end() && *it == where ? static_cast<size_t>(it - unit.at.begin()) : 0];
  }

  // The fields of the pieces of one register together.
  std::vector<Field> fields_at(int side, const std::vector<uint32_t>& units, const std::string& where) const {
    std::vector<Field> all;
    for (const auto u : units) {
      auto fields = fields_of(records_[side][record_at(side, u, where)]);
      if (all.empty()) {
        all = std::move(fields);
        continue;
      }
      for (size_t i = 0; i < all.size(); ++i) {
        if (all[i].name == "width" && !all[i].value.empty() && !fields[i].value.empty()) {
          all[i].value = std::to_string(std::stoll(all[i].value) + std::stoll(fields[i].value));
        } else if (all[i].name == "initial") {
          all[i].value.clear();  // of a piece
        } else if (all[i].value != fields[i].value) {
          all[i].value = all[i].value.empty() || fields[i].value.empty() ? "" : "mixed";
        }
      }
    }
    return all;
  }

  void compare_pairs() {
    for (auto& side : units_) {  // fields_at searches
      for (auto& unit : side) {
        std::vector<std::pair<std::string, uint32_t>> order;
        for (size_t i = 0; i < unit.records.size(); ++i) {
          order.emplace_back(std::move(unit.at[i]), unit.records[i]);
        }
        std::ranges::sort(order);
        for (size_t i = 0; i < order.size(); ++i) {
          unit.at[i] = std::move(order[i].first);
          unit.records[i] = order[i].second;
        }
      }
    }
    for (const auto& pair : pairs_) {
      if (!selected(pair)) {
        continue;
      }
      const auto& a = units_[0][pair.units[0].front()];
      const auto& b = units_[1][pair.units[1].front()];
      const auto& where = instance_of_[static_cast<size_t>(a.definition)];
      const bool one = pair.units[0].size() == 1 && pair.units[1].size() == 1;
      const bool renamed = one && livehd::lec::canon_flop_name(spelled(a.name)) != livehd::lec::canon_flop_name(spelled(b.name));
      Row row{.status = "paired", .how = pair.structure && renamed ? "structure" : "name"};
      size_t compared = 0;
      typename Row::Side changed[2];
      for (const auto& at : a.at) {
        const auto it = where.find(at);
        if (it == where.end()) {
          continue;
        }
        ++compared;
        const auto fields = compare(fields_at(0, pair.units[0], at), fields_at(1, pair.units[1], it->second));
        if (differs(fields)) {
          ++row.instances_different;
          for (const int side : {0, 1}) {
            for (const auto u : pair.units[side]) {
              if (changed[side].paths.size() < kListed) {
                changed[side].paths.push_back(records_[side][record_at(side, u, side == 0 ? at : it->second)].path);
              }
            }
          }
        }
        if (compared == 1 || (row.instances_different == 1 && differs(fields))) {
          row.fields = fields;
        }
      }
      row.instances_compared = compared;
      const auto total = [&](int side) {
        size_t n = 0;
        for (const auto u : pair.units[side]) {
          n += units_[side][u].records.size();
        }
        return n;
      };
      const auto na = total(0), nb = total(1);
      summary.total[0] += na;
      summary.total[1] += nb;
      (row.how == "name" ? summary.name : summary.structure) += compared * pair.units[0].size();
      summary.only[0] += (a.at.size() - compared) * pair.units[0].size();
      summary.only[1] += b.at.size() > compared ? (b.at.size() - compared) * pair.units[1].size() : 0;
      summary.different += row.instances_different;
      if (row.instances_different == 0 && !renamed) {
        continue;
      }
      if (row.instances_different != 0) {
        row.ports = extra_ports(first(0, pair.units[0].front()), first(1, pair.units[1].front()));
      }
      row.side[0] = side_of(0, pair.units[0]);
      row.side[1] = side_of(1, pair.units[1]);
      if (row.instances_different != 0 && row.instances_different != compared) {  // name the ones that differ
        for (const int side : {0, 1}) {
          row.side[side].paths = std::move(changed[side].paths);
          row.side[side].more = row.instances_different * pair.units[side].size() > kListed;
        }
      }
      rows.push_back(std::move(row));
    }
  }

  // ---- candidates ---------------------------------------------------------------

  std::string reason_of(int side, const Unit& unit) const {
    if (unit.cells.empty() || !unit.why.empty()) {
      return std::string{unit.why};
    }
    return std::string{reason_text(decision(side, unit, unit.cells.front()).match)};
  }

  std::string reason_of(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) const {
    const auto ra = a.empty() ? std::string{} : reason_of(0, units_[0][a.front()]);
    const auto rb = b.empty() ? std::string{} : reason_of(1, units_[1][b.front()]);
    return ra.empty() || ra == rb ? rb : rb.empty() ? ra : std::format("a: {}; b: {}", ra, rb);
  }

  // Pieces of state the other side has no element for by design.
  bool implied(int side, const Unit& unit) {
    if (is_clock_gate(records_[side][unit.records.front()])) {
      summary.gates[side] += unit.records.size();
      return true;
    }
    if (unit.cells.empty()) {
      return false;
    }
    const auto all = [&](Match match) { return std::ranges::all_of(unit.cells, [&](auto c) { return decision(side, unit, c).match == match; }); };
    if (all(Match::bank_bit)) {
      summary.storage[side] += unit.records.size();
      return true;
    }
    if (all(Match::clock_gate)) {
      summary.gates[side] += unit.records.size();
      return true;
    }
    return false;
  }

  struct Open {
    uint32_t unit;
    std::vector<std::string> path;  // the instance around it
    std::string leaf, shape, name;
  };

  void propose() {
    std::vector<Open> open[2];
    for (const int side : {0, 1}) {
      for (uint32_t u = 0; u < units_[side].size(); ++u) {
        auto& unit = units_[side][u];
        if (unit.done) {
          continue;
        }
        if (!selected(side, u)) {
          hidden_[side].push_back(u);
          continue;
        }
        if (implied(side, unit)) {
          summary.total[side] += unit.records.size();
          unit.done = true;
          continue;
        }
        const auto& r = first(side, u);
        const auto path = below(r);
        const auto leaf = r.name.size() < path.size() ? r.name : path;
        open[side].push_back({.unit = u,
                              .path = components(std::string_view{path}.substr(0, path.size() - leaf.size())),
                              .leaf = join(components(leaf), "_"),
                              .shape = shape_of(r),
                              .name = path});
      }
    }
    using Key = std::function<std::string(int, const Open&)>;
    // Joins the open elements on a key: a 1:1 bucket is a candidate, and with
    // `groups` a larger one is a group.
    const auto on = [&](std::string_view how, bool groups, const Key& key) {
      std::map<std::string, std::vector<uint32_t>> buckets[2];
      for (const int side : {0, 1}) {
        for (const auto& o : open[side]) {
          if (auto text = key(side, o); !units_[side][o.unit].done && !text.empty()) {
            buckets[side][std::move(text)].push_back(o.unit);
          }
        }
      }
      for (const auto& [text, a] : buckets[0]) {
        const auto it = buckets[1].find(text);
        if (it != buckets[1].end() && (groups || (a.size() == 1 && it->second.size() == 1))) {
          candidate(how, a, it->second);
        }
      }
    };
    const auto place_of = [](const Open& o) { return join(o.path, "."); };
    on("path", false, [&](int, const Open& o) { return join(o.path, "_") + "_" + o.leaf; });
    by_hierarchy(open);
    by_similar_name(open);
    on("shape", true, [&](int, const Open& o) { return place_of(o) + "\n" + o.shape; });
    on("only-left", false, [&](int side, const Open& o) {
      const auto& unit = units_[side][o.unit];
      const bool memory = std::is_same_v<Record, Memory_record>;
      const bool reshaped = !unit.cells.empty() && decision(side, unit, unit.cells.front()).match == Match::kind;
      return memory || reshaped ? place_of(o) + "\n" : std::string{};
    });
    if constexpr (std::is_same_v<Record, Memory_record>) {
      on("shape", true, [&](int side, const Open& o) { return telling_shape(first(side, o.unit)) ? o.shape : std::string{}; });
    } else {
      on("shape", false, [&](int side, const Open& o) { return telling_shape(first(side, o.unit)) ? o.shape : std::string{}; });
      on("similar-name", true, [&](int, const Open& o) { return o.leaf + "\n" + o.shape; });
    }
  }

  // The same name under another hierarchy.
  void by_hierarchy(const std::vector<Open> (&open)[2]) {
    std::vector<std::vector<std::string>> paths[2];
    std::vector<std::string> leaves[2];
    std::vector<uint32_t> units[2];
    for (const int side : {0, 1}) {
      for (const auto& o : open[side]) {
        if (!units_[side][o.unit].done) {
          paths[side].push_back(o.path);
          leaves[side].push_back(o.leaf);
          units[side].push_back(o.unit);
        }
      }
    }
    for (const auto& [a, b] : pair_paths(paths[0], paths[1], leaves[0], leaves[1])) {
      candidate("hierarchy", {units[0][a]}, {units[1][b]});
    }
  }

  // Alike names of one shape: each scores the few elements that share its
  // rarest words, and two that are each other's only best become a candidate.
  void by_similar_name(const std::vector<Open> (&open)[2]) {
    constexpr size_t words = 3, readers = 32;
    constexpr double enough = 1.0 / 3;
    std::vector<uint32_t> units[2];
    std::vector<State_name_tokens> names[2];
    std::vector<const std::string*> shapes[2];
    absl::flat_hash_map<std::string, std::vector<uint32_t>> having[2];
    // `s12` and `3` are positions, not words.
    const auto is_word = [](const std::string& token) {
      const auto letters = std::ranges::count_if(token, [](unsigned char c) { return std::isalpha(c) != 0; });
      return letters > 1 || (letters == 1 && token.size() == 1);
    };
    for (const int side : {0, 1}) {
      for (const auto& o : open[side]) {
        if (units_[side][o.unit].done) {
          continue;
        }
        const auto id = static_cast<uint32_t>(units[side].size());
        units[side].push_back(o.unit);
        shapes[side].push_back(&o.shape);
        for (const auto& token : names[side].emplace_back(o.name).leaf) {
          if (is_word(token)) {
            having[side][token + "\n" + o.shape].push_back(id);
          }
        }
      }
    }
    struct Best {
      double score = 0;
      uint32_t id = 0;
      bool tie = false;
      void offer(double s, uint32_t other) {
        if (s > score) {
          *this = {s, other, false};
        } else if (s == score && other != id) {
          tie = true;
        }
      }
    };
    std::vector<Best> best[2] = {std::vector<Best>(units[0].size()), std::vector<Best>(units[1].size())};
    for (uint32_t a = 0; a < units[0].size(); ++a) {
      std::vector<const std::vector<uint32_t>*> lists;
      for (const auto& token : names[0][a].leaf) {
        if (const auto it = having[1].find(token + "\n" + *shapes[0][a]); it != having[1].end() && it->second.size() <= readers) {
          if (having[0].at(it->first).size() <= readers) {
            lists.push_back(&it->second);
          }
        }
      }
      std::ranges::sort(lists, {}, [](const auto* list) { return list->size(); });
      lists.resize(std::min(lists.size(), words));
      std::set<uint32_t> others;
      for (const auto* list : lists) {
        others.insert(list->begin(), list->end());
      }
      for (const auto b : others) {
        if (const double score = state_name_score(names[0][a], names[1][b]); score >= enough) {
          best[0][a].offer(score, b);
          best[1][b].offer(score, a);
        }
      }
    }
    for (uint32_t a = 0; a < units[0].size(); ++a) {
      if (const auto& to = best[0][a]; to.score > 0 && !to.tie && !best[1][to.id].tie && best[1][to.id].id == a) {
        candidate("similar-name", {units[0][a]}, {units[1][to.id]});
      }
    }
  }

  void candidate(std::string_view how, const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    for (const int side : {0, 1}) {
      for (const auto u : side == 0 ? a : b) {
        units_[side][u].done = true;
      }
    }
    const bool one = a.size() == 1 && b.size() == 1;
    if (one && is_array(first(0, a.front())) && is_array(first(1, b.front()))) {
      for (const int side : {0, 1}) {
        summary.arrays[side] += units_[side][side == 0 ? a.front() : b.front()].records.size();
      }
      return;
    }
    Row row{.status = one ? "candidate" : "group", .how = how, .reason = reason_of(a, b)};
    row.side[0] = side_of(0, a);
    row.side[1] = side_of(1, b);
    if (one) {
      ++summary.candidates;
      row.fields = compare(fields_of(first(0, a.front())), fields_of(first(1, b.front())));
      row.ports = extra_ports(first(0, a.front()), first(1, b.front()));
      summary.different += differs(row.fields);
    }
    for (const int side : {0, 1}) {
      summary.total[side] += row.side[side].count;
      summary.grouped[side] += one ? 0 : row.side[side].count;
    }
    rows.push_back(std::move(row));
  }

  void leftovers() {
    for (const int side : {0, 1}) {
      for (const auto u : hidden_[side]) {
        units_[side][u].done = true;
      }
      for (uint32_t u = 0; u < units_[side].size(); ++u) {
        const auto& unit = units_[side][u];
        if (unit.done) {
          continue;
        }
        if (is_array(first(side, u))) {
          summary.arrays[side] += unit.records.size();
          continue;
        }
        summary.total[side] += unit.records.size();
        (unit.lost ? summary.unlisted : summary.only)[side] += unit.records.size();
        Row row{.status = unit.lost ? "unlisted" : side == 0 ? "only_a" : "only_b", .reason = reason_of(side, unit)};
        row.side[side] = side_of(side, {u});
        rows.push_back(std::move(row));
      }
    }
    // State semdiff matched that no record stands for.
    constexpr bool memory = std::is_same_v<Record, Memory_record>;
    for (const auto& def : same_.definitions) {
      for (const int side : {0, 1}) {
        for (size_t i = 0; i < def->index[side].joined.size(); ++i) {
          const auto& d = (*def->index[side].cells)[i];
          if (d.is_mem == memory && def->index[side].joined[i] == 0 && (d.pair != 0 || d.open()) && filters_.empty()) {
            ++summary.unlisted[side];
            Row row{.status = "unlisted", .reason = "the inventory does not list it"};
            row.side[side] = {.paths = {std::format("{}.{}", def->name[side], spelled(d.name))}, .count = 1, .module = def->name[side], .src = {}};
            rows.push_back(std::move(row));
          }
        }
      }
    }
  }

  std::vector<uint32_t> hidden_[2];  // the filters leave them out
};

// ---- output ------------------------------------------------------------------

struct Report {
  std::string_view noun;  // memory | register
  std::string_view plural;
  std::vector<Row> rows;
  Summary summary;
  std::string top[2];
};

std::string row_json(const Report& report, const Row& row) {
  Tool_json j;
  j.w.StartObject();
  j.field("t", std::format("{}_diff", report.noun));
  j.number("schema_version", 1);
  j.field("record", std::string_view{row.instances ? "instances" : "state"});
  j.field("status", row.status);
  j.field("how", row.how);
  j.field("reason", row.reason);
  if (row.instances) {
    j.field("module", row.module);
  }
  for (const int side : {0, 1}) {
    const auto& s = row.side[side];
    j.key(side == 0 ? "a" : "b");
    if (s.count == 0) {
      j.w.Null();
      continue;
    }
    j.w.StartObject();
    j.number("count", s.count);
    j.list("paths", s.paths);
    if (!row.instances) {
      j.field("module", s.module);
      j.field("src", s.src);
    }
    j.w.EndObject();
  }
  if (!row.instances) {
    if (row.instances_compared != 0) {
      j.number("instances_compared", row.instances_compared);
      j.number("instances_different", row.instances_different);
    }
    j.key("fields");
    j.w.StartArray();
    for (const auto& f : row.fields) {
      j.w.StartObject();
      j.field("name", f.name);
      j.field("a", f.a == "?" ? std::string_view{} : std::string_view{f.a});
      j.field("b", f.b == "?" ? std::string_view{} : std::string_view{f.b});
      j.key("different");
      j.w.Bool(!f.note);
      j.w.EndObject();
    }
    j.w.EndArray();
    j.list("ports", row.ports);
  }
  j.w.EndObject();
  return j.buffer.GetString();
}

std::string summary_json(const Report& report) {
  const auto& s = report.summary;
  Tool_json j;
  j.w.StartObject();
  j.field("t", std::format("{}_diff", report.noun));
  j.number("schema_version", 1);
  j.field("record", std::string_view{"summary"});
  j.key("identical");
  j.w.Bool(report.rows.empty());
  j.field("a_top", report.top[0]);
  j.field("b_top", report.top[1]);
  j.number("a", s.total[0]);
  j.number("b", s.total[1]);
  j.number("by_name", s.name);
  j.number("by_structure", s.structure);
  j.number("by_storage", s.banks);
  j.number("candidates", s.candidates);
  j.number("grouped_a", s.grouped[0]);
  j.number("grouped_b", s.grouped[1]);
  j.number("only_a", s.only[0]);
  j.number("only_b", s.only[1]);
  j.number("different", s.different);
  j.number("unlisted_a", s.unlisted[0]);
  j.number("unlisted_b", s.unlisted[1]);
  j.number("storage_a", s.storage[0]);
  j.number("storage_b", s.storage[1]);
  j.number("clock_gates_a", s.gates[0]);
  j.number("clock_gates_b", s.gates[1]);
  j.number("arrays_a", s.arrays[0]);
  j.number("arrays_b", s.arrays[1]);
  j.w.EndObject();
  return j.buffer.GetString();
}

std::string_view how_text(const Row& row) {
  if (row.how == "path") {
    return "the same path";
  }
  if (row.how == "hierarchy") {
    return "the same name under another hierarchy";
  }
  if (row.how == "similar-name") {
    return row.status == "group" ? "the same name and shape" : "a similar name";
  }
  if (row.how == "shape") {
    return "the same shape";
  }
  return "the only one left in the module";
}

std::string row_text(const Report& report, const Row& row) {
  const auto list = [](const Row::Side& side) { return join(side.paths, " ") + (side.more ? " ..." : ""); };
  const auto& [a, b] = row.side;
  if (row.instances) {
    return row.status == "group" ? std::format("module {}: {} instances in a, {} in b, under other paths\n    a {}\n    b {}\n", row.module, a.count, b.count,
                                               a.count == 0 ? "-" : list(a), b.count == 0 ? "-" : list(b))
                                 : std::format("module {}: instance {} -> {}\n", row.module, a.paths.front(), b.paths.front());
  }
  std::string out;
  if (row.status == "group") {
    out = std::format("candidates: {} {} in a, {} in b, {}\n    a {}\n    b {}\n", a.count, a.count == 1 ? report.noun : report.plural, b.count, how_text(row),
                      list(a), list(b));
  } else if (a.count == 0 || b.count == 0) {
    const auto& side = a.count == 0 ? b : a;
    out = std::format("{} {}{}\n",
                      row.status == "unlisted" ? (a.count == 0 ? "unlisted in b" : "unlisted in a")
                      : row.status == "paired" ? (a.count == 0 ? "in b" : "in a")
                      : a.count == 0           ? "only in b"
                                               : "only in a",
                      list(side), side.count > 1 ? std::format("  ({} instances)", side.count) : "");
    if (!side.src.empty()) {
      out += std::format("    src {}\n", side.src);
    }
  } else {
    const auto same = a.paths == b.paths;
    out = std::format("{}{}{}", row.status == "candidate" ? "candidate " : "", list(a), same ? "" : " -> " + list(b));
    out += row.status == "candidate" ? std::format("  ({})", how_text(row)) : std::format("  (paired by {})", row.how);
    if (row.instances_compared > 1) {
      out += std::format(
          "  {} instances{}", row.instances_compared,
          row.instances_different != 0 && row.instances_different != row.instances_compared ? std::format(", {} differ", row.instances_different) : "");
    }
    out += '\n';
  }
  std::string fields;
  for (const auto& f : row.fields) {
    fields += std::format("{}{} {} -> {}", fields.empty() ? "    " : ", ", f.name, f.a, f.b);
  }
  out += fields.empty() ? "" : fields + '\n';
  for (const auto& port : row.ports) {
    out += std::format("    extra port in {}\n", port);
  }
  if (!row.reason.empty()) {
    out += std::format("    {}{}\n", row.how == "storage" ? "" : "reason: ", row.reason);
  }
  return out;
}

std::string summary_text(const Report& report) {
  const auto& s = report.summary;
  auto out = std::format("{}: {} in a ({}), {} in b ({}): {} paired by name, {} by structure", report.plural, s.total[0], report.top[0], s.total[1],
                         report.top[1], s.name, s.structure);
  if (s.banks != 0) {
    out += std::format(", {} by storage", s.banks);
  }
  out += std::format("; {} candidate pair(s)", s.candidates);
  if (s.grouped[0] + s.grouped[1] != 0) {
    out += std::format(", {}/{} in groups", s.grouped[0], s.grouped[1]);
  }
  out += std::format("; {} only in a, {} only in b; {} with different fields\n", s.only[0], s.only[1], s.different);
  const auto more = [&](const size_t (&count)[2], std::string_view what) {
    if (count[0] + count[1] != 0) {
      out += std::format("    {}/{} {}\n", count[0], count[1], what);
    }
  };
  more(s.unlisted, "not joined to a semdiff decision (unlisted)");
  more(s.storage, "of them are storage of a memory of the other side");
  more(s.gates, "of them are clock gates synthesis inserted");
  more(s.arrays, "combinational arrays, not state, left out");
  return out;
}

void print_report(const Options& opts, const Report& report, bool filtered) {
  const auto listed = std::min(report.rows.size(), tool_budget(opts));
  std::string out;
  const bool json = opts.diag_fmt == Diag_fmt::jsonl;
  for (size_t i = 0; i < listed; ++i) {
    out += json ? row_json(report, report.rows[i]) + '\n' : row_text(report, report.rows[i]);
  }
  out += json ? summary_json(report) + '\n' : summary_text(report);
  if (!json && report.rows.empty()) {
    const bool none = filtered && report.summary.total[0] + report.summary.total[1] == 0;
    out += none ? std::format("no {} selected\n", report.noun) : "identical\n";
  }
  std::fwrite(out.data(), 1, out.size(), stdout);
  std::fflush(stdout);
  if (listed != report.rows.size()) {
    std::print(stderr, "{} of {} {} differences listed; raise --max (0 = unlimited)\n", listed, report.rows.size(), report.noun);
  }
}

// ---- input -------------------------------------------------------------------

Typed_path design_input(const std::string& arg) {
  const auto colon = arg.find(':');
  if (arg.starts_with("verilog:") || arg.starts_with("pyrope:")) {
    return {arg.substr(0, colon), arg.substr(colon + 1)};
  }
  if (tool_input_kind(arg) == "lg") {
    return {"lg", arg.substr(colon + 1)};
  }
  return {arg.ends_with(".prp") ? "pyrope" : "verilog", arg};
}

// The module to compare of one side: the given one, or the only one nobody instantiates.
std::string pick_top(const Eprp_var& var, const std::string& want, std::string_view side) {
  Tool_graphs graphs;
  std::vector<std::string> names;
  for (const auto& graph : var.graphs) {
    if (graph) {
      graphs.push_back(graph);
      names.emplace_back(graph->get_name());
    }
  }
  if (want.empty()) {
    const auto roots = tool_roots(graphs);
    return roots.size() == 1 ? std::string{roots.front()->get_name()} : std::string{};
  }
  const auto name = resolve_top_name(names, want, "lhd.tool");
  if (name.empty()) {
    throw Lhd_error{"config", std::format("tool diff: top '{}' not found in {}", want, side), "name the two tops with --ref-top and --impl-top"};
  }
  return name;
}

Tool_graphs roots_of(const Eprp_var& var, const std::string& top) {
  Tool_graphs graphs;
  for (const auto& graph : var.graphs) {
    if (graph && (top.empty() || graph->get_name() == top)) {
      graphs.push_back(graph);
    }
  }
  return top.empty() ? tool_roots(graphs) : graphs;
}
}  // namespace

std::string state_diff_command(const Options& opts, bool registers, bool memories) {
  const auto readable = [](const std::string& kind) { return kind == "lg" || kind == "verilog" || kind == "pyrope"; };
  if ((!registers && !memories) || opts.quiet || !readable(opts.ref_kind) || !readable(opts.impl_kind)) {
    return {};
  }
  const auto quoted = [](const std::string& text) {
    const bool plain
        = std::ranges::all_of(text, [](unsigned char c) { return std::isalnum(c) != 0 || std::string_view{"_-./:=,+@%"}.contains(static_cast<char>(c)); });
    if (plain) {
      return text;
    }
    std::string out = "'";
    for (const char c : text) {
      out += c == '\'' ? std::string{"'\\''"} : std::string(1, c);
    }
    return out + "'";
  };
  std::string out = std::format("lhd tool diff {} {}", quoted(opts.ref_kind + ":" + opts.ref_path), quoted(opts.impl_kind + ":" + opts.impl_path));
  out += memories ? " --memory" : "";
  out += registers ? " --register" : "";
  out += opts.tool_keep_hierarchy ? " --keep-hierarchy" : "";
  for (const auto& [flag, top] : {
           std::pair{     "--top",      opts.top},
           std::pair{ "--ref-top",  opts.ref_top},
           std::pair{"--impl-top", opts.impl_top}
  }) {
    if (!top.empty()) {
      out += std::format(" {} {}", flag, quoted(top));
    }
  }
  for (const auto& lib : opts.libs) {
    out += std::format(" --lib {}", quoted(lib.kind + ":" + lib.path));
  }
  return out;
}

void tool_state_diff(Options& opts, Result& res, const std::vector<std::string>& args) {
  if (opts.tool_match || opts.tool_structural) {
    throw Lhd_error{"usage", "tool diff --memory and --register do not combine with --structural or --match", "pick one mode"};
  }
  if (!opts.tool_attr.empty() || !opts.tool_target.empty()) {
    throw Lhd_error{"usage", "tool diff --memory and --register do not take --attr or --target", "filter on the record fields instead"};
  }
  std::vector<Typed_path> inputs;
  std::vector<Tool_filter> memory_filters, register_filters;
  for (const auto& arg : args) {
    const auto separator = arg.find_first_of(":=<>~");
    const auto field = std::string_view{arg}.substr(0, separator);
    const bool filter = separator != std::string::npos && (kTool_memory_fields.known(field) || kTool_register_fields.known(field));
    const auto kind = filter ? std::string{} : tool_input_kind(arg);
    if (kind == "ln") {
      throw Lhd_error{"usage", "tool diff --memory and --register read lg: libraries or .prp/.v/.sv sources",
                      "compile the ln: units with --emit-dir lg:DIR first"};
    }
    if (kind.empty()) {
      memory_filters.push_back(parse_tool_filter(arg, kTool_memory_fields));
      register_filters.push_back(parse_tool_filter(arg, kTool_register_fields));
    } else {
      inputs.push_back(design_input(arg));
    }
  }
  for (const auto& in : opts.ins) {
    if (in.kind == "lg") {
      inputs.push_back(in);
    }
  }
  if (inputs.size() != 2) {
    throw Lhd_error{"usage", "tool diff --memory and --register compare exactly two designs",
                    "e.g. `lhd tool diff lg:gold lg:net --memory --register --top m`; compile a design of several files to lg: first"};
  }
  const auto models = load_cell_models(opts);

  auto side_opts = opts;
  side_opts.quiet = true;
  // A comparison of state proves nothing about the design.
  side_opts.sets.emplace_back("compile.formal.mode", "none");
  Eprp_var var[2];
  for (const int side : {0, 1}) {
    const auto& in = inputs[static_cast<size_t>(side)];
    if (in.kind == "lg") {
      check_lg_input_dir(in.path);
    }
    load_side_graphs(side_opts, res, in.kind, in.path, side == 0 ? "ref" : "impl", var[side]);
    if (res.status != "pass") {
      return;
    }
  }
  opts.workdir = side_opts.workdir;
  opts.workdir_scratch = side_opts.workdir_scratch;

  auto a_top = pick_top(var[0], !opts.ref_top.empty() ? opts.ref_top : opts.top, "a");
  // A reference top alone names both sides, whatever file each is in.
  const auto b_want = !opts.impl_top.empty() ? opts.impl_top : !opts.top.empty() ? opts.top : opts.ref_top.substr(opts.ref_top.rfind('.') + 1);
  auto b_top = pick_top(var[1], b_want, "b");
  if (a_top.empty() != b_top.empty()) {
    throw Lhd_error{"config", std::format("tool diff: {} has several tops", a_top.empty() ? "a" : "b"), "name the two tops with --ref-top and --impl-top"};
  }
  side_opts.top.clear();
  side_opts.ref_top = a_top;
  side_opts.impl_top = b_top;
  side_opts.tool_hier = -1;  // applied to the comparison

  collapse_side_fluid_flops(side_opts, var[0], var[1]);
  std::vector<Memory_record> memories[2];
  std::vector<Register_record> registers[2];
  Definitions below[2];
  for (const int side : {0, 1}) {
    const auto roots = roots_of(var[side], side == 0 ? a_top : b_top);
    below[side] = definitions_below(roots);
    // Both, whatever is asked for: a memory can pair with a register.
    memories[side] = memory_inventory(side_opts, roots, /*scopes=*/true);
    registers[side] = register_inventory(side_opts, roots, models, /*scopes=*/true);
  }
  const auto variants = pair_variants(side_opts, var[0], var[1]);
  // Dissolving two independently partitioned designs can turn a top
  // comparison into a flat graph of the entire chip. In hierarchical
  // mode leave one-sided descendants visible in the inventory and let
  // the candidate search explain them without asserting a pairing.
  absl::flat_hash_set<std::string> absorbed;
  if (!opts.tool_keep_hierarchy) {
    absorbed = dissolve_missing_instances(side_opts, var[0], var[1], variants);
  } else if (!models.empty()) {
    throw Lhd_error{"usage", "--keep-hierarchy cannot inline --lib cell models", "omit --keep-hierarchy for mapped netlists"};
  }
  auto same = match_state(pair_semdiff_definitions(side_opts, var[0], var[1], absorbed, variants), below, !models.empty());

  Comparison memory(std::move(memories[0]), std::move(memories[1]), same, opts, memory_filters, &memory_filter_record);
  Comparison registered(std::move(registers[0]), std::move(registers[1]), same, opts, register_filters, &register_filter_record);
  memory.join_decisions();
  registered.join_decisions();
  const auto report = [&](std::string_view noun, std::string_view plural, auto& comparison, const auto& other, const auto& filters) {
    comparison.run(other);
    Report out{
        .noun = noun, .plural = plural, .rows = std::move(comparison.rows), .summary = comparison.summary, .top = {a_top, b_top}
    };
    if (a_top.empty()) {
      out.top[0] = out.top[1] = "all roots";
    }
    print_report(opts, out, !filters.empty() || opts.tool_hier >= 0);
  };
  if (opts.tool_diff_memory) {
    report("memory", "memories", memory, registered, memory_filters);
  }
  if (opts.tool_diff_register) {
    report("register", "registers", registered, memory, register_filters);
  }
}
}  // namespace lhd
