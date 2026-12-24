// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// `lhd tool memory`: the memories of a compiled design, one record per instance.
//
// A property the graph does not establish is null (`?` in the table), never a
// guess. Nets are followed through instance ports, so two ports on one net
// have one address id wherever the hierarchy puts them.

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <print>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "bit_facts.hpp"
#include "control_nets.hpp"
#include "hlop/memory_init.hpp"
#include "lhd_kernel_internal.hpp"
#include "lhd_tool_inventory.hpp"
#include "liberty_dff.hpp"
#include "memory_module.hpp"
#include "memory_view.hpp"
#include "node_util.hpp"

namespace lhd {
namespace {
namespace fs = std::filesystem;
namespace gu = livehd::graph_util;
using Node = hhds::Occurrence_node;
using Pin = hhds::Occurrence_pin;
using Record = Memory_record;
using Port = Memory_port;
using Address = Memory_address;
using Json = Tool_json;

// `bank__li3`, `gen[3]` -> `bank`, `gen`: the copies of one declaration.
std::string without_index(std::string_view name) {
  std::string out;
  const auto digits = [&](size_t i) {
    const auto first = i;
    while (i < name.size() && name[i] >= '0' && name[i] <= '9') {
      ++i;
    }
    return i - first;
  };
  for (size_t i = 0; i < name.size();) {
    if (name.substr(i).starts_with("__li")) {
      const auto n = digits(i + 4);
      if (const auto rest = name.substr(i + 4 + n); n != 0 && (rest.empty() || rest.starts_with('.') || rest.starts_with("__li"))) {
        i += 4 + n;
        continue;
      }
    } else if (name[i] == '[') {
      const auto n = digits(i + 1);
      if (n != 0 && i + 1 + n < name.size() && name[i + 1 + n] == ']') {
        i += n + 2;
        continue;
      }
    }
    out += name[i++];
  }
  return out;
}

// The same for the copies of a Verilog generate loop, which the reader names
// `bk_0_u` (`bk[0].u`) and `mem`, `mem_s1`, `mem_s2`. A name of the source can
// look like that too: only the copies of one Verilog location compare by it.
std::string without_copy(std::string_view name) {
  const auto base = without_index(name);
  std::string out;
  const auto ends = [&](size_t i) { return i == base.size() || base[i] == '.'; };
  for (size_t i = 0; i < base.size();) {
    if (base[i] == '_' && !out.empty() && out.back() != '.') {
      const bool unique = i + 1 < base.size() && base[i + 1] == 's';
      const auto first = i + (unique ? 2 : 1);
      const auto last = std::min(base.find_first_not_of("0123456789", first), base.size());
      if (last > first && (ends(last) || (!unique && base[last] == '_'))) {
        i = last;
        continue;
      }
    }
    out += base[i++];
  }
  return out;
}

// The longest common prefix of dotted names, in whole components.
std::string common_prefix(const std::string& a, const std::string& b) {
  size_t end = 0;
  for (size_t i = 0;; ++i) {
    const bool enda = i == a.size(), endb = i == b.size();
    if ((enda || a[i] == '.') && (endb || b[i] == '.')) {
      end = i;
    }
    if (enda || endb || a[i] != b[i]) {
      return a.substr(0, end);
    }
  }
}

class Inventory : private Instance_names {
public:
  Inventory(const Options& opts, std::string liberty, bool scopes) : opts_(opts), liberty_(std::move(liberty)), scopes_(scopes) {
    if (!liberty_.empty()) {
      for (auto& cell : livehd::liberty::scan_memory_cells(liberty_)) {
        auto name = cell.name;
        macros_.emplace(std::move(name), std::move(cell));
      }
    }
    read_generated_macros();
  }

  std::vector<Record> run(const Tool_graphs& roots) {
    std::vector<const hhds::Graph*> graphs;
    for (const auto& root : roots) {
      graphs.push_back(root.get());
    }
    const Control_nets controls(graphs);
    controls_ = &controls;
    // The registers of a lowered array are its content, not design state.
    auto policy = [](const hhds::Instance_site& site) { return is_lowered(site.base_node()) ? hhds::Instance_action::opaque : hhds::Instance_action::descend; };
    for (const auto& root : roots) {
      root_ = root.get();
      for (const auto& node : root->occurrences(policy).nodes()) {
        const auto op = gu::type_op_of(node.base_node());
        if (op == Ntype_op::Memory) {
          add_memory(node);
        } else if (op == Ntype_op::Sub && !node.is_loop_subnode()) {
          add_instance(node);
        }
      }
    }
    std::ranges::stable_sort(records_, before_in_path, &Record::path);
    group_banks();
    group_replicas();
    number_addresses();
    if (opts_.tool_hier >= 0) {
      std::erase_if(records_, [&](const Record& r) { return r.level > opts_.tool_hier; });
    }
    return std::move(records_);
  }

private:
  const Options& opts_;
  std::string liberty_;
  bool scopes_ = false;
  std::map<std::string, livehd::liberty::Memory_cell, std::less<>> macros_;
  struct Generated {
    int64_t bits = 0, size = 0;
  };
  std::map<std::string, Generated, std::less<>> generated_;
  std::map<std::string, bool, std::less<>> logic_cell_;  // definitions a given Liberty describes as ordinary cells
  const Control_nets* controls_ = nullptr;
  std::vector<Record> records_;
  // Value numbering: one id per net, and per wiring that computes the same value.
  absl::flat_hash_map<Pin, int> value_of_pin_;
  std::map<std::string, int> value_of_text_;
  std::map<int, int> address_ids_;

  static bool is_lowered(const hhds::Node_class& site) {
    if (site.get_subnode_gid() == hhds::Gid_invalid) {
      return false;
    }
    const auto body = site.get_subnode_graph();
    if (!body || !body->get_input_node().attr(livehd::attrs::memory_module).has()) {
      return false;
    }
    return std::ranges::none_of(body->body().nodes(), [](const auto& node) { return gu::type_op_of(node) == Ntype_op::Memory; });
  }

  // <workdir>/synth/sram.txt: the shape of the macros `synth.memory=sram` generated.
  void read_generated_macros() {
    if (opts_.workdir.empty() || opts_.workdir_scratch) {
      return;
    }
    std::ifstream table(fs::path(opts_.workdir) / "synth" / "sram.txt");
    std::string line;
    std::getline(table, line);
    while (std::getline(table, line)) {
      std::istringstream fields(line);
      std::string name;
      Generated macro;
      if (fields >> name >> macro.bits >> macro.size) {
        generated_[name] = macro;
      }
    }
  }

  // ---- values --------------------------------------------------------------

  int text_value(const std::string& text) { return value_of_text_.emplace(text, static_cast<int>(value_of_text_.size())).first->second; }

  int value(const std::vector<Pin>& drivers, int depth = 0) {
    if (drivers.size() == 1) {
      return value(drivers.front(), depth);
    }
    std::string text = "all";
    for (const auto& driver : drivers) {
      text += std::format(",{}", value(driver, depth));
    }
    return text_value(text);
  }

