// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "clock_model.hpp"
#include "clock_schedule.hpp"
#include "core/diag.hpp"
#include "core/file_utils.hpp"
#include "core/hash_util.hpp"
#include "custom_cells.hpp"
#include "graph_library_singleton.hpp"
#include "gui/gui_session.hpp"
#include "node_util.hpp"
#include "pass/liberty/timing_model.hpp"
#include "pass/place/pcrs/clock_gate.hpp"
#include "pass/place/pcrs/clock_tree.hpp"
#include "pass/route/route_tech.hpp"
#include "pass/timing/physical_rank.hpp"
#include "pass/timing/sdc.hpp"
#include "placement_hints.hpp"
#include "placement_technology.hpp"
#include "rapidjson/ostreamwrapper.h"
#include "rapidjson/writer.h"
#include "rcx.hpp"
#include "repair.hpp"
#include "repair_internal.hpp"
#include "row_occupancy.hpp"
#include "steiner_net.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
namespace {
namespace gu = graph_util;
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;
using Clock_instances = std::map<std::string, const physical::Component*, std::less<>>;

// A reset-pipeline flop minted by pass.pcrs (its instance leaf starts with __pcrs_rstf; see pcrs::instance_leaf).
bool is_reset_stage(std::string_view instance) {
  const auto dot = instance.rfind('.');
  return (dot == std::string_view::npos ? instance : instance.substr(dot + 1)).starts_with("__pcrs_rstf");
}

// synth.place.pcrs.reset_follow_sinks: for each reset-pipeline flop among the clock loads, the clock pins of the flops its
// Q reaches through at most four combinational cells (a clock-gate cell ends the walk; another reset-pipeline flop counts
// only when nothing else is reached).
Reset_follow reset_follow_sinks(const physical::Floorplan& fp, const Technology& tech, const liberty::timing::Library& timing, const Clock_instances& instances,
                                const std::vector<std::pair<uint64_t, Pin_label>>& stages) {
  Reset_follow out;
  if (stages.empty()) {
    return out;
  }
  std::map<std::string, std::string, std::less<>> clock_pin;  // flop master -> its clock pin
  for (const auto* family : {&tech.cells.dffs, &tech.cells.async_dffs}) {
    for (const auto& flop : *family) {
      clock_pin.emplace(flop.name, flop.clk_pin);
    }
  }
  std::unordered_map<std::string_view, std::vector<std::pair<std::string_view, size_t>>> pins_of;  // instance -> (pin, net)
  for (size_t i = 0; i < fp.nets.size(); ++i) {
    for (const auto& c : fp.nets[i].connections) {
      if (c.instance != "PIN") {
        pins_of[c.instance.view()].emplace_back(c.pin.view(), i);
      }
    }
  }
  const auto output = [&](const physical::Component& cell, std::string_view pin) {
    const auto macro = tech.lef.macros.find(cell.macro.str());
    if (macro == tech.lef.macros.end()) {
      return false;
    }
    const auto it = macro->second.pins.find(std::string(pin));
    return it != macro->second.pins.end() && it->second.direction == "OUTPUT";
  };
  for (const auto& [member, clock] : stages) {
    Reset_follow_pin pin{member, clock, {}};
    std::vector<Pin_label> staged;
    std::set<std::string_view> seen{clock.instance().view()};
    std::vector<std::pair<std::string_view, unsigned>> frontier{
        {clock.instance().view(), 0}
    };
    while (!frontier.empty() && seen.size() < 4096) {
      const auto [name, level] = frontier.back();
      frontier.pop_back();
      const auto cell = instances.find(name);
      const auto pins = pins_of.find(name);
      if (cell == instances.end() || pins == pins_of.end()) {
        continue;
      }
      for (const auto& [from, net] : pins->second) {
        if (!output(*cell->second, from)) {
          continue;
        }
        for (const auto& c : fp.nets[net].connections) {
          if (c.instance == "PIN" || !seen.insert(c.instance.view()).second) {
            continue;
          }
          const auto load = instances.find(c.instance.view());
          if (load == instances.end()) {
            continue;
          }
          const auto& master = load->second->macro;
          if (const auto flop = clock_pin.find(master.str()); flop != clock_pin.end()) {
            if (c.pin.view() != flop->second) {
              (is_reset_stage(c.instance) ? staged : pin.sinks).emplace_back(c.instance, Name(flop->second));
            }
            continue;
          }
          const auto lib = timing.cells.find(master.str());
          if (lib == timing.cells.end() || lib->second.clock_gate || level + 1 > 4) {
            continue;
          }
          frontier.emplace_back(c.instance.view(), level + 1);
        }
      }
    }
    if (pin.sinks.empty()) {
      pin.sinks = std::move(staged);
    }
    if (!pin.sinks.empty()) {
      out.push_back(std::move(pin));
    }
  }
  return out;
}

struct Pending_clock_report {
  std::filesystem::path path;
  explicit Pending_clock_report(const std::filesystem::path& target) {
    static std::atomic<uint64_t> sequence{};
    path = std::format("{}.{}.{}.tmp", target.string(), getpid(), sequence.fetch_add(1));
  }
  ~Pending_clock_report() {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
  }
};

struct Clock_distribution {
  Name source_master;
  bool gate_leaf = false;
  std::string failure;  // why this domain has no tree (infeasible); its sinks stay on the original net
  std::optional<size_t> merged_into;
  std::string net;
  size_t net_index = 0;
  bool serves_gate = false;
  bool discrete_gate_feeder = false;
  std::vector<physical::Connection> sinks, direct;
  std::vector<std::string> names;
  Pin source;
  std::optional<physical::Connection> source_connection;
  std::vector<pcrs::Clock_sink> loads;
  std::vector<Pin> pins;
  pcrs::Clock_tree tree;
  pcrs::Clock_source source_model;
  std::string source_chunk;
  size_t source_component = 0;  // the cell that drives it, in the floorplan
  Name netlist_master;          // that of the cell, when the tree chose another size for it

  std::vector<size_t> branch_parents() const {
    std::vector<size_t> parents(names.size(), names.size());
    for (size_t i = 0; i < names.size(); ++i) {
      if (!tree.branches[i].leaf) {
        for (auto child : tree.branches[i].children) {
          parents.at(child) = i;
        }
      }
    }
    return parents;
  }
  bool minimize_source_latency(bool balance) const { return serves_gate || (balance && discrete_gate_feeder); }
  // Whether the source drives all of `sinks` itself: a gate that a trial made a leaf, or one that the planner found strong enough.
  bool drives_pins() const { return gate_leaf || !tree.source_pins.empty(); }
};

// Use the same color, placement-block and macro identities as fp_plan. Pins
// without a planned object (ports and newly synthesized cells) use the nearest
// accepted region. A GUI reassignment therefore takes priority over position.

struct Previous_clock_branch {
  std::string instance;
  bool leaf;
  std::vector<Pin_label> children;
};
using Clock_source_pin = std::pair<Name, Name>;
using Previous_clock_branches = std::map<Clock_source_pin, std::vector<Previous_clock_branch>>;

// A previous invocation supplies identities only. Electrical sizing, positions
// and graph connectivity are computed from the current design.
Previous_clock_branches read_clock_history(const std::string& path) {
  Previous_clock_branches history;
  if (path.empty()) {
    return history;
  }
  const auto input = file_utils::read_file(path);
  rapidjson::Document report;
  if (!input || report.Parse(input->c_str()).HasParseError() || !report.IsObject() || !report.HasMember("networks") || !report["networks"].IsArray()) {
    return {};
  }
  for (const auto& net : report["networks"].GetArray()) {
    if (!net.IsObject() || !net.HasMember("source_instance") || !net["source_instance"].IsString() || !net.HasMember("source_pin")
        || !net["source_pin"].IsString() || !net.HasMember("branches") || !net["branches"].IsArray()) {
      return {};
    }
    auto& branches = history[{net["source_instance"].GetString(), net["source_pin"].GetString()}];
    for (const auto& branch : net["branches"].GetArray()) {
      if (!branch.IsObject() || !branch.HasMember("instance") || !branch["instance"].IsString()
          || !std::string_view(branch["instance"].GetString()).starts_with("__pcrs_clk_") || !branch.HasMember("leaf") || !branch["leaf"].IsBool()
          || !branch.HasMember("children") || !branch["children"].IsArray()) {
        return {};
      }
      auto& old = branches.emplace_back(Previous_clock_branch{branch["instance"].GetString(), branch["leaf"].GetBool(), {}});
      for (const auto& child : branch["children"].GetArray()) {
        if (!child.IsString()) {
          return {};
        }
        old.children.emplace_back(child.GetString());
      }
    }
  }
  return history;
}

using Clock_buffers = std::map<std::string, Node, std::less<>>;
Clock_buffers native_clock_buffers(const Result& work) {
  Clock_buffers marked;
  for (auto node : work.graph->body().nodes()) {
    if (node.attr(attrs::pcrs_clock_buffer).has()) {
      marked.emplace(std::string(node.get_name()), node);
    }
  }
  return marked;
}
// Takes the marked buffers out of the graph and the placement: their loads join the net that drives the whole chain. Returns the
// branches they made, by the source that drove them.
Previous_clock_branches strip_clock_buffers(Result& work, const physical::Technology& tech, Clock_buffers marked) {
  auto& fp = work.floorplan;
  std::map<Name, Name> masters;
  for (const auto& c : fp.components) {
    masters.emplace(c.name, c.macro);
  }
  std::map<std::string, size_t, std::less<>> incoming, outgoing;
  std::vector<std::string> driver(fp.nets.size());
  for (size_t i = 0; i < fp.nets.size(); ++i) {
    for (const auto& pin : fp.nets[i].connections) {
      if (!marked.contains(pin.instance.view())) {
        continue;
      }
      const auto& row = tech.macros.at(masters.at(pin.instance)).pins.at(pin.pin);
      auto& indexed = row.direction == "OUTPUT" ? outgoing : incoming;
      if (!indexed.emplace(pin.instance.str(), i).second) {
        throw std::runtime_error("multiply connected PCRS clock buffer " + pin.instance.str());
      }
      if (row.direction == "OUTPUT") {
        driver[i] = pin.instance.str();
      }
      work.pin_locations.erase(physical::connection_label(pin));
    }
  }
  if (outgoing.size() != marked.size() || incoming.size() != marked.size()) {
    throw std::runtime_error("incomplete native clock buffer connections during rebuild");
  }
  Previous_clock_branches previous;
  std::set<size_t> removed;
  std::map<size_t, Clock_source_pin> sources;
  for (auto& [name, node] : marked) {
    size_t root = incoming.at(name);
    const Node* root_buffer = &node;
    std::set<size_t> path;
    while (!driver[root].empty()) {
      if (!path.insert(root).second) {
        throw std::runtime_error("cycle in native clock tree during rebuild");
      }
      root_buffer = &marked.at(driver[root]);
      root = incoming.at(driver[root]);
    }
    auto [source, fresh] = sources.try_emplace(root);
    if (fresh) {
      const auto inputs = root_buffer->inp_sorted_pins();
      if (std::distance(inputs.begin(), inputs.end()) != 1) {
        throw std::runtime_error("non-unary native clock buffer " + std::string(root_buffer->get_name()));
      }
      const auto input = (*inputs.begin()).get_driver_pin();
      const auto owner = input.get_master_node();
      source->second = {owner.is_input_node() ? Name("PIN") : Name(owner.get_name()), Name(input.get_pin_name())};
    }
    const size_t net = outgoing.at(name);
    removed.insert(net);
    fp.snapshot_ndr.net_rules.erase(fp.nets[net].name.str());
    auto& branch = previous[source->second].emplace_back(Previous_clock_branch{name, true, {}});
    for (const auto& pin : fp.nets[net].connections) {
      if (pin.instance == name) {
        continue;
      }
      if (marked.contains(pin.instance.view())) {
        branch.children.push_back(pin.instance.str());
        branch.leaf = false;
      } else {
        branch.children.push_back(physical::connection_label(pin));
        fp.nets[root].connections.push_back(pin);
      }
    }
    if (!fp.nets[root].wires.empty() || !fp.nets[net].wires.empty()) {
      throw std::runtime_error("clock rebuild requires a pre-route placement");
    }
  }
  for (const auto& [name, node] : marked) {
    auto inputs = node.inp_sorted_pins();
    if (std::distance(inputs.begin(), inputs.end()) != 1) {
      throw std::runtime_error("non-unary native clock buffer " + name);
    }
    auto root = (*inputs.begin()).get_driver_pin();
    while (marked.contains(root.get_master_node().get_name())) {
      root = (*root.get_master_node().inp_sorted_pins().begin()).get_driver_pin();
    }
    for (auto out : node.out_pins_snapshot()) {
      std::vector<Pin> sinks;
      for (const auto& edge : out.out_edges()) {
        sinks.push_back(edge.sink);
      }
      for (auto sink : sinks) {
        if (!marked.contains(sink.get_master_node().get_name())) {
          gu::drop_drivers(sink);
          sink.connect_driver(root);
        }
      }
    }
  }
  for (auto& [_, node] : marked) {
    node.del_node();
  }
  for (auto& net : fp.nets) {
    std::erase_if(net.connections, [&](const auto& pin) { return marked.contains(pin.instance.view()); });
  }
  size_t index = 0;
  std::erase_if(fp.nets, [&](const auto&) { return removed.contains(index++); });
  std::erase_if(fp.components, [&](const auto& cell) { return marked.contains(cell.name.view()); });
  work.parasitics.reset();
  work.preroute_design.reset();
  return previous;
}
// Work from the leaves up. Reserve a previous identity for the greatest
// overlap before assigning fresh hashes, with deterministic ties between siblings.
void assign_clock_names(Clock_distribution& d, const Previous_clock_branches& previous, const std::map<std::string, Node, std::less<>>& nodes,
                        std::set<std::string>& assigned) {
  const auto history = previous.find({d.source_connection->instance, d.source_connection->pin});
  std::map<Pin_label, const Previous_clock_branch*> owner;
  if (history != previous.end()) {
    for (const auto& branch : history->second) {
      for (const auto& child : branch.children) {
        owner.emplace(child, &branch);
      }
    }
  }
  std::vector<unsigned> height(d.tree.branches.size());
  std::vector<std::vector<size_t>> levels;
  d.names.resize(height.size());
  for (size_t i = 0; i < height.size(); ++i) {
    const auto& branch = d.tree.branches[i];
    if (!branch.leaf) {
      for (auto child : branch.children) {
        height[i] = std::max(height[i], 1 + height.at(child));
      }
    }
    if (levels.size() <= height[i]) {
      levels.resize(height[i] + 1);
    }
    levels[height[i]].push_back(i);
  }
  for (const auto& level : levels) {
    struct Match {
      size_t branch, overlap;
      std::string name;
      bool exact;
    };
    std::vector<Match> matches;
    for (auto i : level) {
      const auto& branch = d.tree.branches[i];
      uint64_t hash = hash_util::fnv1a64(d.net);
      std::map<const Previous_clock_branch*, size_t> votes;
      for (auto child : branch.children) {
        if (branch.leaf) {
          const auto& id = d.loads.at(child).name;
          hash = hash_util::fnv1a64_u64(id.size(), hash);
          if (!id.bare()) {
            hash = hash_util::fnv1a64(id.instance().view(), hash);
            hash = hash_util::fnv1a64(":", hash);
          }
          hash = hash_util::fnv1a64(id.pin().view(), hash);
          if (const auto it = owner.find(id); it != owner.end() && it->second->leaf) {
            ++votes[it->second];
          }
        } else {
          const auto& id = d.names.at(child);
          hash = hash_util::fnv1a64_u64(id.size(), hash);
          hash = hash_util::fnv1a64(id, hash);
          if (!owner.empty()) {
            if (const auto it = owner.find(id); it != owner.end() && !it->second->leaf) {
              ++votes[it->second];
            }
          }
        }
      }
      d.names[i] = std::format("__pcrs_clk_{:016x}", hash);
      for (const auto& [old, overlap] : votes) {
        matches.push_back({i, overlap, old->instance, overlap == old->children.size() && overlap == branch.children.size()});
      }
    }
    std::ranges::sort(matches, [](const Match& a, const Match& b) {
      if (a.exact != b.exact) {
        return a.exact;
      }
      if (a.overlap != b.overlap) {
        return a.overlap > b.overlap;
      }
      return std::tie(a.name, a.branch) < std::tie(b.name, b.branch);
    });
    std::set<size_t> reused;
    for (const auto& m : matches) {
      if (reused.contains(m.branch) || nodes.contains(m.name) || !assigned.insert(m.name).second) {
        continue;
      }
      d.names[m.branch] = m.name;
      reused.insert(m.branch);
    }
    for (auto i : level) {
      if (reused.contains(i)) {
        continue;
      }
      // A fresh name is a hash of the members, and a retained name stays with the branch that kept most of its old
      // members: after a regrouping the two can meet (a third build in one workdir). Take the next free identity.
      auto& name = d.names[i];
      auto hash = hash_util::fnv1a64(name);
      for (uint64_t salt = 1; nodes.contains(name) || !assigned.insert(name).second; ++salt) {
        hash = hash_util::fnv1a64_u64(salt, hash);
        name = std::format("__pcrs_clk_{:016x}", hash);
      }
    }
  }
}
Ann_place clock_pose(const pcrs::Clock_branch& branch, const physical::Macro& m, int64_t dbu) {
  Ann_place pose((branch.x_um - m.width / 2) * dbu, (branch.y_um - m.height / 2) * dbu, m.width * dbu, m.height * dbu);
  pose.status = Ann_place::Status::PLACED;
  return pose;
}

// The closest free legal site to the planned pose of a source root buffer (Clock_tree::source_root). Rows lose
// macros (with the halo), fixed cells and hard blockages; movable cells are not legal yet and may overlap it. The
// buffer stays movable: a new fixed node cannot join a continued global placement (DREAMPlace GP rebind inserts only
// movable cells and zero-area terminals). Built once per floorplan; nullopt without a usable row.
class Source_root_sites {
public:
  Source_root_sites(const physical::Floorplan& f, const physical::Technology& t, std::pair<int64_t, int64_t> h) : fp(f), tech(t), halo(h) {}
  std::optional<Ann_place> claim(const physical::Macro& m, const Ann_place& planned) {
    if (!built) {
      built = true;
      try {
        rows = row_gaps(tech, fp, "PCRS source root");
        for (const auto& c : fp.components) {
          const auto role = frame_role(tech, c);
          if (role == Frame_role::obstacle) {
            for (const auto& piece : obstacle_rects(tech, c, halo.first, halo.second)) {
              reserve_gaps(rows, piece);
            }
          } else if (role == Frame_role::fixed_logic) {
            reserve_gaps(rows, padded_rect(tech, c, 0));
          }
        }
        for (const auto& blockage : fp.blockages) {
          if (!blockage.soft) {
            for (const auto& rect : blockage.rectangles) {
              reserve_gaps(rows, rect);
            }
          }
        }
      } catch (const std::invalid_argument&) {
        rows.clear();
      }
    }
    if (rows.empty()) {
      return std::nullopt;
    }
    auto pose = closest_free_site(fp, rows, m, planned.x, planned.y);
    if (!pose) {
      return std::nullopt;
    }
    reserve_gaps(rows, physical::placed_rect(m, *pose, fp.dbu, {0, 0, m.width, m.height}));
    return pose;
  }

private:
  const physical::Floorplan& fp;
  const physical::Technology& tech;
  std::pair<int64_t, int64_t> halo;
  std::vector<Row_gaps> rows;
  bool built = false;
};

void place_clock_branches(physical::Floorplan& fp, const physical::Technology& tech, const std::vector<Clock_distribution>& plans,
                          const std::vector<pcrs::Clock_driver>& drivers, std::pair<int64_t, int64_t> halo = {0, 0}) {
  Source_root_sites source_roots(fp, tech, halo);
  std::map<std::string, physical::Terminal*, std::less<>> terminals;
  for (auto& t : fp.terminals) {
    terminals.emplace(t.name, &t);
  }
  std::set<std::string_view> net_names;
  for (const auto& net : fp.nets) {
    net_names.insert(net.name.view());
  }
  for (const auto& terminal : fp.terminals) {
    net_names.insert(terminal.name);
  }
  for (const auto& d : plans) {
    if (d.merged_into) {
      continue;
    }
    if (d.tree.branches.empty()) {
      auto& root = fp.nets.at(d.net_index);
      if (d.drives_pins()) {
        root.connections = {*d.source_connection};
        root.connections.insert(root.connections.end(), d.sinks.begin(), d.sinks.end());
      }
      root.use = "CLOCK";
      continue;
    }
    const auto& names = d.names;
    const auto child_input = [&](size_t child) -> physical::Connection { return {names.at(child), drivers.at(d.tree.branches.at(child).driver).input}; };
    for (size_t i = 0; i < names.size(); ++i) {
      const auto& branch = d.tree.branches[i];
      const auto& name = names[i];
      const auto& driver = drivers[branch.driver];
      const auto& master = tech.macros.at(driver.master);
      auto pose = clock_pose(branch, master, fp.dbu);
      if (d.tree.source_root == i) {
        pose = source_roots.claim(master, pose).value_or(pose);
      }
      fp.components.push_back({name, driver.master, pose});
      const std::string base = name + "_" + driver.output;
      physical::Net branch_net{base, {{name, driver.output}}, {}, "CLOCK"};
      for (unsigned suffix = 1; !net_names.insert(branch_net.name.view()).second; ++suffix) {
        branch_net.name = base + "_" + std::to_string(suffix);
      }
      for (auto child : branch.children) {
        const auto conn = branch.leaf ? d.sinks.at(child) : child_input(child);
        branch_net.connections.push_back(conn);
        if (conn.instance == "PIN") {
          terminals.at(conn.pin.str())->net = branch_net.name.str();
        }
      }
      if (const auto rule = fp.snapshot_ndr.net_rules.find(d.net); rule != fp.snapshot_ndr.net_rules.end()) {
        fp.snapshot_ndr.net_rules.emplace(branch_net.name.str(), rule->second);
      }
      fp.nets.push_back(std::move(branch_net));
    }
    auto& root_net = fp.nets.at(d.net_index);
    root_net.connections = {*d.source_connection};
    for (auto root : d.tree.roots) {
      root_net.connections.push_back(child_input(root));
    }
    root_net.connections.insert(root_net.connections.end(), d.direct.begin(), d.direct.end());
    root_net.wires.clear();
    root_net.use = "CLOCK";
  }
}

double max_input_cap(const liberty::timing::Pin& pin) {
  double cap = 0;
  for (size_t t = 0; t < 2; ++t) {
    cap = std::max(cap, pin.capacitance_range_ff[t] ? (*pin.capacitance_range_ff[t])[1] : pin.capacitance_ff[t].value_or(0));
  }
  return cap;
}

// The area of the placed standard cells.
double cell_area(const physical::Floorplan& fp, const physical::Technology& lef) {
  double um2 = 0;
  for (const auto& c : fp.components) {
    if (const auto m = lef.macros.find(c.macro.str()); m != lef.macros.end() && m->second.klass.starts_with("CORE")) {
      um2 += m->second.width * m->second.height;
    }
  }
  return um2;
}
// The area that a chain of the buffer takes for each ps that it delays.
double area_per_ps(const pcrs::Clock_driver& buffer) {
  double delay = 0;
  for (const auto& arc : buffer.arcs) {
    delay = std::max(delay, arc.delay.lookup(liberty::timing::Query{buffer.reference_slew_ps, buffer.input_ff}));
  }
  return delay > 0 ? buffer.area_um2 / delay : std::numeric_limits<double>::infinity();
}
std::vector<pcrs::Clock_driver> clock_drivers(const Options& options, const liberty::timing::Library& timing, const physical::Floorplan& fp,
                                             std::vector<pcrs::Clock_driver>& data_drivers) {
  const auto& tech = options.technology();
  const routing::Row_pin_access access(tech.lef, options.legroute_options.route_layers);
  Multirow_options controls;
  controls.access = options.row_access ? &*options.row_access : nullptr;
  controls.templates = &options.multirow_templates;
  controls.core_origins = first_core_rows(fp);
  std::vector<pcrs::Clock_driver> clocks, drivers, pairs;
  std::string rejected;
  for (const auto& cell : tech.cells.clock_models()) {
    if (cell.inputs.size() != 1) {
      continue;
    }
    const auto truth = liberty::cell_truth(cell);
    const bool invert = truth == 0x5555555555555555ULL;
    if (!invert && truth != 0xaaaaaaaaaaaaaaaaULL) {
      continue;
    }
    const auto reject = [&](std::string_view why) { rejected += std::format("; {}: {}", cell.name, why); };
    const bool dedicated = cell.clock_buffer || options.clock_tree_cells.contains(cell.name);
    if (!dedicated && std::ranges::contains(tech.cells.dont_use, cell.name)) {
      reject("dont_use");
      continue;
    }
    if (cell.physical_barrier || detail::matches_dont_use(cell.name, options)
        || (!options.clock_tree_cells.empty() && !options.clock_tree_cells.contains(cell.name))) {
      reject("usage restriction");
      continue;
    }
    const std::array<std::string_view, 2> pins{cell.output, cell.inputs.front()};
    if (const auto why = clock_cell_refusal(tech.lef, access, cell.name, pins); !why.empty()) {
      if (dedicated || options.clock_unmarked_cells) {
        diag::warn("pass.place", "clock-buffer-lef", "unsupported").msg("Skipping clock driver {}: {}", cell.name, why).emit();
      }
      reject(why);
      continue;
    }
    if (!fp.rows.empty() && !has_compatible_rows(tech.lef, fp, cell.name, controls)) {
      reject("incompatible rows for site " + tech.lef.macros.at(cell.name).site);
      continue;
    }
    const auto model = timing.cells.find(cell.name);
    if (model == timing.cells.end() || !model->second.pins.contains(cell.inputs.front())) {
      reject("missing timing model");
      continue;
    }
    pcrs::Clock_driver driver{cell.name,
                              cell.inputs.front(),
                              cell.output,
                              max_input_cap(model->second.pins.at(cell.inputs.front())),
                              cell.max_capacitance_ff.value_or(0),
                              cell.area,
                              cell.resistance_ohm,
                              cell.max_transition_ps.value_or(0),
                              static_cast<size_t>(std::max(0.0, cell.max_fanout.value_or(0))),
                              cell.intrinsic_ps};
    pcrs::characterize_clock_driver(driver, model->second);
    if (driver.arcs.empty()) {
      reject("missing rise/fall delay or slew");
      continue;
    }
    if (!invert) {
      if (!dedicated && options.clock_unmarked_cells) {
        clocks.push_back(driver);  // and it stays one for the data paths
      }
      (dedicated ? clocks : drivers).push_back(std::move(driver));
      continue;
    }
    // A fallback stage is a pair. Charge the first inverter for driving the second, then
    // characterize the second at that slew. Materialize both before naming or timing the tree.
    double slew = 0, delay = 0;
    for (const auto& arc : driver.arcs) {
      const liberty::timing::Query query{driver.reference_slew_ps, driver.input_ff};
      slew = std::max(slew, arc.slew.lookup(query));
      delay = std::max(delay, arc.delay.lookup(query));
    }
    if ((driver.max_load_ff && driver.input_ff > driver.max_load_ff) || (driver.max_slew_ps && slew > driver.max_slew_ps)
        || (driver.input_max_slew_ps && slew > driver.input_max_slew_ps)) {
      reject("inverter cannot drive its mate");
      continue;
    }
    pcrs::characterize_clock_driver(driver, model->second, slew);
    driver.paired_input_delay_ps = delay;
    driver.area_um2 *= 2;
    for (auto& arc : driver.arcs) {
      for (auto& value : arc.delay.values) {
        value += delay;
      }
    }
    pairs.push_back(std::move(driver));
  }
  if (!clocks.empty()) {
    data_drivers = std::move(drivers);
    return clocks;
  }
  if (drivers.empty() && pairs.empty() && options.clock_tree) {
    for (const auto& name : options.clock_tree_cells) {
      if (!timing.cells.contains(name)) {
        rejected += "; " + name + ": absent from Liberty";
      }
    }
    throw std::invalid_argument("no eligible clock buffers or inverter pairs" + rejected);
  }
  return drivers.empty() ? std::move(pairs) : std::move(drivers);
}

void expand_clock_pairs(pcrs::Clock_tree& tree, const std::vector<pcrs::Clock_driver>& drivers) {
  if (drivers.empty() || drivers.front().paired_input_delay_ps < 0) {
    return;
  }
  std::vector<pcrs::Clock_branch> expanded;
  for (auto& branch : tree.branches) {
    const auto& driver = drivers.at(branch.driver);
    if (!branch.leaf) {
      for (auto& child : branch.children) {
        child = child * 2 + 1;
      }
    }
    const auto delay = driver.paired_input_delay_ps;
    branch.cell_delay_ps -= delay;
    branch.delay_ps -= delay;
    branch.input_arrival_ps += delay;
    expanded.push_back(std::move(branch));
    auto& out = expanded.back();
    pcrs::Clock_branch input{out.driver, out.x_um, out.y_um, driver.input_ff, 0, false, {expanded.size() - 1}, delay, driver.reference_slew_ps};
    input.cell_delay_ps = delay;
    input.input_arrival_ps = out.input_arrival_ps - delay;
    expanded.push_back(std::move(input));
  }
  tree.branches = std::move(expanded);
  for (auto& root : tree.roots) {
    root = root * 2 + 1;
  }
  for (auto& [name, index] : tree.chunk_entries) {
    index = index * 2 + 1;
  }
  if (tree.source_root) {
    *tree.source_root = *tree.source_root * 2 + 1;
  }
}

const liberty::timing::Pin& load_pin(const liberty::timing::Library& timing, const physical::Component& instance, const physical::Connection& conn) {
  const auto cell = timing.cells.find(instance.macro);
  if (cell != timing.cells.end()) {
    const auto pin = cell->second.pins.find(conn.pin);
    if (pin != cell->second.pins.end()) {
      return pin->second;
    }
  }
  throw std::runtime_error("clock sink absent from timing library: " + physical::connection_label(conn));
}
// Evaluate Tcl object queries on the same physical names the tree will use.
// The existing placement holds the pins and cells, so parsing drive constraints
// does not require binding another copy of the timing graph.

struct Phase_moves {
  std::map<size_t, Ann_place> poses;
  std::map<std::string, Point> pins;
};

void record_phase_pose(Phase_moves& result, const Result& placed, const physical::Component& cell, const physical::Macro& master, const Ann_place& pose) {
  const auto& fp = placed.floorplan;
  result.poses.emplace(&cell - fp.components.data(), pose);
  for (const auto& [terminal, info] : master.pins) {
    const auto label = physical::connection_label(cell.name, terminal);
    if (placed.pin_locations.contains(label)) {
      const auto off = placement_pin_offset(master, terminal, pose.orientation, fp.dbu);
      result.pins.emplace(label, Point{pose.x + off.first, pose.y + off.second});
    }
  }
}

bool movable_phase_cell(const physical::Floorplan& fp, const physical::Component& cell, const physical::Macro& master) {
  return cell.place.status == physical::Status::PLACED && master.klass.starts_with("CORE") && !master.origin_x && !master.origin_y
         && std::ranges::none_of(fp.blockages, [&](const auto& b) { return b.component == cell.name; });
}

// The clock pins of each latch-based discrete gate fork that the planner keeps on one leaf (the pins a retained phase path
// keeps at the existing source are not among them), and how many fork pins each instance has.
struct Gate_fork_groups {
  std::map<std::string, std::vector<physical::Connection>> groups;
  std::unordered_map<Name, size_t> membership;
};
Gate_fork_groups gate_fork_groups(const physical::Floorplan& fp, const pcrs::Gate_clock_paths& gates) {
  Gate_fork_groups result;
  std::set<size_t> fork_nets;
  for (const auto& gate : gates.gates) {
    fork_nets.insert(gate.upstream_net);
  }
  for (size_t n : fork_nets) {
    for (const auto& conn : fp.nets[n].connections) {
      const auto label = physical::connection_label(conn);
      if (const auto g = gates.leaf_group.find(label); g != gates.leaf_group.end()) {
        ++result.membership[conn.instance];
        if (!gates.direct_sinks.contains(n) || !gates.direct_sinks.at(n).contains(label)) {
          result.groups[g->second].push_back(conn);
        }
      }
    }
  }
  return result;
}

pcrs::Clock_sink gate_fork_sink(const liberty::timing::Library& timing, const physical::Component& cell, const physical::Connection& conn, const Point& pos,
                                double dbu, const std::string& group) {
  const auto& pin = load_pin(timing, cell, conn);
  pcrs::Clock_sink sink{physical::connection_label(conn), pos.first / dbu, pos.second / dbu, max_input_cap(pin), false, pin.max_transition_ps.value_or(0)};
  sink.coupled_group = group;
  return sink;
}

bool gate_fork_fits(const std::vector<pcrs::Clock_sink>& sinks, const std::vector<pcrs::Clock_driver>& drivers, const pcrs::Clock_limits& limits) {
  try {
    return pcrs::plan_clock_leaves(sinks, drivers, limits).size() == 1;
  } catch (const pcrs::Clock_infeasible&) {
    return false;
  }
}

Phase_moves place_clock_phases(const Result& placed, const physical::Technology& tech, const pcrs::Gate_clock_paths& gates, const Clock_instances& instances,
                               bool compact, const liberty::timing::Library& timing, const std::vector<pcrs::Clock_driver>& drivers,
                               const pcrs::Clock_limits& limits, const Clock_chunk_homes& homes, const std::map<std::string, Node, std::less<>>& nodes) {
  Phase_moves result;
  const auto& fp = placed.floorplan;
  if (fp.rows.empty() || (gates.private_phase_targets.empty() && (!compact || gates.leaf_group.empty()))) {
    return result;
  }
  auto rows = unoccupied_rows(tech, fp);
  for (const auto& [name, target] : gates.private_phase_targets) {
    const auto& c = *instances.at(name);
    const auto& m = tech.macros.at(c.macro);
    if (!movable_phase_cell(fp, c, m)) {
      continue;
    }
    const auto& pin = placed.pin_locations.at(target);
    const double x = pin.first - m.width * fp.dbu / 2, y = pin.second - m.height * fp.dbu / 2;
    const auto pose = closest_free_site(fp, rows, m, x, y);
    if (!pose || std::abs(pose->x - x) + std::abs(pose->y - y) >= std::abs(c.place.x - x) + std::abs(c.place.y - y)) {
      continue;
    }
    reserve_gaps(rows, physical::placed_rect(m, *pose, fp.dbu, {0, 0, m.width, m.height}));
    record_phase_pose(result, placed, c, m, *pose);
  }
  if (!compact || std::ranges::any_of(fp.nets, [](const auto& net) { return !net.wires.empty(); })) {
    return result;
  }
  // These pins share an electrical clock edge at a latch-based gate. Keep the fork intact.
  // Only try moving its members if no permitted driver can serve their actual positions.
  const auto [groups, membership] = gate_fork_groups(fp, gates);
  for (const auto& [group, pins] : groups) {
    if (pins.size() < 2 || pins.size() > limits.fanout) {
      continue;
    }
    std::vector<pcrs::Clock_sink> sinks;
    std::vector<double> xs, ys, stationary_x, stationary_y;
    std::vector<bool> movable;
    for (const auto& conn : pins) {
      const auto label = physical::connection_label(conn);
      const auto& pos = result.pins.contains(label) ? result.pins.at(label) : placed.pin_locations.at(label);
      const auto& cell = *instances.at(conn.instance.str());
      sinks.push_back(gate_fork_sink(timing, cell, conn, pos, fp.dbu, group));
      xs.push_back(pos.first);
      ys.push_back(pos.second);
      movable.push_back(membership.at(conn.instance) == 1 && !result.poses.contains(&cell - fp.components.data())
                        && movable_phase_cell(fp, cell, tech.macros.at(cell.macro)));
      if (!movable.back()) {
        stationary_x.push_back(pos.first);
        stationary_y.push_back(pos.second);
      }
    }
    const auto fits = [&] { return gate_fork_fits(sinks, drivers, limits); };
    if (fits()) {
      continue;
    }
    const std::vector<std::array<double, 4>>* region = nullptr;
    if (!homes.regions.empty()) {
      const auto home = [&](const physical::Connection& conn) {
        const auto label = physical::connection_label(conn);
        return homes.home(conn, nodes, instances, false, placed.pin_locations.at(label));
      };
      if (homes.regions.size() == 1) {
        region = &homes.regions.begin()->second;
      } else {
        const auto owner = home(pins.front());
        if (!std::ranges::all_of(pins, [&](const auto& conn) { return home(conn) == owner; })) {
          continue;
        }
        region = &homes.regions.at(owner);
      }
    }
    const auto inside_region = [&](const Ann_place& pose) {
      return !region || std::ranges::any_of(*region, [&](const auto& box) {
        return pose.x >= box[0] && pose.y >= box[1] && pose.x + pose.width <= box[2] && pose.y + pose.height <= box[3];
      });
    };
    const auto median = [](std::vector<double>& a) {
      std::ranges::sort(a);
      return std::midpoint(a[(a.size() - 1) / 2], a[a.size() / 2]);
    };
    const double cx = median(stationary_x.empty() ? xs : stationary_x);
    const double cy = median(stationary_y.empty() ? ys : stationary_y);
    std::vector<size_t> order(pins.size());
    std::iota(order.begin(), order.end(), 0);
    const auto distance = [&](size_t i) { return std::abs(sinks[i].x_um * fp.dbu - cx) + std::abs(sinks[i].y_um * fp.dbu - cy); };
    std::ranges::stable_sort(order, std::greater<>{}, distance);
    auto trial_rows = rows;
    Phase_moves trial;
    for (size_t i : order) {
      if (!movable[i]) {
        continue;
      }
      const auto& conn = pins[i];
      const auto& cell = *instances.at(conn.instance.str());
      const auto& master = tech.macros.at(cell.macro);
      const auto off = placement_pin_offset(master, conn.pin, cell.place.orientation, fp.dbu);
      auto pose = closest_free_site(fp, trial_rows, master, cx - off.first, cy - off.second);
      if (!pose || !inside_region(*pose)) {
        continue;
      }
      const auto position = [&](const Ann_place& candidate) {
        const auto offset = placement_pin_offset(master, conn.pin, candidate.orientation, fp.dbu);
        return Point{candidate.x + offset.first, candidate.y + offset.second};
      };
      const auto [x, y] = position(*pose);
      if (std::abs(x - cx) + std::abs(y - cy) >= distance(i)) {
        continue;
      }
      const auto set_position = [&](const Ann_place& candidate) {
        const auto [px, py] = position(candidate);
        sinks[i].x_um = px / fp.dbu;
        sinks[i].y_um = py / fp.dbu;
      };
      set_position(*pose);
      const bool feasible = fits();
      if (feasible) {
        // The median is only a direction. Keep the nearest tested legal pose that
        // still lets the complete fork meet the characterized electrical limits.
        const auto far = *pose;
        double lo = 0, hi = 1;
        for (int step = 0; step < 8; ++step) {
          const double t = std::midpoint(lo, hi);
          auto probe
              = closest_free_site(fp, trial_rows, master, std::lerp(double(cell.place.x), double(far.x), t), std::lerp(double(cell.place.y), double(far.y), t));
          if (!probe || !inside_region(*probe)) {
            lo = t;
            continue;
          }
          set_position(*probe);
          if (fits()) {
            hi = t;
            if (std::abs(probe->x - cell.place.x) + std::abs(probe->y - cell.place.y) < std::abs(pose->x - cell.place.x) + std::abs(pose->y - cell.place.y)) {
              pose = probe;
            }
          } else {
            lo = t;
          }
        }
        set_position(*pose);
      }
      reserve_gaps(trial_rows, physical::placed_rect(master, *pose, fp.dbu, {0, 0, master.width, master.height}));
      record_phase_pose(trial, placed, cell, master, *pose);
      if (feasible) {
        std::fprintf(stderr, "PCRS: compacted %zu of %zu cells for a common clock leaf at %s\n", trial.poses.size(), pins.size(), group.c_str());
        result.poses.merge(trial.poses);
        result.pins.merge(trial.pins);
        rows.swap(trial_rows);
        break;
      }
    }
  }
  return result;
}

// The discrete gate forks whose clock pins, at their positions after place_clock_phases, no legal leaf driver reaches
// (compaction off, no free site toward the fork, a fork across floorplan regions, routed nets). The planner cuts these
// forks by position (Clock_limits::cut_forks) instead of failing the build; any other fork stays refused.
std::set<Pin_label> unfit_gate_forks(const Result& placed, const pcrs::Gate_clock_paths& gates, const Clock_instances& instances, const Phase_moves& phases,
                                     const liberty::timing::Library& timing, const std::vector<pcrs::Clock_driver>& drivers, const pcrs::Clock_limits& limits) {
  std::set<Pin_label> unfit;
  if (gates.leaf_group.empty()) {
    return unfit;
  }
  const auto& fp = placed.floorplan;
  for (const auto& [group, pins] : gate_fork_groups(fp, gates).groups) {
    if (pins.size() < 2 || pins.size() > limits.fanout) {
      continue;  // a fork larger than a leaf is cut by the planner itself
    }
    std::vector<pcrs::Clock_sink> sinks;
    for (const auto& conn : pins) {
      const auto label = physical::connection_label(conn);
      const auto moved = phases.pins.find(label);
      const auto& pos = moved != phases.pins.end() ? moved->second : placed.pin_locations.at(label);
      sinks.push_back(gate_fork_sink(timing, *instances.at(conn.instance.str()), conn, pos, fp.dbu, group));
    }
    if (!gate_fork_fits(sinks, drivers, limits)) {
      unfit.insert(Pin_label(group));
    }
  }
  return unfit;
}

class Clock_sdc_design final : public timing::fast::Sdc_design {
public:
  Clock_sdc_design(const physical::Floorplan& fp, const physical::Technology& tech, const Clock_instances& cells)
      : floorplan(fp), technology(tech), instances(cells) {
    for (const auto& net : fp.nets) {
      net_names.insert(net.name);
    }
  }