  // Two pins with one id carry the same value. Different ids: not known to be the same.
  int value(const Pin& pin, int depth = 0) {
    if (pin.is_const()) {
      return text_value("c" + gu::const_of(pin.base_pin()).to_pyrope());
    }
    if (const auto index = loop_index(pin)) {
      return text_value("c" + Dlop::create_integer(*index)->to_pyrope());
    }
    if (const auto it = value_of_pin_.find(pin); it != value_of_pin_.end()) {
      return it->second;
    }
    const auto leaf = text_value(std::format("p{}", value_of_pin_.size()));
    value_of_pin_.emplace(pin, leaf);  // also what a combinational cycle comes back to
    constexpr int max_depth = 6;
    const auto base = pin.base_pin();
    if (depth >= max_depth || gu::is_graph_input_pin(base) || !Ntype::is_comb(gu::type_op_of(base.get_master_node()))) {
      return leaf;
    }
    auto text = std::format("{}:{}:{}:{}", Ntype::get_name(gu::type_op_of(base.get_master_node())), pin.get_port_id(), gu::bits_of(base), gu::is_unsign(base));
    for (const auto& sink : pin.get_master_node().inp_sorted_pins()) {
      text += std::format(";{}={}", sink.get_port_id(), value(drivers_of(sink), depth + 1));
    }
    const auto id = text_value(text);
    value_of_pin_[pin] = id;
    return id;
  }

  static std::vector<Pin> drivers_of(const Pin& sink) {
    const auto range = sink.get_driver_pins();
    return {range.begin(), range.end()};
  }
  static std::optional<Pin> driver_of(const std::map<hhds::Port_id, Pin>& sinks, hhds::Port_id pid) {
    const auto it = sinks.find(pid);
    if (it == sinks.end()) {
      return std::nullopt;
    }
    auto drivers = drivers_of(it->second);
    return drivers.size() == 1 ? std::optional{drivers.front()} : std::nullopt;
  }
  static std::map<hhds::Port_id, Pin> sinks_of(const Node& node) {
    std::map<hhds::Port_id, Pin> sinks;
    for (const auto& sink : node.inp_sorted_pins()) {
      sinks.emplace(sink.get_port_id(), sink);
    }
    return sinks;
  }

  static bool is_wiring(Ntype_op op) { return op == Ntype_op::Concat || op == Ntype_op::Get_mask || op == Ntype_op::Set_mask || op == Ntype_op::Sext; }

  // Whether every bit comes straight from a register. nullopt: a bit comes from
  // outside the design or from a cell without a body.
  std::optional<bool> from_register(const Pin& pin, int depth = 0) {
    const auto base = pin.base_pin();
    if (gu::is_graph_input_pin(base)) {
      return loop_index(pin) ? std::optional{false} : std::nullopt;
    }
    const auto op = gu::type_op_of(base.get_master_node());
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop) {
      return true;
    }
    if (op == Ntype_op::Sub) {
      return std::nullopt;
    }
    if (!is_wiring(op) || depth > 8) {
      return false;
    }
    std::optional<bool> all = true;
    bool any = false;
    for (const auto& sink : pin.get_master_node().inp_sorted_pins()) {
      for (const auto& driver : drivers_of(sink)) {
        if (driver.is_const()) {
          continue;
        }
        any = true;
        const auto one = from_register(driver, depth + 1);
        if (one == false) {
          return false;
        }
        all = one && all ? all : std::nullopt;
      }
    }
    return any ? all : std::optional{false};
  }

  // Whether every reader is the data input of a register; `used` says whether there is a reader.
  std::optional<bool> to_register(const Pin& pin, bool& used, int depth = 0) {
    std::optional<bool> all = true;
    for (const auto& edge : pin.out_edges()) {
      used = true;
      const auto sink = edge.sink;
      const auto node = sink.get_master_node();
      const auto op = gu::type_op_of(node.base_node());
      std::optional<bool> one = false;
      if (node.is_output_node() || op == Ntype_op::Sub) {
        one = std::nullopt;
      } else if (op == Ntype_op::Flop || op == Ntype_op::Fflop) {
        one = sink.get_port_id() == Ntype::get_sink_pid(op, "din");
      } else if (is_wiring(op) && depth <= 8) {
        bool read = false;
        for (const auto& out : node.out_sorted_pins()) {
          one = to_register(out, read, depth + 1);
        }
      }
      if (one == false) {
        return false;
      }
      all = one && all ? all : std::nullopt;
    }
    return used ? all : std::nullopt;
  }

  std::optional<Address> address_of(const std::vector<Pin>& drivers) {
    if (drivers.empty()) {
      return std::nullopt;
    }
    Address address;
    address.id = address_ids_.emplace(value(drivers), static_cast<int>(address_ids_.size())).first->second;
    if (drivers.size() != 1) {
      address.net = "?";
      return address;
    }
    const auto& pin = drivers.front();
    if (pin.is_const()) {
      address.constant = gu::const_of(pin.base_pin()).to_pyrope();
    } else if (const auto index = loop_index(pin)) {
      address.constant = std::to_string(*index);
    }
    address.net = address.constant ? *address.constant : net_name(pin);
    address.registered = address.constant ? std::optional{false} : from_register(pin);
    return address;
  }

  // ---- write lanes ---------------------------------------------------------

  // Whether the operators between the enable and the nets it reads say what each lane does.
  static bool lanes_are_structural(const hhds::Pin_class& pin, int depth = 0) {
    if (pin.is_const() || gu::is_graph_input_pin(pin) || gu::bits_of(pin) == 1) {
      return true;
    }
    const auto node = pin.get_master_node();
    const auto op = gu::type_op_of(node);
    if (!Ntype::is_comb(op)) {
      return true;
    }
    const auto operands = [&](auto&& accept) {
      for (const auto& sink : node.inp_sorted_pins()) {
        for (const auto& driver : sink.get_driver_pins()) {
          if (!accept(sink.get_port_id(), driver)) {
            return false;
          }
        }
      }
      return true;
    };
    if (depth > 12) {
      return false;
    }
    switch (op) {
      case Ntype_op::And:
      case Ntype_op::Or:
      case Ntype_op::Not:
      case Ntype_op::Mux:
      case Ntype_op::Hotmux:
      case Ntype_op::Concat:
      case Ntype_op::Get_mask:
      case Ntype_op::Set_mask:
      case Ntype_op::Sext    : return operands([&](auto, const auto& driver) { return lanes_are_structural(driver, depth + 1); });
      case Ntype_op::SHL:
        return operands([&](auto pid, const auto& driver) {
          return pid == Ntype::get_sink_pid(Ntype_op::SHL, "b") ? driver.is_const() : lanes_are_structural(driver, depth + 1);
        });
      case Ntype_op::Mult: {  // `cond * K`, the spelling of `cond ? K : 0`
        return operands([&](auto, const auto& driver) { return driver.is_const() || gu::bits_of(driver) == 1; });
      }
      default: return false;
    }
  }

  // The lanes a write is not proven to leave alone.
  std::optional<std::vector<int>> lanes_of(const std::optional<Pin>& enable, int64_t count) {
    std::vector<int> lanes;
    if (count == 1 || !enable) {
      for (int i = 0; i < count; ++i) {
        lanes.push_back(i);
      }
      return lanes;
    }
    const auto base = enable->base_pin();
    std::vector<hhds::Node_class> instances;
    if (const auto steps = steps_of(enable->path());
        !steps.empty() && !steps.back().ordinal && (gu::is_graph_input_pin(base) || gu::type_op_of(base.get_master_node()) != Ntype_op::Sub)) {
      instances.push_back(site_of(steps.back()).node);
    }
    const auto zero = livehd::synth::bit_facts::known_zero_bits(base, static_cast<int>(count), instances);
    for (int i = 0; i < count; ++i) {
      if (!zero[static_cast<size_t>(i)]) {
        lanes.push_back(i);
      }
    }
    if (static_cast<int64_t>(lanes.size()) == count && !lanes_are_structural(base)) {
      return std::nullopt;
    }
    return lanes;
  }

  // ---- records -------------------------------------------------------------

  void access_source(Port& port, const std::vector<gu::Memory_port_sources::Site>& sites, const Record& r, std::initializer_list<hhds::Pin_class> drivers) {
    for (const auto& site : sites) {
      port.source.push_back(site_text(site.file, site.line, site.column));
    }
    if (!port.source.empty()) {
      return;
    }
    // No access was recorded: the logic behind the port is the closest thing,
    // unless it is only what the reader made for the declaration.
    for (const auto& pin : drivers) {
      if (pin.is_invalid() || pin.is_const() || gu::is_graph_input_pin(pin)) {
        continue;
      }
      if (const auto text = span_text(gu::source_span_of(pin.get_master_node())); !text.empty() && text != r.src) {
        port.source.push_back(text);
        port.derived = true;
        return;
      }
    }
  }

  static void whole_sources(Record& r, const gu::Memory_port_sources& sources) {
    for (const auto& site : sources.of(gu::Memory_port_sources::whole_read_block)) {
      r.reads_all_src.push_back(site_text(site.file, site.line, site.column));
    }
    for (const auto& site : sources.of(gu::Memory_port_sources::whole_store_block)) {
      r.writes_all_src.push_back(site_text(site.file, site.line, site.column));
    }
  }

  static std::string ordering_of(const std::vector<std::pair<std::optional<bool>, std::optional<bool>>>& row) {
    if (row.empty()) {
      return {};
    }
    size_t news = 0, undefined = 0;
    for (const auto& [fwd, undef] : row) {
      if (!fwd || !undef) {
        return "unknown";
      }
      news += *fwd;
      undefined += *undef;
    }
    return news == row.size() ? "fwd" : undefined == row.size() ? "none" : news + undefined == 0 ? "old" : undefined == 0 ? "program" : "mixed";
  }

  Record new_record(const hhds::Node_class& named, const Steps& parent) {
    Record r;
    const auto name = gu::logical_hier_name(gu::default_instance_name(named));
    const auto [logical, physical] = path_name(parent);
    r.name = name;
    r.parent = in_root(logical);
    r.path = std::format("{}.{}", r.parent, name);
    r.physical_path = std::format("{}.{}", in_root(physical), name);
    if (r.physical_path == r.path) {
      r.physical_path.clear();
    }
    r.src = span_text(gu::source_span_of(named));
    if (!r.src.empty()) {
      r.declaration = declaration_of(named, name, parent) + r.src;
    }
    r.module = named.get_graph()->get_name();
    if (scopes_) {
      r.scopes = scopes_of(parent, named.get_graph(), name);
    }
    if (const auto spec = named.attr(livehd::attrs::memory_spec); spec.has()) {
      r.spec = declared_text(gu::Memory_spec::parse(spec.get()));
    }
    return r;
  }

  // What the copies and the fields of one array have in common: the calls around
  // it, by source and name, and its own name.
  std::string declaration_of(const hhds::Node_class& named, const std::string& name, const Steps& parent) {
    const auto common = [](std::string_view text, const hhds::Source_span& span) {
      return span.file.empty() || span.file.ends_with(".prp") ? without_index(text) : without_copy(text);
    };
    std::string out(root_->get_name());
    for (const auto& step : parent) {
      const auto& site = site_of(step);
      const auto span = gu::source_span_of(site.node);
      out += std::format("\n{}\t{}", span_text(span), common(site.logical, span));
    }
    const auto span = gu::source_span_of(named);
    std::string array;
    if (gu::type_op_of(named) == Ntype_op::Memory) {
      array = common(name, span);
      array.resize(std::min(array.find('.'), array.size()));  // the rest are the fields of an entry
    } else {
      // Flattening puts the instances of a netlist in the name, without their source.
      const auto leaf = name.rfind('.');
      array = leaf == std::string::npos ? common(name, span) : without_index(std::string_view{name}.substr(0, leaf));
    }
    return std::format("{}\n{}\n", out, array);
  }

  // What the source promised, without what the passes noted next to it.
  static std::string declared_text(gu::Memory_spec spec) {
    spec.split_lanes.clear();
    spec.checked = false;
    auto text = spec.text();
    if (!text.empty()) {
      text.pop_back();
    }
    return text;
  }

  void finish(Record&& r, const Steps& parent) {
    // Which writes share an address.
    std::set<int> write_addresses;
    for (const auto& port : r.ports) {
      if (port.reset || !port.kind.contains('w') || !port.address) {
        continue;
      }
      write_addresses.insert(port.address->id);
      auto it = std::ranges::find(r.write_groups, port.address->id, &Write_group::address);
      if (it == r.write_groups.end()) {
        r.write_groups.push_back(Write_group{.address = port.address->id});
        it = std::prev(r.write_groups.end());
      }
      it->ports.push_back(port.index);
      it->accesses += port.derived ? 0 : port.source.size();
      if (!port.lanes) {
        it->lanes_known = false;
        continue;
      }
      for (const int lane : *port.lanes) {
        if (std::ranges::find(it->lanes, lane) != it->lanes.end()) {
          it->disjoint = false;
        } else {
          it->lanes.push_back(lane);
        }
      }
      std::ranges::sort(it->lanes);
    }
    for (auto& port : r.ports) {
      port.shared_address = port.kind == "r" && port.address && !port.address->constant && write_addresses.contains(port.address->id);
    }
    r.level = level_of(parent);
    records_.push_back(std::move(r));
  }

  // The identity of what a write port does, for the replica proof.
  std::string write_text(const Port& p) const {
    return std::format("|{}:{}:{}:{}", p.address ? p.address->id : -1, p.din.value_or(-1), p.enable.value_or(-1), p.clock);
  }