  mutable bool queried_internals = false;
  mutable std::set<std::string, std::less<>> named_cells, named_nets;  // the ones a constraint spells out
  void ports(const std::function<void(std::string_view, bool)>& visit) const override {
    for (const auto& port : floorplan.terminals) {
      visit(port.name, port.direction == "INPUT");
    }
  }
  void pins(const std::function<void(std::string_view, std::string_view)>& visit) const override {
    queried_internals = true;
    for (const auto& [instance, component] : instances) {
      for (const auto& [name, pin] : technology.macros.at(component->macro).pins) {
        visit(instance, name);
      }
    }
  }
  bool has_pin(std::string_view instance, std::string_view pin) const override {
    queried_internals = true;
    const auto it = instances.find(instance);
    if (it == instances.end() || !technology.macros.at(it->second->macro).pins.contains(std::string(pin))) {
      return false;
    }
    named_cells.emplace(instance);
    return true;
  }
  void cells(const std::function<void(std::string_view)>& visit) const override {
    queried_internals = true;
    for (const auto& [name, component] : instances) {
      visit(name);
    }
  }
  bool has_cell(std::string_view name) const override {
    queried_internals = true;
    if (!instances.contains(name)) {
      return false;
    }
    named_cells.emplace(name);
    return true;
  }
  void nets(const std::function<void(std::string_view)>& visit) const override {
    queried_internals = true;
    for (const auto& net : floorplan.nets) {
      visit(net.name);
    }
  }
  bool has_net(std::string_view name) const override {
    queried_internals = true;
    if (!net_names.contains(name)) {
      return false;
    }
    named_nets.emplace(name);
    return true;
  }

private:
  const physical::Floorplan& floorplan;
  const physical::Technology& technology;
  const Clock_instances& instances;
  std::set<std::string_view> net_names;
};

// The cells and nets a constraint refers to, directly or through a pattern. An edit that removes one of them changes the constraint.
struct Constrained_objects {
  std::set<std::string, std::less<>> cells, nets;
};
Constrained_objects constrained_objects(const timing::fast::Sdc& sdc) {
  Constrained_objects result;
  const auto protect = [&](const auto& objects) {
    using Kind = timing::fast::Sdc_object::Kind;
    for (const auto& obj : objects) {
      if (obj.kind == Kind::cell) {
        result.cells.insert(obj.name);
      }
      if (obj.kind == Kind::pin) {
        result.cells.insert(obj.name.substr(0, obj.name.rfind('/')));
      }
      if (obj.kind == Kind::net) {
        result.nets.insert(obj.name);
      }
    }
  };
  for (const auto& clock : sdc.clocks) {
    protect(clock.sources);
  }
  for (const auto& path : sdc.false_paths) {
    protect(path.from);
    protect(path.through);
    protect(path.to);
  }
  for (const auto& path : sdc.max_delays) {
    protect(path.from);
    protect(path.to);
  }
  for (const auto& path : sdc.clock_exceptions) {
    protect(path.from);
    protect(path.to);
  }
  for (const auto& latency : sdc.sink_latencies) {
    protect(std::span(&latency.pin, 1));
  }
  for (const auto& [object, value] : sdc.cases) {
    protect(std::span(&object, 1));
  }
  protect(sdc.disabled);
  return result;
}

// The plain buffers of the mapped netlist between a clock source and its sinks. Synthesis chose their drive for a net without a
// placement, and each of them cuts one distribution into two that are planned and balanced apart. A cell that the design or a
// constraint names is a point of the clock that somebody relies on, and a buffer in front of a port gives the port its net: both
// stay. So does one whose wires are there already. `skipped` says why no buffer is looked for.
Clock_buffers synthesis_clock_buffers(const Result& placed, const Options& options, const liberty::timing::Library& timing, const Prects_networks& roles,
                                      std::string_view sdc_text, std::string& skipped) {
  if (options.mutation_policy().no_buffer_edits) {
    skipped = "the mutation policy forbids buffer edits";
    return {};
  }
  const auto& tech = options.technology();
  const auto& fp = placed.floorplan;
  std::set<std::string_view> masters;
  for (const auto& cell : tech.cells.clock_models()) {
    if (!cell.physical_barrier && detail::identity(cell)) {
      masters.insert(cell.name);
    }
  }
  Clock_instances instances;
  for (const auto& c : fp.components) {
    instances.emplace(c.name, &c);
  }
  struct Ends {
    std::optional<size_t> input, output;
    bool stays = false;
  };
  std::map<std::string, Ends, std::less<>> buffers;
  for (size_t i = 0; i < fp.nets.size(); ++i) {
    if (!roles.clock_nets.at(i)) {
      continue;
    }
    const auto& pins = fp.nets[i].connections;
    const bool port = std::ranges::any_of(pins, [](const auto& c) { return c.instance == "PIN"; });
    const bool routed = !fp.nets[i].wires.empty();
    for (const auto& c : pins) {
      const auto cell = instances.find(c.instance.str());
      if (cell == instances.end() || !masters.contains(cell->second->macro.view())) {
        continue;
      }
      auto& ends = buffers[c.instance.str()];
      const bool output = tech.lef.macros.at(cell->second->macro).pins.at(c.pin).direction == "OUTPUT";
      (output ? ends.output : ends.input) = i;
      ends.stays |= routed || (output && port);
    }
  }
  std::erase_if(buffers, [](const auto& item) { return !item.second.input || !item.second.output || item.second.stays; });
  if (!buffers.empty() && !sdc_text.empty()) {
    Clock_sdc_design design(fp, tech.lef, instances);
    const auto sdc = timing::fast::read_sdc(sdc_text, {timing.time_unit_ps, timing.capacitance_unit_ff}, design);
    if (!sdc.unsupported.empty()) {
      skipped = "the SDC has a command the timing engine cannot express: " + sdc.unsupported.front();
      return {};
    }
    const auto constrained = constrained_objects(sdc);
    std::erase_if(buffers, [&](const auto& item) {
      const auto net = fp.nets[*item.second.output].name.view();
      return constrained.cells.contains(item.first) || design.named_cells.contains(item.first) || constrained.nets.contains(net)
             || design.named_nets.contains(net);
    });
  }
  Clock_buffers result;
  if (!buffers.empty()) {
    for (auto node : placed.graph->body().nodes()) {
      if (buffers.contains(node.get_name()) && !detail::keep_structure(node)) {
        result.emplace(node.get_name(), node);
      }
    }
  }
  return result;
}

pcrs::Clock_driver source_cell(const Technology& tech, const liberty::timing::Cell& cell, const liberty::timing::Pin& out, const Prects_library& roles,
                               std::optional<double> input_slew, std::string_view clock_input = {}) {
  pcrs::Clock_driver model;
  model.master = cell.name;
  model.output = out.name;
  model.max_load_ff = out.max_capacitance_ff.value_or(0);
  model.max_slew_ps = out.max_transition_ps.value_or(0);
  for (const auto& drive : tech.cells.drives) {
    if (drive.name == cell.name && drive.output == out.name) {
      model.max_fanout = static_cast<size_t>(drive.max_fanout.value_or(0));
      model.max_load_ff = out.max_capacitance_ff.value_or(drive.max_capacitance_ff.value_or(0));
      model.max_slew_ps = out.max_transition_ps.value_or(drive.max_transition_ps.value_or(0));
      model.resistance_ohm = drive.resistance_ohm;
      model.intrinsic_ps = drive.intrinsic_ps;
      break;
    }
  }
  // For a gate with a known clock input, exclude its enable arc. At another
  // generated clock output, bound the waveform over its characterized inputs.
  const auto links = roles.links.find(cell.name);
  std::set<std::string> inputs;
  for (const auto& arc : out.arcs) {
    if (!clock_input.empty() && arc.related_pin != clock_input) {
      continue;
    }
    if (links == roles.links.end() || std::ranges::find(links->second, std::pair{arc.related_pin, out.name}) != links->second.end()) {
      inputs.insert(arc.related_pin);
    }
  }
  for (const auto& name : inputs) {
    const auto input = cell.pins.find(name);
    if (input == cell.pins.end()) {
      continue;
    }
    pcrs::Clock_driver arc_driver;
    arc_driver.input = name;
    arc_driver.output = out.name;
    arc_driver.input_ff = max_input_cap(input->second);
    pcrs::characterize_clock_driver(arc_driver, cell, input_slew);
    model.arcs.insert(model.arcs.end(), std::make_move_iterator(arc_driver.arcs.begin()), std::make_move_iterator(arc_driver.arcs.end()));
  }
  model.reference_slew_ps = input_slew.value_or(0);
  return model;
}

// A Liberty `dont_use` gate takes the place of another one only: synthesis falls back to these when no ordinary gate
// has a physical view.
bool may_replace_gate(const liberty::Cell_library& cells, const std::string& from, const std::string& to) {
  return !std::ranges::contains(cells.dont_use, to) || std::ranges::contains(cells.dont_use, from);
}

// The cells that sizing may put in the place of one in the clock network, that one among them: the same function on the same pins, in a cell
// of the same kind. Each as the driver of `output` behind the clock at `input`, with its area.
std::vector<pcrs::Clock_driver> equal_cells(const Options& options, const liberty::timing::Library& timing, const Prects_library& roles,
                                            const std::string& master, const std::string& input, const std::string& output) {
  const auto& tech = options.technology();
  std::vector<std::pair<std::string, double>> cells;
  for (const auto* cell : detail::drive_ladder(master, options)) {
    cells.emplace_back(cell->name, cell->area);
  }
  if (const auto gate = std::ranges::find(tech.cells.icgs, master, &liberty::Icg_cell::name); gate != tech.cells.icgs.end()) {
    const auto kind = [](const liberty::Icg_cell& g) { return std::tie(g.state_model, g.clk_pin, g.en_pin, g.test_pin, g.out_pin); };
    const auto& frame = tech.lef.macros.at(master);
    const routing::Row_pin_access access(tech.lef, options.legroute_options.route_layers);
    for (const auto& other : tech.cells.icgs) {
      const auto macro = tech.lef.macros.find(other.name);
      const bool same = other.name == master
                        || (!other.state_model.empty() && kind(other) == kind(*gate) && may_replace_gate(tech.cells, master, other.name)
                            && !detail::matches_dont_use(other.name, options) && macro != tech.lef.macros.end() && macro->second.klass == frame.klass
                            && macro->second.site == frame.site && macro->second.height == frame.height);
      std::vector<std::string_view> pins{other.clk_pin, other.en_pin, other.out_pin};
      if (!other.test_pin.empty()) {
        pins.push_back(other.test_pin);
      }
      if (same && (other.name == master || access.allows(macro->second, pins))) {
        cells.emplace_back(other.name, other.area);
      }
    }
  }
  std::vector<pcrs::Clock_driver> result;
  for (const auto& [name, area] : cells) {
    const auto cell = timing.cells.find(name);
    if (cell == timing.cells.end() || !cell->second.pins.contains(input) || !cell->second.pins.contains(output)) {
      continue;
    }
    auto driver = source_cell(tech, cell->second, cell->second.pins.at(output), roles, {}, input);
    if (driver.arcs.empty()) {
      continue;
    }
    const auto& clock = cell->second.pins.at(input);
    driver.input = input;
    driver.input_ff = max_input_cap(clock);
    driver.input_max_slew_ps = clock.max_transition_ps.value_or(0);
    driver.area_um2 = area;
    if (!driver.max_fanout || driver.max_fanout > options.clock_source_fanout) {
      driver.max_fanout = options.clock_source_fanout;
    }
    result.push_back(std::move(driver));
  }
  return result;
}
}  // namespace
Clock_chunk_homes::Clock_chunk_homes(const std::shared_ptr<const std::string>& plan) {
  if (!plan) {
    return;
  }
  rapidjson::Document doc;
  doc.Parse(plan->c_str());
  if (!doc.IsObject() || !doc.HasMember("chunks") || !doc["chunks"].IsArray()) {
    throw std::runtime_error("invalid accepted chunk plan at clock synthesis");
  }
  for (const auto& row : doc["chunks"].GetArray()) {
    std::string home = row["id"].GetString();
    if (row.HasMember("worker_prefix") && row["worker_prefix"].IsString()) {
      workers.emplace(row["worker_prefix"].GetString(), home);
    }
    for (const auto& member : row["members"].GetArray()) {
      if (!members.emplace(std::pair{member["macro"].GetBool(), std::string(member["id"].GetString())}, home).second) {
        throw std::runtime_error("ambiguous floorplan owner at clock synthesis");
      }
      if (member.HasMember("obstacle") && member["obstacle"].GetBool()) {
        obstacles.emplace(member["id"].GetString());
      }
    }
    auto& boxes = regions[home];
    auto add = [&](const auto& b) { boxes.push_back({b[0].GetDouble(), b[1].GetDouble(), b[2].GetDouble(), b[3].GetDouble()}); };
    if (row.HasMember("region_dbu")) {
      for (const auto& b : row["region_dbu"].GetArray()) {
        add(b);
      }
    }
    if (boxes.empty()) {
      add(row["box_dbu"]);
    }
  }
}

std::string_view Clock_chunk_homes::member(bool macro, std::string_view key) const {
  auto owner = members.find({macro, std::string(key)});
  if (owner == members.end()) {
    owner = members.find({macro, gu::logical_hier_name(std::string(key), true)});
  }
  return owner != members.end() ? std::string_view(owner->second) : std::string_view{};
}

std::string Clock_chunk_homes::locate(bool macro, std::string_view key, Point pos) const {
  if (regions.size() < 2) {
    return {};
  }
  if (const auto owner = member(macro, key); !owner.empty()) {
    return std::string(owner);
  }
  double best = std::numeric_limits<double>::infinity();
  std::string_view result;
  for (const auto& [name, boxes] : regions) {
    for (const auto& b : boxes) {
      const double distance = std::max({b[0] - pos.first, pos.first - b[2], 0.}) + std::max({b[1] - pos.second, pos.second - b[3], 0.});
      if (distance < best) {
        best = distance;
        result = name;
      }
    }
  }
  return std::string(result);
}

std::string Clock_chunk_homes::home(const physical::Connection& pin, const std::map<std::string, Node, std::less<>>& nodes, const Clock_instances& instances,
                                    bool macro, Point pos) const {
  if (regions.size() < 2) {
    return {};
  }
  std::string key;
  if (pin.instance != "PIN") {
    if (!workers.empty()) {
      const auto name = pin.instance.view();
      if (auto owner = workers.find(name.substr(0,name.find('.'))); owner != workers.end()) {
        return owner->second;
      }
    }
    auto node = nodes.at(pin.instance.str());
    if (macro) {
      key = pin.instance.str();
    } else if (gu::Color_group::has(node)) {
      key = gu::Color_group::text(node);
    } else if (gu::Placement_block::has(node)) {
      key = gu::Placement_block::text(node);
    }
    const auto& pose = instances.at(pin.instance.str())->place;
    pos = {pose.x + .5 * pose.width, pose.y + .5 * pose.height};
  }
  return locate(macro, key, pos);
}