  void add_memory(const Node& node) {
    const auto mem = node.base_node();
    const auto view = gu::memory_view(mem);
    const auto pid = [](std::string_view name) { return Ntype::get_sink_pid(Ntype_op::Memory, name); };
    // A memory in a module of its own goes by the name of that instance.
    const bool enclosed = mem.get_graph()->get_input_node().attr(livehd::attrs::memory_module).has() && !node.path().steps().empty();
    const auto parent = enclosed ? around(node) : steps_of(node.path());
    Record r = new_record(enclosed ? site_of(node.path().steps().back()).node : mem, parent);
    const auto known = [](int64_t value) { return value > 0 ? std::optional{value} : std::nullopt; };
    r.depth = known(view.size);
    r.width = known(view.bits);
    r.lanes = view.wensize;
    r.reads_all = view.read_all;
    r.writes_all = !view.update.is_invalid();
    whole_sources(r, view.sources);
    if (enclosed && scopes_) {
      r.scopes.insert(r.scopes.begin(), {mem.get_graph(), gu::logical_hier_name(gu::default_instance_name(mem))});
    }
    if (enclosed && r.spec.empty()) {
      r.spec = declared_text(view.spec);
    }

    // Contents at power-on and at reset.
    r.initial = view.initial.is_invalid() ? "none" : view.initial.is_const() ? "constant" : "runtime";
    std::optional<hlop::Memory_image> image;
    if (!view.initial.is_invalid() && view.initial.is_const() && !gu::const_of(view.initial).is_integer()) {
      image = hlop::memory_image(gu::const_of(view.initial).to_string());
    }
    if (image) {
      r.initial = "file";
      r.preload = image->path;
    }
    r.realization = view.is_array() ? kArray : image ? kPreloaded : kInferred;
    // Macro generation encloses the memory in a copy of the netlist: the name of that module tells which one.
    const auto key = enclosed ? std::string(mem.get_graph()->get_name()) : "_" + livehd::synth::memory_instance_key(mem);
    for (const auto& [name, macro] : generated_) {
      if (name.ends_with(key) && macro.bits == view.bits && macro.size == view.size) {
        r.realization = kMacro;
        r.macro = name;
      }
    }

    const auto sinks = sinks_of(node);
    const auto port_driver
        = [&](int block, std::string_view name) { return driver_of(sinks, static_cast<hhds::Port_id>(block * Ntype::Memory_port_stride + pid(name))); };
    const auto is_reset = [&](const hhds::Pin_class& pin) { return controls_->is_active_reset(pin); };
    const auto resets = gu::reset_writes(view, is_reset);
    if (const auto reset = driver_of(sinks, pid("reset")); reset && !(reset->is_const() && reset->is_known_false())) {
      const auto async = mem.attr(livehd::attrs::memory_async_reset);
      r.reset = async.has() && async.get() != 0 ? "async" : "sync";
      r.reset_net = net_name(*reset);
    } else if (const auto when = driver_of(sinks, pid("update_enable")); when && gu::is_whole_reset(view, is_reset)) {
      r.reset = "sync";
      r.reset_net = net_name(*when);
      r.writes_all = false;  // that write is the reset, not an access
      r.writes_all_src.clear();
    } else {
      r.reset = std::ranges::contains(resets, true) ? "entry-writes" : "none";
    }

    const auto clock_text = [&](int block) {
      auto clock = port_driver(block, "clock_pin");
      if (!clock) {
        for (const auto& [sink_pid, sink] : sinks) {
          if (sink_pid % Ntype::Memory_port_stride == pid("clock_pin")) {
            clock = driver_of(sinks, sink_pid);
            break;
          }
        }
      }
      return clock ? net_name(*clock) : std::string{};
    };
    const std::string_view edge = view.posclk == Ntype::Memory_posclk_mixed ? "mixed" : view.posclk == 0 ? "negedge" : "posedge";
    const auto add_clock = [&](const std::string& clock) {
      if (!clock.empty() && !view.is_array() && std::ranges::find(r.clocks, clock, &std::pair<std::string, std::string>::first) == r.clocks.end()) {
        r.clocks.emplace_back(clock, edge);
      }
    };
    std::map<hhds::Port_id, Pin> outs;
    for (const auto& out : node.out_sorted_pins()) {
      outs.emplace(out.get_port_id(), out);
    }
    r.replica_key
        = std::format("{}/{}x{}/{}/{}/{}/{}", r.parent, view.size, view.bits, view.wensize, view.type == Ntype::Memory_type_array, edge, r.reset_net + r.reset);
    bool replicable = view.update.is_invalid() && (!view.writes.empty() || r.initial == "constant");
    if (const auto it = sinks.find(pid("initial")); it != sinks.end()) {
      r.replica_key += std::format("/{}", value(drivers_of(it->second)));
    }

    std::vector<bool> user_write;
    for (const auto& w : view.writes) {
      Port port{.kind = "w", .index = w.ordinal};
      const auto enable = port_driver(w.block, "enable");
      port.address = address_of(drivers_of(sinks.at(static_cast<hhds::Port_id>(w.block * Ntype::Memory_port_stride + pid("addr")))));
      port.enable = enable ? std::optional{value(*enable)} : std::nullopt;
      const auto din = port_driver(w.block, "din");
      port.din = din ? std::optional{value(*din)} : std::nullopt;
      port.clock = clock_text(w.block);
      add_clock(port.clock);
      port.reset = resets[static_cast<size_t>(w.ordinal)];
      port.lanes = lanes_of(enable, view.wensize);
      access_source(port, view.sources.of(w.block), r, {w.addr, w.enable, w.din});
      r.replica_key += write_text(port);
      replicable = replicable && port.address && port.din;
      user_write.push_back(!port.reset);
      r.ports.push_back(std::move(port));
    }
    std::set<std::string> orderings;
    for (const auto& rd : view.reads) {
      Port port{.kind = "r", .index = rd.ordinal};
      port.address = address_of(drivers_of(sinks.at(static_cast<hhds::Port_id>(rd.block * Ntype::Memory_port_stride + pid("addr")))));
      if (const auto enable = port_driver(rd.block, "enable")) {
        port.enable = value(*enable);
      }
      port.clock = rd.sync ? clock_text(rd.block) : std::string{};
      add_clock(port.clock);
      port.latency = rd.sync ? 1 : 0;
      const auto out = outs.find(static_cast<hhds::Port_id>(view.writes.size() + static_cast<size_t>(rd.ordinal)));
      port.used = false;
      if (out != outs.end()) {
        bool used = false;
        port.data_registered = to_register(out->second, used);
        port.used = used;
      }
      std::vector<std::pair<std::optional<bool>, std::optional<bool>>> row;
      for (size_t w = 0; w < view.writes.size(); ++w) {
        if (user_write[w]) {
          const auto bit = static_cast<size_t>(rd.ordinal) * view.writes.size() + w;
          row.emplace_back(gu::Memory_view::matrix_bit(view.fwd, bit), gu::Memory_view::matrix_bit(view.undef, bit));
        }
      }
      port.ordering = ordering_of(row);
      if (!port.ordering.empty()) {
        orderings.insert(port.ordering);
      }
      access_source(port, view.sources.of(rd.block), r, {rd.addr, rd.enable});
      r.ports.push_back(std::move(port));
    }
    summarize_reads(r, orderings);
    if (!replicable) {
      r.replica_key.clear();
    }
    finish(std::move(r), parent);
  }

  static void summarize_reads(Record& r, const std::set<std::string>& orderings) {
    r.ordering = orderings.empty() ? "" : orderings.size() == 1 ? *orderings.begin() : "mixed";
    std::set<std::optional<int>> latency;
    for (const auto& port : r.ports) {
      if (port.kind != "w") {
        latency.insert(port.latency);
      }
    }
    if (latency.size() == 1 && *latency.begin()) {
      r.latency = **latency.begin();
    }
  }

  // An instance whose module is not a design module: a lowered array, a bound
  // macro, or a cell nobody describes.
  void add_instance(const Node& node) {
    const auto site = node.base_node();
    const auto io = site.get_subnode_io();
    if (!io) {
      return;
    }
    const std::string cell{io->get_name()};
    if (const auto body = site.get_subnode_graph(); body && !is_stub(*body)) {
      if (is_lowered(site)) {
        add_module_ports(node, *io, kRegisters);
      }
      return;
    }
    if (const auto it = macros_.find(cell); it != macros_.end()) {
      add_macro(node, *io, it->second);
      return;
    }
    if (cell.starts_with("cgen_memory_")
        && std::ranges::any_of(io->get_input_pin_decls(), [](const auto& d) { return d.name.starts_with("wr_addr_") || d.name.starts_with("rd_addr_"); })) {
      add_module_ports(node, *io, kMacro);
      return;
    }
    // A cell of the standard library has one-bit pins. Only a bus can be an address or a word.
    const auto bus = [](const auto& decl) { return decl.bits > 1; };
    if (std::ranges::none_of(io->get_input_pin_decls(), bus) && std::ranges::none_of(io->get_output_pin_decls(), bus)) {
      return;
    }
    if (is_logic_cell(cell)) {
      return;
    }
    Record r = new_record(site, around(node));
    r.macro = cell;
    r.ports_known = false;
    finish(std::move(r), around(node));
  }