Clock_planning_model clock_planning_model(const Options& options, const liberty::timing::Library& timing, const physical::Floorplan& fp,
                                          const Net_wire_rc& wires) {
  const double dbu = fp.dbu;

  const auto& rc = wires.clock;
  const auto scaled = [&](const std::array<double, 2>& factors) {
    return Wire_rc{rc.horizontal_r * factors[0], rc.horizontal_c * factors[1], rc.vertical_r * factors[0], rc.vertical_c * factors[1], rc.source};
  };
  const auto leaf_rc = scaled(options.clock_leaf_rc_scale), trunk_rc = scaled(options.clock_trunk_rc_scale);
  pcrs::Clock_limits limits{options.clock_leaf_fanout, std::max(rc.horizontal_c, rc.vertical_c), std::max(rc.horizontal_r, rc.vertical_r),
                            options.clock_leaf_radius_um};
  limits.balance = options.clock_balance;
  limits.outward = true;
  // A leaf may wait longer than the arrivals differ then, so that all of them can have some of it in common.
  limits.common_delay_at_root = options.clock_windows && options.clock_window_hold_loss > 0;
  limits.trunk_drive_steps = options.clock_trunk_drive_steps;
  limits.source_buffer = options.clock_source_buffer;
  limits.source_root_um = options.clock_source_root_um;
  limits.trunk_fanout = options.clock_trunk_fanout;
  limits.fast_trunk = options.clock_fast_trunk;
  limits.split_scheduled_leaves
      = (options.clock_balance || options.clock_balance_unverified || options.clock_split_scheduled_leaves) && !options.clock_leaf_schedule.empty();
  limits.leaf_rc = per_um(leaf_rc);
  limits.trunk_rc = per_um(trunk_rc);
  limits.dbu_per_um = dbu;
  limits.directional_rc = per_um(rc);
  std::vector<pcrs::Clock_driver> data_drivers;
  auto drivers = clock_drivers(options, timing, fp, data_drivers);
  if (!drivers.empty() && !fp.rows.empty() && options.technology().lef.sites.contains(fp.rows.front().site)) {
    // Where the middle of the narrowest buffer cannot stand: on a macro, on its margins unless they take buffers, and outside the core.
    const auto& tech = options.technology().lef;
    const bool in_margins = options.legroute_options.margin_repeaters;
    const auto halo = placement_buffer_halo(options, tech.sites.at(fp.rows.front().site), fp.dbu);
    double half_width = std::numeric_limits<double>::infinity(), half_height = 0;
    for (auto& driver : drivers) {
      const auto& macro = tech.macros.at(driver.master);
      driver.side_um = macro.width / 2;
      half_width = std::min(half_width, macro.width / 2);
      half_height = std::max(half_height, macro.height / 2);
    }
    for (auto& driver : drivers) {
      driver.side_um -= half_width;
    }
    limits.delay_pitch_um = 8 * half_width;  // room for the stages on the way back and for as much of the logic
    for (const auto& component : fp.components) {
      if (frame_role(tech, component) == Frame_role::obstacle && !tech.macros.at(component.macro).klass.starts_with("CORE")) {
        const bool mask = physical::placement_mask(component, tech) != physical::Placement_mask::none;
        const auto margin = mask || in_margins ? gcell::Macro_halo{}
                                               : gcell::margin_for(options.legroute_options.macro_halos, component.name.view(), halo.first, halo.second);
        for (const auto& outline : obstacle_rects(tech, component, 0, 0)) {
          const auto r = margin.expand(outline);
          limits.obstacles.push_back({r.xl / dbu - half_width, r.yl / dbu - half_height, r.xh / dbu + half_width, r.yh / dbu + half_height});
        }
      }
    }
    constexpr double far = 1e9;
    double xl = far, yl = far, xh = -far, yh = -far;
    for (const auto& row : fp.rows) {
      const auto& site = tech.sites.at(row.site);
      xl = std::min(xl, row.x / dbu);
      yl = std::min(yl, row.y / dbu);
      xh = std::max(xh, (row.x + row.count * row.step) / dbu);
      yh = std::max(yh, row.y / dbu + site.height);
    }
    limits.outside = {
        {           -far,             -far, xl + half_width,              far},
        {xh - half_width,             -far,             far,              far},
        {           -far,             -far,             far, yl + half_height},
        {           -far, yh - half_height,             far,              far}
    };
    if (!limits.obstacles.empty()) {
      limits.obstacles.insert(limits.obstacles.end(), limits.outside.begin(), limits.outside.end());
    }
  }

  Clock_planning_model result{std::move(drivers), wires, leaf_rc, trunk_rc, limits};
  result.data_drivers = std::move(data_drivers);
  if (options.clock_gated_leaves && options.clock_balance) {
    const auto& tech = options.technology();
    for (const auto& gate : tech.cells.icgs) {
      auto cell = timing.cells.find(gate.name);
      if (cell == timing.cells.end() || !cell->second.pins.contains(gate.clk_pin) || !cell->second.pins.contains(gate.out_pin)) {
        continue;
      }
      const auto& input = cell->second.pins.at(gate.clk_pin);
      auto driver = source_cell(tech, cell->second, cell->second.pins.at(gate.out_pin), {}, {}, gate.clk_pin);
      driver.input = gate.clk_pin;
      driver.input_ff = max_input_cap(input);
      driver.input_max_slew_ps = input.max_transition_ps.value_or(0);
      if (!driver.arcs.empty() && driver.input_ff > 0) {
        result.gate_drivers.emplace(gate.name, std::move(driver));
      }
    }
  }
  return result;
}

std::set<std::string> build_clock_tree(Result& placed, const Options& options, const std::vector<std::string>& macro_libraries, std::string_view sdc_text) {
  return build_clock_tree(placed, options, macro_libraries, sdc_text, nullptr);
}

std::set<std::string> build_clock_tree(Result& placed, const Options& options, const std::vector<std::string>& macro_libraries, std::string_view sdc_text,
                                       std::unique_ptr<timing::fast::Physical_ranker> timer) {
  return build_clock_handoff(placed, options, macro_libraries, sdc_text, std::move(timer)).buffers;
}

// The clock decisions of the authored centroids (placement hints) joined with the explicit inputs of the options: a wanted
// arrival or a leaf drive step on a centroid is the same decision as one in arrival_targets or leaf_schedule.
static std::optional<Options> options_with_centroid_clock(const Options& options, Result& placed) {
  std::shared_ptr<const metadata::Bundle> bundle = options.gui ? std::make_shared<const metadata::Bundle>(options.gui->intent()) : options.metadata;
  if (!bundle || !placed.graph) {
    return std::nullopt;
  }
  const auto& tech = options.technology();
  const auto& fp = placed.floorplan;
  bool any = false;
  for (const auto* record : bundle->select("livehd.placement.hints", fp.design)) {
    any = any || record->IsObject();
  }
  if (!any) {
    return std::nullopt;
  }
  const auto scopes = placement_hint_scopes(*placed.graph, tech.lef);
  Placement_hints hints(bundle, fp.design, scopes, {}, fp.dbu, true);
  if (hints.centroids().empty()) {
    return std::nullopt;
  }
  std::map<std::string, std::string> clock_pin;  // flop master -> its clock pin
  for (const auto* family : {&tech.cells.dffs, &tech.cells.async_dffs}) {
    for (const auto& flop : *family) {
      clock_pin.emplace(flop.name, flop.clk_pin);
    }
  }
  std::unordered_map<std::string, std::string> label;  // normalized instance name -> "instance:clock pin"
  for (const auto& component : fp.components) {
    if (const auto pin = clock_pin.find(component.macro); pin != clock_pin.end()) {
      label.emplace(gu::logical_hier_name(component.name, true), component.name + ":" + pin->second);
    }
  }
  const auto derived = centroid_clock_inputs(
      hints.centroids(),
      [&](const std::string& name) {
        const auto found = label.find(name);
        return found == label.end() ? std::string{} : found->second;
      },
      options.clock_arrival_targets, options.clock_leaf_schedule);
  if (derived.empty()) {
    return std::nullopt;
  }
  Options merged = options;
  merged.clock_arrival_targets.insert(derived.arrival.begin(), derived.arrival.end());
  merged.clock_leaf_schedule.insert(derived.schedule.begin(), derived.schedule.end());
  merged.clock_balance = merged.balances_clock();
  return merged;
}