  // A module without contents (`(* blackbox *) module ram(...); endmodule`):
  // no logic, and nothing drives its outputs.
  static bool is_stub(const hhds::Graph& body) {
    for (const auto& node : body.body().nodes()) {
      static_cast<void>(node);
      return false;
    }
    const auto outputs = body.get_output_node().inp_sorted_pins();
    bool any = false;
    for (const auto& sink : outputs) {
      any = true;
      const auto driver = sink.get_driver_pin();
      if (!driver.is_invalid() && !(driver.is_const() && gu::const_of(driver).has_unknowns())) {
        return false;
      }
    }
    return any || !body.get_io()->get_output_pin_decls().empty();
  }

  bool is_logic_cell(const std::string& cell) {
    if (liberty_.empty()) {
      return false;
    }
    const auto [it, fresh] = logic_cell_.try_emplace(cell, false);
    if (fresh) {
      it->second = !livehd::liberty::scan_logic_cells(liberty_, {cell}).empty();
    }
    return it->second;
  }

  // The modules LiveHD makes for a memory: `wr_addr_0`, `rd_dout_1`, ...
  void add_module_ports(const Node& node, const hhds::GraphIO& io, std::string_view realization) {
    const auto site = node.base_node();
    Record r = new_record(site, around(node));
    r.realization = realization;
    r.macro = realization == kMacro ? std::string(io.get_name()) : std::string{};
    std::optional<gu::Memory_shape> shape;
    if (const auto attr = site.attr(livehd::attrs::memory_shape); attr.has()) {
      shape = gu::Memory_shape::parse(attr.get());
    } else if (const auto it = generated_.find(io.get_name()); it != generated_.end()) {
      shape.emplace();
      shape->bits = it->second.bits;
      shape->size = it->second.size;
    }
    gu::Memory_port_sources sources;
    if (const auto attr = site.attr(livehd::attrs::memory_port_src); attr.has()) {
      sources = gu::Memory_port_sources::parse(attr.get());
    }
    const auto sinks = sinks_of(node);
    std::map<hhds::Port_id, Pin> outs;
    for (const auto& out : node.out_sorted_pins()) {
      outs.emplace(out.get_port_id(), out);
    }
    struct Pins {
      std::map<std::string, hhds::Port_id, std::less<>> pid;  // by role: addr, din, enable, clock, dout
    };
    std::map<std::pair<bool, int>, Pins> ports;  // (read, index)
    std::map<std::string, hhds::Port_id, std::less<>> globals;
    const auto scan = [&](const auto& decls) {
      for (const auto& decl : decls) {
        const std::string_view name = decl.name;
        const auto last = name.rfind('_');
        int index = -1;
        const bool read = name.starts_with("rd_");
        if ((read || name.starts_with("wr_")) && last > 2 && last != std::string_view::npos) {
          std::from_chars(name.data() + last + 1, name.data() + name.size(), index);
        }
        if (index < 0) {
          globals.emplace(name, decl.port_id);
          continue;
        }
        const auto role = name.substr(3, last - 3);
        ports[{read, index}].pid.emplace(role, decl.port_id);
        if ((role == "din" || role == "dout") && !r.width && decl.bits > 0) {
          r.width = decl.bits;
        }
      }
    };
    scan(io.get_input_pin_decls());
    scan(io.get_output_pin_decls());
    if (shape) {
      r.depth = shape->size > 0 ? std::optional{shape->size} : std::nullopt;
      r.width = shape->bits > 0 ? std::optional{shape->bits} : r.width;
      if (site.attr(livehd::attrs::memory_shape).has()) {
        r.lanes = shape->wensize;
      }
    }
    r.reads_all = globals.contains("read_all");
    const auto global = [&](hhds::Port_id memory_pid) -> std::optional<Pin> {
      const auto it = globals.find(std::format("memory_{}", memory_pid));
      return it == globals.end() ? std::nullopt : driver_of(sinks, it->second);
    };
    const auto pid = [](std::string_view name) { return Ntype::get_sink_pid(Ntype_op::Memory, name); };
    r.writes_all = globals.contains(std::format("memory_{}", pid("update")));
    whole_sources(r, sources);
    if (realization == kRegisters) {
      if (const auto reset = global(pid("reset"))) {
        const auto async = site.attr(livehd::attrs::memory_async_reset);
        r.reset = async.has() && async.get() != 0 ? "async" : "sync";
        r.reset_net = net_name(*reset);
      } else if (const auto update = global(pid("update")), when = global(pid("update_enable")); update && update->is_const() && when) {
        // A constant into every entry: the reset, unless the mapped condition hides it.
        if (gu::reset_terms(when->base_pin(), [&](const hhds::Pin_class& pin) { return controls_->is_active_reset(pin); }).any) {
          r.reset = "sync";
          r.reset_net = net_name(*when);
          r.writes_all = false;
          r.writes_all_src.clear();
        }
      } else {
        r.reset = "none";
      }
    }
    const auto edge = !site.attr(livehd::attrs::memory_shape).has() ? std::string{}
                      : shape->posclk == Ntype::Memory_posclk_mixed ? std::string{"mixed"}
                                                                    : std::string{shape->posclk == 0 ? "negedge" : "posedge"};
    const auto clock_of = [&](const Pins& pins) {
      std::optional<Pin> clock;
      if (const auto it = pins.pid.find("clock"); it != pins.pid.end()) {
        clock = driver_of(sinks, it->second);
      } else if (const auto shared = globals.find("clk"); shared != globals.end()) {
        clock = driver_of(sinks, shared->second);
      }
      const auto name = clock ? net_name(*clock) : std::string{};
      if (!name.empty() && std::ranges::find(r.clocks, name, &std::pair<std::string, std::string>::first) == r.clocks.end()) {
        r.clocks.emplace_back(name, edge);
      }
      return name;
    };
    const auto writes = static_cast<size_t>(std::ranges::count_if(ports, [](const auto& p) { return !p.first.first; }));
    const auto fwd = matrix(shape ? shape->fwd : "?"), undef = matrix(shape ? shape->undef : "?");
    const bool described = site.attr(livehd::attrs::memory_shape).has();
    r.replica_key = std::format("{}/{}x{}/{}/{}", r.parent, r.depth.value_or(0), r.width.value_or(0), realization, r.reset_net + r.reset);
    bool replicable = described && writes != 0 && !globals.contains(std::format("memory_{}", pid("update")));
    std::set<std::string> orderings;
    for (const auto& [key, pins] : ports) {
      const auto [read, index] = key;
      Port port{.kind = read ? "r" : "w", .index = index};
      const auto local = [&](std::string_view role) {
        const auto it = pins.pid.find(role);
        const auto sink = it == pins.pid.end() ? hhds::Pin_class{} : site.try_get_sink_pin(it->second);
        return sink.is_invalid() ? hhds::Pin_class{} : sink.get_driver_pin();
      };
      const auto driver = [&](std::string_view role) { return pins.pid.contains(role) ? driver_of(sinks, pins.pid.find(role)->second) : std::nullopt; };
      if (const auto addr = driver("addr")) {
        port.address = address_of({*addr});
      }
      const auto enable = driver("enable");
      port.enable = enable ? std::optional{value(*enable)} : std::nullopt;
      if (read) {
        port.latency = described && (shape->sync_reads == 0 || shape->sync_reads == static_cast<int64_t>(ports.size() - writes))
                           ? std::optional{shape->sync_reads == 0 ? 0 : 1}
                           : std::nullopt;
        const auto it = pins.pid.find("dout");
        const auto out = it == pins.pid.end() ? outs.end() : outs.find(it->second);
        bool used = false;
        if (out != outs.end()) {
          port.data_registered = to_register(out->second, used);
        }
        port.used = used;
        std::vector<std::pair<std::optional<bool>, std::optional<bool>>> row;
        for (size_t w = 0; described && w < writes; ++w) {
          const auto bit = static_cast<int>(static_cast<size_t>(index) * writes + w);
          const auto cell = [&](const auto& m) { return m && !m->unknown_bit_test(bit) ? std::optional{m->bit_test(bit)} : std::nullopt; };
          row.emplace_back(cell(fwd), cell(undef));
        }
        port.ordering = ordering_of(row);
        if (!port.ordering.empty()) {
          orderings.insert(port.ordering);
        }
        access_source(port, sources.of(static_cast<int>(writes) + index), r, {local("addr"), local("enable")});
      } else {
        port.clock = clock_of(pins);
        const auto din = driver("din");
        port.din = din ? std::optional{value(*din)} : std::nullopt;
        if (r.lanes) {
          // A one-bit enable of a masked array: one condition on fixed lanes, which the module holds.
          const auto one = pins.pid.contains("enable") ? port_bits(io, pins.pid.find("enable")->second) : 0;
          port.lanes = *r.lanes > 1 && one == 1 ? std::nullopt : lanes_of(enable, *r.lanes);
        }
        access_source(port, sources.of(index), r, {local("addr"), local("enable"), local("din")});
        r.replica_key += write_text(port);
        replicable = replicable && port.address && port.din;
      }
      r.ports.push_back(std::move(port));
    }
    summarize_reads(r, orderings);
    if (!replicable) {
      r.replica_key.clear();
    }
    finish(std::move(r), around(node));
  }

  static uint32_t port_bits(const hhds::GraphIO& io, hhds::Port_id pid) {
    for (const auto& decl : io.get_input_pin_decls()) {
      if (decl.port_id == pid) {
        return decl.bits;
      }
    }
    return 0;
  }

  static std::optional<Dlop> matrix(const std::string& text) {
    if (text == "?") {
      return std::nullopt;
    }
    return *Dlop::from_pyrope(text);
  }

  // A cell the Liberty describes as a memory: its ports are the data pins with a
  // memory_read or memory_write group, by address pin.
  void add_macro(const Node& node, const hhds::GraphIO& io, const livehd::liberty::Memory_cell& cell) {
    Record r = new_record(node.base_node(), around(node));
    r.realization = kMacro;
    r.macro = cell.name;
    if (cell.address_bits > 0 && cell.address_bits < 63) {
      r.depth = int64_t{1} << cell.address_bits;  // what its address reaches
    }
    if (const auto it = generated_.find(cell.name); it != generated_.end()) {
      r.depth = it->second.size;
    }
    r.width = cell.word_bits > 0 ? std::optional<int64_t>{cell.word_bits} : std::nullopt;
    const auto sinks = sinks_of(node);
    const auto driver = [&](const std::string& pin) { return io.has_input(pin) ? driver_of(sinks, io.get_input_port_id(pin)) : std::nullopt; };
    std::map<hhds::Port_id, Pin> outs;
    for (const auto& out : node.out_sorted_pins()) {
      outs.emplace(out.get_port_id(), out);
    }
    for (const auto& pin : cell.pins) {
      if (pin.clock_input) {
        if (const auto clock = driver(pin.name)) {
          r.clocks.emplace_back(net_name(*clock), "");
        }
      }
    }
    struct Access {
      std::vector<const livehd::liberty::Memory_pin*> reads, writes;
    };
    std::map<std::string, Access> by_address;
    for (const auto& pin : cell.pins) {
      if (!pin.write_address.empty() && pin.direction == "input") {
        by_address[pin.write_address].writes.push_back(&pin);
      }
      if (!pin.read_address.empty() && pin.direction == "output") {
        by_address[pin.read_address].reads.push_back(&pin);
      }
    }
    r.ports_known = !by_address.empty();
    int index = 0;
    std::set<std::string> none;
    for (const auto& [address, access] : by_address) {
      Port port{.kind = access.reads.empty() ? "w" : access.writes.empty() ? "r" : "rw", .index = index++};
      for (const auto* list : {&access.writes, &access.reads}) {
        for (const auto* pin : *list) {
          port.pin += (port.pin.empty() ? "" : ",") + pin->name;
        }
      }
      if (const auto net = driver(address)) {
        port.address = address_of({*net});
      }
      if (!access.reads.empty()) {
        if (std::ranges::all_of(access.reads, [](const auto* pin) { return pin->clocked; })) {
          port.latency = 1;
        }
        bool used = false;
        std::optional<bool> all = true;
        for (const auto* pin : access.reads) {
          const auto out = io.has_output(pin->name) ? outs.find(io.get_output_port_id(pin->name)) : outs.end();
          bool read = false;
          if (out != outs.end()) {
            const auto one = to_register(out->second, read);
            all = one && all ? std::optional{*one && *all} : std::nullopt;
          }
          used |= read;
        }
        port.used = used;
        port.data_registered = used ? all : std::nullopt;
      }
      r.ports.push_back(std::move(port));
    }
    summarize_reads(r, none);
    finish(std::move(r), around(node));
  }

  // ---- groups --------------------------------------------------------------

  // a0, a1, ... in the order of the listing.
  void number_addresses() {
    std::map<int, int> order;
    const auto renumber = [&](int& id) { id = order.emplace(id, static_cast<int>(order.size())).first->second; };
    for (auto& r : records_) {
      for (auto& port : r.ports) {
        if (port.address) {
          renumber(port.address->id);
        }
      }
      for (auto& group : r.write_groups) {
        renumber(group.address);
      }
    }
  }

  // The memories one declaration makes: the copies of a loop and the fields of a struct.
  void group_banks() {
    std::map<std::string, std::vector<Record*>> by_declaration;
    for (auto& r : records_) {
      r.array = without_index(r.name);
      r.group = std::format("{}.{}", without_index(r.parent), r.array);
      by_declaration[r.declaration.empty() ? r.group : r.declaration].push_back(&r);
    }
    for (auto& [key, members] : by_declaration) {
      const auto same = [&](auto&& name) { return std::ranges::all_of(members, [&](const auto* r) { return name(*r) == name(*members.front()); }); };
      auto parent = without_index(members.front()->parent);
      if (!same([](const Record& r) { return without_index(r.parent); })) {
        parent = without_copy(members.front()->parent);
      }
      auto array = members.front()->array;
      if (!same([](const Record& r) { return r.array; })) {
        for (const auto* r : members) {
          array = common_prefix(array, r->array);
        }
        if (array.empty()) {  // `mem`, `mem_s1`
          array = without_copy(members.front()->array);
          for (const auto* r : members) {
            array = common_prefix(array, without_copy(r->array));
          }
        }
      }
      for (auto* r : members) {
        r->array = array;
        r->group = std::format("{}.{}", parent, array);
        r->banks = members.size();
      }
    }
  }