static Clock_handoff build_clock_handoff_impl(Result& placed, const Options& base_options, const std::vector<std::string>& macro_libraries,
                                              std::string_view sdc_text, std::unique_ptr<timing::fast::Physical_ranker> timer,
                                              const Previous_clock_branches& previous, Clock_forecast* forecast) {
  const auto centroid_options = options_with_centroid_clock(base_options, placed);
  const auto& options = centroid_options ? *centroid_options : base_options;
  Clock_driver_pins driver_pins;
  const auto& tech = options.technology();
  std::set<std::string> constant_masters;  // tie cells: a clock net they drive is a constant, not a clock domain
  for (const auto& model : tech.cells.constants) {
    constant_masters.insert(model.name);
  }
  // Counted for diagnosis; no report reads them yet (clang -Werror,-Wunused-but-set-variable).
  [[maybe_unused]] size_t constant_domains = 0, retained_demoted = 0;
  auto& graph = *placed.graph;
  auto& fp = placed.floorplan;
  std::string extra;
  std::set<std::string> loaded{options.liberty};
  for (const auto& path : macro_libraries) {
    if (loaded.insert(path).second) {
      const auto contents = file_utils::read_file(path);
      if (!contents) {
        throw std::runtime_error("cannot read PCRS macro timing library: " + path);
      }
      extra += "\n" + *contents;
    }
  }
  add_clock_pins(placed.prects, tech.macro_clock_pins(extra));
  const auto clock_library = tech.clock_library(std::move(extra));
  const auto& timing = *clock_library;
  Prects_networks roles;
  pcrs::Gate_clock_paths gates;
  // A worker can start at a cut downstream of the original clock port.
  // Its scheduled sinks remain clocks even if a gate or mixed-use fork
  // would otherwise make this isolated component look like data.
  rapidjson::Document worker_input;
  if (!options.worker_clock.empty()) {
    worker_input.Parse(file_utils::read_file(options.worker_clock).value_or("").c_str());
    if (!worker_input.IsObject() || !worker_input.HasMember("sinks") || !worker_input["sinks"].IsObject() || !worker_input.HasMember("balance")
        || !worker_input["balance"].IsBool()) {
      throw std::invalid_argument("invalid unified PCRS worker schedule " + options.worker_clock);
    }
    for (const auto& entry : worker_input["sinks"].GetObject()) {
      placed.prects.clock_pins.emplace(entry.name.GetString());
    }
    for (const auto& t : fp.terminals) {
      if (t.use == "CLOCK" && t.direction == "INPUT") {
        placed.prects.clock_ports.emplace(t.name);
      }
    }
  }
  const auto find_clock_nets = [&] {
    roles = prects_networks(tech.lef, fp, placed.prects);
    gates = pcrs::discrete_gate_paths(fp, tech.cells, roles.clock_nets);
    for (const auto& gate : gates.gates) {
      // The common fork and the actual gate input can be on different nets.
      // Both carry clock insertion to the gated sinks, including when an
      // opposite-edge enable permits buffering each arm independently.
      roles.clock_nets[gate.output_net] = true;
      roles.clock_nets[gate.upstream_net] = true;
      roles.clock_nets[gate.latch_net] = true;
    }
    for (const auto net : gates.arm_nets) {
      roles.clock_nets[net] = true;
    }
  };
  find_clock_nets();
  std::string bypass_skipped;
  const auto bypassed = options.clock_bypass_buffers ? synthesis_clock_buffers(placed, options, timing, roles, sdc_text, bypass_skipped) : Clock_buffers{};
  if (!bypassed.empty()) {
    strip_clock_buffers(placed, tech.lef, bypassed);
    find_clock_nets();
  }
  std::map<size_t, std::string_view> gate_clock_arcs;
  std::set<Pin_label> discrete_clock_inputs;
  for (const auto& gate : gates.gates) {
    discrete_clock_inputs.emplace(gate.clock_fork_pin);
    discrete_clock_inputs.emplace(gate.instance, gate.clock_pin);
    gate_clock_arcs.emplace(gate.output_net, gate.clock_pin);
  }
  auto unmatched_targets = options.clock_arrival_targets;
  Clock_wire_context context{&fp, options.clock_coupling.get()};
  if (options.uses_clock_coupling()) {
    context.placed_span = placed_wire_span(fp, tech.lef);
  }
  auto clock_wire = options.net_wire(tech.lef, context);
  clock_wire.clock = Wire_rc(dominant_clock_rc(clock_wire, fp));  // the tree is planned with the clock nets' NDR spacing
  auto [drivers, wires, leaf_rc, trunk_rc, limits, gate_drivers, data_drivers] = clock_planning_model(options, timing, fp, clock_wire);
  Clock_rc_estimator estimate;
  if (options.unified_clock && placed.parasitics && timer) {
    // The signal search already has the local routed loads. Only wires
    // with changed terminals, including new clock branches, need a model.
    std::map<Pin_label, const physical::Rc_net*> measured;
    for (const auto& net : placed.parasitics->nets) {
      measured.emplace(net.driver, &net);
    }
    estimate = [&, stored = std::move(measured)](const physical::Floorplan& frame, const auto& branches) {
      auto rc = estimate_floorplan_rc(frame, tech.lef, wires, branches);
      const auto pins = [](const physical::Rc_net& net) {
        std::vector<Pin_label> labels;
        for (const auto& n : net.nodes) {
          if (!n.pin.empty()) {
            labels.push_back(n.pin);
          }
        }
        std::ranges::sort(labels);
        return labels;
      };
      for (auto& net : rc.nets) {
        if (branches.contains(net.driver.str())) {
          continue;
        }
        if (auto old = stored.find(net.driver); old != stored.end() && pins(net) == pins(*old->second)) {
          net = *old->second;
        }
      }
      return Clock_rc_estimate{std::move(rc)};
    };
  } else if (options.clock_rcx && (timer || forecast)) {
    // A common track grid keeps the same frame for all candidates. Recompute signal demand
    // on each trial, including moved enables and new gate copies. Clock nets retain their
    // calibrated branch and NDR models in rcx::placed.
    auto model = options.placement_rcx(wires.signal);
    try {
      auto grid = placement_capacity(tech.lef, fp, options.legroute_options);
      if (grid.layers.empty()) {
        throw std::invalid_argument("no layer capacities");
      }
      estimate = [&, capacity = std::move(grid), early = std::move(model)](const physical::Floorplan& frame, const auto& branches) {
        physical::Pin_locations pins;
        auto rc = estimate_floorplan_rc(frame, tech.lef, wires, branches, {}, &pins);
        auto snapshot = rcx::placed(frame, rc, pins, capacity, early);
        size_t fallbacks = 0;
        for (const auto& [reason, count] : snapshot.fallback) {
          fallbacks += count;
        }
        snapshot.apply(rc, physical::Parasitics::Stage::placement);
        return Clock_rc_estimate{std::move(rc), fallbacks};
      };
    } catch (const std::invalid_argument& e) {
      diag::warn("synth.rcx", "clock-rcx-capacity", "time").msg("Keeping nominal PCRS capacitance: {}", e.what()).emit();
    }
  }
  double reference_ps = 0;
  limits.leaf_drive_steps = options.clock_leaf_drive_steps;
  if (!fp.rows.empty()) {
    limits.repeater_sites = 0;
    for (const auto& row : fp.rows) {
      limits.repeater_sites += std::max<int64_t>(0, row.count);
    }
  }
  std::map<std::string, Node, std::less<>> nodes;
  for (auto node : graph.body().nodes()) {
    if (!node.get_name().empty()) {
      nodes.emplace(std::string(node.get_name()), node);
    }
  }
  Clock_instances instances;
  for (const auto& c : fp.components) {
    instances.emplace(c.name, &c);
  }
  [[maybe_unused]] size_t upsized_sources = 0;  // plain buffers at the root of a large gated subtree, given the strongest drive
  // A plain buffer at the root of a gated subtree may have been sized for a data load.
  // Before planning the tree, give a source with at least 64 sinks the strongest buffer with the same pins.
  const bool single_buffers = !drivers.empty() && drivers.front().paired_input_delay_ps < 0;
  const bool gate_sizes = options.clock_gate_sizes && limits.fast_trunk && !options.clock_balance && single_buffers && !options.searches_clock_gates()
                          && !options.mutation_policy().no_sizing;
  if (options.clock_source_upsize && !gate_sizes && single_buffers) {
    std::map<std::string_view, std::string_view> footprints;
    for (size_t ni = 0; ni < fp.nets.size(); ++ni) {
      const auto& net = fp.nets[ni];
      if (ni >= roles.clock_nets.size() || !roles.clock_nets[ni] || net.connections.size() < 65) {
        continue;
      }
      for (const auto& conn : net.connections) {
        if (conn.instance == "PIN" || !instances.contains(conn.instance.str())) {
          continue;
        }
        const auto name = conn.instance.str();
        const auto& now = *instances.at(name);
        const auto cur = std::ranges::find_if(drivers, [&](const auto& dr) { return dr.master == now.macro; });
        if (cur == drivers.end() || conn.pin.str() != cur->output) {
          continue;
        }
        const auto node = nodes.find(name);
        if (node == nodes.end() || !detail::can_size(node->second, options)) {
          break;
        }
        const bool explicit_cell = node->second.attr(attrs::user_cell).has();
        if (explicit_cell && footprints.empty()) {
          for (const auto& cell : tech.cells.clock_models()) {
            if (cell.inputs.size() == 1) {
              footprints.emplace(cell.name, cell.footprint);
            }
          }
        }
        const pcrs::Clock_driver* best = &*cur;
        for (const auto& dr : drivers) {
          if (dr.input == best->input && dr.output == best->output && dr.resistance_ohm > 0 && dr.resistance_ohm < best->resistance_ohm
              && (!explicit_cell || footprints.at(dr.master) == footprints.at(cur->master))) {
            best = &dr;
          }
        }
        if (best->master == cur->master) {
          break;
        }
        auto n = node->second;
        if (n.get_sink_pin(cur->input).get_driver_pins().size() != 1 || n.out_pins_snapshot().size() != 1) {
          break;
        }
        const std::span input(&best->input, 1);
        detail::change_master(n, input, best->output, liberty::create_comb_io(*graph.get_io()->get_library(), best->master, input, best->output));
        for (auto& c : fp.components) {
          if (c.name == name) {
            const auto& m = tech.lef.macros.at(best->master);
            c.macro = best->master;
            c.place.width = std::llround(m.width * fp.dbu);
            c.place.height = std::llround(m.height * fp.dbu);
            for (const auto& pin : {best->input, best->output}) {
              const auto [ox, oy] = placement_pin_offset(m, pin, c.place.orientation, fp.dbu);
              placed.pin_locations[physical::connection_label(name, pin)] = {double(c.place.x) + ox, double(c.place.y) + oy};
            }
            break;
          }
        }
        ++upsized_sources;
        break;
      }
    }
  }
  const auto& accepted_plan = placed.accepted_chunk_plan ? placed.accepted_chunk_plan : options.accepted_chunk_plan;
  const Clock_chunk_homes chunk_homes(accepted_plan);
  const auto phases = place_clock_phases(placed, tech.lef, gates, instances, options.clock_compact_gate_forks, timing, drivers, limits, chunk_homes, nodes);
  // A fork still without a common leaf after compaction is cut by position, not refused, and said so.
  limits.cut_forks = unfit_gate_forks(placed, gates, instances, phases, timing, drivers, limits);
  for (const auto& fork : limits.cut_forks) {
    std::fprintf(stderr,
                 "WARNING: PCRS: no legal clock leaf reaches all pins of discrete gate fork %s; it is cut by position, its "
                 "pins on separate leaves balanced by the tree above\n",
                 fork.str().c_str());
  }
  const auto pin_position = [&](const std::string& label) -> Point {
    if (const auto it = phases.pins.find(label); it != phases.pins.end()) {
      return it->second;
    }
    const auto it = placed.pin_locations.find(label);
    if (it == placed.pin_locations.end()) {
      throw std::runtime_error("missing placed clock pin: " + label);
    }
    return it->second;
  };
  std::map<std::string, physical::Terminal*, std::less<>> terminals;
  for (auto& port : fp.terminals) {
    terminals.emplace(port.name, &port);
  }
  timing::fast::Sdc sdc;
  bool internal_constraints = false;
  const timing::fast::Sdc_units units{timing.time_unit_ps, timing.capacitance_unit_ff};
  if (!sdc_text.empty()) {
    Clock_sdc_design design(fp, tech.lef, instances);
    sdc = timing::fast::read_sdc(sdc_text, units, design);
    internal_constraints = design.queried_internals;
  }
  {
    // Half of the skew the period tolerates is the gap between sibling subtrees that balancing leaves alone.
    double period = std::numeric_limits<double>::infinity();
    for (const auto& clock : sdc.clocks) {
      if (clock.period_ps > 0) {
        period = std::min(period, clock.period_ps);
      }
    }
    limits.skew_bound_ps = std::isfinite(period) ? options.clock_skew_period_fraction * period / 2 : 0.;
    // Prefer the placed setup path. Without placement timing the shortest constraint supplies the initial estimate.
    reference_ps = std::isfinite(period) ? period : 0.;
    if (options.clock_reference_ps > 0 && std::isfinite(options.clock_reference_ps)) {
      reference_ps = options.clock_reference_ps;
    }
    limits.least_gain_ps = std::isfinite(period) ? 1e-3 * period : 0.;
    limits.target_slew_ps = options.clock_max_slew_percent / 100 * reference_ps;
    // Cap padding, so that a slow gated branch cannot delay every IO path.
    if (const auto& pad = options.clock_pad_limit; pad && reference_ps > 0) {
      limits.pad_limit_ps = pad->ps(reference_ps);
    }
  }
  const double hold_margin_ps = options.clock_skew_hold_margin_percent ? *options.clock_skew_hold_margin_percent / 100 * reference_ps
                                                                      : pcrs::clock_stage_delay_ps(drivers, limits);
  std::map<std::string, double> port_slews;
  for (const auto& t : sdc.transitions) {
    port_slews[t.port.name] = t.slew_ps;
  }
  std::map<std::string, const timing::fast::Sdc::Drive*> external_drives;
  for (const auto& drive : sdc.drives) {
    external_drives[drive.port.name] = &drive;
  }

  std::vector<Clock_distribution> plans;
  std::unordered_set<uint64_t> reset_stage_pins;  // synth.place.pcrs.reset_follow_sinks: graph pins of reset-pipeline flops
  std::set<std::string> buffers;
  for (size_t i = 0; i < fp.nets.size(); ++i) {
    if (!roles.clock_nets.at(i)) {
      continue;
    }
    const auto& net = fp.nets[i];
    Clock_distribution d;
    std::vector<Pin> direct_pins;  // the graph pin of each retained sink, in the order of d.direct
    const auto retained = gates.direct_sinks.find(i);
    d.net_index = i;
    d.net = net.name;
    d.serves_gate = gate_clock_arcs.contains(i);
    const auto constant = [&](const physical::Connection& c) {
      const auto instance = instances.find(c.instance.str());
      return instance != instances.end() && constant_masters.contains(instance->second->macro);
    };
    if (std::ranges::any_of(net.connections, constant)) {
      // A constant clock pin has no edge to distribute. Its tie cell stands beside it and drives it directly, and perhaps other inputs
      // of the same macro with it.
      for (const auto& c : net.connections) {
        unmatched_targets.erase(physical::connection_label(c));
      }
      ++constant_domains;
      continue;
    }
    std::vector<physical::Connection> connections = net.connections;
    std::ranges::sort(connections, [](const auto& a, const auto& b) { return std::tie(a.instance, a.pin) < std::tie(b.instance, b.pin); });
    // Two pins at a discrete gate fork must see the same clock edge. If the
    // floorplan separates them, retain both on their existing common source.
    std::set<std::string> cross_chunk_forks;
    if (!chunk_homes.regions.empty() && !gates.leaf_group.empty()) {
      std::map<std::string, std::string> homes;
      for (const auto& c : connections) {
        const auto label = physical::connection_label(c);
        if (auto g = gates.leaf_group.find(label); g != gates.leaf_group.end()) {
          const auto home = chunk_homes.home(c, nodes, instances, false, pin_position(label));
          auto [it, added] = homes.try_emplace(g->second, home);
          if (!added && it->second != home) {
            cross_chunk_forks.insert(g->second);
          }
        }
      }
    }
    for (const auto& c : connections) {
      bool source;
      if (c.instance == "PIN") {
        const auto port = terminals.find(c.pin.str());
        if (port == terminals.end()) {
          throw std::runtime_error("clock net " + d.net + " refers to missing port " + c.pin.str());
        }
        source = port->second->direction == "INPUT";
      } else {
        const auto instance = instances.find(c.instance.str());
        if (instance == instances.end()) {
          throw std::runtime_error("clock net " + d.net + " refers to missing instance " + c.instance.str());
        }
        const auto macro = tech.lef.macros.find(instance->second->macro);
        if (macro == tech.lef.macros.end()) {
          throw std::runtime_error("clock connection " + physical::connection_label(c) + " needs a LEF for master " + instance->second->macro.str()
                                   + " and a characterized clock pin in Liberty");
        }
        const auto pin = macro->second.pins.find(c.pin);
        if (pin == macro->second.pins.end()) {
          throw std::runtime_error("clock connection " + physical::connection_label(c) + " has no LEF pin on master " + instance->second->macro.str());
        }
        source = pin->second.direction == "OUTPUT";
      }
      if (source) {
        if (d.source_connection && *d.source_connection != c) {
          throw std::runtime_error("multiple physical clock drivers on " + d.net);
        }
        d.source_connection = c;
        continue;
      }
      Pin sink;
      bool macro = false;
      double cap = 0, max_slew = 0, insertion = 0;
      if (c.instance == "PIN") {
        sink = graph.get_output_pin(c.pin);
      } else {
        const auto& inst = *instances.at(c.instance.str());
        const auto& master = tech.lef.macros.at(inst.macro);
        sink = nodes.at(c.instance.str()).get_sink_pin(c.pin);
        macro = physical::hard_macro(master);
        const auto& pin = load_pin(timing, inst, c);
        if (discrete_clock_inputs.contains({c.instance, c.pin})) {
          d.discrete_gate_feeder = true;
        }
        if (timing.cells.at(inst.macro).clock_gate && pin.clock) {
          d.serves_gate = true;
        }
        if (macro) {
          if (const auto* model = liberty::timing::clock_tree_path(pin, liberty::timing::Transition::rise, false)) {
            insertion = model->lookup({.input_slew_ps = drivers.empty() ? 0.0 : drivers.front().reference_slew_ps});
          }
        }
        cap = max_input_cap(pin);
        max_slew = pin.max_transition_ps.value_or(0);
      }
      const auto label = physical::connection_label(c);
      if (sink.is_invalid() || sink.get_driver_pins().size() != 1) {
        throw std::runtime_error("clock sink needs a single mapped driver: " + label);
      }
      const auto driver = sink.get_driver_pin();
      if (!d.source.is_invalid() && d.source != driver) {
        throw std::runtime_error("multiple clock sources on " + d.net);
      }
      d.source = driver;
      const auto pos = pin_position(label);
      pcrs::Clock_sink load{Pin_label(c.instance, c.pin), pos.first / fp.dbu, pos.second / fp.dbu, cap, macro, max_slew};
      load.graph_pin = sink.get_class_index().value;
      load.insertion_ps = insertion;
      if (options.clock_reset_follow_sinks && is_reset_stage(c.instance)) {
        reset_stage_pins.insert(load.graph_pin);
      }
      if (const auto target = unmatched_targets.find(label); target != unmatched_targets.end()) {
        load.insertion_ps = target->second.first.value_or(insertion);
        load.wanted_ps = target->second.second;
        unmatched_targets.erase(target);
      }
      load.chunk = chunk_homes.home(c, nodes, instances, macro, pos);
      const auto group = gates.leaf_group.find(label);
      if ((retained != gates.direct_sinks.end() && retained->second.contains(label))
          || (group != gates.leaf_group.end() && cross_chunk_forks.contains(group->second))) {
        d.direct.push_back(c);
        d.source_model.direct.push_back(std::move(load));
        direct_pins.push_back(sink);
        continue;
      }
      if (group != gates.leaf_group.end()) {
        d.serves_gate = true;
        load.coupled_group = group->second;
        if (phases.pins.contains(label)) {
          const auto& old = placed.pin_locations.at(label);
          load.previous_position = Point{old.first / fp.dbu, old.second / fp.dbu};
        }
      }
      d.loads.push_back(std::move(load));
      d.sinks.push_back(c);
      d.pins.push_back(sink);
    }
    if (!d.loads.empty() || !d.direct.empty()) {
      if (!d.source_connection) {
        throw std::runtime_error("missing physical clock source on " + d.net);
      }
      const auto& conn = *d.source_connection;
      const auto label = physical::connection_label(conn);
      const auto pos = pin_position(label);
      // A retained pin shares its source with the paired gate. If the source cannot drive the distance,
      // the pin joins the tree as an ordinary buffered sink.
      for (size_t k = d.source_model.direct.size(); k-- > 0;) {
        const auto& load = d.source_model.direct[k];
        const double far = std::abs(load.x_um - pos.first / fp.dbu) + std::abs(load.y_um - pos.second / fp.dbu);
        if (far <= options.clock_retained_reach_um || options.clock_retained_reach_um <= 0) {
          continue;
        }
        d.loads.push_back(load);
        d.sinks.push_back(d.direct[k]);
        d.pins.push_back(direct_pins[k]);
        d.source_model.direct.erase(d.source_model.direct.begin() + long(k));
        d.direct.erase(d.direct.begin() + long(k));
        direct_pins.erase(direct_pins.begin() + long(k));
        ++retained_demoted;
      }
      if (conn.instance != "PIN") {
        const bool macro = physical::hard_macro(tech.lef.macros.at(instances.at(conn.instance.str())->macro));
        d.source_chunk = chunk_homes.home(conn, nodes, instances, macro, pos);
      }
      pcrs::Clock_source source{pos.first / fp.dbu, pos.second / fp.dbu, {}};
      source.chunk = d.source_chunk;
      source.direct = std::move(d.source_model.direct);
      if (conn.instance != "PIN") {
        const auto& inst = *instances.at(conn.instance.str());
        d.source_component = static_cast<size_t>(&inst - fp.components.data());
        d.source_master = inst.macro;
        const auto& cell = timing.cells.at(inst.macro);
        const auto arc = gate_clock_arcs.find(i);
        d.serves_gate |= cell.clock_gate;
        source.driver
            = source_cell(tech, cell, cell.pins.at(conn.pin.str()), placed.prects, {}, arc == gate_clock_arcs.end() ? std::string_view{} : arc->second);
      } else {
        const auto name = conn.pin.str();
        if (const auto slew = port_slews.find(name); slew != port_slews.end()) {
          source.driver.reference_slew_ps = slew->second;
        }
        if (const auto it = external_drives.find(name); it != external_drives.end()) {
          const auto& drive = *it->second;
          const auto cell = timing.cells.find(drive.cell);
          if (cell == timing.cells.end()) {
            throw std::runtime_error("unknown SDC driving cell for clock source " + label + ": " + drive.cell);
          }
          auto pin = std::ranges::find_if(
              cell->second.pins, [&](const auto& item) { return item.second.direction == "output" && (drive.pin.empty() || drive.pin == item.first); });
          if (pin == cell->second.pins.end()) {
            throw std::runtime_error("unknown SDC driving pin for clock source " + label + ": " + drive.pin);
          }
          source.driver = source_cell(tech, cell->second, pin->second, placed.prects, drive.input_slew_ps);
        }
      }
      // Include retained loads and the root input even for an ideal port or a Liberty cell without a fanout limit.
      if (!source.driver.max_fanout || source.driver.max_fanout > options.clock_source_fanout) {
        source.driver.max_fanout = options.clock_source_fanout;
      }
      // Even nearby retained pins can exceed the source's slew limit in aggregate. Move the farthest into
      // the tree one at a time until the source can drive the rest and the tree's first buffer input.
      if (!source.direct.empty() && !drivers.empty()) {
        const auto& first = *std::ranges::min_element(drivers, {}, &pcrs::Clock_driver::input_ff);
        const auto drives = [&] {
          auto probe = source;
          if (!d.loads.empty()) {
            probe.direct.push_back({Pin_label(std::string("__pcrs_retained_probe")), source.x_um, source.y_um, first.input_ff, false, first.input_max_slew_ps});
          }
          try {
            (void)pcrs::plan_clock_tree({}, {}, limits, probe);
            return true;
          } catch (const pcrs::Clock_infeasible&) {
            return false;
          }
        };
        while (!source.direct.empty() && !drives()) {
          const auto distance = [&](const pcrs::Clock_sink& s) { return std::abs(s.x_um - source.x_um) + std::abs(s.y_um - source.y_um); };
          size_t k = 0;
          for (size_t j = 1; j < source.direct.size(); ++j) {
            if (std::pair{distance(source.direct[k]), source.direct[k].name} < std::pair{distance(source.direct[j]), source.direct[j].name}) {
              k = j;
            }
          }
          d.loads.push_back(source.direct[k]);
          d.sinks.push_back(d.direct[k]);
          d.pins.push_back(direct_pins[k]);
          source.direct.erase(source.direct.begin() + long(k));
          d.direct.erase(d.direct.begin() + long(k));
          direct_pins.erase(direct_pins.begin() + long(k));
          ++retained_demoted;
        }
      }
      d.source_model = std::move(source);
      plans.push_back(std::move(d));
    }
  }
  if (!unmatched_targets.empty()) {
    throw std::invalid_argument("unknown PCRS arrival target pin " + unmatched_targets.begin()->first);
  }
  const bool reuse_trial_plans = timer && options.clock_incremental_trials;
  std::vector<pcrs::Clock_plan_cache> plan_cache(plans.size());
  std::unordered_map<uint64_t, Pin_label> pin_names;
  std::unordered_map<Pin_label, uint64_t> pin_ids;
  for (const auto& domain : plans) {
    for (const auto& sink : domain.loads) {
      pin_names.emplace(sink.graph_pin, sink.name);
      if (!options.clock_leaf_schedule.empty() || !options.clock_leaf_delays_ps.empty()) {
        pin_ids.emplace(sink.name, sink.graph_pin);
      }
    }
  }
  Clock_schedule schedule;
  schedule.balance = options.clock_balance;
  schedule.balance_unverified = options.clock_balance_unverified;
  schedule.balance_bounds = options.clock_balance_bounds;
  schedule.windows = options.clock_windows;
  schedule.signed_arrivals = options.clock_schedule;
  schedule.split_windows = options.clock_window_split || options.clock_schedule;
  schedule.weigh_launches = options.clock_fast_trunk;
  schedule.window_hold_loss = options.clock_window_hold_loss;
  for (const auto& [name, steps] : options.clock_leaf_schedule) {
    const auto pin = pin_ids.find(name);
    if (pin == pin_ids.end()) {
      throw std::invalid_argument("clock leaf schedule names an unknown sink: " + name);
    }
    schedule.drive_steps.emplace(pin->second, steps);
  }
  for (const auto& [name, delay] : options.clock_leaf_delays_ps) {
    const auto pin = pin_ids.find(name);
    if (pin == pin_ids.end() || !schedule.drive_steps.contains(pin->second)) {
      throw std::invalid_argument("clock leaf delay has no corresponding scheduled pin: " + name);
    }
    schedule.delay_ps.emplace(pin->second, delay);
    if (delay > 0) {
      schedule.separate.insert(pin->second);
    }
  }
  // Graph pin indices belong to an individual graph library. Match the
  // chip's selected skew decisions by physical sink identity on replay.
  std::map<uint64_t,double> worker_targets;
  if (!options.worker_clock.empty()) {
    const auto& input = worker_input;
    schedule.balance = input["balance"].GetBool();
    std::map<std::string, const rapidjson::Value*, std::less<>> selected;
    for (const auto& entry : input["sinks"].GetObject()) {
      const auto& s = entry.value;
      if (!s.IsObject() || !s.HasMember("delay_ps") || !s["delay_ps"].IsNumber() || s["delay_ps"].GetDouble() < 0 || !s.HasMember("part")
          || !s["part"].IsUint64() || !s.HasMember("separate") || !s["separate"].IsBool() || !s.HasMember("early") || !s["early"].IsBool()
          || (s.HasMember("steps") && !s["steps"].IsUint()) || !s.HasMember("target_ps") || !s["target_ps"].IsNumber() || !s.HasMember("slew_ps")
          || !s["slew_ps"].IsNumber() || s["slew_ps"].GetDouble() < 0 || !selected.emplace(entry.name.GetString(), &s).second) {
        throw std::invalid_argument("invalid unified PCRS sink " + std::string(entry.name.GetString()));
      }
    }
    for (auto& domain : plans) {
      for (const auto& sink : domain.loads) {
        auto at = selected.find(sink.name.str());
        if (at == selected.end()) {
          continue;  // The driver of a cut gets an extra output pin.
        }
        const auto id = sink.graph_pin;
        const auto& value = *at->second;
        if (value.HasMember("steps")) {
          schedule.drive_steps[id] = value["steps"].GetUint();
        }
        if (double delay = value["delay_ps"].GetDouble(); delay > 0) {
          schedule.delay_ps[id] = delay;
        }
        if (value["separate"].GetBool()) {
          schedule.separate.insert(id);
        }
        if (auto group = value["part"].GetUint64()) {
          schedule.leaf_part[id] = group;
        }
        if (value["early"].GetBool()) {
          schedule.early.insert(id);
        }
        if (domain.source_connection->instance == "PIN" && value["slew_ps"].GetDouble() > 0) {
          domain.source_model.driver.reference_slew_ps = value["slew_ps"].GetDouble();
        }
        worker_targets[id] = value["target_ps"].GetDouble();
        selected.erase(at);
      }
      for (const auto& sink : domain.source_model.direct) {
        selected.erase(sink.name.str());  // A retained gate input has no leaf.
      }
    }
    if (!selected.empty()) {
      throw std::invalid_argument("unified PCRS schedule does not match this worker, missing " + selected.begin()->first);
    }
  }
  const auto fixed_steps = schedule.drive_steps;
  // The build that is kept may leave an infeasible domain without a tree (its sinks stay on the original net, and the report
  // says why); a trial that would be accepted on a tree it cannot build still fails, so the search counts it as infeasible.
  bool tolerate_infeasible = false;
  // The gating check times enable storage against the gate's own clock pin. Give the enable arm the gate arm's
  // downstream insertion so balancing preserves their relative arrival at the gate.
  std::map<Pin_label, Pin_label> enable_arms;  // storage-side fork pin -> gate-side fork pin
  if (options.clock_enable_with_gate) {
    for (const auto& gate : gates.gates) {
      if (gate.latch_fork_pin != gate.clock_fork_pin) {
        enable_arms.emplace(Pin_label(gate.latch_fork_pin), Pin_label(gate.clock_fork_pin));
      }
    }
  }
  // The clock pins a domain follows: its gate's, or those of the buffer or cell that drives it.
  const auto source_clock_pins = [&](const Clock_distribution& d) {
    std::vector<Pin_label> pins;
    const auto& source = *d.source_connection;
    if (source.instance == "PIN") {
      return pins;
    }
    if (const auto arc = gate_clock_arcs.find(d.net_index); arc != gate_clock_arcs.end()) {
      pins.emplace_back(source.instance, Name(arc->second));
    } else if (const auto links = placed.prects.links.find(d.source_master.str()); links != placed.prects.links.end()) {
      for (const auto& [input, output] : links->second) {
        if (source.pin == output) {
          pins.emplace_back(source.instance, input);
        }
      }
    } else if (const auto& cell = timing.cells.at(d.source_master.str()); cell.clock_gate) {
      for (const auto& [input, pin] : cell.pins) {
        if (pin.clock && pin.direction == "input") {
          pins.emplace_back(source.instance, input);
        }
      }
    }
    return pins;
  };
  // At a gate the clock arrives for every pin behind it.
  std::vector<size_t> gates_first;  // the domains, each one after those behind its gates
  const auto weigh_pins = [&](const std::set<uint64_t>& early) {
    gates_first.clear();
    std::unordered_multimap<Pin_label, size_t> behind;
    for (size_t i = 0; i < plans.size(); ++i) {
      if (!plans[i].merged_into) {
        for (auto& pin : source_clock_pins(plans[i])) {
          behind.emplace(std::move(pin), i);
        }
      }
    }
    std::vector<double> pins(plans.size(), -1);
    const auto count = [&](auto&& self, size_t index) -> double {
      auto& d = plans[index];
      if (pins[index] < 0) {
        pins[index] = 0;  // also ends a cycle of gates
        double sum = 0;
        for (auto* loads : {&d.loads, &d.source_model.direct}) {
          for (auto& sink : *loads) {
            const auto [begin, end] = behind.equal_range(sink.name);
            sink.weight = begin != end ? 0 : early.contains(sink.graph_pin) ? double(limits.fanout) : 1;
            for (auto it = begin; it != end; ++it) {
              sink.weight += self(self, it->second);
            }
            sum += sink.weight;
          }
        }
        pins[index] = sum;
        gates_first.push_back(index);
      }
      return pins[index];
    };
    for (size_t i = 0; i < plans.size(); ++i) {
      count(count, i);
    }
  };
  struct Gate_drive {
    size_t component;
    Pin_label clock;
    pcrs::Clock_driver before, after;
    std::shared_ptr<hhds::GraphIO> io;
  };
  // By domain and master: a tree that is refused may have asked for another gate than the one that is kept.
  std::map<std::pair<size_t, std::string>, Gate_drive> source_choices;
  const auto limit_domain = [&](const Clock_distribution& d, const Clock_schedule& requested, pcrs::Clock_limits& remaining) {
    remaining.minimize_source_latency = d.minimize_source_latency(requested.balance);
    remaining.source_drive_stages = d.source_connection->instance == "PIN" ? requested.port_source_stages : 0;
    remaining.allow_source_fork = options.clock_source_fork && !d.source_model.driver.arcs.empty();
    remaining.bare_leaf = gate_sizes && !d.source_model.driver.arcs.empty();
    remaining.source_fork_cap_ff.reset();
    if (options.clock_source_fork && !chunk_homes.regions.empty() && d.source_connection->instance == "PIN"
        && !external_drives.contains(d.source_connection->pin.str()) && d.source_model.direct.empty()) {
      const auto dbu = remaining.dbu_per_um;
      std::vector<std::pair<double, double>> pins{
          {d.source_model.x_um * dbu, d.source_model.y_um * dbu}
      };
      double pin_cap = 0;
      for (const auto& sink : d.loads) {
        pins.emplace_back(sink.x_um * dbu, sink.y_um * dbu);
        pin_cap += sink.cap_ff;
      }
      const auto net = steiner_net(pins, 0, remaining.directional_rc.value(), dbu);
      remaining.source_fork_cap_ff = std::accumulate(net.node_cap_ff.begin(), net.node_cap_ff.end(), pin_cap);
      remaining.allow_source_fork = true;
    }
  };
  const auto plan = [&](const auto& requested, std::vector<pcrs::Clock_plan_cache>& cache) {
    // A gate strength changes the parent load as well as its own output.
    // Restore both for a refused trial. Only the selected tree edits the graph.
    std::map<Pin_label, const liberty::timing::Pin*> new_loads;
    for (const auto& [key, choice] : source_choices) {
      auto& domain = plans.at(key.first);
      auto& component = fp.components.at(choice.component);
      const auto size = requested.gate_sizes.find(component.name.str());
      if (size != requested.gate_sizes.end() && size->second != key.second) {
        continue;
      }
      const auto& driver = size == requested.gate_sizes.end() ? choice.before : choice.after;
      component.macro = driver.master;
      domain.source_master = driver.master;
      domain.source_model.driver = driver;
      new_loads.emplace(choice.clock, &timing.cells.at(driver.master).pins.at(driver.input));
    }
    if (!new_loads.empty()) {
      for (auto& domain : plans) {
        for (auto* group : {&domain.loads, &domain.source_model.direct}) {
          for (auto& sink : *group) {
            if (const auto it = new_loads.find(sink.name); it != new_loads.end()) {
              sink.cap_ff = max_input_cap(*it->second);
              sink.max_slew_ps = it->second->max_transition_ps.value_or(0);
            }
          }
        }
      }
    }
    auto unmatched_schedule = requested.drive_steps;
    auto remaining = limits;
    remaining.balance = requested.balance;
    buffers.clear();
    if (limits.fast_trunk) {
      weigh_pins(requested.early);  // a trial can move pins from one gate to another
    }
    // Follow only characterized clock arcs and the recognized clock pin of
    // a discrete gate. Its enable can be driven by an unrelated data path.
    std::unordered_multimap<Pin_label, size_t> downstream_domains;
    // Fit gated leaves first even if timing rejected balance padding.
    // The parent still needs the range below each CK pin.
    if (requested.balance || (options.clock_gated_leaves && std::ranges::any_of(plans, &Clock_distribution::gate_leaf))) {
      for (size_t i = 0; i < plans.size(); ++i) {
        if (plans[i].merged_into) {
          continue;
        }
        for (auto& pin : source_clock_pins(plans[i])) {
          downstream_domains.emplace(std::move(pin), i);
        }
      }
    }
    std::vector<unsigned> visited(plans.size());
    std::vector<double> latency(plans.size(), -std::numeric_limits<double>::infinity());
    std::vector<double> latency_min(plans.size(), std::numeric_limits<double>::infinity());
    const auto fit_domain = [&](auto&& self, size_t index) -> void {
      auto& d = plans[index];
      if (d.merged_into || visited[index] == 2) {
        return;
      }
      if (visited[index] == 1) {
        throw std::invalid_argument("cycle in clock-gate domains at " + d.net);
      }
      visited[index] = 1;
      const auto propagate = [&](pcrs::Clock_sink& pin) {
        pin.downstream_ps = 0;
        pin.downstream_min_ps.reset();
        const auto [begin, end] = downstream_domains.equal_range(pin.name);
        double earliest = std::numeric_limits<double>::infinity();
        for (auto it = begin; it != end; ++it) {
          self(self, it->second);
          pin.downstream_ps = it == begin ? latency[it->second] : std::max(pin.downstream_ps, latency[it->second]);
          earliest = std::min(earliest, latency_min[it->second]);
        }
        if (std::isfinite(earliest) && earliest < pin.downstream_ps) {
          pin.downstream_min_ps = earliest;
        }
      };
      std::ranges::for_each(d.loads, propagate);
      std::ranges::for_each(d.source_model.direct, propagate);
      if (requested.balance && !enable_arms.empty()) {
        std::map<Pin_label, pcrs::Clock_sink*> by_name;
        for (auto* pins : {&d.loads, &d.source_model.direct}) {
          for (auto& pin : *pins) {
            by_name.emplace(pin.name, &pin);
          }
        }
        for (auto& [name, pin] : by_name) {
          const auto arm = enable_arms.find(name);
          if (arm == enable_arms.end()) {
            continue;
          }
          const auto gate = by_name.find(arm->second);
          if (gate == by_name.end() || gate->second->tail_hi_ps() <= pin->tail_hi_ps()) {
            continue;
          }
          const double own = pin->insertion_ps - pin->wanted_ps;
          pin->downstream_ps = gate->second->tail_hi_ps() - own;
          pin->downstream_min_ps = gate->second->tail_lo_ps() - own;
          if (*pin->downstream_min_ps >= pin->downstream_ps) {
            pin->downstream_min_ps.reset();
          }
        }
      }
      d.names.clear();
      for (auto& sink : d.loads) {
        const auto delay = requested.delay_ps.find(sink.graph_pin);
        sink.leaf_delay_ps = delay == requested.delay_ps.end() ? 0 : delay->second;
        sink.separate_leaf = requested.separate.contains(sink.graph_pin);
        sink.leaf_class = requested.split_reset && reset_stage_pins.contains(sink.graph_pin) ? Name("reset_follow") : Name();
        const auto part = requested.leaf_part.find(sink.graph_pin);
        sink.leaf_part = part == requested.leaf_part.end() ? 0 : part->second;
        sink.drive_steps.reset();
        if (const auto it = unmatched_schedule.find(sink.graph_pin); it != unmatched_schedule.end()) {
          sink.drive_steps = it->second;
          unmatched_schedule.erase(it);
        }
      }
      limit_domain(d, requested, remaining);
      d.failure.clear();
      try {
        if (d.gate_leaf) {
          auto source = d.source_model;
          source.direct = d.loads;
          d.tree = pcrs::plan_clock_tree({}, drivers, remaining, source);
        } else {
          d.tree = pcrs::plan_clock_tree(d.loads, drivers, remaining, d.source_model, reuse_trial_plans ? &cache[index] : nullptr);
        }
      } catch (const pcrs::Clock_infeasible& e) {
        if (!tolerate_infeasible) {
          throw;
        }
        d.tree = {};
        d.failure = e.what();
        assign_clock_names(d, previous, nodes, buffers);
        visited[index] = 2;
        return;
      }
      expand_clock_pairs(d.tree, drivers);
      remaining.repeater_sites -= d.tree.wire_repeaters + d.tree.balance_buffers + d.tree.schedule_buffers;
      assign_clock_names(d, previous, nodes, buffers);
      const auto record_latency = [&](const auto& pins, const auto& arrivals) {
        for (size_t i = 0; i < pins.size(); ++i) {
          const auto& pin = pins[i];
          latency[index] = std::max(latency[index], d.tree.source_cell_delay_ps + arrivals.at(i) + pin.tail_hi_ps());
          latency_min[index] = std::min(latency_min[index], d.tree.source_cell_delay_ps + arrivals.at(i) + pin.tail_lo_ps());
        }
      };
      record_latency(d.loads, d.gate_leaf ? d.tree.retained_arrival_ps : d.tree.arrival_ps);
      record_latency(d.source_model.direct, d.tree.retained_arrival_ps);
      visited[index] = 2;
    };
    std::optional<pcrs::Clock_drive_unavailable> unavailable;  // with the pins of all domains, so that a search can ask again without them
    for (size_t i = 0; i < plans.size(); ++i) {
      try {
        fit_domain(fit_domain, i);
      } catch (const pcrs::Clock_drive_unavailable& domain) {
        if (!downstream_domains.empty()) {
          throw;  // the domain above needs the arrivals of this one
        }
        if (unavailable) {
          unavailable->pins.insert(unavailable->pins.end(), domain.pins.begin(), domain.pins.end());
        } else {
          unavailable = domain;
        }
      } catch (const pcrs::Clock_infeasible&) {
        if (!unavailable) {
          throw;
        }
        break;
      }
    }
    if (unavailable) {
      throw pcrs::Clock_drive_unavailable(*unavailable);
    }
    if (!unmatched_schedule.empty()) {
      throw std::invalid_argument("clock leaf schedule names an unknown sink: " + pin_names.at(unmatched_schedule.begin()->first).str());
    }
  };
  Clock_gate_search gate_search;
  if (options.clock_schedule) {
    gate_search.credits.insert(options.clock_credits.begin(), options.clock_credits.end());
    // Group bits by request, independently of the source register. Retain
    // coupled leaves and explicit drives. A credit is never a balance target.
    std::map<double, uint64_t> parts;
    for (const auto& domain : plans) {
      for (const auto& sink : domain.loads) {
        if (const auto credit = options.clock_credits.find(sink.name.str());
            credit != options.clock_credits.end() && sink.coupled_group.empty() && !fixed_steps.contains(sink.graph_pin)) {
          const auto part = parts.try_emplace(credit->second, parts.size() + 1).first;
          gate_search.credit_part.emplace(sink.graph_pin, part->second);
        }
      }
    }
  }
  gate_search.every_pulse = options.clock_gated_leaves && options.clock_balance;
  gate_search.check_pulses = options.clock_schedule || gate_search.every_pulse;
  std::map<size_t, size_t> plan_index;
  struct Original_distributions {
    Clock_distribution parent, keep, drop;
  };
  std::optional<Original_distributions> original;
  const auto policy = options.mutation_policy();
  // A path exception through a gate output can reach more flops after a merge
  // even if the SDC still resolves to the same net or pin name.
  std::set<std::string> constrained_cells, constrained_nets;
  // A named clock gate must survive merge and clone searches, even without SDC references.
  for (const auto& distribution : plans) {
    if (distribution.source_connection) {
      const auto source = nodes.find(distribution.source_connection->instance.str());
      if (source != nodes.end() && source->second.attr(attrs::user_cell).has()) {
        constrained_cells.insert(source->first);
      }
    }
  }
  {
    const auto constrained = constrained_objects(sdc);
    constrained_cells.insert(constrained.cells.begin(), constrained.cells.end());
    constrained_nets.insert(constrained.nets.begin(), constrained.nets.end());
  }
  // A search that was asked for and could not run says why, instead of leaving its list empty.
  std::vector<std::pair<std::string, std::string>> skipped_searches;
  const auto skip_reason = [&](const char* name, unsigned requested, bool needs_resynthesis, bool needs_icg, bool no_leaf_steps) {
    if (!requested) {
      return;
    }
    std::string why;
    if (needs_resynthesis && policy.no_resynthesis) {
      why = "the mutation policy forbids resynthesis";
    } else if (policy.no_buffer_edits) {
      why = "the mutation policy forbids buffer edits";
    } else if (needs_icg && tech.cells.icgs.empty()) {
      why = "the library has no integrated clock gate cell";
    } else if (no_leaf_steps && options.clock_leaf_drive_steps) {
      why = "leaf_drive_steps is set";
    } else if (sdc.clocks.empty()) {
      why = "the SDC defines no clock";
    } else if (!sdc.unsupported.empty()) {
      why = "the SDC has a command the timing engine cannot express: " + sdc.unsupported.front();
    }
    if (!why.empty()) {
      skipped_searches.emplace_back(name, std::move(why));
    }
  };
  if (!bypass_skipped.empty()) {
    skipped_searches.emplace_back("bypass_buffers", bypass_skipped);
  }
  skip_reason("gate_merge", options.clock_gate_merge_trials, true, false, false);
  if (options.clock_gated_leaves && !options.clock_balance) {
    skipped_searches.emplace_back("gated_leaves", "clock balancing is disabled");
  } else {
    skip_reason("gated_leaves", options.clock_gated_leaves, false, true, true);
  }
  skip_reason("gate_leaf", options.clock_gate_leaf_trials, false, true, true);
  skip_reason("gate_raise", options.clock_gate_raise_trials, false, true, true);
  skip_reason("gate_clone", options.clock_gate_clone_trials, true, true, false);
  if (options.clock_gate_merge_trials && !policy.no_resynthesis && !policy.no_buffer_edits && !sdc.clocks.empty() && sdc.unsupported.empty()) {
    for (size_t i = 0; i < plans.size(); ++i) {
      plan_index.emplace(plans[i].net_index, i);
    }
    gate_search.candidates = pcrs::gate_merges(fp, tech.cells, roles.clock_nets);
    gate_search.budget = options.clock_gate_merge_trials;
  }
  gate_search.prepare = [&](Clock_merge_trial& trial) {
    auto& gate = trial.gate;
    if (!plan_index.contains(gate.clock_net) || !plan_index.contains(gate.keep_net) || !plan_index.contains(gate.drop_net)) {
      return false;
    }
    // Follow contractions only between accepted pairs. The next neighbouring
    // groups may now belong to different physical survivors than at discovery.
    const auto survivor = [&](size_t net) -> const Clock_distribution& {
      size_t index = plan_index.at(net);
      while (plans[index].merged_into) {
        index = *plans[index].merged_into;
      }
      return plans[index];
    };
    const auto& keep = survivor(gate.keep_net);
    const auto& drop = survivor(gate.drop_net);
    if (&keep == &drop || !keep.direct.empty() || !drop.direct.empty()) {
      return false;
    }
    gate.keep_net = keep.net_index;
    gate.drop_net = drop.net_index;
    gate.keep = keep.source_connection->instance.str();
    gate.drop = drop.source_connection->instance.str();
    if (constrained_cells.contains(gate.keep) || constrained_cells.contains(gate.drop) || constrained_nets.contains(keep.net)
        || constrained_nets.contains(drop.net)) {
      return false;
    }
    const auto& parent = plans.at(plan_index.at(gate.clock_net));
    const auto pin = gate.drop + ":" + gate.clock_pin;
    const auto load = std::ranges::find(parent.loads, pin, &pcrs::Clock_sink::name);
    if (load == parent.loads.end() || !load->coupled_group.empty() || options.clock_leaf_schedule.contains(pin)) {
      return false;
    }
    for (const auto* instance : {&gate.keep, &gate.drop}) {
      trial.clock_sinks.push_back(*instance + ":" + gate.clock_pin);
      trial.controls.push_back(*instance + ":" + gate.enable_pin);
      if (!gate.test_pin.empty()) {
        trial.controls.push_back(*instance + ":" + gate.test_pin);
      }
    }
    for (const auto* dist : {&keep, &drop}) {
      for (const auto& sink : dist->loads) {
        trial.clock_sinks.push_back(sink.name);
      }
    }
    return true;
  };
  std::map<std::string, std::vector<pcrs::Clock_driver>> clone_drives;
  const auto equivalent_drives = [&](const liberty::Icg_cell& g) -> const std::vector<pcrs::Clock_driver>& {
    auto [ladder, inserted] = clone_drives.try_emplace(g.name);
    if (inserted && !policy.no_sizing && !g.state_model.empty()) {
      for (const auto& other : tech.cells.icgs) {
        if (other.name == g.name || other.state_model != g.state_model || other.clk_pin != g.clk_pin || other.en_pin != g.en_pin || other.out_pin != g.out_pin
            || other.test_pin != g.test_pin || detail::matches_dont_use(other.name, options) || !may_replace_gate(tech.cells, g.name, other.name)) {
          continue;
        }
        const auto macro = tech.lef.macros.find(other.name);
        if (macro == tech.lef.macros.end() || !macro->second.klass.starts_with("CORE") || !macro->second.pins.contains(other.clk_pin)
            || !macro->second.pins.contains(other.en_pin) || !macro->second.pins.contains(other.out_pin)
            || (!other.test_pin.empty() && !macro->second.pins.contains(other.test_pin))) {
          continue;
        }
        const auto& cell = timing.cells.at(other.name);
        auto model = source_cell(tech, cell, cell.pins.at(other.out_pin), placed.prects, {}, other.clk_pin);
        if (model.arcs.empty()) {
          continue;
        }
        model.area_um2 = macro->second.width * macro->second.height;
        ladder->second.push_back(std::move(model));
      }
      std::ranges::sort(ladder->second, {}, [](const auto& m) { return std::tie(m.area_um2, m.master); });
    }
    return ladder->second;
  };
  if ((options.clock_gated_leaves || options.clock_gate_leaf_trials || options.clock_gate_raise_trials) && !options.clock_leaf_drive_steps
      && !policy.no_buffer_edits && !tech.cells.icgs.empty() && !sdc.clocks.empty() && sdc.unsupported.empty()) {
    gate_search.leaf_candidates = [&]() {
      std::map<std::string_view, const liberty::Icg_cell*> gates_by_master;
      std::map<std::string_view, std::string_view> flop_clock;
      for (const auto& gate : tech.cells.icgs) {
        gates_by_master.emplace(gate.name, &gate);
      }
      for (const auto* family : {&tech.cells.dffs, &tech.cells.async_dffs}) {
        for (const auto& flop : *family) {
          flop_clock.emplace(flop.name, flop.clk_pin);
        }
      }
      std::vector<Gate_leaf_trial> candidates;
      // A lone unbuffered gate may require extra padding to match its
      // sibling. Compare the whole set on a parent before placing padding.
      std::map<std::pair<Name, Name>, size_t> parent_net;
      std::map<size_t, size_t> parent_trial;
      if (options.clock_gated_leaves && options.clock_balance) {
        for (const auto& parent : plans) {
          if (parent.merged_into || constrained_nets.contains(parent.net) || !fp.nets[parent.net_index].wires.empty()
              || fp.snapshot_ndr.net_rules.contains(parent.net)) {
            continue;
          }
          for (const auto& pin : parent.sinks) {
            parent_net.emplace(std::pair{pin.instance, pin.pin}, &parent - plans.data());
          }
        }
      }
      unsigned planned = 0, late = 0;
      for (size_t i = 0; i < plans.size() && (planned < options.clock_gated_leaves || late < options.clock_gate_leaf_trials); ++i) {
        const auto& d = plans[i];
        if (d.merged_into || !d.source_connection || d.source_connection->instance == "PIN" || !d.direct.empty()
            || std::ranges::any_of(d.loads, [&](const auto& sink) { return sink.chunk != d.source_chunk; }) || d.loads.empty()
            || (!options.clock_gated_leaves && d.loads.size() > options.clock_source_fanout) || !fp.nets[d.net_index].wires.empty()
            || fp.snapshot_ndr.net_rules.contains(d.net)) {
          continue;
        }
        const auto gate = gates_by_master.find(instances.at(d.source_connection->instance.str())->macro);
        if (gate == gates_by_master.end() || gate->second->out_pin != d.source_connection->pin) {
          continue;
        }
        const bool eligible = std::ranges::all_of(d.sinks, [&](const auto& sink) {
          if (sink.instance == "PIN" || options.clock_leaf_schedule.contains(physical::connection_label(sink))) {
            return false;
          }
          const auto flop = flop_clock.find(instances.at(sink.instance.str())->macro);
          return flop != flop_clock.end() && flop->second == sink.pin;
        });
        if (!eligible) {
          continue;
        }
        // The existing ICG is already legal. Fit the group at the actual
        // GCLK location before evaluating its parent and ordinary siblings.
        const auto& cell = *instances.at(d.source_connection->instance.str());
        bool local = false;
        const auto parent = parent_net.find({cell.name, Name(gate->second->clk_pin)});
        if (planned < options.clock_gated_leaves && parent != parent_net.end() && cell.place.status == physical::Status::PLACED
            && !constrained_cells.contains(cell.name.str()) && !constrained_nets.contains(d.net) && !d.source_model.driver.arcs.empty()
            && d.loads.size() == d.sinks.size()) {
          const auto model = gate_drivers.find(cell.macro);
          if (model != gate_drivers.end()) {
            auto groups = pcrs::plan_gated_leaves(d.loads, model->second, limits, options.clock_source_fanout);
            if (groups.size() > 1 && !policy.no_resynthesis && !detail::matches_dont_use(cell.macro.str(), options)) {
              // Keep the nearest group on the donor. Each accepted copy
              // becomes part of the incumbent for the next group.
              std::ranges::stable_sort(groups, std::greater{}, [&](const auto& group) {
                return std::abs(group.x_um - d.source_model.x_um) + std::abs(group.y_um - d.source_model.y_um);
              });
              const auto base = std::format("__pcrs_leaf_{:016x}", hash_util::fnv1a64(d.net));
              const auto drives = equivalent_drives(*gate->second);
              for (size_t rank = 0; rank + 1 < groups.size() && rank < options.clock_gate_copies; ++rank) {
                Gate_partition_trial split;
                split.donor = i;
                split.parent = parent->second;
                split.gate = cell.name.str();
                split.clk = gate->second->clk_pin;
                split.enable = gate->second->en_pin;
                split.test = gate->second->test_pin;
                split.cell.name = rank ? std::format("{}_{}", base, rank + 1) : base;
                split.groups = groups.size();
                for (auto k : groups[rank].children) {
                  split.member_pins.push_back(d.loads.at(k).graph_pin);
                }
                std::ranges::sort(split.member_pins);
                for (const auto& name : {split.gate, split.cell.name.str()}) {
                  split.clock_sinks.push_back(name + ":" + split.clk);
                  split.controls.push_back(name + ":" + split.enable);
                  if (!split.test.empty()) {
                    split.controls.push_back(name + ":" + split.test);
                  }
                }
                const auto offer = [&](const Name& master) {
                  split.cell.macro = master;
                  for (bool toward_enable : {false, true}) {
                    split.toward_enable = toward_enable;
                    gate_search.partitions.push_back(split);
                  }
                };
                offer(cell.macro);
                for (const auto& drive : drives) {
                  if (gate_drivers.contains(drive.master) && (!drive.max_fanout || split.member_pins.size() <= drive.max_fanout)) {
                    offer(drive.master);
                  }
                }
              }
              ++planned;
              continue;
            }
            local = groups.size() == 1 && groups.front().children.size() == d.loads.size() && std::ranges::all_of(d.loads, [&](const auto& s) {
                      return !limits.radius_um || std::abs(d.source_model.x_um - s.x_um) + std::abs(d.source_model.y_um - s.y_um) <= limits.radius_um;
                    });
          }
        }
        if (local) {
          ++planned;
        } else if (late < options.clock_gate_leaf_trials && d.loads.size() >= 6 && d.loads.size() <= options.clock_source_fanout) {
          ++late;
        } else {
          continue;
        }
        const auto slot = local ? parent_trial.try_emplace(parent->second, candidates.size()).first->second : candidates.size();
        const auto instance = d.source_connection->instance.str();
        if (slot == candidates.size()) {
          auto& first = candidates.emplace_back();
          first.planned = local;
          first.distribution = i;
          first.instance = instance;
        } else {
          candidates.at(slot).siblings.emplace_back(i, instance);
        }
        auto& candidate = candidates.at(slot);
        candidate.controls.push_back(instance + ":" + gate->second->en_pin);
        if (!gate->second->test_pin.empty()) {
          candidate.controls.push_back(instance + ":" + gate->second->test_pin);
        }
        candidate.clock_sinks.push_back(instance + ":" + gate->second->clk_pin);
        for (const auto& sink : d.loads) {
          candidate.clock_sinks.push_back(sink.name);
        }
      }
      // After same-function gates have merged, an upstream net with one remaining gate
      // can start the gated subtree at its source, ahead of any planned distribution buffers.
      unsigned raised = 0;
      for (size_t i = 0; i < plans.size() && raised < options.clock_gate_raise_trials; ++i) {
        const auto& parent = plans[i];
        if (parent.merged_into || !parent.direct.empty() || parent.sinks.size() != 1 || parent.loads.size() != 1 || !fp.nets[parent.net_index].wires.empty()
            || fp.snapshot_ndr.net_rules.contains(parent.net)) {
          continue;
        }
        const auto& sink = parent.sinks.front();
        if (sink.instance == "PIN" || fixed_steps.contains(parent.loads.front().graph_pin) || constrained_nets.contains(parent.net)
            || constrained_cells.contains(sink.instance.str())) {
          continue;
        }
        const auto master = gates_by_master.find(instances.at(sink.instance.str())->macro);
        if (master == gates_by_master.end() || master->second->clk_pin != sink.pin) {
          continue;
        }
        const auto child = std::ranges::find_if(plans, [&](const auto& d) {
          return !d.merged_into && d.source_connection && d.source_connection->instance == sink.instance && d.source_connection->pin == master->second->out_pin;
        });
        if (child == plans.end() || child->loads.empty() || !parent.loads.front().coupled_group.empty()) {
          continue;
        }
        auto& trial = candidates.emplace_back();
        trial.distribution = i;
        trial.instance = sink.instance.str();
        trial.raised = true;
        trial.controls.push_back(trial.instance + ":" + master->second->en_pin);
        if (!master->second->test_pin.empty()) {
          trial.controls.push_back(trial.instance + ":" + master->second->test_pin);
        }
        trial.clock_sinks.push_back(parent.loads.front().name);
        for (const auto& load : child->loads) {
          trial.clock_sinks.push_back(load.name);
        }
        ++raised;
      }
      return candidates;
    };
    gate_search.direct_leaf = [&](size_t index, bool enable) { plans.at(index).gate_leaf = enable; };
  }
  // Without any possible merge, all direct-leaf candidates are already
  // known. An empty set needs neither a baseline RC snapshot nor an STA run.
  if (gate_search.candidates.empty() && gate_search.leaf_candidates) {
    gate_search.leaves = gate_search.leaf_candidates();
    gate_search.leaf_candidates = {};
  }
  gate_search.apply = [&](const pcrs::Gate_merge& gate) {
    auto& parent = plans.at(plan_index.at(gate.clock_net));
    auto& keep = plans.at(plan_index.at(gate.keep_net));
    auto& drop = plans.at(plan_index.at(gate.drop_net));
    const auto pos = std::ranges::find(parent.loads, gate.drop + ":" + gate.clock_pin, &pcrs::Clock_sink::name) - parent.loads.begin();
    original.emplace(parent, keep, std::move(drop));
    parent.loads.erase(parent.loads.begin() + pos);
    parent.pins.erase(parent.pins.begin() + pos);
    parent.sinks.erase(parent.sinks.begin() + pos);
    const auto& retired = original->drop;
    keep.loads.insert(keep.loads.end(), retired.loads.begin(), retired.loads.end());
    keep.sinks.insert(keep.sinks.end(), retired.sinks.begin(), retired.sinks.end());
    keep.pins.insert(keep.pins.end(), retired.pins.begin(), retired.pins.end());
    drop = {};
    drop.merged_into = plan_index.at(gate.keep_net);
    gate_search.active.push_back(gate);
  };
  gate_search.undo = [&]() {
    const auto& gate = gate_search.active.back();
    plans.at(plan_index.at(gate.clock_net)) = std::move(original->parent);
    plans.at(plan_index.at(gate.keep_net)) = std::move(original->keep);
    plans.at(plan_index.at(gate.drop_net)) = std::move(original->drop);
    original.reset();
    gate_search.active.pop_back();
  };
  // Keep provisional copies out of the mapped graph. Stable net and plan
  // indices let the trial floorplan and final publication use the same edit.
  const auto original_domains = plans.size();
  std::vector<const Gate_partition_trial*> partitions;
  const auto install_partitions = [&](physical::Floorplan& target) {
    for (size_t i = 0; i < partitions.size(); ++i) {
      const auto& copy = *partitions[i];
      target.components.push_back(copy.cell);
      target.nets.push_back({plans.at(original_domains + i).net, {}, {}, "CLOCK"});
      for (const auto& [pin, net] : copy.inputs) {
        target.nets.at(net).connections.push_back({copy.cell.name, pin});
      }
    }
  };
  gate_search.locate = [&](Gate_partition_trial& edit) {
    const auto reject = [&](const char* reason) {
      edit.decision = reason;
      return false;
    };
    const auto& donor = plans.at(edit.donor);
    const auto& parent = plans.at(edit.parent);
    const auto old_ck = std::ranges::find(parent.loads, edit.gate + ":" + edit.clk, &pcrs::Clock_sink::name);
    if (old_ck == parent.loads.end() || !old_ck->coupled_group.empty() || fixed_steps.contains(old_ck->graph_pin) || parent.gate_leaf
        || detail::matches_dont_use(edit.cell.macro.str(), options)) {
      return reject("protected_gate_clock");
    }
    for (const auto& special : fp.special_nets) {
      if (std::ranges::any_of(special.connections, [&](const auto& pin) { return pin.instance == edit.gate; })) {
        return reject("explicit_special_connection");
      }
    }
    const auto output = edit.cell.name.str() + "_" + donor.source_connection->pin.str();
    if (nodes.contains(edit.cell.name.str()) || instances.contains(edit.cell.name.str()) || terminals.contains(output)
        || std::ranges::find(fp.nets, output, &physical::Net::name) != fp.nets.end()) {
      return reject("partition_name_in_use");
    }
    // Only occupancy is needed for a site query. Do not duplicate all
    // signal nets, wires, pins or route history for every candidate.
    physical::Floorplan frame;
    frame.dbu = fp.dbu;
    frame.die = fp.die;
    frame.rows = fp.rows;
    frame.blockages = fp.blockages;
    frame.components = fp.components;
    for (const auto& [index, pose] : phases.poses) {
      frame.components.at(index).place = pose;
    }
    std::map<size_t, size_t> added_inputs;
    size_t remaining = edit.groups;
    for (const auto* accepted : partitions) {
      if (accepted->donor == edit.donor) {
        --remaining;
        const auto name = accepted->cell.name.str();
        edit.clock_sinks.push_back(name + ":" + edit.clk);
        edit.controls.push_back(name + ":" + edit.enable);
        if (!edit.test.empty()) {
          edit.controls.push_back(name + ":" + edit.test);
        }
      }
      frame.components.push_back(accepted->cell);
      for (const auto& input : accepted->inputs) {
        ++added_inputs[input.second];
      }
    }
    Point center{};
    size_t matched = 0;
    edit.direct_residual = remaining == 2;
    for (const auto& sink : donor.loads) {
      edit.clock_sinks.push_back(sink.name);
      if (edit.contains(sink.graph_pin)) {
        ++matched;
        center.first += sink.x_um * fp.dbu / edit.member_pins.size();
        center.second += sink.y_um * fp.dbu / edit.member_pins.size();
      } else if (limits.radius_um && std::abs(donor.source_model.x_um - sink.x_um) + std::abs(donor.source_model.y_um - sink.y_um) > limits.radius_um) {
        edit.direct_residual = false;
      }
    }
    if (!matched || matched != edit.member_pins.size() || matched >= donor.loads.size()) {
      return reject("changed_gate_members");
    }
    // Check accumulated control fanout, including the case of tied test and
    // functional enables. The parent clock is rebuilt independently below.
    for (const auto& pin : {edit.enable, edit.test}) {
      if (pin.empty()) {
        continue;
      }
      std::optional<size_t> input;
      for (size_t i = 0; i < fp.nets.size(); ++i) {
        const auto& net = fp.nets[i];
        if (std::ranges::find(net.connections, physical::Connection{edit.gate, pin}) == net.connections.end()) {
          continue;
        }
        if (input || !physical::unrouted_signal(net) || fp.snapshot_ndr.net_rules.contains(net.name.view()) || constrained_nets.contains(net.name.str())
            || roles.clock_nets.at(i)) {
          return reject("protected_gate_input");
        }
        input = i;
      }
      if (!input) {
        return reject("missing_gate_input");
      }
      const auto& net = fp.nets[*input];
      std::optional<Point> driver;
      for (const auto& conn : net.connections) {
        if (conn.instance == "PIN") {
          if (!terminals.contains(conn.pin.str()) || terminals.at(conn.pin.str())->direction != "INPUT") {
            continue;
          }
        } else {
          const auto cell = instances.find(conn.instance.str());
          if (cell == instances.end() || tech.lef.macros.at(cell->second->macro).pins.at(conn.pin).direction != "OUTPUT") {
            continue;
          }
          for (const auto& drive : tech.cells.drives) {
            if (drive.name == cell->second->macro && drive.output == conn.pin && drive.max_fanout && *drive.max_fanout > 0
                && net.connections.size() + added_inputs[*input] > *drive.max_fanout) {
              return reject("control_fanout");
            }
          }
        }
        if (driver) {
          return reject("ambiguous_gate_input");
        }
        driver = pin_position(physical::connection_label(conn));
      }
      if (!driver) {
        return reject("missing_control_driver");
      }
      if (edit.toward_enable && pin == edit.enable) {
        center.first = .75 * center.first + .25 * driver->first;
        center.second = .75 * center.second + .25 * driver->second;
      }
      edit.inputs.emplace_back(pin, *input);
      ++added_inputs[*input];
    }
    const auto& master = tech.lef.macros.at(edit.cell.macro);
    auto site = closest_free_site(frame, unoccupied_rows(tech.lef, frame), master, center.first - master.width * fp.dbu / 2,
                                  center.second - master.height * fp.dbu / 2);
    if (!site) {
      return reject("no_gate_site");
    }
    edit.cell.place = *site;
    if (chunk_homes.locate(false, {}, {site->x + .5 * site->width, site->y + .5 * site->height}) != donor.source_chunk) {
      return reject("different_chunk_home");
    }
    const auto position = [&](const auto& pin) {
      const auto [x, y] = placement_pin_offset(master, pin, site->orientation, fp.dbu);
      return Point{site->x + x, site->y + y};
    };
    const auto out = position(donor.source_connection->pin.str());
    if (limits.radius_um && std::ranges::any_of(donor.loads, [&](const auto& sink) {
          return edit.contains(sink.graph_pin) && std::abs(out.first / fp.dbu - sink.x_um) + std::abs(out.second / fp.dbu - sink.y_um) > limits.radius_um;
        })) {
      return reject("gate_radius");
    }
    // Incremental bounding-box wire capacitance plus the new control pins.
    // Timing uses the full routed-as-data model for both locations.
    for (const auto& [pin, index] : edit.inputs) {
      const auto pos = position(pin);
      auto lo = pin_position(edit.gate + ":" + pin), hi = lo;
      const auto extend = [&](Point p) {
        lo.first = std::min(lo.first, p.first);
        lo.second = std::min(lo.second, p.second);
        hi.first = std::max(hi.first, p.first);
        hi.second = std::max(hi.second, p.second);
      };
      for (const auto& c : fp.nets[index].connections) {
        extend(pin_position(physical::connection_label(c)));
      }
      // Earlier accepted copies already paid for their extension of
      // this control net. Only charge the additional bounding box.
      for (const auto* copy : partitions) {
        for (const auto& [port, net] : copy->inputs) {
          if (net != index) {
            continue;
          }
          const auto& placement = copy->cell.place;
          const auto [x, y] = placement_pin_offset(tech.lef.macros.at(copy->cell.macro), port, placement.orientation, fp.dbu);
          extend({placement.x + x, placement.y + y});
        }
      }
      edit.control_ff += max_input_cap(timing.cells.at(edit.cell.macro.str()).pins.at(pin))
                         + (wires.signal.horizontal_c * std::abs(pos.first - std::clamp(pos.first, lo.first, hi.first))
                            + wires.signal.vertical_c * std::abs(pos.second - std::clamp(pos.second, lo.second, hi.second)))
                               / fp.dbu;
    }
    return true;
  };
  std::optional<std::pair<Clock_distribution, Clock_distribution>> before_partition;
  gate_search.partition = [&](const Gate_partition_trial& edit) {
    auto& parent = plans.at(edit.parent);
    auto& donor = plans.at(edit.donor);
    before_partition.emplace(parent, donor);
    const auto& cell = edit.cell;
    const auto& master = tech.lef.macros.at(cell.macro);
    const auto position = [&](const auto& pin) {
      const auto [x, y] = placement_pin_offset(master, pin, cell.place.orientation, fp.dbu);
      return Point{(cell.place.x + x) / fp.dbu, (cell.place.y + y) / fp.dbu};
    };
    auto ck = *std::ranges::find(parent.loads, edit.gate + ":" + edit.clk, &pcrs::Clock_sink::name);
    ck.name = Pin_label(cell.name, edit.clk);
    std::tie(ck.x_um, ck.y_um) = position(edit.clk);
    const auto& drive = gate_drivers.at(cell.macro);
    ck.cap_ff = drive.input_ff;
    ck.max_slew_ps = drive.input_max_slew_ps;
    ck.previous_position.reset();
    ck.graph_pin = std::numeric_limits<uint64_t>::max() - partitions.size();
    pin_names.emplace(ck.graph_pin, ck.name);
    parent.loads.push_back(ck);
    parent.sinks.push_back({cell.name, edit.clk});
    parent.pins.emplace_back();
    Clock_distribution local;
    local.source_master = cell.macro;
    local.source_connection = physical::Connection{cell.name, donor.source_connection->pin};
    local.net = cell.name.str() + "_" + local.source_connection->pin.str();
    local.net_index = fp.nets.size() + partitions.size();
    local.source_model = donor.source_model;
    local.source_model.driver = drive;
    local.source_chunk = donor.source_chunk;
    std::tie(local.source_model.x_um, local.source_model.y_um) = position(local.source_connection->pin.str());
    local.gate_leaf = true;
    donor.gate_leaf = edit.direct_residual;
    donor.loads.clear();
    donor.sinks.clear();
    donor.pins.clear();
    const auto& original_gate = before_partition->second;
    for (size_t i = 0; i < original_gate.loads.size(); ++i) {
      auto& target = edit.contains(original_gate.loads[i].graph_pin) ? local : donor;
      target.loads.push_back(original_gate.loads[i]);
      target.sinks.push_back(original_gate.sinks[i]);
      target.pins.push_back(original_gate.pins[i]);
    }
    plans.push_back(std::move(local));
    plan_cache.emplace_back();
    partitions.push_back(&edit);
  };
  gate_search.undo_partition = [&]() {
    const auto& edit = *partitions.back();
    pin_names.erase(plans.at(edit.parent).loads.back().graph_pin);
    plans.at(edit.parent) = std::move(before_partition->first);
    plans.at(edit.donor) = std::move(before_partition->second);
    before_partition.reset();
    partitions.pop_back();
    plans.pop_back();
    plan_cache.pop_back();
  };
  std::unordered_set<std::string> gate_sources;
  for (const auto& gate : gates.gates) {
    gate_sources.emplace(fp.nets[gate.output_net].name.str());
  }
  for (const auto& d : plans) {
    if (!d.source_master.empty()) {
      auto model = timing.cells.find(d.source_master.str());
      if (model != timing.cells.end() && model->second.clock_gate) {
        gate_sources.emplace(d.net);
      }
    }
  }
  gate_search.measured_activity = !options.clock_activity.empty();
  gate_search.switched_cap = [&]() {
    double total = 0;
    for (const auto& d : plans) {
      if (d.merged_into) {
        continue;
      }
      const auto index = static_cast<size_t>(&d - plans.data());
      const auto& net = index < original_domains ? d.net : plans.at(partitions.at(index - original_domains)->donor).net;
      auto specified = options.clock_activity.find(net);
      double activity = specified != options.clock_activity.end() ? specified->second : (gate_sources.contains(net) ? .5 : 1.);
      double cap = d.tree.source_load_ff;
      for (const auto& b : d.tree.branches) {
        cap += b.load_ff;
      }
      total += activity * cap;
    }
    for (const auto* edit : partitions) {
      total += edit->control_ff;
    }
    return total;
  };
  gate_search.clock_area = [&]() {
    double area = 0;
    for (const auto& c : fp.components) {
      auto model = timing.cells.find(c.macro.str());
      if (model == timing.cells.end() || !model->second.clock_gate) {
        continue;
      }
      const auto& m = tech.lef.macros.at(c.macro);
      area += m.width * m.height;
    }
    for (const auto& edit : gate_search.active) {
      const auto& master = tech.lef.macros.at(instances.at(edit.drop)->macro);
      area -= master.width * master.height;
    }
    for (const auto* edit : partitions) {
      const auto& master = tech.lef.macros.at(edit->cell.macro);
      area += master.width * master.height;
    }
    for (const auto& dist : plans) {
      for (const auto& branch : dist.tree.branches) {
        const auto& master = tech.lef.macros.at(drivers.at(branch.driver).master);
        area += master.width * master.height;
      }
    }
    return area;
  };
  const auto retire_gates = [&](physical::Floorplan& target) {
    if (gate_search.active.empty()) {
      return;
    }
    std::set<Name> cells, nets;
    for (const auto& edit : gate_search.active) {
      cells.emplace(edit.drop);
      nets.insert(target.nets.at(edit.drop_net).name);
    }
    std::erase_if(target.nets, [&](const auto& net) { return nets.contains(net.name); });
    for (auto& net : target.nets) {
      std::erase_if(net.connections, [&](const auto& pin) { return cells.contains(pin.instance); });
    }
    std::erase_if(target.components, [&](const auto& cell) { return cells.contains(cell.name); });
  };
  if (options.clock_gate_clone_trials && !policy.no_resynthesis && !policy.no_buffer_edits && !tech.cells.icgs.empty() && !sdc.clocks.empty()
      && sdc.unsupported.empty()) {
    gate_search.clone_budget = options.clock_gate_clone_trials;
    gate_search.clone_limits = limits;
    gate_search.clone_limits.fanout = std::min<size_t>(limits.fanout, options.clock_source_fanout);
    for (const auto& output : tech.cells.drives) {
      if (output.max_fanout && *output.max_fanout > 0) {
        gate_search.input_limits.emplace(std::pair{Name(output.name), Name(output.output)}, *output.max_fanout);
      }
    }
    // An SDC driving cell sits outside the physical netlist. Check its
    // characterized drive on the edited port net, including earlier copies.
    gate_search.external_clock_legal = [&](const physical::Floorplan& layout, const Clock_clone& copy) {
      const auto port = std::ranges::find_if(plans, [&](const auto& d) { return d.source_connection == copy.clock_driver; });
      if (port == plans.end()) {
        return false;
      }
      const auto input = std::ranges::find_if(copy.inputs, [&](const auto& item) { return item.first == copy.clk; });
      const auto net = std::ranges::find(layout.nets, input->second, &physical::Net::name);
      Clock_instances cells;
      for (const auto& c : layout.components) {
        cells.emplace(c.name, &c);
      }
      cells.emplace(copy.cell.name, &copy.cell);
      pcrs::Clock_source source{port->source_model.x_um, port->source_model.y_um, port->source_model.driver};
      const auto add_load = [&](const physical::Connection& conn) {
        auto label = physical::connection_label(conn);
        if (conn.instance == "PIN") {
          const auto pos = pin_position(label);
          source.direct.push_back({label, pos.first / layout.dbu, pos.second / layout.dbu, 0});
          return;
        }
        const auto& c = *cells.at(conn.instance.str());
        const auto& macro = tech.lef.macros.at(c.macro);
        const auto offset = placement_pin_offset(macro, conn.pin, c.place.orientation, layout.dbu);
        const auto& pin = load_pin(timing, c, conn);
        source.direct.push_back({label, (c.place.x + offset.first) / layout.dbu, (c.place.y + offset.second) / layout.dbu, max_input_cap(pin),
                                 physical::hard_macro(macro), pin.max_transition_ps.value_or(0)});
      };
      for (const auto& conn : net->connections) {
        if (conn != copy.clock_driver) {
          add_load(conn);
        }
      }
      add_load({copy.cell.name, copy.clk});
      try {
        (void)pcrs::plan_clock_tree({}, {}, limits, source);
        return true;
      } catch (const pcrs::Clock_infeasible&) {
        return false;
      }
    };
    gate_search.clone_candidates = [&](const Endpoint_hold& setup, const Endpoint_hold& hold) {
      std::map<std::string_view, const liberty::Icg_cell*> gate_cells;
      for (const auto& g : tech.cells.icgs) {
        gate_cells.emplace(g.name, &g);
      }
      std::map<std::string_view, const liberty::Dff_cell*> flops;
      for (const auto* family : {&tech.cells.dffs, &tech.cells.async_dffs}) {
        for (const auto& f : *family) {
          flops.emplace(f.name, &f);
        }
      }
      std::map<std::pair<Name, Name>, physical::Connection> clock_taps;
      for (const auto& parent : plans) {
        if (parent.merged_into || constrained_nets.contains(parent.net)) {
          continue;
        }
        for (size_t i = 0; i < parent.tree.branches.size(); ++i) {
          const auto& branch = parent.tree.branches[i];
          if (!branch.leaf) {
            continue;
          }
          for (auto child : branch.children) {
            const auto& sink = parent.sinks.at(child);
            if (sink.instance == "PIN") {
              continue;
            }
            if (!instances.contains(sink.instance.str())) {
              continue;
            }
            const auto gate = gate_cells.find(instances.at(sink.instance.str())->macro);
            if (gate != gate_cells.end() && gate->second->clk_pin == sink.pin) {
              clock_taps.emplace(std::pair{sink.instance, sink.pin}, physical::Connection{parent.names[i], drivers[branch.driver].input});
            }
          }
        }
      }
      std::vector<Clock_clone_leaf> choices;
      for (const auto& d : plans) {
        if (d.merged_into || d.gate_leaf || d.tree.branches.size() < 2 || !d.direct.empty() || !d.source_connection
            || std::ranges::any_of(d.loads, [&](const auto& sink) { return sink.chunk != d.source_chunk; }) || d.source_connection->instance == "PIN"
            || constrained_nets.contains(d.net)) {
          continue;
        }
        const auto& gate_instance = *instances.at(d.source_connection->instance.str());
        const auto gi = gate_cells.find(gate_instance.macro);
        if (gi == gate_cells.end() || gate_instance.place.status != physical::Status::PLACED || constrained_cells.contains(gate_instance.name.str())
            || gi->second->out_pin != d.source_connection->pin) {
          continue;
        }
        const auto& g = *gi->second;
        if (detail::matches_dont_use(g.name, options)) {
          continue;
        }
        const auto parents = d.branch_parents();
        if (std::ranges::count_if(d.tree.branches, [](const auto& b) { return b.leaf; }) < 2) {
          continue;
        }
        for (size_t i = 0; i < d.names.size(); ++i) {
          const auto& b = d.tree.branches[i];
          if (!b.leaf || b.children.size() < 6 || b.children.size() > gate_search.clone_limits.fanout) {
            continue;
          }
          Clock_clone_leaf leaf{gate_instance.name.str(),
                                g.clk_pin,
                                g.en_pin,
                                g.test_pin,
                                g.out_pin,
                                drivers[b.driver].output,
                                {},
                                {},
                                &d.source_model.driver,
                                std::numeric_limits<double>::infinity(),
                                b.wire_um,
                                equivalent_drives(g)};
          if (const auto tap = clock_taps.find({gate_instance.name, Name(g.clk_pin)}); tap != clock_taps.end()) {
            leaf.upstream_tap = tap->second;
          }
          for (auto child : b.children) {
            const auto& pin = d.sinks.at(child);
            if (pin.instance == "PIN" || fixed_steps.contains(d.loads.at(child).graph_pin)) {
              break;
            }
            const auto f = flops.find(instances.at(pin.instance.str())->macro);
            if (f == flops.end() || f->second->clk_pin != pin.pin) {
              break;
            }
            leaf.sinks.push_back(d.loads.at(child));
            const auto label = pin.instance.str() + ":" + f->second->d_pin;
            for (const auto* slacks : {&hold, &setup}) {
              if (const auto e = slacks->find(label); e != slacks->end()) {
                leaf.priority_ps = std::min<double>(leaf.priority_ps, e->second);
              }
            }
          }
          if (leaf.sinks.size() != b.children.size()) {
            continue;
          }
          for (size_t n = i; n < d.names.size(); n = parents[n]) {
            leaf.path.push_back({d.names[n], drivers[d.tree.branches[n].driver].input});
          }
          choices.push_back(std::move(leaf));
        }
      }
      std::ranges::sort(choices, {}, [](const auto& c) { return std::tuple{c.priority_ps, -c.wire_um, c.gate, c.path.front().instance}; });
      return choices;
    };
  }
  // Synthesis chose the gates, inverters and buffers of the clock network for nets without a tree. Nearly all of them have the smallest
  // size, and every pin behind one waits for it. Each gets the size that suits the trunk behind it, those next to the pins first. A larger
  // input slows down the network in front, which the tree there tells: that of the round before, so it takes a few rounds.
  if (gate_sizes) {
    struct Gate {
      const std::vector<pcrs::Clock_driver>* cells = nullptr;  // what can stand there; nothing when its size is fixed
      size_t front = 0;                                        // the domain with its clock pin
      pcrs::Clock_sink* load = nullptr;                        // that pin
      // What drives the pin, and the weight of all the pins behind that.
      const pcrs::Clock_driver* driver = nullptr;
      double load_ff = 0, wire_ps = 0, weight = 0;
    };
    std::unordered_map<Pin_label, std::pair<size_t, pcrs::Clock_sink*>> loads;
    for (size_t i = 0; i < plans.size(); ++i) {
      for (auto* pins : {&plans[i].loads, &plans[i].source_model.direct}) {
        for (auto& pin : *pins) {
          loads.emplace(pin.name, std::pair{i, &pin});
        }
      }
    }
    std::map<std::pair<Name, Name>, std::vector<pcrs::Clock_driver>> families;  // by master and clock input
    std::vector<Gate> cells(plans.size());
    std::unordered_map<Pin_label, size_t> gate_at;
    for (size_t i = 0; i < plans.size(); ++i) {
      auto& d = plans[i];
      const auto clocks = source_clock_pins(d);
      const auto name = d.source_connection->instance.str();
      if (clocks.size() != 1 || !loads.contains(clocks.front()) || constrained_cells.contains(name) || !fp.nets[d.net_index].wires.empty()
          || !detail::can_size(nodes.at(name), options)) {
        continue;
      }
      const auto [family, fresh] = families.try_emplace({d.source_master, clocks.front().pin()});
      if (fresh) {
        family->second = equal_cells(options, timing, placed.prects, d.source_master.str(), clocks.front().pin().str(), d.source_connection->pin.str());
      }
      const auto now = std::ranges::find(family->second, d.source_master.view(), &pcrs::Clock_driver::master);
      if (now == family->second.end() || family->second.size() < 2) {
        continue;
      }
      d.source_model.driver = *now;  // with its area
      const auto [front, load] = loads.at(clocks.front());
      cells[i] = {&family->second, front, load};
      gate_at.emplace(clocks.front(), i);
    }
    const auto resize = [&](size_t index, const pcrs::Clock_driver& cell) {
      auto& d = plans[index];
      auto component = fp.components.at(d.source_component);
      const auto master = component.macro;
      if (const auto pose = phases.poses.find(d.source_component); pose != phases.poses.end()) {
        component.place = pose->second;
      }
      const auto pose = detail::with_master(std::move(component), cell.master, tech.lef, placed.floorplan, false).place;
      const auto at = [&](const std::string& pin) {
        const auto [x, y] = placement_pin_offset(tech.lef.macros.at(cell.master), pin, pose.orientation, fp.dbu);
        return Point{(double(pose.x) + x) / fp.dbu, (double(pose.y) + y) / fp.dbu};
      };
      auto& load = *cells[index].load;
      std::tie(load.x_um, load.y_um) = at(cell.input);
      load.cap_ff = cell.input_ff;
      load.max_slew_ps = cell.input_max_slew_ps;
      std::tie(d.source_model.x_um, d.source_model.y_um) = at(cell.output);
      d.source_model.driver = cell;
      d.source_master = cell.master;
      d.netlist_master = master == d.source_master ? Name{} : master;
    };
    const double gain = std::ranges::fold_left(drivers | std::views::transform(&pcrs::Clock_driver::slew_gain), 0., std::plus{}) / double(drivers.size());
    // What a larger input costs all the pins that share its driver, in ps at a pin of weight 1.
    const auto price = [&](const Gate& gate, double more_ff) {
      if (!gate.driver) {
        return 0.;
      }
      const auto now = pcrs::clock_drive(*gate.driver, gate.load_ff, gate.wire_ps);
      const auto then = pcrs::clock_drive(*gate.driver, gate.load_ff + more_ff, gate.wire_ps);
      return gate.weight * (then.delay_ps - now.delay_ps + gain * (then.slew_ps - now.slew_ps));
    };
    const auto look_in_front = [&] {
      for (const auto& d : plans) {
        const auto weight = [&](const auto& pins) { return std::ranges::fold_left(pins | std::views::transform(&pcrs::Clock_sink::weight), 0., std::plus{}); };
        const auto feed = [&](const Pin_label& pin, const pcrs::Clock_driver& driver, double load_ff, double wire_ps, double behind) {
          if (const auto gate = gate_at.find(pin); gate != gate_at.end()) {
            auto& at = cells[gate->second];
            at.driver = &driver;
            at.load_ff = load_ff;
            at.wire_ps = wire_ps;
            at.weight = behind;
          }
        };
        for (const auto& leaf : d.tree.branches) {
          if (leaf.leaf) {
            const auto pins = leaf.children | std::views::transform([&](size_t child) -> const pcrs::Clock_sink& { return d.loads.at(child); });
            const double behind = weight(pins);
            for (const auto& pin : pins) {
              feed(pin.name, drivers.at(leaf.driver), leaf.load_ff, leaf.delay_ps - leaf.cell_delay_ps, behind);
            }
          }
        }
        const auto feed_from_source = [&](const auto& pins) {
          for (const auto& pin : pins) {
            feed(pin.name, d.source_model.driver, d.tree.source_load_ff, 0, weight(d.loads) + weight(d.source_model.direct));
          }
        };
        feed_from_source(d.source_model.direct);
        if (!d.tree.source_pins.empty()) {
          feed_from_source(d.loads);
        }
      }
    };
    std::vector<pcrs::Clock_plan_cache> session(plans.size());
    tolerate_infeasible = true;
    plan(schedule, session);
    tolerate_infeasible = false;
    constexpr unsigned rounds = 3;
    std::vector<char> changed(plans.size());
    for (unsigned round = 0; round < rounds; ++round) {
      look_in_front();
      std::ranges::fill(changed, 0);
      for (const auto index : gates_first) {
        auto& d = plans[index];
        auto& gate = cells[index];
        if (d.gate_leaf || !d.failure.empty() || (!gate.cells && !changed[index])) {
          continue;
        }
        d.source_model.sizes.clear();
        if (gate.cells) {
          for (const auto& cell : *gate.cells) {
            if (cell.master != d.source_master.view()) {
              d.source_model.sizes.push_back({cell, price(gate, cell.input_ff - d.source_model.driver.input_ff)});
            }
          }
        }
        auto here = limits;
        limit_domain(d, schedule, here);
        try {
          d.tree = pcrs::plan_clock_tree(d.loads, drivers, here, d.source_model, &session[index]);
          if (d.tree.source_size) {
            resize(index, d.source_model.sizes.at(*d.tree.source_size).driver);
            changed[gate.front] = 1;
          }
        } catch (const pcrs::Clock_infeasible&) {
          // The size stays, and the plan that is kept says why there is no tree.
        }
        d.source_model.sizes.clear();
      }
      if (std::ranges::count(changed, 1) == 0) {
        break;
      }
    }
  }
  // The cells whose size the tree has chosen.
  const auto resize_gates = [&](physical::Floorplan& target) {
    for (const auto& d : plans) {
      if (!d.merged_into && !d.netlist_master.empty()) {
        auto& cell = target.components.at(d.source_component);
        cell = detail::with_master(std::move(cell), d.source_master.str(), tech.lef, placed.floorplan, false);
      }
    }
  };
  std::pair<int64_t, int64_t> root_halo{0, 0};  // the macro halo a source root buffer keeps out of
  if (options.clock_source_root_um > 0 && !fp.rows.empty()) {
    root_halo = placement_buffer_halo(options, tech.lef.sites.at(fp.rows.front().site), fp.dbu);
  }
  // The ordinary merge/clone trials own their source cells. For a stable
  // topology compare an equivalent clock gate at the actual source load.
  // Keep the pin centres and site rectangle fixed. Wider gates need a
  // legalization transaction and stay for a later physical optimization.
  if (options.clock_schedule && !policy.no_sizing && !options.searches_clock_gates()) {
    gate_search.size_sources = [&](Clock_schedule& choice, const std::map<Pin_label, double>& shifts) {
      std::map<Name, size_t> component;
      for (size_t i = 0; i < fp.components.size(); ++i) {
        component.emplace(fp.components[i].name, i);
      }
      const auto same_pins = [](const auto& left, const auto& right) {
        return std::ranges::equal(left, right, [](const auto& a, const auto& b) { return a.name == b.name && a.port_id == b.port_id; });
      };
      for (size_t index = 0; index < plans.size(); ++index) {
        const auto& d = plans[index];
        if (!d.source_connection || d.source_master.empty() || d.merged_into || d.source_model.driver.arcs.empty()) {
          continue;
        }
        const auto& source = *d.source_connection;
        const auto& name = source.instance.str();
        const auto node = nodes.find(name);
        if (node == nodes.end() || !component.contains(source.instance) || constrained_cells.contains(name) || !detail::can_size(node->second, options)
            || node->second.attr(attrs::user_cell).has()) {
          continue;
        }
        double wanted = 0;
        for (const auto* group : {&d.loads, &d.source_model.direct}) {
          for (const auto& sink : *group) {
            if (const auto it = shifts.find(sink.name); it != shifts.end() && std::abs(it->second) > std::abs(wanted)) {
              wanted = it->second;
            }
          }
        }
        if (std::abs(wanted) <= slack_epsilon_ps) {
          continue;
        }
        const auto& master = d.source_master.str();
        const auto& shape = tech.lef.macros.at(master);
        const auto& inst = fp.components.at(component.at(source.instance));
        const auto icg = std::ranges::find(tech.cells.icgs, master, &liberty::Icg_cell::name);
        const bool integrated = icg != tech.cells.icgs.end();
        if (!integrated && !gate_clock_arcs.contains(d.net_index)) {
          continue;
        }
        const auto pin = integrated ? icg->clk_pin : std::string(gate_clock_arcs.at(d.net_index));
        const auto loaded_delay = [&](const auto& model) {
          double delay = 0;
          for (const auto& arc : model.arcs) {
            delay = std::max(delay, arc.delay.lookup({.output_load_ff = d.tree.source_load_ff}));
          }
          return delay;
        };
        auto old = d.source_model.driver;
        old.input = pin;
        double best = wanted < 0 ? loaded_delay(old) : max_input_cap(timing.cells.at(master).pins.at(pin));
        const auto consider = [&](const std::string& other, auto declaration) {
          if (other == master || detail::matches_dont_use(other, options) || !tech.lef.macros.contains(other) || !timing.cells.contains(other)) {
            return;
          }
          const auto& next = tech.lef.macros.at(other);
          if (shape.width != next.width || shape.height != next.height || shape.site != next.site || shape.klass != next.klass) {
            return;
          }
          const auto& cell = timing.cells.at(other);
          for (const auto& [port, model] : timing.cells.at(master).pins) {
            if (model.direction == "internal") {
              continue;  // the state node of an integrated gate has no pin in the layout
            }
            if (!cell.pins.contains(port) || !shape.pins.contains(port) || !next.pins.contains(port)
                || placement_pin_offset(shape, port, inst.place.orientation, fp.dbu) != placement_pin_offset(next, port, inst.place.orientation, fp.dbu)) {
              return;
            }
          }
          auto model = source_cell(tech, cell, cell.pins.at(source.pin.str()), placed.prects, {}, pin);
          model.input = pin;
          if (!model.max_fanout || model.max_fanout > options.clock_source_fanout) {
            model.max_fanout = options.clock_source_fanout;
          }
          const auto value = wanted < 0 ? loaded_delay(model) : max_input_cap(cell.pins.at(pin));
          if (model.arcs.empty() || value >= best || (model.max_load_ff > 0 && d.tree.source_load_ff > model.max_load_ff)) {
            return;
          }
          auto io = declaration();
          const auto previous_io = node->second.get_subnode_io();
          if (!io || !previous_io || !same_pins(previous_io->get_input_pin_decls(), io->get_input_pin_decls())
              || !same_pins(previous_io->get_output_pin_decls(), io->get_output_pin_decls())) {
            return;
          }
          best = value;
          source_choices.insert_or_assign({index, other},
                                          Gate_drive{component.at(source.instance), Pin_label(source.instance, pin), old, std::move(model), io});
          choice.gate_sizes[name] = other;
        };
        auto& lib = *graph.get_io()->get_library();
        if (integrated && !icg->state_model.empty()) {
          for (const auto& alt : tech.cells.icgs) {
            if (alt.state_model == icg->state_model && alt.clk_pin == pin && alt.out_pin == icg->out_pin && alt.en_pin == icg->en_pin
                && alt.test_pin == icg->test_pin && may_replace_gate(tech.cells, master, alt.name)) {
              consider(alt.name, [&] { return liberty::create_icg_io(lib, alt); });
            }
          }
        } else if (!integrated) {
          const auto& comb = tech.cells.combinational;
          const auto source_gate = std::ranges::find(comb, master, &liberty::Comb_cell::name);
          if (source_gate == comb.end() || source_gate->physical_barrier || !liberty::cell_truth(*source_gate)) {
            continue;
          }
          for (const auto& alt : comb) {
            if (!alt.physical_barrier && alt.inputs == source_gate->inputs && alt.output == source_gate->output && alt.footprint == source_gate->footprint
                && liberty::cell_truth(alt) == liberty::cell_truth(*source_gate)) {
              consider(alt.name, [&] { return liberty::create_comb_io(lib, alt.name, alt.inputs, alt.output); });
            }
          }
        }
      }
    };
  }
  std::optional<Clock_schedule_result> useful_skew;
  if (((timer && (options.clock_balance || options.clock_balance_unverified || options.clock_windows || options.clock_schedule)) || options.clock_skew_rounds
       || options.clock_hold_area_um2 > 0 || !gate_search.candidates.empty() || !gate_search.leaves.empty() || !gate_search.partitions.empty()
       || gate_search.leaf_candidates || gate_search.clone_candidates)
      && !plans.empty()) {
    if (!timer) {
      throw std::invalid_argument("PCRS clock optimization requires a timing session");
    }
    std::mutex planning;  // two searches can ask for their trees at the same time
    const auto build = [&](const Clock_schedule& requested, std::vector<pcrs::Clock_plan_cache>& cache) {
      const std::lock_guard lock(planning);
      plan(requested, cache);
      Clock_trial_layout trial{fp, {}};
      trial.score_half_cycle = options.clock_score_half_cycle || options.clock_time_inverted_capture;
      if (options.clock_time_inverted_capture && sdc.clocks.size() == 1 && !sdc.clocks.front().generated) {
        const auto& clock = sdc.clocks.front();
        const double high = clock.waveform_given ? clock.fall_ps - clock.rise_ps : clock.period_ps / 2;
        if (high > 0 && high < clock.period_ps) {
          trial.falling_to_rising_ps = clock.period_ps - high;
        }
      }
      for (const auto& [index, pose] : phases.poses) {
        trial.floorplan.components.at(index).place = pose;
      }
      resize_gates(trial.floorplan);
      install_partitions(trial.floorplan);
      const auto first_branch = trial.floorplan.components.size();
      place_clock_branches(trial.floorplan, tech.lef, plans, drivers, root_halo);
      if (options.legroute_options.exclusions_block_routing) {
        project_chunk_wishes(tech.lef, trial.floorplan, first_branch);
      }
      retire_gates(trial.floorplan);
      for (const auto& copy : gate_search.copies) {
        apply_clock_clone(trial.floorplan, copy);
      }
      for (const auto& d : plans) {
        if (d.merged_into) {
          continue;
        }
        const auto parents = options.clock_skew_rounds ? d.branch_parents() : std::vector<size_t>{};
        trial.port_source_pair |= d.tree.source_pair_available && d.source_connection->instance == "PIN";
        const auto add_leaf = [&](const std::vector<size_t>& pins, unsigned steps, const Name& parent) {
          const auto anchor = d.loads.at(pins.front()).graph_pin;
          const bool fixed = std::ranges::any_of(pins, [&](auto pin) { return fixed_steps.contains(d.loads.at(pin).graph_pin); });
          for (auto pin : pins) {
            const auto& sink = d.loads.at(pin);
            trial.sinks.emplace(sink.name, Schedule_leaf{anchor, steps, fixed, sink.graph_pin, 0, parent, 0, !sink.coupled_group.empty()});
          }
        };
        if (!d.tree.source_pins.empty()) {
          add_leaf(d.tree.source_pins, 0, {});
        }
        for (size_t i = 0; i < d.tree.branches.size(); ++i) {
          const auto& branch = d.tree.branches[i];
          trial.branch_rc.emplace(d.names.at(i) + ":" + drivers[branch.driver].output, branch.leaf ? leaf_rc : trunk_rc);
          if (branch.leaf) {
            add_leaf(branch.children, branch.drive_steps, !parents.empty() && parents[i] < d.names.size() ? Name(d.names[parents[i]]) : Name{});
          }
        }
      }
      trial.split_windows = requested.split_windows;
      trial.active_edges = requested.split_windows || requested.window_hold_loss > 0;
      if (requested.windows || schedule.windows || requested.signed_arrivals) {
        for (const auto& d : plans) {
          if (d.merged_into) {
            continue;
          }
          for (const auto& pin : source_clock_pins(d)) {
            for (const auto* pins : {&d.loads, &d.source_model.direct}) {
              for (const auto& sink : *pins) {
                if (!trial.sinks.contains(sink.name)) {
                  trial.carried_by.emplace(sink.name, pin);
                }
              }
            }
            const auto gate = trial.sinks.find(pin);
            if (gate == trial.sinks.end()) {
              continue;
            }
            const auto stands_behind = [&](const std::vector<size_t>& pins) {
              const auto anchor = d.loads.at(pins.front()).graph_pin;
              trial.leaf_above.emplace(anchor, gate->second.anchor);
              trial.gate_above.emplace(anchor, gate->second.member);
            };
            if (!d.tree.source_pins.empty()) {
              stands_behind(d.tree.source_pins);
            }
            for (const auto& branch : d.tree.branches) {
              if (branch.leaf) {
                stands_behind(branch.children);
              }
            }
          }
        }
      }
      return trial;
    };
    const auto resolve_sdc = [&](Clock_trial_layout& trial) {
      if (internal_constraints
          && (options.clock_gated_leaves || options.clock_gate_merge_trials || options.clock_gate_leaf_trials || options.clock_gate_clone_trials
              || options.clock_gate_raise_trials || options.clock_hold_area_um2 > 0)) {
        trial.internal_sdc.clear();
        Clock_instances trial_instances;
        for (const auto& cell : trial.floorplan.components) {
          trial_instances.emplace(cell.name, &cell);
        }
        const auto resolved = timing::fast::read_sdc(sdc_text, units, Clock_sdc_design(trial.floorplan, tech.lef, trial_instances));
        trial.sdc_supported = resolved.unsupported.empty();
        for (const auto& command : resolved.commands) {
          trial.internal_sdc.push_back(command.text);
        }
      }
    };
    Hold_repair_options hold_repair{policy.no_buffer_edits ? 0 : options.clock_hold_area_um2, timing, {}};
    if (hold_repair.area_um2 > 0) {
      hold_repair.pin_access = placed.hold_pin_access ? placed.hold_pin_access.get() : options.satlegalize_options.routing.get();
      hold_repair.padding_sites = options.terminal_legalize_options.padding_sites;
      hold_repair.batch = options.clock_hold_batch;
      hold_repair.target_ps = options.clock_hold_target_percent / 100 * reference_ps;
      hold_repair.max_cells = options.clock_hold_max_cells;
      if (options.clock_hold_area_frac > 0) {  // synth.clock.tree.hold_area_frac: a share of the placed cell area
        hold_repair.area_um2 = std::min(hold_repair.area_um2, options.clock_hold_area_frac * cell_area(fp, tech.lef));
      }
      if (!fp.rows.empty()) {
        const auto& site = tech.lef.sites.at(fp.rows.front().site);
        std::tie(hold_repair.halo_x_dbu, hold_repair.halo_y_dbu) = placement_buffer_halo(options, site, fp.dbu);
      }
      for (const auto& driver : data_drivers.empty() ? drivers : data_drivers) {
        if (driver.paired_input_delay_ps < 0 && !detail::matches_dont_use(driver.master, options)) {
          hold_repair.drivers.push_back(&driver);
        }
      }
    }
    if (options.clock_window_hold_auto) {
      double per_ps = std::numeric_limits<double>::infinity();
      for (const auto& driver : data_drivers.empty() ? drivers : data_drivers) {
        if (driver.paired_input_delay_ps < 0 && !detail::matches_dont_use(driver.master, options)) {
          per_ps = std::min(per_ps, area_per_ps(driver));
        }
      }
      if (std::isfinite(per_ps)) {
        // A buffer often repairs hold for several endpoints: the whole repair takes less than half of what one for each would.
        constexpr double shared = .4;
        schedule.hold_area_per_ps = shared * per_ps;
        schedule.cell_area_um2 = cell_area(fp, tech.lef);
      }
    }
    Reset_follow reset_follow;
    if (options.clock_reset_follow_sinks) {
      std::vector<std::pair<uint64_t, Pin_label>> stages;
      for (const auto& d : plans) {
        if (d.merged_into) {
          continue;
        }
        for (const auto& load : d.loads) {
          if (reset_stage_pins.contains(load.graph_pin)) {
            stages.emplace_back(load.graph_pin, load.name);
          }
        }
      }
      reset_follow = reset_follow_sinks(fp, tech, timing, instances, stages);
    }
    useful_skew = choose_clock_schedule(schedule, options.clock_skew_rounds, options.clock_skew_period_fraction, hold_margin_ps, hold_repair, tech.lef, wires,
                                        std::move(timer), build, plan_cache, resolve_sdc, &gate_search, options.clock_incremental_trials, &reset_follow,
                                        estimate, options.threads);
    if (options.clock_hold_area_um2 > 0 && options.mutation_policy().no_buffer_edits) {
      useful_skew->delay_stop = "buffer_edits_disabled";
      useful_skew->after_delays = useful_skew->selected;
    }
    schedule = useful_skew->schedule;
  }
  tolerate_infeasible = true;
  plan(schedule, plan_cache);
  tolerate_infeasible = false;
  for (const auto& [key, choice] : source_choices) {
    const auto& gate = fp.components.at(choice.component).name.str();
    if (const auto size = schedule.gate_sizes.find(gate); size != schedule.gate_sizes.end() && size->second == key.second) {
      nodes.at(gate).set_subnode(choice.io);
    }
  }
  for (const auto& [index, pose] : phases.poses) {
    auto& c = fp.components.at(index);
    c.place = pose;
    nodes.at(c.name.str()).attr(attrs::place).set(pose);
  }
  for (const auto& [label, pos] : phases.pins) {
    placed.pin_locations[label] = pos;
  }
  const auto locate_pins = [&](const physical::Component& cell) {
    const auto& master = tech.lef.macros.at(cell.macro);
    for (const auto& [name, pin] : master.pins) {
      if (pin.use == "POWER" || pin.use == "GROUND") {
        continue;
      }
      const auto [x, y] = placement_pin_offset(master, name, cell.place.orientation, fp.dbu);
      placed.pin_locations[physical::connection_label({cell.name, name})] = {cell.place.x + x, cell.place.y + y};
    }
  };
  resize_gates(fp);
  std::set<Name> resized;
  for (auto& d : plans) {
    if (d.merged_into || d.netlist_master.empty()) {
      continue;
    }
    const auto& cell = fp.components.at(d.source_component);
    const auto master = cell.macro.str();
    auto node = nodes.at(cell.name.str());
    auto& models = *graph.get_io()->get_library();
    const auto output = d.source_connection->pin.str();
    if (const auto gate = std::ranges::find(tech.cells.icgs, master, &liberty::Icg_cell::name); gate != tech.cells.icgs.end()) {
      const std::array inputs{gate->clk_pin, gate->en_pin, gate->test_pin};
      detail::change_master(node, std::span(inputs).first(gate->test_pin.empty() ? 2 : 3), output, liberty::create_icg_io(models, *gate));
    } else {
      auto models_by_name = tech.cells.clock_models();
      const auto& model = *std::ranges::find(models_by_name, master, &liberty::Comb_cell::name);
      detail::change_master(node, model.inputs, output, liberty::create_comb_io(models, master, model.inputs, output));
    }
    node.attr(attrs::place).set(cell.place);
    locate_pins(cell);
    d.source = node.get_driver_pin(output);
    resized.insert(cell.name);
  }
  if (!resized.empty()) {
    for (auto& d : plans) {
      for (size_t i = 0; i < d.sinks.size(); ++i) {
        if (resized.contains(d.sinks[i].instance)) {
          d.pins[i] = nodes.at(d.sinks[i].instance.str()).get_sink_pin(d.sinks[i].pin);
        }
      }
    }
  }
  const auto old_components = fp.components.size();
  install_partitions(fp);
  const auto first_branch = fp.components.size();
  place_clock_branches(fp, tech.lef, plans, drivers, root_halo);
  std::map<std::string, Ann_place> projected;
  if (options.legroute_options.exclusions_block_routing) {
    for (const auto i : project_chunk_wishes(tech.lef, fp, first_branch)) {
      const auto& c = fp.components[i];
      projected.emplace(c.name.str(), c.place);
    }
  }
  const auto appended = fp.components.size() - old_components;
  const auto path = std::filesystem::path(options.output_dir) / "pcrs_clock.json";
  Pending_clock_report pending(path);
  std::ofstream file(pending.path);
  file.exceptions(std::ios::badbit | std::ios::failbit);
  rapidjson::OStreamWrapper stream(file);
  rapidjson::Writer writer(stream);
  writer.StartObject();
  writer.Key("mode");
  writer.String("tree");
  writer.Key("pad_limit_ps");
  if (limits.pad_limit_ps >= 0) {
    writer.Double(limits.pad_limit_ps);
  } else {
    writer.Null();
  }
  if (!chunk_homes.regions.empty()) {
    writer.Key("chunk_plan_revision");
    writer.String(std::format("{:016x}", hash_util::fnv1a64(*accepted_plan)).c_str());
    writer.Key("floorplan_chunks");
    writer.StartArray();
    for (const auto& [id, boxes] : chunk_homes.regions) {
      writer.String(id.c_str());
    }
    writer.EndArray();
  }
  auto source_entry = [&](const std::string& chunk, const std::string& instance, const std::string& pin) {
    writer.Key("chunk_entries");
    writer.StartArray();
    writer.StartObject();
    writer.Key("chunk");
    writer.String(chunk.c_str());
    writer.Key("instance");
    writer.String(instance.c_str());
    writer.Key("output_pin");
    writer.String(pin.c_str());
    writer.Key("estimated_from_source_ps");
    writer.Double(0);
    writer.EndObject();
    writer.EndArray();
  };
  writer.Key("skew_search_status");
  writer.String(useful_skew ? useful_skew->skew_stop.c_str() : (options.clock_skew_rounds ? "no_clock_domains" : "no_rounds_requested"));
  writer.Key("requested_leaf_drive_steps");
  writer.Uint(options.clock_leaf_drive_steps);
  const auto violation = [&](const char* key, const std::optional<Clock_bound_violation>& item) {
    if (!item) {
      return;
    }
    writer.Key(key);
    writer.StartObject();
    writer.Key("pin");
    writer.String(item->pin.c_str());
    if (!item->edge.empty()) {
      writer.Key("corner");
      writer.String(item->corner.c_str());
      writer.Key("edge");
      writer.String(item->edge.c_str());
    }
    writer.Key("reference_ps");
    writer.Double(item->reference_ps);
    writer.Key("trial_ps");
    writer.Double(item->trial_ps);
    writer.Key("limit_ps");
    writer.Double(item->limit_ps);
    writer.Key("excess_ps");
    writer.Double(item->excess_ps);
    writer.EndObject();
  };
  if (useful_skew) {
    writer.Key("useful_skew");
    writer.StartObject();
    size_t groups_reused = 0, stages_reused = 0, stages_fitted = 0;
    for (const auto& cache : plan_cache) {
      groups_reused += cache.grouping_hits;
      stages_reused += cache.reused_stages;
      stages_fitted += cache.fitted_stages;
    }
    const auto worst_slack = [&](const char* key, double ps) {  // null without a check of that kind
      writer.Key(key);
      if (std::isfinite(ps)) {
        writer.Double(ps);
      } else {
        writer.Null();
      }
    };
    writer.Key("grouping_reuses");
    writer.Uint64(groups_reused);
    writer.Key("trunk_fit_reuses");
    writer.Uint64(stages_reused);
    writer.Key("trunk_fits");
    writer.Uint64(stages_fitted);
    if (!useful_skew->window_decision.empty()) {
      writer.Key("window_decision");
      writer.String(useful_skew->window_decision.c_str());
      writer.Key("window_leaves");
      writer.Uint64(useful_skew->window_leaves);
      writer.Key("window_edges");
      writer.Uint64(useful_skew->window_edges);
      writer.Key("window_rounds");
      writer.Uint64(useful_skew->window_rounds);
      writer.Key("window_max_ps");
      writer.Double(useful_skew->window_max_ps);
      if (schedule.split_windows) {
        writer.Key("window_splits");
        writer.Uint64(useful_skew->window_splits);
      }
      if (options.clock_window_hold_auto) {
        writer.Key("window_hold_share");
        writer.Double(useful_skew->window_hold_share);
      }
      if (useful_skew->window_score) {
        worst_slack("window_setup_ps", useful_skew->window_score->setup);
        worst_slack("window_hold_ps", useful_skew->window_score->hold);
      }
    }
    if (options.clock_schedule) {
      writer.Key("scheduled_gates");
      writer.StartObject();
      for (const auto& [name, master] : schedule.gate_sizes) {
        writer.Key(name.c_str());
        writer.String(master.c_str());
      }
      writer.EndObject();
      writer.Key("schedule_decision");
      writer.String(useful_skew->schedule_decision.c_str());
      if (useful_skew->scheduled_score) {  // the tree that the arrival windows start from
        worst_slack("schedule_setup_ps", useful_skew->scheduled_score->setup);
        worst_slack("schedule_hold_ps", useful_skew->scheduled_score->hold);
      }
      writer.Key("arrival_requests");
      writer.StartArray();
      for (const auto& [pin, r] : useful_skew->requests) {
        writer.StartObject();
        writer.Key("pin");
        writer.String(pin.str().c_str());
        writer.Key("requested_ps");
        writer.Double(r.requested_ps);
        writer.Key("earlier_ps");
        writer.Double(r.earlier_ps);
        writer.Key("later_ps");
        writer.Double(r.later_ps);
        writer.Key("built_ps");
        if (r.built_ps) {
          writer.Double(*r.built_ps);
        } else {
          writer.Null();
        }
        if (const auto it = options.clock_credits.find(pin.str()); it != options.clock_credits.end()) {
          writer.Key("synthesis_credit_ps");
          writer.Double(it->second);
        }
        writer.EndObject();
      }
      writer.EndArray();
      writer.Key("failing_outputs");
      writer.StartArray();
      for (const auto& entry : useful_skew->failing_outputs) {
        writer.StartObject();
        writer.Key("port");
        writer.String(entry.port.str().c_str());
        writer.Key("launch");
        writer.String(entry.launch.str().c_str());
        writer.Key("setup_ps");
        writer.Double(entry.slack_ps);
        writer.Key("launch_insertion_ps");
        writer.Double(entry.insertion_ps);
        writer.EndObject();
      }
      writer.EndArray();
      writer.Key("unmatched_credits_ps");
      writer.StartObject();
      for (const auto& [pin, credit] : gate_search.credits) {
        if (!useful_skew->requests.contains(pin)) {
          writer.Key(pin.str().c_str());
          writer.Double(credit);
        }
      }
      writer.EndObject();
    }
    if (useful_skew->half_cycle_endpoints) {
      writer.Key("half_cycle_endpoints");
      writer.Uint64(useful_skew->half_cycle_endpoints);
    }
    if (useful_skew->timed_inverted_captures) {
      writer.Key("timed_inverted_captures");
      writer.Uint64(useful_skew->timed_inverted_captures);
    }
    if (!useful_skew->unsupported_checks.empty()) {
      writer.Key("unsupported_checks");
      writer.StartArray();
      for (const auto& reason : useful_skew->unsupported_checks) {
        writer.String(reason.c_str());
      }
      writer.EndArray();
    }
    if (useful_skew->unbalanced_score) {  // the tree as planned, before the signed schedule, balancing or arrival windows
      worst_slack("unbalanced_setup_ps", useful_skew->unbalanced_score->setup);
    }
    if (!useful_skew->balance_decision.empty()) {
      writer.Key("balance_decision");
      writer.String(useful_skew->balance_decision.c_str());
      if (useful_skew->balanced_score) {
        worst_slack("balanced_setup_ps", useful_skew->balanced_score->setup);
      }
    }
    if (!useful_skew->reset_follow_decision.empty()) {  // synth.place.pcrs.reset_follow_sinks
      writer.Key("reset_follow");
      writer.StartObject();
      writer.Key("decision");
      writer.String(useful_skew->reset_follow_decision.c_str());
      writer.Key("flops");
      writer.Uint64(useful_skew->reset_follow_pins);
      writer.Key("delayed");
      writer.Uint64(useful_skew->reset_follow_delayed);
      writer.Key("max_delay_ps");
      writer.Double(useful_skew->reset_follow_max_ps);
      if (const auto& score = useful_skew->reset_follow_score) {
        for (const auto& [key, value] : {
                 std::pair{    "setup_ps",     score->setup},
                 std::pair{     "hold_ps",      score->hold},
                 std::pair{"setup_tns_ps", score->setup_tns},
                 std::pair{ "hold_tns_ps",  score->hold_tns}
        }) {
          writer.Key(key);
          if (std::isfinite(value)) {
            writer.Double(value);
          } else {
            writer.Null();
          }
        }
      }
      writer.EndObject();
    }
    if (options.clock_rcx) {
      writer.Key("placement_rcx");
      writer.Bool(bool(estimate));
      writer.Key("rcx_fallback_nets_total");
      writer.Uint64(useful_skew->rcx_fallbacks);
    }
    writer.Key("incremental_trials");
    writer.Uint(useful_skew->incremental_trials);
    writer.Key("full_evaluations");
    writer.Uint(useful_skew->full_evaluations);
    writer.Key("timed_plans");
    writer.Uint(useful_skew->timed);
    writer.Key("infeasible_plans");
    writer.Uint(useful_skew->infeasible);
    writer.Key("accepted_rounds");
    writer.Uint(useful_skew->accepted);
    writer.Key("max_offset_period_fraction");
    writer.Double(options.clock_skew_period_fraction);
    writer.Key("reference_path_ps");
    writer.Double(reference_ps);
    writer.Key("hold_margin_ps");
    writer.Double(hold_margin_ps);
    writer.Key("selected_max_shift_ps");
    writer.Double(useful_skew->selected_max_shift_ps);
    writer.Key("offset_rejections");
    writer.Uint(useful_skew->offset_rejections);
    writer.Key("hold_margin_rejections");
    writer.Uint(useful_skew->hold_rejections);
    violation("worst_offset_rejection", useful_skew->worst_offset);
    violation("worst_hold_margin_rejection", useful_skew->worst_hold);
    const auto score = [&](const char* key, const std::optional<Clock_score>& value) {
      writer.Key(key);
      if (!value) {
        writer.Null();
        return;
      }
      writer.StartObject();
      writer.Key("worst_setup_ps");
      writer.Double(value->setup);
      writer.Key("worst_hold_ps");
      writer.Double(value->hold);
      writer.Key("setup_tns_ps");
      writer.Double(value->setup_tns);
      writer.Key("hold_tns_ps");
      writer.Double(value->hold_tns);
      writer.EndObject();
    };
    score("baseline", useful_skew->baseline);
    score("selected", useful_skew->selected);
    if (options.clock_hold_area_um2 > 0) {
      writer.Key("hold_repair");
      writer.StartObject();
      writer.Key("budget_um2");
      writer.Double(options.clock_hold_area_um2);
      if (options.clock_hold_batch) {
        writer.Key("batch_target_ps");
        writer.Double(options.clock_hold_target_percent / 100 * reference_ps);
      }
      writer.Key("added_area_um2");
      writer.Double(useful_skew->added_area_um2);
      writer.Key("added_hpwl_um");
      writer.Double(
          std::accumulate(useful_skew->delays.begin(), useful_skew->delays.end(), 0., [](double n, const Hold_delay& e) { return n + e.hpwl_delta_um; }));
      writer.Key("timed_trials");
      writer.Uint(useful_skew->delay_trials);
      writer.Key("batch_trials");
      writer.Uint(useful_skew->delay_batch_trials);
      writer.Key("accepted_batches");
      writer.Uint(useful_skew->delay_batches);
      writer.Key("stop");
      writer.String(useful_skew->delay_stop.c_str());
      score("selected", useful_skew->after_delays);
      writer.Key("buffers");
      writer.StartArray();
      for (const auto& edit : useful_skew->delays) {
        writer.StartObject();
        writer.Key("instance");
        writer.String(edit.cell.name.c_str());
        writer.Key("master");
        writer.String(edit.cell.macro.c_str());
        writer.Key("source_net");
        writer.String(edit.source_net.c_str());
        writer.Key("output_net");
        writer.String(edit.new_net.c_str());
        writer.Key("x_dbu");
        writer.Int64(edit.cell.place.x);
        writer.Key("y_dbu");
        writer.Int64(edit.cell.place.y);
        writer.Key("sinks");
        writer.StartArray();
        for (const auto& sink : edit.sinks) {
          writer.String(physical::connection_label(sink).c_str());
        }
        writer.EndArray();
        writer.EndObject();
      }
      writer.EndArray();
      writer.EndObject();
    }
    violation("balance_limiting_pin", useful_skew->balance_bound);
    if (!useful_skew->source_drive_trials.empty()) {
      writer.Key("source_drive_trials");
      writer.StartArray();
      for (const auto& trial : useful_skew->source_drive_trials) {
        writer.StartObject();
        writer.Key("stages");
        writer.Uint(trial.stages);
        writer.Key("decision");
        writer.String(trial.decision.c_str());
        score("timing", trial.score);
        violation("limiting_pin", trial.bound);
        writer.EndObject();
      }
      writer.EndArray();
    }
    writer.Key("trials");
    writer.StartArray();
    for (const auto& event : useful_skew->trials) {
      writer.StartObject();
      writer.Key("round");
      writer.Uint(event.round);
      writer.Key("target");
      writer.String(event.targets_hold ? "hold" : "setup");
      writer.Key("launch_pin");
      writer.String(event.launch_pin.c_str());
      writer.Key("endpoint_pin");
      writer.String(event.endpoint_pin.c_str());
      if (!event.compensated_endpoint.empty()) {
        writer.Key("compensated_setup_endpoint");
        writer.String(event.compensated_endpoint.c_str());
      }
      writer.Key("changes");
      writer.StartObject();
      for (const auto& [pin, steps] : event.changes.drive_steps) {
        writer.Key(pin_names.at(pin).str().c_str());
        writer.Uint(steps);
      }
      writer.EndObject();
      writer.Key("joint_leaf_schedule");
      writer.Bool(event.joint);
      writer.Key("delay_ps");
      writer.StartObject();
      for (const auto& [pin, delay] : event.changes.delay_ps) {
        writer.Key(pin_names.at(pin).str().c_str());
        writer.Double(delay);
      }
      writer.EndObject();
      writer.Key("separate_leaf_pins");
      writer.StartArray();
      for (const auto& pin : event.changes.separate) {
        writer.String(pin_names.at(pin).str().c_str());
      }
      writer.EndArray();
      writer.Key("decision");
      writer.String(event.decision.c_str());
      violation("limiting_pin", event.bound);
      score("timing", event.score);
      writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
  }
  if (options.unified_clock) {
    writer.Key("worker_schedule");
    writer.StartObject();
    writer.Key("balance");
    writer.Bool(schedule.balance);
    writer.Key("sinks");
    writer.StartObject();
    for (const auto& d : plans) {
      if (!d.failure.empty() || d.merged_into) {
        continue;
      }
      std::map<std::string, std::pair<double, double>> inputs;
      std::vector<double> input_slew(d.tree.branches.size(), d.tree.source_far_slew_ps);
      for (const auto& branch : d.tree.branches) {
        if (!branch.leaf) {
          for (auto child : branch.children) {
            input_slew.at(child) = branch.far_slew_ps;
          }
        }
      }
      for (const auto& [home, entry] : d.tree.chunk_entries) {
        const auto& b = d.tree.branches.at(entry);
        inputs.emplace(home, std::pair{b.input_arrival_ps, input_slew.at(entry)});
      }
      for (size_t i = 0; i < d.loads.size(); ++i) {
        const auto& pin = d.loads[i];
        if (d.sinks[i].instance == "PIN") {
          continue;
        }
        const auto id = pin.graph_pin;
        const auto [latency, slew] = inputs[pin.chunk];
        const auto& arrivals = d.gate_leaf ? d.tree.retained_arrival_ps : d.tree.arrival_ps;
        writer.Key(pin.name.str().c_str());
        writer.StartObject();
        writer.Key("entry_ps");
        writer.Double(latency);
        writer.Key("slew_ps");
        writer.Double(slew);
        writer.Key("target_ps");
        writer.Double(arrivals.at(i) - latency);
        writer.Key("part");
        writer.Uint64(schedule.leaf_part.contains(id) ? schedule.leaf_part.at(id) : 0);
        writer.Key("separate");
        writer.Bool(schedule.separate.contains(id));
        writer.Key("early");
        writer.Bool(schedule.early.contains(id));
        writer.Key("delay_ps");
        writer.Double(schedule.delay_ps.contains(id) ? schedule.delay_ps.at(id) : 0);
        if (schedule.drive_steps.contains(id)) {
          writer.Key("steps");
          writer.Uint(schedule.drive_steps.at(id));
        }
        writer.EndObject();
      }
    }
    writer.EndObject();
    writer.EndObject();
  }
  if (!options.worker_clock.empty()) {
    writer.Key("unified_sinks");
    writer.Uint64(worker_targets.size());
    writer.Key("unified_mean_absolute_error_ps");
    size_t n = 0;
    double delta = 0;
    for (const auto& d : plans) {
      for (size_t i = 0; i < d.loads.size() && i < d.tree.arrival_ps.size(); ++i) {
        if (auto it = worker_targets.find(d.loads[i].graph_pin); it != worker_targets.end()) {
          delta += std::abs(it->second - d.tree.arrival_ps[i]);
          ++n;
        }
      }
    }
    writer.Double(delta / std::max<size_t>(1, n));
  }
  writer.Key("leaf_schedule");
  writer.StartObject();
  for (const auto& [pin, steps] : schedule.drive_steps) {
    writer.Key(pin_names.at(pin).str().c_str());
    writer.Uint(steps);
  }
  writer.EndObject();
  writer.Key("leaf_scheduled_delay_ps");
  writer.StartObject();
  for (const auto& [pin, delay] : schedule.delay_ps) {
    writer.Key(pin_names.at(pin).str().c_str());
    writer.Double(delay);
  }
  writer.EndObject();
  writer.Key("separate_leaf_pins");
  writer.StartArray();
  for (const auto& pin : schedule.separate) {
    writer.String(pin_names.at(pin).str().c_str());
  }
  writer.EndArray();
  writer.Key("relocated_phase_cells");
  writer.StartArray();
  for (const auto& [index, pose] : phases.poses) {
    writer.String(fp.components.at(index).name.c_str());
  }
  writer.EndArray();
  writer.Key("discrete_clock_gates");
  writer.StartArray();
  for (const auto& gate : gates.gates) {
    writer.StartObject();
    writer.Key("instance");
    writer.String(gate.instance.c_str());
    writer.Key("clock_pin");
    writer.String(gate.clock_pin.c_str());
    writer.Key("control_pin");
    writer.String(gate.control_pin.c_str());
    writer.Key(gate.edge_triggered_enable ? "enable_flop" : "latch");
    writer.String(gate.latch.c_str());
    writer.Key(gate.edge_triggered_enable ? "enable_flop_clock_pin" : "latch_clock_pin");
    writer.String(gate.latch_clock.c_str());
    writer.Key(gate.edge_triggered_enable ? "enable_flop_data_pin" : "latch_data_pin");
    writer.String(gate.latch_data.c_str());
    writer.Key("fork_net");
    writer.String(fp.nets[gate.upstream_net].name.c_str());
    writer.Key("output_net");
    writer.String(fp.nets[gate.output_net].name.c_str());
    writer.Key("fork_pins");
    writer.StartArray();
    writer.String(gate.clock_fork_pin.c_str());
    writer.String(gate.latch_fork_pin.c_str());
    writer.EndArray();
    writer.EndObject();
  }
  writer.EndArray();
  const auto write_gate_baseline = [&](const char* key, const std::optional<Clock_score>& score) {
    if (!score || !std::isfinite(score->setup) || !std::isfinite(score->hold)) {
      return;
    }
    writer.Key(key);
    writer.StartObject();
    writer.Key("setup_ps");
    writer.Double(score->setup);
    writer.Key("hold_ps");
    writer.Double(score->hold);
    writer.EndObject();
  };
  write_gate_baseline("before_gate_merge", gate_search.baseline);
  write_gate_baseline("before_gate_leaf", gate_search.before_leaves);
  write_gate_baseline("before_gate_clone", gate_search.before_clones);
  const auto write_gate_trial = [&](const Clock_gate_trial& trial) {
    violation("limiting_pin", trial.bound);
    writer.Key("decision");
    writer.String(trial.decision.c_str());
    writer.Key("saved_area_um2");
    writer.Double(trial.saved_area_um2);
    writer.Key("saved_activity_weighted_cap_ff");
    writer.Double(trial.saved_switched_ff);
    writer.Key("minimum_gating_slack_ps");
    writer.Double(trial.gating_slack_ps);
    if (trial.pulses) {
      const auto& pulse = *trial.pulses;
      writer.Key("pulse_checks");
      writer.StartObject();
      writer.Key("checks");
      writer.Uint64(pulse.checks);
      writer.Key("unspecified_phases");
      writer.Uint64(pulse.unspecified);
      if (!pulse.missing.empty()) {
        writer.Key("missing");
        writer.String(pulse.missing.c_str());
      }
      if (!pulse.limiting.empty()) {
        writer.Key("pin");
        writer.String(pulse.limiting.c_str());
        writer.Key("corner");
        writer.String(pulse.corner.c_str());
        writer.Key("phase");
        writer.String(pulse.high ? "high" : "low");
        writer.Key("width_ps");
        writer.Double(pulse.width_ps);
        writer.Key("minimum_ps");
        writer.Double(pulse.minimum_ps);
        writer.Key("slack_ps");
        writer.Double(pulse.slack_ps);
      }
      writer.EndObject();
    }
    writer.Key("normalized_cost_gain");
    writer.Double(trial.cost_gain);
    if (trial.score && std::isfinite(trial.score->setup) && std::isfinite(trial.score->hold)) {
      writer.Key("setup_ps");
      writer.Double(trial.score->setup);
      writer.Key("hold_ps");
      writer.Double(trial.score->hold);
    }
  };
  if (!roles.demoted_clock_nets.empty()) {
    // Clock pins on these nets are in no tree and no report below: the net looked like data (more ordinary pins than clock
    // role pins and no name that says clock).
    writer.Key("demoted_clock_nets");
    writer.StartArray();
    for (const auto& [name, pins] : roles.demoted_clock_nets) {
      writer.StartObject();
      writer.Key("net");
      writer.String(name.c_str());
      writer.Key("connections");
      writer.Uint64(pins);
      writer.EndObject();
    }
    writer.EndArray();
  }
  if (!bypassed.empty()) {
    writer.Key("bypassed_buffers");  // of the mapped netlist: their loads are in the domain of the net that drove them
    writer.StartArray();
    for (const auto& [name, node] : bypassed) {
      writer.String(name.c_str());
    }
    writer.EndArray();
  }
  if (!skipped_searches.empty()) {
    writer.Key("skipped_searches");
    writer.StartObject();
    for (const auto& [name, why] : skipped_searches) {
      writer.Key(name.c_str());
      writer.String(why.c_str());
    }
    writer.EndObject();
  }
  writer.Key("gate_merge_trials");
  writer.StartArray();
  for (const auto& trial : gate_search.trials) {
    writer.StartObject();
    writer.Key("keep");
    writer.String(trial.gate.keep.c_str());
    writer.Key("drop");
    writer.String(trial.gate.drop.c_str());
    write_gate_trial(trial);
    writer.EndObject();
  }
  writer.EndArray();
  writer.Key("gate_leaf_trials");
  writer.StartArray();
  for (const auto& trial : gate_search.leaves) {
    writer.StartObject();
    writer.Key("gate");
    writer.String(trial.instance.c_str());
    writer.Key("operation");
    writer.String(trial.raised ? "raise_gate" : trial.planned ? "planned_gate_leaf" : "gate_as_leaf");
    if (trial.planned) {
      writer.Key("gates");
      writer.StartArray();
      writer.String(trial.instance.c_str());
      for (const auto& sibling : trial.siblings) {
        writer.String(sibling.second.c_str());
      }
      writer.EndArray();
    }
    write_gate_trial(trial);
    writer.EndObject();
  }
  writer.EndArray();
  writer.Key("gate_partition_trials");
  writer.StartArray();
  for (const auto& trial : gate_search.partitions) {
    writer.StartObject();
    writer.Key("gate");
    writer.String(trial.gate.c_str());
    writer.Key("copy");
    writer.String(trial.cell.name.c_str());
    writer.Key("location");
    writer.String(trial.toward_enable ? "toward_enable" : "near_sinks");
    writer.Key("sinks");
    writer.Uint64(trial.member_pins.size());
    writer.Key("donor_groups");
    writer.Uint64(trial.groups);
    writer.Key("master");
    writer.String(trial.cell.macro.c_str());
    if (trial.cell.place.is_valid()) {
      writer.Key("x_dbu");
      writer.Int64(trial.cell.place.x);
      writer.Key("y_dbu");
      writer.Int64(trial.cell.place.y);
    }
    writer.Key("control_load_ff");
    writer.Double(trial.control_ff);
    writer.Key("direct_residual");
    writer.Bool(trial.direct_residual);
    write_gate_trial(trial);
    writer.EndObject();
  }
  writer.EndArray();
  writer.Key("gate_clone_trials");
  writer.StartArray();
  for (const auto& trial : gate_search.clone_trials) {
    writer.StartObject();
    writer.Key("gate");
    writer.String(trial.gate.c_str());
    writer.Key("leaf");
    writer.String(trial.leaf.c_str());
    writer.Key("sinks");
    writer.Uint(trial.loads);
    if (trial.upstream_tap) {
      writer.Key("clock_tap");
      writer.String(physical::connection_label(*trial.upstream_tap).c_str());
    }
    writer.Key("decision");
    writer.String(trial.decision.c_str());
    writer.Key("area_delta_um2");
    writer.Double(trial.area_delta_um2);
    if (trial.cell) {
      writer.Key("instance");
      writer.String(trial.cell->name.c_str());
      writer.Key("master");
      writer.String(trial.cell->macro.c_str());
      writer.Key("x_dbu");
      writer.Int64(trial.cell->place.x);
      writer.Key("y_dbu");
      writer.Int64(trial.cell->place.y);
      writer.Key("orientation");
      writer.String(physical::orientation_name(trial.cell->place.orientation).c_str());
      violation("limiting_pin", trial.bound);
    }
    if (trial.score && std::isfinite(trial.score->setup) && std::isfinite(trial.score->hold)) {
      writer.Key("setup_ps");
      writer.Double(trial.score->setup);
      writer.Key("hold_ps");
      writer.Double(trial.score->hold);
    }
    writer.EndObject();
  }
  writer.EndArray();
  retire_gates(fp);
  // Gate merges removed original instances. Cloning below only replaces appended branches.
  const auto first_clock_cell = fp.components.size() - appended;
  std::set<std::string> retired_buffers;
  std::map<std::string, size_t> moved_sinks;
  std::map<std::string, std::vector<std::string>> added_sinks;
  for (const auto& copy : gate_search.copies) {
    retired_buffers.insert(copy.removed_buffers.begin(), copy.removed_buffers.end());
    moved_sinks[copy.gate] += copy.sinks.size();
    added_sinks[physical::connection_label(copy.clock_driver)].push_back(physical::connection_label({copy.cell.name, copy.clk}));
  }
  writer.Key("networks");
  writer.StartArray();
  auto* library = graph.get_io()->get_library();
  const auto buffer_node = [&](const std::string& name, const std::string& master, const std::string& input, const std::string& output, const Ann_place& pose) {
    auto node = gu::create_typed_node(graph, Ntype_op::Sub);
    node.set_subnode(liberty::create_comb_io(*library, master, {&input, 1}, output));
    node.set_name(name);
    nodes.emplace(name, node);
    node.attr(attrs::place).set(pose);
    for (const auto& pin : {input, output}) {
      const auto [x, y] = placement_pin_offset(tech.lef.macros.at(master), pin, pose.orientation, fp.dbu);
      placed.pin_locations[physical::connection_label(name, pin)] = {pose.x + x, pose.y + y};
    }
    return node;
  };
  // Only the winning copies become graph nodes. Parent branch construction
  // below connects CK and the ordinary direct-leaf path connects all flops.
  for (size_t i = 0; i < partitions.size(); ++i) {
    const auto& edit = *partitions[i];
    auto& local = plans.at(original_domains + i);
    auto& parent = plans.at(edit.parent);
    auto source = nodes.at(edit.gate);
    auto node = gu::create_typed_node(graph, Ntype_op::Sub);
    if (source.get_subnode_io()->get_name() == edit.cell.macro.view()) {
      node.set_subnode(source.get_subnode_io());
    } else {
      const auto master = std::ranges::find(tech.cells.icgs, edit.cell.macro.str(), &liberty::Icg_cell::name);
      node.set_subnode(liberty::create_icg_io(*library, *master));
    }
    node.set_name(edit.cell.name.str());
    node.attr(attrs::place).set(edit.cell.place);
    nodes.emplace(edit.cell.name.str(), node);
    const auto pos = std::ranges::find(parent.sinks, physical::Connection{edit.cell.name, edit.clk});
    parent.pins.at(pos - parent.sinks.begin()) = node.create_sink_pin(edit.clk);
    for (const auto& [pin, input] : edit.inputs) {
      node.create_sink_pin(pin).connect_driver(source.get_sink_pin(pin).get_driver_pin());
    }
    local.source = node.create_driver_pin(local.source_connection->pin.str());
    gu::set_bits(local.source, 1);
    locate_pins(edit.cell);
  }
  for (const auto& d : plans) {
    if (d.merged_into) {
      continue;
    }
    writer.StartObject();
    if (const auto index = static_cast<size_t>(&d - plans.data()); index >= original_domains) {
      writer.Key("partitioned_from");
      writer.String(partitions.at(index - original_domains)->gate.c_str());
    }
    writer.Key("source_net");
    writer.String(d.net.c_str());
    writer.Key("source_instance");
    writer.String(d.source_connection->instance.c_str());
    writer.Key("source_pin");
    writer.String(d.source_connection->pin.c_str());
    driver_pins.emplace(d.source_connection->instance, d.source_connection->pin);
    if (!d.source_master.empty()) {
      writer.Key("source_master");
      writer.String(d.source_master.c_str());
    }
    if (!d.netlist_master.empty()) {
      writer.Key("netlist_master");
      writer.String(d.netlist_master.c_str());
    }
    writer.Key("sinks");
    const auto& added_at_source = added_sinks[physical::connection_label(*d.source_connection)];
    size_t added = added_at_source.size();
    for (size_t i = 0; i < d.names.size(); ++i) {
      const auto& driver = drivers.at(d.tree.branches[i].driver);
      const auto it = added_sinks.find(physical::connection_label(d.names[i], driver.output));
      if (it != added_sinks.end()) {
        added += it->second.size();
      }
    }
    const auto moved = moved_sinks[d.source_connection->instance.str()];
    writer.Uint64(d.loads.size() + d.direct.size() + added - moved);
    if (!d.source_chunk.empty()) {
      writer.Key("source_chunk");
      writer.String(d.source_chunk.c_str());
    }
    if (!d.tree.chunk_entries.empty()) {
      writer.Key("chunk_entries");
      writer.StartArray();
      for (const auto& [home, entry] : d.tree.chunk_entries) {
        const auto& name = d.names.at(entry);
        if (retired_buffers.contains(name)) {
          continue;
        }
        const auto& branch = d.tree.branches.at(entry);
        writer.StartObject();
        writer.Key("chunk");
        writer.String(home.c_str());
        writer.Key("instance");
        writer.String(name.c_str());
        writer.Key("input_pin");
        writer.String(drivers[branch.driver].input.c_str());
        writer.Key("estimated_from_source_ps");
        writer.Double(branch.input_arrival_ps);
        writer.EndObject();
      }
      writer.EndArray();
    } else if (!d.loads.empty() && !d.source_chunk.empty() && std::ranges::all_of(d.loads, [&](const auto& sink) { return sink.chunk == d.source_chunk; })) {
      source_entry(d.source_chunk, d.source_connection->instance.str(), d.source_connection->pin.str());
    }
    if (added || moved) {
      writer.Key("estimates_before_gate_cloning");
      writer.Bool(true);
    }
    writer.Key("retained_sinks");
    writer.StartArray();
    for (const auto& pin : d.direct) {
      writer.String(physical::connection_label(pin).c_str());
    }
    for (const auto& child : added_at_source) {
      writer.String(child.c_str());
    }
    writer.EndArray();
    if (const auto& arrivals = d.tree.source_pins.empty() ? d.tree.retained_arrival_ps : d.tree.arrival_ps; added == 0 && moved == 0 && !arrivals.empty()) {
      // A phase-sensitive pin or direct gate leaf has no buffer branch in the
      // report. The planner still computes its wire delay from the source pin.
      writer.Key("estimated_direct_sink_arrivals_ps");
      writer.StartObject();
      for (size_t i = 0; i < arrivals.size(); ++i) {
        const auto label = d.drives_pins() ? d.loads.at(i).name.str() : physical::connection_label(d.direct.at(i));
        writer.Key(label.c_str());
        writer.Double(arrivals[i]);
      }
      writer.EndObject();
    }
    writer.Key("wire_repeaters");
    writer.Uint64(d.tree.wire_repeaters);
    writer.Key("outward_trunk");
    writer.Bool(d.tree.outward);
    writer.Key("source_wire_um");
    writer.Double(d.tree.source_wire_um);
    writer.Key("source_load_ff");
    writer.Double(d.tree.source_load_ff);
    writer.Key("source_far_slew_ps");
    writer.Double(d.tree.source_far_slew_ps);
    if (!d.failure.empty()) {
      writer.Key("infeasible");
      writer.String(d.failure.c_str());
    }
    if (!d.tree.cut_forks.empty()) {
      writer.Key("cut_forks");
      writer.StartArray();
      for (const auto& fork : d.tree.cut_forks) {
        writer.String(fork.c_str());
      }
      writer.EndArray();
    }
    writer.Key("minimize_source_latency");
    writer.Bool(d.minimize_source_latency(schedule.balance));
    writer.Key("source_repeaters");
    writer.Uint64(d.tree.source_repeaters);
    if (d.tree.branches.empty()) {
      if (d.drives_pins()) {
        writer.Key("gate_leaf_sinks");
        writer.StartArray();
        for (size_t i = 0; i < d.pins.size(); ++i) {
          auto pin = d.pins[i];
          if (pin.get_driver_pin() != d.source) {
            gu::drop_drivers(pin);
            pin.connect_driver(d.source);
          }
          writer.String(d.loads[i].name.str().c_str());
        }
        writer.EndArray();
      }
      writer.Key("branches");
      writer.StartArray();
      writer.EndArray();
      writer.Key("root_buffer");
      writer.Null();
      writer.EndObject();
      continue;
    }
    const auto [earliest, latest] = std::ranges::minmax(d.tree.arrival_ps);
    writer.Key("estimated_insertion");
    writer.StartObject();
    writer.Key("min_ps");
    writer.Double(earliest);
    writer.Key("max_ps");
    writer.Double(latest);
    writer.Key("global_skew_ps");
    writer.Double(latest - earliest);
    writer.Key("max_within_leaf_skew_ps");
    writer.Double(d.tree.max_leaf_skew_ps);
    writer.EndObject();
    writer.Key("used_previous_leaf_regions");
    writer.Bool(d.tree.used_previous_leaf_regions);
    writer.Key("target_skew_ps");
    writer.Double(d.tree.target_skew_ps);
    writer.Key("scheduled_buffers");
    writer.Uint64(d.tree.schedule_buffers);
    writer.Key("balance_buffers");
    writer.Uint64(d.tree.balance_buffers);
    writer.Key("border_moves");
    writer.Uint64(d.tree.border_moves);
    const auto write_leaves = [&](const char* key, const pcrs::Clock_tree::Leaf_metrics& metrics) {
      writer.Key(key);
      writer.StartObject();
      writer.Key("min_stage_delay_ps");
      writer.Double(metrics.min_delay_ps);
      writer.Key("max_stage_delay_ps");
      writer.Double(metrics.max_delay_ps);
      writer.Key("stage_delay_stddev_ps");
      writer.Double(metrics.delay_stddev_ps);
      writer.Key("star_wire_um");
      writer.Double(metrics.star_wire_um);
      writer.Key("mean_member_distance_um");
      writer.Double(metrics.members ? metrics.star_wire_um / metrics.members : 0.);
      writer.Key("max_member_distance_um");
      writer.Double(metrics.max_member_distance_um);
      writer.Key("steiner_wire_um");
      writer.Double(metrics.wire_um);
      writer.Key("leaf_size_histogram");
      writer.StartObject();
      for (const auto& [size, count] : metrics.size_histogram) {
        writer.Key(std::to_string(size).c_str());
        writer.Uint64(count);
      }
      writer.EndObject();
      writer.Key("driver_histogram");
      writer.StartObject();
      for (const auto& [master, count] : metrics.driver_histogram) {
        writer.Key(master.c_str());
        writer.Uint64(count);
      }
      writer.EndObject();
      writer.EndObject();
    };
    write_leaves("initial_flop_leaves", d.tree.initial_leaves);
    write_leaves("refined_flop_leaves", d.tree.refined_leaves);
    writer.Key("branches");
    writer.StartArray();
    const auto& names = d.names;
    std::vector<Pin> inputs;
    for (const auto& branch : d.tree.branches) {
      const auto& name = d.names.at(inputs.size());
      const auto& driver = drivers.at(branch.driver);
      auto planned = clock_pose(branch, tech.lef.macros.at(driver.master), fp.dbu);
      if (const auto shift_it = projected.find(name); shift_it != projected.end()) {
        planned = shift_it->second;
      } else if (d.tree.source_root == inputs.size()) {  // place_clock_branches gave it a legal site
        const auto it = std::ranges::find_if(fp.components, [&](const auto& c) { return c.name.view() == name; });
        if (it != fp.components.end()) {
          planned = it->place;
        }
      }
      auto node = buffer_node(name, driver.master, driver.input, driver.output, planned);
      node.attr(attrs::pcrs_clock_buffer).set({});
      inputs.push_back(node.create_sink_pin(driver.input));
      auto output = node.create_driver_pin(driver.output);
      gu::set_bits(output, 1);
      for (auto child : branch.children) {
        auto sink = branch.leaf ? d.pins.at(child) : inputs.at(child);
        if (branch.leaf) {
          gu::drop_drivers(sink);
        }
        sink.connect_driver(output);
      }
      if (retired_buffers.contains(name)) {
        continue;
      }
      driver_pins.emplace(name, driver.output);
      const auto new_pins = added_sinks.find(physical::connection_label(name, driver.output));
      writer.StartObject();
      writer.Key("instance");
      writer.String(name.c_str());
      writer.Key("master");
      writer.String(driver.master.c_str());
      writer.Key("leaf");
      writer.Bool(branch.leaf);
      // Where the planner put the buffer: what the final placement moved it from.
      writer.Key("planned_x_dbu");
      writer.Int64(planned.x);
      writer.Key("planned_y_dbu");
      writer.Int64(planned.y);
      if (branch.leaf) {
        const auto& home = d.loads.at(branch.children.front()).chunk;
        if (!home.empty()) {
          writer.Key("chunk");
          writer.String(home.c_str());
        }
        writer.Key("drive_steps");
        writer.Uint(branch.drive_steps);
      }
      if (branch.leaf && new_pins == added_sinks.end()) {
        double star_um = 0;
        writer.Key("estimated_sink_arrivals_ps");
        writer.StartArray();
        for (auto child : branch.children) {
          writer.Double(d.tree.arrival_ps.at(child));
          star_um += branch.member_distance_um(d.loads.at(child));
        }
        writer.EndArray();
        writer.Key("star_wire_um");
        writer.Double(star_um);
      }
      writer.Key("load_ff");
      writer.Double(branch.load_ff);
      writer.Key("radius_um");
      writer.Double(branch.radius_um);
      writer.Key("estimated_stage_delay_ps");
      writer.Double(branch.delay_ps);
      writer.Key("estimated_far_slew_ps");
      writer.Double(branch.far_slew_ps);
      writer.Key("reference_input_slew_ps");
      writer.Double(driver.reference_slew_ps);
      writer.Key("driver_model");
      writer.String(driver.arcs.empty() ? "linear_rc" : "liberty_nldm");
      writer.Key("children");
      writer.StartArray();
      for (auto child : branch.children) {
        if (branch.leaf || !retired_buffers.contains(names.at(child))) {
          if (branch.leaf) {
            writer.String(d.loads.at(child).name.str().c_str());
          } else {
            writer.String(names.at(child).c_str());
          }
        }
      }
      if (!branch.leaf && new_pins != added_sinks.end()) {
        writer.EndArray();
        writer.Key("direct_sinks");
        writer.StartArray();
      }
      if (new_pins != added_sinks.end()) {
        for (const auto& child : new_pins->second) {
          writer.String(child.c_str());
        }
      }
      writer.EndArray();
      writer.EndObject();
    }
    writer.EndArray();
    std::vector<size_t> surviving_roots;
    for (auto root : d.tree.roots) {
      inputs.at(root).connect_driver(d.source);
      if (!retired_buffers.contains(names.at(root))) {
        surviving_roots.push_back(root);
      }
    }
    if (surviving_roots.size() == 1) {
      writer.Key("root_buffer");
      writer.String(names.at(surviving_roots.front()).c_str());
    } else {
      writer.Key("root_buffers");
      writer.StartArray();
      for (auto root : surviving_roots) {
        writer.String(names.at(root).c_str());
      }
      writer.EndArray();
    }
    if (d.tree.source_root) {
      writer.Key("source_root");
      writer.String(names.at(*d.tree.source_root).c_str());
    }
    writer.EndObject();
  }
  if (!gate_search.active.empty()) {
    std::set<Name> retired;
    for (const auto& edit : gate_search.active) {
      nodes.at(edit.drop).del_node();
      retired.emplace(edit.drop);
    }
    std::erase_if(placed.pin_locations, [&](const auto& entry) { return retired.contains(entry.first.instance()); });
  }
  for (const auto& copy : gate_search.copies) {
    auto source_gate = nodes.at(copy.gate);
    auto node = gu::create_typed_node(graph, Ntype_op::Sub);
    if (source_gate.get_subnode_io()->get_name() == copy.cell.macro.view()) {
      node.set_subnode(source_gate.get_subnode_io());
    } else {
      const auto master = std::ranges::find(tech.cells.icgs, copy.cell.macro.str(), &liberty::Icg_cell::name);
      if (master == tech.cells.icgs.end()) {
        throw std::logic_error("lost characterized PCRS gate master");
      }
      node.set_subnode(liberty::create_icg_io(*library, *master));
    }
    node.set_name(copy.cell.name.str());
    node.attr(attrs::place).set(copy.cell.place);
    nodes.emplace(copy.cell.name.str(), node);
    for (const auto& input : copy.inputs) {
      const auto source = input.first == copy.clk && copy.upstream_tap
                              ? nodes.at(copy.upstream_tap->instance.str()).get_sink_pin(copy.upstream_tap->pin.str()).get_driver_pin()
                              : source_gate.get_sink_pin(input.first).get_driver_pin();
      node.create_sink_pin(input.first).connect_driver(source);
    }
    auto driver = node.create_driver_pin(copy.output);
    gu::set_bits(driver, 1);
    for (const auto& conn : copy.sinks) {
      auto pin = nodes.at(conn.instance.str()).get_sink_pin(conn.pin);
      gu::drop_drivers(pin);
      pin.connect_driver(driver);
    }
    for (const auto& name : copy.removed_buffers) {
      nodes.at(name).del_node();
      nodes.erase(name);
      buffers.erase(name);
    }
    apply_clock_clone(fp, copy);
    locate_pins(copy.cell);
    writer.StartObject();
    writer.Key("source_net");
    writer.String(copy.leaf_net.c_str());
    writer.Key("source_instance");
    writer.String(copy.cell.name.c_str());
    writer.Key("source_pin");
    writer.String(copy.output.c_str());
    driver_pins.emplace(copy.cell.name, copy.output);
    writer.Key("source_master");
    writer.String(copy.cell.macro.c_str());
    writer.Key("cloned_from");
    writer.String(copy.gate.c_str());
    if (!copy.chunk.empty()) {
      source_entry(copy.chunk, copy.cell.name.str(), copy.output);
    }
    writer.Key("sinks");
    writer.Uint64(copy.sinks.size());
    writer.Key("gate_leaf_sinks");
    writer.StartArray();
    for (const auto& sink : copy.sinks) {
      writer.String(physical::connection_label(sink).c_str());
    }
    writer.EndArray();
    writer.Key("retained_sinks");
    writer.StartArray();
    writer.EndArray();
    writer.Key("branches");
    writer.StartArray();
    writer.EndArray();
    writer.Key("wire_repeaters");
    writer.Uint(0);
    writer.Key("root_buffer");
    writer.Null();
    writer.EndObject();
  }
  if (useful_skew) {
    // A batched edit (synth.clock.tree.hold_batch) whose sinks do not share one driver in the graph is left out, with
    // the rest of its chain, instead of stopping the flow; the floorplan stays in step with the graph.
    std::set<std::string> skipped_nets;
    for (const auto& planned : useful_skew->delays) {
      std::vector<Pin> sinks;
      Pin source;
      bool mismatch = options.clock_hold_batch && skipped_nets.contains(planned.source_net);
      for (const auto& conn : planned.sinks) {
        if (mismatch) {
          break;
        }
        if (options.clock_hold_batch && conn.instance != "PIN" && !nodes.contains(conn.instance.str())) {
          mismatch = true;  // a sink behind a chain cell that was itself left out
          break;
        }
        const auto sink = conn.instance == "PIN" ? graph.get_output_pin(conn.pin) : nodes.at(conn.instance.str()).get_sink_pin(conn.pin);
        if (sink.is_invalid() || sink.get_driver_pins().size() != 1 || (!source.is_invalid() && source != sink.get_driver_pin())) {
          if (options.clock_hold_batch) {
            mismatch = true;
            break;
          }
          throw std::runtime_error("hold repair needs the same single driver on " + planned.source_net);
        }
        source = sink.get_driver_pin();
        sinks.push_back(sink);
      }
      if (mismatch) {
        skipped_nets.insert(planned.new_net);
        continue;
      }
      auto edit = planned;
      if (edit.net_index >= fp.nets.size() || fp.nets[edit.net_index].name != edit.source_net) {
        const auto it = std::ranges::find(fp.nets, Name(edit.source_net), &physical::Net::name);
        if (it == fp.nets.end()) {
          throw std::runtime_error("hold repair source net vanished: " + edit.source_net);
        }
        edit.net_index = static_cast<size_t>(it - fp.nets.begin());
      }
      if (source.is_invalid() || nodes.contains(edit.cell.name.str())) {
        throw std::runtime_error("invalid hold buffer " + edit.cell.name);
      }
      auto node = buffer_node(edit.cell.name.str(), edit.cell.macro.str(), edit.input, edit.output, edit.cell.place);
      auto input = node.create_sink_pin(edit.input);
      auto output = node.create_driver_pin(edit.output);
      gu::set_bits(output, 1);
      input.connect_driver(source);
      for (auto sink : sinks) {
        gu::drop_drivers(sink);
        sink.connect_driver(output);
      }
      insert_hold_delay(fp, edit);
    }
  }
  writer.EndArray();
  writer.EndObject();
  file << '\n';
  file.close();
  if (options.clock_after_gr && !fp.rows.empty()) {
    // The clock stage sites single-row cells, but treats tall cells as anchors.
    // The new branches have only continuous seeds until we give them legal sites.
    const auto packed = anchor_late_multirow_cells(tech.lef, placed, options, first_clock_cell, /*clock=*/true);
    release_multirow_anchors(fp, packed);
    for (const auto& anchor : packed.anchors) {
      const auto& cell = fp.components.at(anchor.component);
      auto& node = nodes.at(cell.name.str());
      change_custom_declaration(node, cell.macro.str());
      node.attr(attrs::place).set(cell.place);
      locate_pins(cell);
    }
  }
  placed.prects.published_clock_drivers.clear();
  for (const auto& [instance, port] : driver_pins) {
    placed.prects.published_clock_drivers.emplace(instance, port);
    const auto pin = instance == "PIN" ? graph.get_input_pin(port) : nodes.at(instance.str()).get_driver_pin(port);
    pin.attr(attrs::pcrs_clock_driver).set(1);
    gu::add_signal_roles(pin, attrs::signal_clock);
  }
  if (forecast) {
    std::map<std::string, Wire_rc> branch_rc;
    for (const auto& d : plans) {
      if (d.merged_into) {
        continue;
      }
      for (size_t i = 0; i < d.tree.branches.size(); ++i) {
        const auto& branch = d.tree.branches[i];
        branch_rc.emplace(d.names.at(i) + ":" + drivers[branch.driver].output, branch.leaf ? leaf_rc : trunk_rc);
      }
    }
    for (const auto& edit : partitions) {
      forecast->copies.emplace(edit->cell.name.str(), edit->gate);
    }
    auto estimated = estimate ? estimate(fp, branch_rc) : Clock_rc_estimate{estimate_floorplan_rc(fp, tech.lef, wires, branch_rc)};
    if (options.clock_rcx && (!estimate || estimated.fallbacks)) {
      throw std::invalid_argument("incomplete placement RCX for PCRS clock forecast");
    }
    forecast->parasitics = std::make_shared<physical::Parasitics>(std::move(estimated.rc));
  }
  std::filesystem::rename(pending.path, path);
  return {std::move(buffers), std::move(driver_pins)};
}

void record_final_clock_leaf_geometry(const Result& placed, const std::string& output_dir) {
  const auto path = std::filesystem::path(output_dir) / "pcrs_clock.json";
  const auto input = file_utils::read_file(path.string());
  rapidjson::Document report;
  if (!input || report.Parse(input->c_str()).HasParseError() || !report.IsObject() || !report.HasMember("networks")) {
    throw std::runtime_error("cannot read the clock handoff at " + path.string());
  }
  auto& allocator = report.GetAllocator();
  const auto measure = [&](rapidjson::Value& owner, const rapidjson::Value& members) {
    if (members.Empty()) {
      return;
    }
    using Pin_position = std::pair<double, double>;
    std::vector<Pin_position> pins;
    pins.reserve(members.Size());
    for (const auto& member : members.GetArray()) {
      pins.push_back(placed.pin_locations.at(member.GetString()));
    }
    const auto [left, right] = std::ranges::minmax_element(pins, {}, &Pin_position::first);
    const auto [bottom, top] = std::ranges::minmax_element(pins, {}, &Pin_position::second);
    const auto x = std::midpoint(left->first, right->first);
    const auto y = std::midpoint(bottom->second, top->second);
    double star = 0, radius = 0;
    for (auto [u, v] : pins) {
      const auto distance = std::abs(u - x) + std::abs(v - y);
      star += distance;
      radius = std::max(radius, distance);
    }
    rapidjson::Value geometry(rapidjson::kObjectType);
    geometry.AddMember("center_x_um", x / placed.floorplan.dbu, allocator);
    geometry.AddMember("center_y_um", y / placed.floorplan.dbu, allocator);
    geometry.AddMember("star_wire_um", star / placed.floorplan.dbu, allocator);
    geometry.AddMember("max_member_distance_um", radius / placed.floorplan.dbu, allocator);
    if (owner.HasMember("final_placement")) {
      owner["final_placement"] = geometry;
    } else {
      owner.AddMember("final_placement", geometry, allocator);
    }
  };
  // How far legalization and the later rounds moved each buffer of the tree from where it was planned (Manhattan, um).
  std::map<std::string_view, const physical::Component*> components;
  for (const auto& c : placed.floorplan.components) {
    components.emplace(c.name.view(), &c);
  }
  size_t moved = 0;
  double total = 0, worst = 0;
  const auto displacement = [&](rapidjson::Value& branch) {
    if (!branch.HasMember("planned_x_dbu") || !branch.HasMember("instance")) {
      return;
    }
    const auto found = components.find(std::string_view(branch["instance"].GetString(), branch["instance"].GetStringLength()));
    if (found == components.end()) {
      return;
    }
    const double d = (std::abs(double(found->second->place.x) - branch["planned_x_dbu"].GetInt64())
                      + std::abs(double(found->second->place.y) - branch["planned_y_dbu"].GetInt64()))
                     / placed.floorplan.dbu;
    branch.RemoveMember("moved_um");
    branch.AddMember("moved_um", d, allocator);
    moved += d > 0;
    total += d;
    worst = std::max(worst, d);
  };
  for (auto& network : report["networks"].GetArray()) {
    for (auto& branch : network["branches"].GetArray()) {
      displacement(branch);
      if (branch["leaf"].GetBool()) {
        measure(branch, branch["children"]);
      }
    }
    if (network.HasMember("gate_leaf_sinks")) {
      measure(network, network["gate_leaf_sinks"]);
    }
  }
  {
    rapidjson::Value summary(rapidjson::kObjectType);
    summary.AddMember("buffers_moved", static_cast<uint64_t>(moved), allocator);
    summary.AddMember("total_um", total, allocator);
    summary.AddMember("max_um", worst, allocator);
    report.RemoveMember("buffer_displacement");
    report.AddMember("buffer_displacement", summary, allocator);
  }
  Pending_clock_report pending(path);
  std::ofstream file(pending.path);
  file.exceptions(std::ios::badbit | std::ios::failbit);
  rapidjson::OStreamWrapper stream(file);
  rapidjson::Writer writer(stream);
  report.Accept(writer);
  file << '\n';
  file.close();
  std::filesystem::rename(pending.path, path);
}

Clock_handoff build_clock_handoff(Result& placed, const Options& options, const std::vector<std::string>& macro_libraries, std::string_view sdc_text,
                                  std::unique_ptr<timing::fast::Physical_ranker> timer, const std::string& previous_clock_report, Clock_forecast* forecast) {
  bool rebuild = !placed.prects.published_clock_drivers.empty();
  for (auto node : placed.graph->body().nodes()) {
    if (node.attr(attrs::pcrs_clock_buffer).has()) {
      rebuild = true;
      break;
    }
  }
  if (!rebuild) {
    return build_clock_handoff_impl(placed, options, macro_libraries, sdc_text, std::move(timer), read_clock_history(previous_clock_report), forecast);
  }
  // Keep the accepted graph, placement and extracted model together until the
  // replacement has passed the same planning and timing checks as an initial tree.
  Result work = placed;
  work.fp_library = std::make_shared<hhds::GraphLibrary>();
  work.graph = copy_with_callees(*work.fp_library, *placed.graph);
  if (!work.graph) {
    throw std::runtime_error("could not clone native clock tree for rebuilding");
  }
  gu::visit_published_clock_drivers(*work.graph, [](const Pin& p) { p.attr(attrs::pcrs_clock_driver).del(); });
  work.prects.published_clock_drivers.clear();
  const auto previous = strip_clock_buffers(work, options.technology().lef, native_clock_buffers(work));
  auto result = build_clock_handoff_impl(work, options, macro_libraries, sdc_text, std::move(timer), previous, forecast);
  placed = std::move(work);
  return result;
}
}  // namespace livehd::placement