  // Arrays of one module instance that every write leaves equal.
  void group_replicas() {
    std::map<std::string, std::vector<Record*>> same;
    for (auto& r : records_) {
      if (!r.replica_key.empty()) {
        same[r.replica_key].push_back(&r);
      }
    }
    for (auto& [key, members] : same) {
      if (members.size() < 2) {
        continue;
      }
      for (auto* r : members) {
        r->replica_group = members.front()->path;
        r->replicas = members.size();
      }
    }
  }
};

// ---- output ---------------------------------------------------------------

std::optional<int64_t> total_bits(const Record& r) { return r.depth && r.width ? std::optional{*r.depth * *r.width} : std::nullopt; }

std::optional<size_t> if_known(const Record& r, size_t count) { return r.ports_known ? std::optional{count} : std::nullopt; }

// Every lane of the row behind one enable-masked port. nullopt: the lanes are unknown.
std::optional<bool> one_masked_port(const Record& r, const Write_group& group) {
  if (group.ports.size() != 1) {
    return false;
  }
  return r.lanes ? std::optional{*r.lanes > 1} : std::nullopt;
}

std::optional<bool> disjoint_lanes(const Write_group& group) {
  return group.ports.size() < 2 || !group.lanes_known ? std::nullopt : std::optional{group.disjoint};
}

std::string record_json(const Record& r) {
  Json j;
  j.w.StartObject();
  j.field("t", std::string_view{"memory"});
  j.number("schema_version", 1);
  j.field("path", r.path);
  j.field("physical_path", r.physical_path);
  j.field("module", r.module);
  j.field("name", r.name);
  j.field("array", r.array);
  j.field("group", r.group);
  j.number("banks", r.banks);
  j.field("replica_group", r.replica_group);
  j.number("replicas", r.replicas);
  j.field("src", r.src);
  j.field("realization", r.realization);
  j.field("cell", r.macro);
  j.field("depth", r.depth);
  j.field("width", r.width);
  j.field("bits", total_bits(r));
  j.field("lanes", r.lanes);
  j.field("spec", r.spec);
  j.key("clocks");
  j.w.StartArray();
  for (const auto& [net, edge] : r.clocks) {
    j.w.StartObject();
    j.field("net", net);
    j.field("edge", edge);
    j.w.EndObject();
  }
  j.w.EndArray();
  j.field("reset", r.reset);
  j.field("reset_net", r.reset_net);
  j.field("initial", r.initial);
  j.field("preload", r.preload);
  j.field("ordering", r.ordering);
  j.field("latency", r.latency);
  j.field("reads", if_known(r, r.count(false)));
  j.field("writes", if_known(r, r.count(true)));
  j.field("reset_writes", if_known(r, r.count(true, true)));
  j.field("read_addresses", if_known(r, r.addresses(true, false)));
  j.field("write_addresses", if_known(r, r.addresses(false, true)));
  j.field("addresses", if_known(r, r.addresses(true, true)));
  j.field("whole_array_read", r.reads_all);
  j.list("whole_array_read_src", r.reads_all_src);
  j.field("whole_array_write", r.writes_all);
  j.list("whole_array_write_src", r.writes_all_src);
  j.key("write_groups");
  j.w.StartArray();
  for (const auto& group : r.write_groups) {
    j.w.StartObject();
    j.field("address", std::optional{group.address});
    j.list("ports", group.ports);
    j.key("lanes");
    if (group.lanes_known) {
      j.w.StartArray();
      for (const int lane : group.lanes) {
        j.w.Int(lane);
      }
      j.w.EndArray();
    } else {
      j.w.Null();
    }
    j.field("disjoint_lanes", disjoint_lanes(group));
    j.field("accesses", group.accesses == 0 ? std::nullopt : std::optional{group.accesses});
    j.field("one_masked_port", one_masked_port(r, group));
    j.w.EndObject();
  }
  j.w.EndArray();
  j.key("ports");
  if (!r.ports_known) {
    j.w.Null();
    j.w.EndObject();
    return j.buffer.GetString();
  }
  j.w.StartArray();
  for (const auto& p : r.ports) {
    j.w.StartObject();
    j.field("kind", p.kind);
    j.field("index", std::optional{p.index});
    if (!p.pin.empty()) {
      j.field("pin", p.pin);
    }
    j.key("address");
    if (p.address) {
      j.w.StartObject();
      j.field("id", std::optional{p.address->id});
      j.field("net", p.address->net);
      j.field("constant", p.address->constant ? std::string_view{*p.address->constant} : std::string_view{});
      j.field("registered", p.address->registered);
      j.w.EndObject();
    } else {
      j.w.Null();
    }
    if (p.kind.contains('w')) {
      j.field("reset_write", std::optional{p.reset});
      if (p.lanes) {
        j.list("lanes", *p.lanes);
      } else {
        j.key("lanes");
        j.w.Null();
      }
    }
    if (p.kind.contains('r')) {
      j.field("latency", p.latency);
      j.field("data_registered", p.data_registered);
      j.field("used", p.used);
      j.field("ordering", p.ordering);
      j.field("rw_capable", std::optional{p.shared_address || p.kind == "rw"});
    }
    j.field("clock", p.clock);
    j.list("src", p.source);
    j.field("src_kind", std::string_view{p.source.empty() ? "" : p.derived ? "derived" : "access"});
    j.w.EndObject();
  }
  j.w.EndArray();
  j.w.EndObject();
  return j.buffer.GetString();
}

std::string list_text(const std::vector<int>& items) {
  std::string out;
  for (size_t i = 0; i < items.size();) {  // 0,2-5
    size_t end = i;
    while (end + 1 < items.size() && items[end + 1] == items[end] + 1) {
      ++end;
    }
    out += std::format("{}{}", out.empty() ? "" : ",", items[i]);
    if (end != i) {
      out += std::format("-{}", items[end]);
    }
    i = end + 1;
  }
  return out.empty() ? "none" : out;
}

std::string join(const std::vector<std::string>& items) {
  std::string out;
  for (const auto& item : items) {
    out += (out.empty() ? "" : " ") + item;
  }
  return out;
}

std::string port_text(const Record& r, const Port& p) {
  std::string out = p.pin.empty() ? "" : std::format(" [{}]", p.pin);
  if (!p.address) {
    out += "  addr ?";
  } else if (p.address->constant) {
    out += std::format("  addr const {}", *p.address->constant);
  } else {
    out += std::format("  addr a{} {}{}", p.address->id, p.address->net, p.address->registered == true ? " (register)" : "");
  }
  if (p.reset) {
    out += "  reset";
  }
  if (p.kind.contains('w') && r.lanes.value_or(2) > 1) {
    out += std::format("  lanes {}", p.lanes ? list_text(*p.lanes) : "?");
  }
  if (p.kind.contains('r')) {
    out += std::format("  latency {}{}", text_of(p.latency), p.used == false ? "  unused" : p.data_registered == true ? " + data register" : "");
    if (!p.ordering.empty()) {
      out += std::format("  ordering {}", p.ordering);
    }
    if (p.shared_address) {
      out += "  rw-capable";
    }
  }
  if (!p.source.empty()) {
    out += std::format("  {} {}", p.derived ? "near" : "src", join(p.source));
  }
  return out;
}

std::string group_line(const Record& r, const Write_group& group) {
  std::string ports;
  for (const int port : group.ports) {
    ports += std::format("{}w{}", ports.empty() ? "" : " ", port);
  }
  std::string verdict;
  if (group.ports.size() > 1) {
    const auto disjoint = disjoint_lanes(group);
    verdict = std::format("{} ports, not one masked port ({} lanes)", group.ports.size(), !disjoint ? "unknown" : *disjoint ? "disjoint" : "overlapping");
  } else {
    const auto masked = one_masked_port(r, group);
    verdict = !masked ? "one port" : *masked ? "one masked port" : "one port, no mask";
    if (group.accesses > 1) {
      verdict += std::format(" for {} accesses", group.accesses);
    }
  }
  return std::format("    a{}: {}  {}", group.address, ports, verdict);
}

std::vector<std::string> table_row(const Record& r) {
  const auto count = [&](size_t n) { return text_of(if_known(r, n)); };
  return {r.path,
          std::string(r.realization),
          text_of(r.depth),
          text_of(r.width),
          text_of(total_bits(r)),
          text_of(r.lanes),
          count(r.count(false)),
          count(r.count(true)),
          count(r.addresses(true, true)),
          r.src.empty() ? "?" : r.src};
}

std::string record_details(const Record& r) {
  std::vector<std::string> facts;
  if (!r.physical_path.empty()) {
    facts.push_back("physical " + r.physical_path);
  }
  if (!r.macro.empty()) {
    facts.push_back("cell " + r.macro);
  }
  if (r.banks > 1) {
    facts.push_back(std::format("{} banks of {}", r.banks, r.group));
  }
  if (r.replicas > 1) {
    facts.push_back(std::format("{} replicas of {}", r.replicas, r.replica_group));
  }
  if (!r.spec.empty()) {
    facts.push_back("declared " + r.spec);
  }
  for (const auto& [net, edge] : r.clocks) {
    facts.push_back(std::format("clock {}{}{}", net, edge.empty() ? "" : " ", edge));
  }
  if (!r.reset.empty() && r.reset != "none") {
    facts.push_back(r.reset == "entry-writes" ? std::format("reset by {} entry writes", r.count(true, true))
                                              : std::format("{} reset {}", r.reset, r.reset_net));
  }
  if (!r.initial.empty() && r.initial != "none") {
    facts.push_back(r.preload.empty() ? "initial " + r.initial : "initial file " + r.preload);
  }
  if (r.reads_all == true) {
    facts.push_back("whole-array read" + (r.reads_all_src.empty() ? "" : " src " + join(r.reads_all_src)));
  }
  if (r.writes_all == true) {
    facts.push_back("whole-array write" + (r.writes_all_src.empty() ? "" : " src " + join(r.writes_all_src)));
  }
  std::string out;
  for (const auto& fact : facts) {
    out += (out.empty() ? "    " : ", ") + fact;
  }
  if (!out.empty()) {
    out += '\n';
  }
  for (size_t i = 0; i < r.ports.size(); ++i) {
    const auto& port = r.ports[i];
    if (port.reset) {  // one line per entry says nothing more than their number
      continue;
    }
    const auto text = port_text(r, port);
    const auto same = [&](const Port& next) { return !next.reset && next.kind == port.kind && port_text(r, next) == text; };
    auto last = i;
    while (last + 1 < r.ports.size() && same(r.ports[last + 1])) {
      ++last;
    }
    out += last == i ? std::format("    {}{}{}\n", port.kind, port.index, text)
                     : std::format("    {0}{1}-{0}{2}{3}\n", port.kind, port.index, r.ports[last].index, text);
    i = last;
  }
  for (const auto& group : r.write_groups) {
    if (group.ports.size() > 1 || r.lanes.value_or(1) > 1) {
      out += group_line(r, group) + '\n';
    }
  }
  if (!r.ports_known) {
    out += "    ports ?\n";
  }
  return out;
}

bool is_number_field(std::string_view f) {
  return f == "depth" || f == "size" || f == "width" || f == "bits" || f == "lanes" || f == "reads" || f == "writes" || f == "reset_writes"
         || f == "read_addresses" || f == "write_addresses" || f == "addresses" || f == "banks" || f == "replicas" || f == "latency";
}
bool is_field(std::string_view f) {
  return is_number_field(f) || f == "path" || f == "physical_path" || f == "module" || f == "name" || f == "array" || f == "group" || f == "kind"
         || f == "realization" || f == "cell" || f == "src" || f == "spec" || f == "clock" || f == "reset" || f == "initial" || f == "ordering"
         || f == "replica_group";
}
Tool_record filter_record(const Record& r) {
  const auto text = [](std::string_view value) { return value.empty() ? std::string{"nil"} : std::string{value}; };
  const auto count = [&](size_t n) { return text_of(if_known(r, n), "nil"); };
  std::vector<std::string> clocks;
  for (const auto& clock : r.clocks) {
    clocks.push_back(clock.first);
  }
  return Tool_record{
      .type = 'm',
      .ident = r.path,
      .cols = {{"path", r.path},
               {"physical_path", text(r.physical_path)},
               {"module", r.module},
               {"name", r.name},
               {"array", r.array},
               {"group", r.group},
               {"kind", std::string(r.realization)},
               {"realization", std::string(r.realization)},
               {"cell", text(r.macro)},
               {"src", text(r.src)},
               {"spec", text(r.spec)},
               {"clock", text(join(clocks))},
               {"reset", text(r.reset)},
               {"initial", text(r.initial)},
               {"ordering", text(r.ordering)},
               {"replica_group", text(r.replica_group)},
               {"depth", text_of(r.depth, "nil")},
               {"size", text_of(r.depth, "nil")},
               {"width", text_of(r.width, "nil")},
               {"bits", text_of(total_bits(r), "nil")},
               {"lanes", text_of(r.lanes, "nil")},
               {"latency", text_of(r.latency, "nil")},
               {"reads", count(r.count(false))},
               {"writes", count(r.count(true))},
               {"reset_writes", count(r.count(true, true))},
               {"read_addresses", count(r.addresses(true, false))},
               {"write_addresses", count(r.addresses(false, true))},
               {"addresses", count(r.addresses(true, true))},
               {"banks", std::to_string(r.banks)},
               {"replicas", std::to_string(r.replicas)}}
  };
}

}  // namespace

std::vector<Memory_record> memory_inventory(const Options& opts, const Tool_graphs& roots, bool scopes) {
  const auto liberty = frontend_liberties(opts);
  std::istringstream files(liberty);
  for (std::string path; files >> path;) {
    if (!fs::exists(path)) {  // a macro would pass for an unknown cell
      throw Lhd_error{"missing_file", "Liberty cell library not found: " + path, "check the path in synth.liberty and synth.macro_liberty"};
    }
  }
  return Inventory(opts, liberty, scopes).run(roots);
}

const Tool_fields kTool_memory_fields{is_field, is_number_field};
Tool_record memory_filter_record(const Memory_record& r) { return filter_record(r); }

void tool_memory(Options& opts, Result& res, const std::vector<std::string>& args) {
  const auto input = tool_inventory_input(opts, res, args, "memory", kTool_memory_fields);
  if (res.status != "pass") {
    return;
  }
  auto records = memory_inventory(opts, input.roots, /*scopes=*/false);
  std::erase_if(records, [&](const Record& r) { return tool_match_all(filter_record(r), input.filters) == opts.tool_invert; });
  const auto total = records.size();
  records.resize(std::min(total, tool_budget(opts)));

  std::string out;
  if (opts.diag_fmt == Diag_fmt::jsonl) {
    for (const auto& r : records) {
      out += record_json(r) + '\n';
    }
  } else {
    std::vector<std::vector<std::string>> rows{
        {"memory", "realization", "depth", "width", "bits", "lanes", "r", "w", "addrs", "src"}
    };
    std::vector<std::string> details;
    for (const auto& r : records) {
      rows.push_back(table_row(r));
      details.push_back(record_details(r));
    }
    out = tool_table(rows, "<<>>>>>>><", details) + std::format("{} {}\n", total, total == 1 ? "memory" : "memories");
  }
  std::fwrite(out.data(), 1, out.size(), stdout);
  std::fflush(stdout);
  if (total > records.size()) {
    std::print(stderr, "{} of {} memories listed; raise --max (0 = unlimited)\n", records.size(), total);
  }
}
}  // namespace lhd
