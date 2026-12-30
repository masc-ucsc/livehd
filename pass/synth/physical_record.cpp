// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "physical_record.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <format>
#include <optional>
#include <stdexcept>
#include <utility>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "file_utils.hpp"
#include "hhds/graph.hpp"
#include "mask_tracer.hpp"
#include "node_util.hpp"
#include "pass/timing/wire.hpp"
#include "physical_rc.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "timing_feedback.hpp"
#include "window.hpp"

namespace livehd::synth {
namespace {

void require(bool valid) {
  if (!valid) {
    throw std::runtime_error("invalid physical record");
  }
}

float number(const rapidjson::Value& value) {
  require(value.IsNumber() && std::isfinite(value.GetDouble()));
  return static_cast<float>(value.GetDouble());
}

// The index i of an instance g<i>_<cell> of a mapped body, by its leaf name.
std::optional<uint32_t> cell_index(std::string_view leaf) {
  if (leaf.size() < 3 || leaf.front() != 'g') {
    return std::nullopt;
  }
  uint32_t index = 0;
  const auto end = std::from_chars(leaf.data() + 1, leaf.data() + leaf.size(), index);
  if (end.ec != std::errc{} || end.ptr == leaf.data() + 1 || end.ptr == leaf.data() + leaf.size() || *end.ptr != '_') {
    return std::nullopt;
  }
  return index;
}

}  // namespace

Physical_record::Harvest Physical_record::measure(const Physical_sample& sample) {
  Harvest harvest;
  if (sample.parasitics == nullptr || sample.timing_pins == nullptr || !sample.region_of || sample.dbu_per_um <= 0) {
    return harvest;
  }
  const auto& rc = *sample.parasitics;
  const auto& fb = *sample.timing_pins;
  if (timing != sample.timing) {  // slacks of another model do not mix with these
    for (auto& [module, region] : regions) {
      region.stage.clear();
      region.occurrences = 0;
      region.roots.clear();
      region.ports.clear();
      region.state.clear();
      region.wire_ff = 0;
    }
    timing = sample.timing;
  }
  const double ps = fb.time_unit_ps;
  const auto um = [&](int64_t dbu) { return static_cast<float>(static_cast<double>(dbu) / sample.dbu_per_um); };
  const auto per = [&](const timing::Feedback::Pin& pin) { return (pin.period > 0 ? pin.period : fb.clock_period) * ps; };

  // One row per timing relation: its period and the least slack of the pins on it.
  std::map<float, float> relation;
  const auto relate = [&](const timing::Feedback::Pin& pin) {
    if (pin.clock || !pin.slack || !std::isfinite(*pin.slack)) {
      return;
    }
    const auto period = static_cast<float>(per(pin));
    const auto slack = static_cast<float>(*pin.slack * ps);
    const auto [it, novel] = relation.try_emplace(period, slack);
    if (!novel) {
      it->second = std::min(it->second, slack);
    }
  };
  fb.for_each_pin([&](const auto&, const auto& pin) { relate(pin); });
  relations.clear();
  for (const auto& [period, slack] : relation) {
    relations.push_back({period, slack});
  }

  // RC names are already interned. Use their identity for lookup only,
  // keeping the ordered occurrence map below for deterministic slack ties.
  using Name_hash = Name::Identity_hash;
  struct Cell_index {
    uint32_t index;
    bool mapped;
  };
  absl::flat_hash_map<Name, Cell_index, Name_hash> cell_at;
  cell_at.reserve(rc.cells.size());
  // Flattening can shorten just the unambiguous names in an occurrence.
  using Occurrence_key = std::pair<std::string_view, std::string_view>;
  absl::flat_hash_map<Occurrence_key, absl::flat_hash_map<std::string_view, Name>> physical_cells;
  for (uint32_t i = 0; i < rc.cells.size(); ++i) {
    const auto name = rc.cells[i].name;
    const auto owner = sample.region_of(name.view());
    cell_at.emplace(name, Cell_index{i, !owner.module.empty()});
    if (owner.occurrence) {
      physical_cells[{owner.module, *owner.occurrence}].emplace(owner.cell, name);
    }
  }
  const auto is_added = [&](Name name) {
    const auto at = cell_at.find(name);
    return at == cell_at.end() ? sample.region_of(name.view()).module.empty() : !at->second.mapped;
  };
  // A cell with a clock pin is a register of the body, never a root of the cover: an unnamed one is g<k>_<cell> too.
  absl::flat_hash_set<Name, Name_hash> clocked;
  for (const auto& net : rc.nets) {
    for (const auto& node : net.nodes) {
      if (node.pin.empty() || node.pin.bare() || node.pin == net.driver) {
        continue;
      }
      if (const auto* pin = fb.find_label(node.pin); pin != nullptr && pin->clock) {
        clocked.insert(node.pin.instance());
      }
    }
  }

  // A cell the flow added between a recorded cell and its sinks (a repair buffer) is no cell of any region: it has one
  // input pin and drives one net. Its net is part of the net the recorded cell drove before the split, so the length
  // of the whole tree is recorded on that cell, beside the wire its output pin sees now.
  struct Added {
    uint32_t inputs = 0, driven = 0, net = 0;
  };
  absl::flat_hash_map<Name, Added, Name_hash> added;
  for (uint32_t n = 0; n < rc.nets.size(); ++n) {
    const auto& net = rc.nets[n];
    if (!net.driver.empty() && !net.driver.bare() && is_added(net.driver.instance())) {
      auto& cell = added[net.driver.instance()];
      ++cell.driven;
      cell.net = n;
    }
    for (const auto& node : net.nodes) {
      if (!node.pin.empty() && !node.pin.bare() && node.pin != net.driver && is_added(node.pin.instance())) {
        ++added[node.pin.instance()].inputs;
      }
    }
  }
  // The wire length of a net with the trees of added cells behind it.
  const auto tree = [&](const physical::Rc_net& first) {
    float total = 0;
    std::vector<const physical::Rc_net*> pending{&first};
    for (size_t visited = 0; visited < pending.size() && visited < 4096; ++visited) {
      const auto& net = *pending[visited];
      total += static_cast<float>(net.wire_length_um);
      for (const auto& node : net.nodes) {
        if (node.pin.empty() || node.pin.bare() || node.pin == net.driver) {
          continue;
        }
        if (const auto cell = added.find(node.pin.instance()); cell != added.end() && cell->second.inputs == 1 && cell->second.driven == 1) {
          pending.push_back(&rc.nets[cell->second.net]);
        }
      }
    }
    return total;
  };

  absl::flat_hash_map<Name, uint32_t, Name_hash> driven_net;  // by driver instance: one net it drives

  struct Occurrence {
    std::vector<Root> roots;
    std::map<std::string, std::array<float, 3>, std::less<>> state;
    float slack = std::numeric_limits<float>::infinity();
  };
  timing::fast::Elmore wire_solver;
  std::vector<float> caps;
  std::vector<timing::fast::Wire_edge> edges;
  const auto worst_wire = [&](const physical::Rc_net& net) {
    uint32_t driver = UINT32_MAX;
    caps.clear();
    edges.clear();
    for (const auto& node : net.nodes) {
      double cap = node.capacitance_ff;
      if (node.pin == net.driver) {
        driver = static_cast<uint32_t>(caps.size());
      } else if (!node.pin.empty()) {
        if (const auto* pin = fb.find_label(node.pin)) {
          cap += pin->capacitance_ff.value_or(0.);
        }
      }
      caps.push_back(static_cast<float>(cap));
    }
    for (const auto& e : net.edges) {
      edges.push_back({e.from, e.to, static_cast<float>(e.resistance_ohm)});
    }
    float worst = 0;
    if (wire_solver.solve(caps, edges, driver)) {
      for (size_t i = 0; i < net.nodes.size(); ++i) {
        if (!net.nodes[i].pin.empty()) {
          worst = std::max(worst, wire_solver.delay_ps(i));
        }
      }
    }
    return worst;
  };
  // By region module, then by the path of the instance of the region.
  std::map<std::string_view, std::map<std::string_view, Occurrence>> seen;
  absl::flat_hash_map<Pin_label, uint32_t> generated_drivers;
  for (const auto& net : rc.nets) {
    if (net.driver.empty() || net.driver.bare()) {
      continue;
    }
    const auto instance = net.driver.instance();
    driven_net.try_emplace(instance, static_cast<uint32_t>(&net - rc.nets.data()));
    const auto owner = sample.region_of(instance.view());
    const auto region = owner.module.empty() ? regions.end() : regions.find(owner.module);
    if (region == regions.end() || (!owner.occurrence && !instance.ends_with(owner.cell))) {
      continue;
    }
    const auto path = owner.occurrence ? *owner.occurrence : instance.view().substr(0, instance.size() - owner.cell.size());  // of the instance of the region
    // A direct cell can drive two ports with different required times.
    // Keep the pin identity even though these cells have no cut literals.
    if (region->second.structure.starts_with("ware/")) {
      generated_drivers.emplace(net.driver, static_cast<uint32_t>(&net - rc.nets.data()));
      auto& occurrence = seen[region->first][path];
      if (const auto* pin = fb.find_label(net.driver); pin && pin->slack && !pin->clock) {
        occurrence.slack = std::min(occurrence.slack, static_cast<float>(*pin->slack * ps));
      }
    }
    float wire = 0;
    for (const auto& node : net.nodes) {
      wire += static_cast<float>(node.capacitance_ff);
    }
    const auto length = static_cast<float>(net.wire_length_um);
    if (owner.state || clocked.contains(instance)) {  // a register: found again by its name, not by a literal
      auto& at = seen[region->first][path].state[std::string(owner.cell)];
      if (wire >= at[0]) {  // of two outputs, the one with more wire
        at = {wire, length, tree(net)};
      }
      continue;
    }
    const auto index = cell_index(owner.cell);
    const auto at = cell_at.find(instance);
    if (!index || *index >= region->second.cover.size() || region->second.cover[*index] == kNoRoot || at == cell_at.end()) {
      continue;
    }
    Root root;
    root.literal = region->second.cover[*index];
    root.x_um = um(rc.cells[at->second.index].x);
    root.y_um = um(rc.cells[at->second.index].y);
    root.net_um = length;
    root.wire_ff = wire;
    root.wire_delay_ps = worst_wire(net);
    root.tree_um = tree(net);
    if (const auto* pin = fb.find_label(net.driver)) {
      root.load_ff = static_cast<float>(pin->load_ff.value_or(0));
      root.slew_ps = static_cast<float>(pin->slew.value_or(0) * ps);
      root.period_ps = static_cast<float>(per(*pin));
      if (pin->slack && std::isfinite(*pin->slack)) {
        root.slack_ps = static_cast<float>(*pin->slack * ps);
      }
    }
    auto& occurrence = seen[region->first][path];
    occurrence.slack = std::min(occurrence.slack, root.slack_ps);
    occurrence.roots.push_back(root);
  }

  // The boundary time of a port bit at a pin of the kept instance.
  const auto timed = [&](Port& port, const timing::Feedback::Pin* pin, bool output) {
    if (pin == nullptr || pin->clock || !pin->slack || !std::isfinite(*pin->slack)) {
      return;
    }
    const auto& time = output ? pin->required : pin->arrival;
    if (!time || !std::isfinite(*time)) {
      return;
    }
    port.time_ps = static_cast<float>(*time * ps);
    port.slack_ps = static_cast<float>(*pin->slack * ps);
    port.period_ps = static_cast<float>(per(*pin));
  };
  // The kept instance of every region, and the pins its input ports are looked up by.
  struct Wanted {
    Region* region;
    std::string_view port;
  };
  absl::flat_hash_map<Pin_label, std::vector<Wanted>> wanted;  // by the label of a cell pin an input port enters by
  for (auto& [module, occurrences] : seen) {
    auto& region = regions.find(module)->second;
    const auto kept = std::min_element(occurrences.begin(), occurrences.end(), [](const auto& a, const auto& b) {
      return a.second.slack < b.second.slack;  // the map order breaks a tie
    });
    region.stage = sample.stage;
    region.occurrences = static_cast<uint32_t>(occurrences.size());
    region.roots = std::move(kept->second.roots);
    region.state = std::move(kept->second.state);
    harvest.state += static_cast<uint32_t>(region.state.size());
    region.ports.clear();
    std::sort(region.roots.begin(), region.roots.end(), [](const Root& a, const Root& b) { return a.literal < b.literal; });
    // Two cells on one literal (a cell the flow added under a mapped name): the first one stands.
    region.roots.erase(std::unique(region.roots.begin(), region.roots.end(), [](const Root& a, const Root& b) { return a.literal == b.literal; }),
                       region.roots.end());
    double wire = 0;
    for (const auto& root : region.roots) {
      wire += root.wire_ff;
    }
    region.wire_ff = region.roots.empty() ? 0 : static_cast<float>(wire / static_cast<double>(region.roots.size()));
    ++harvest.regions;
    harvest.occurrences += region.occurrences;
    harvest.roots += static_cast<uint32_t>(region.roots.size());
    if (const auto ports = sample.ports.find(module); ports != sample.ports.end()) {
      const auto names = physical_cells.find({module, kept->first});
      for (const auto& port : ports->second) {
        Name cell;
        if (names != physical_cells.end()) {
          const auto at = names->second.find(port.cell);
          if (at == names->second.end()) {
            continue;
          }
          cell = at->second;
        } else {
          cell = std::string(kept->first) + port.cell;
        }
        if (!port.output) {
          wanted[Pin_label(cell, port.pin)].push_back({&region, port.name});
        } else if (const auto at = cell_at.find(cell); at != cell_at.end()) {
          auto& bit = region.ports[port.name];
          bit = {um(rc.cells[at->second.index].x), um(rc.cells[at->second.index].y)};
          if (const auto exact = generated_drivers.find(Pin_label(cell, port.pin)); exact != generated_drivers.end()) {
            timed(bit, fb.find_label(rc.nets[exact->second].driver), true);
          } else if (const auto net = driven_net.find(cell); net != driven_net.end()) {
            timed(bit, fb.find_label(rc.nets[net->second].driver), true);
          }
        }
      }
    }
  }
  // An input port is where its driver is: the cell, or the terminal, that drives the net into the region.
  if (!wanted.empty()) {
    absl::flat_hash_map<Name, uint32_t, Name_hash> terminal_at;
    for (uint32_t i = 0; i < rc.terminals.size(); ++i) {
      terminal_at.emplace(rc.terminals[i].name, i);
    }
    for (const auto& net : rc.nets) {
      std::optional<std::array<float, 2>> from;
      if (net.driver.bare()) {
        if (const auto at = terminal_at.find(net.driver.pin()); at != terminal_at.end()) {
          from = {um(rc.terminals[at->second].x), um(rc.terminals[at->second].y)};
        }
      } else if (const auto at = cell_at.find(net.driver.instance()); at != cell_at.end()) {
        from = {um(rc.cells[at->second.index].x), um(rc.cells[at->second.index].y)};
      }
      if (!from) {
        continue;
      }
      for (const auto& node : net.nodes) {
        if (node.pin.empty() || node.pin.bare()) {
          continue;
        }
        if (const auto ports = wanted.find(node.pin); ports != wanted.end()) {
          for (const auto& port : ports->second) {
            const auto [bit, novel] = port.region->ports.try_emplace(std::string(port.port), Port{(*from)[0], (*from)[1]});
            if (novel) {
              timed(bit->second, fb.find_label(node.pin), false);
            }
          }
        }
      }
    }
  }
  for (const auto& [module, occurrences] : seen) {
    harvest.ports += static_cast<uint32_t>(regions.find(module)->second.ports.size());
  }
  return harvest;
}

bool Physical_record::mapped(const std::string& module, std::string structure, std::vector<uint32_t> cover) {
  auto& region = regions[module];
  if (region.structure == structure && region.cover == cover) {
    return false;
  }
  if (region.structure != structure) {
    region.roots.clear();  // named by the literals of the other structure
  }
  region.structure = std::move(structure);
  region.cover = std::move(cover);
  return true;
}

float Physical_record::score(float slack_ps, float period_ps, double window_percent) const {
  // The relation of the root, and the worst normalized violation of the design (Engine::criticality_pass).
  const Relation* relation = nullptr;
  float worst = 0;
  for (const auto& row : relations) {
    if (row.period_ps <= 0) {
      continue;
    }
    worst = std::min(worst, row.worst_slack_ps / row.period_ps);
    if (relation == nullptr || std::abs(row.period_ps - period_ps) < std::abs(relation->period_ps - period_ps)) {
      relation = &row;
    }
  }
  if (relation == nullptr || !std::isfinite(slack_ps) || !(window_percent >= 0 && window_percent <= 100)) {
    return -1;
  }
  const auto limit = timing::window_limit(relation->period_ps, relation->worst_slack_ps, window_percent);
  return timing::window_score(slack_ps, relation->period_ps, limit, worst);
}

const Physical_record::Root* Physical_record::find(std::string_view module, std::string_view structure, uint32_t literal) const {
  const auto found = regions.find(std::string(module));
  if (found == regions.end() || found->second.structure != structure) {
    return nullptr;
  }
  const auto& roots = found->second.roots;
  const auto at = std::lower_bound(roots.begin(), roots.end(), literal, [](const Root& root, uint32_t l) { return root.literal < l; });
  return at != roots.end() && at->literal == literal ? &*at : nullptr;
}

std::string Physical_record::text() const {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  w.SetMaxDecimalPlaces(3);
  w.StartObject();
  w.Key("schema");
  w.Int(1);
  w.Key("timing");
  w.String(timing.c_str());
  w.Key("relations");
  w.StartArray();
  for (const auto& relation : relations) {
    w.StartArray();
    w.Double(relation.period_ps);
    w.Double(relation.worst_slack_ps);
    w.EndArray();
  }
  w.EndArray();
  w.Key("regions");
  w.StartObject();
  for (const auto& [module, region] : regions) {
    w.Key(module.c_str());
    w.StartObject();
    w.Key("structure");
    w.String(region.structure.c_str());
    w.Key("cover");
    w.StartArray();
    for (const auto literal : region.cover) {
      literal == kNoRoot ? w.Int(-1) : w.Uint(literal);
    }
    w.EndArray();
    w.Key("stage");
    w.String(region.stage.c_str());
    w.Key("occurrences");
    w.Uint(region.occurrences);
    w.Key("wire");
    w.Double(region.wire_ff);
    // literal, x, y, load, slew, period, net length, wire capacitance, tree length, slack (absent without a timed path)
    w.Key("roots");
    w.StartArray();
    for (const auto& root : region.roots) {
      w.StartArray();
      w.Uint(root.literal);
      for (const auto value : {root.x_um, root.y_um, root.load_ff, root.slew_ps, root.period_ps, root.net_um, root.wire_ff, root.tree_um}) {
        w.Double(value);
      }
      if (std::isfinite(root.slack_ps)) {
        w.Double(root.slack_ps);
      }
      w.EndArray();
    }
    w.EndArray();
    w.Key("wire_delays");
    w.StartArray();
    for (const auto& root : region.roots) {
      w.Double(root.wire_delay_ps);
    }
    w.EndArray();
    w.Key("ports");
    w.StartObject();
    // port bit -> x, y, and with a timed path: period, boundary time, slack
    for (const auto& [port, at] : region.ports) {
      w.Key(port.c_str());
      w.StartArray();
      w.Double(at.x_um);
      w.Double(at.y_um);
      if (std::isfinite(at.slack_ps)) {
        w.Double(at.period_ps);
        w.Double(at.time_ps);
        w.Double(at.slack_ps);
      }
      w.EndArray();
    }
    w.EndObject();
    // register -> wire capacitance, net length, tree length
    w.Key("state");
    w.StartObject();
    for (const auto& [name, at] : region.state) {
      w.Key(name.c_str());
      w.StartArray();
      w.Double(at[0]);
      w.Double(at[1]);
      w.Double(at[2]);
      w.EndArray();
    }
    w.EndObject();
    w.EndObject();
  }
  w.EndObject();
  w.EndObject();
  return std::string(buffer.GetString(), buffer.GetSize());
}

Physical_record Physical_record::parse(std::string_view text) {
  rapidjson::Document d;
  d.Parse(text.data(), text.size());
  require(!d.HasParseError() && d.IsObject() && d.HasMember("schema") && d["schema"].IsInt() && d["schema"].GetInt() == 1);
  require(d.HasMember("timing") && d["timing"].IsString() && d.HasMember("relations") && d["relations"].IsArray() && d.HasMember("regions")
          && d["regions"].IsObject());
  Physical_record record;
  record.timing = d["timing"].GetString();
  for (const auto& row : d["relations"].GetArray()) {
    require(row.IsArray() && row.Size() == 2);
    record.relations.push_back({number(row[0]), number(row[1])});
  }
  for (const auto& member : d["regions"].GetObject()) {
    const auto& v = member.value;
    require(v.IsObject() && v.HasMember("structure") && v["structure"].IsString() && v.HasMember("cover") && v["cover"].IsArray() && v.HasMember("stage")
            && v["stage"].IsString() && v.HasMember("occurrences") && v["occurrences"].IsUint() && v.HasMember("roots") && v["roots"].IsArray()
            && v.HasMember("ports") && v["ports"].IsObject());
    auto& region = record.regions[member.name.GetString()];
    region.structure = v["structure"].GetString();
    region.stage = v["stage"].GetString();
    region.occurrences = v["occurrences"].GetUint();
    require(v.HasMember("wire") && v["wire"].IsNumber());
    region.wire_ff = number(v["wire"]);
    for (const auto& literal : v["cover"].GetArray()) {
      require(literal.IsUint() || (literal.IsInt() && literal.GetInt() == -1));
      region.cover.push_back(literal.IsUint() ? literal.GetUint() : kNoRoot);
    }
    for (const auto& row : v["roots"].GetArray()) {
      require(row.IsArray() && (row.Size() == 9 || row.Size() == 10) && row[0].IsUint());
      Root root;
      root.literal = row[0].GetUint();
      root.x_um = number(row[1]);
      root.y_um = number(row[2]);
      root.load_ff = number(row[3]);
      root.slew_ps = number(row[4]);
      root.period_ps = number(row[5]);
      root.net_um = number(row[6]);
      root.wire_ff = number(row[7]);
      root.tree_um = number(row[8]);
      if (row.Size() == 10) {
        root.slack_ps = number(row[9]);
      }
      require(region.roots.empty() || region.roots.back().literal < root.literal);
      region.roots.push_back(root);
    }
    if (v.HasMember("wire_delays")) {
      const auto& delays = v["wire_delays"];
      require(delays.IsArray() && delays.Size() == region.roots.size());
      for (unsigned i = 0; i < delays.Size(); ++i) {
        region.roots[i].wire_delay_ps = number(delays[i]);
        require(region.roots[i].wire_delay_ps >= 0);
      }
    }
    for (const auto& port : v["ports"].GetObject()) {
      require(port.value.IsArray() && (port.value.Size() == 2 || port.value.Size() == 5));
      auto& at = region.ports[port.name.GetString()];
      at = {number(port.value[0]), number(port.value[1])};
      if (port.value.Size() == 5) {
        at.period_ps = number(port.value[2]);
        at.time_ps = number(port.value[3]);
        at.slack_ps = number(port.value[4]);
      }
    }
    require(v.HasMember("state") && v["state"].IsObject());
    for (const auto& reg : v["state"].GetObject()) {
      require(reg.value.IsArray() && reg.value.Size() == 3);
      region.state[reg.name.GetString()] = {number(reg.value[0]), number(reg.value[1]), number(reg.value[2])};
    }
  }
  return record;
}

Physical_record Physical_record::load(const std::string& directory) {
  const auto text = file_utils::read_file(path(directory));
  return text ? parse(*text) : Physical_record{};
}

void Physical_record::save(const std::string& directory) const {
  std::filesystem::create_directories(directory);
  if (const auto error = file_utils::write_file_atomic(path(directory), text() + "\n"); error) {
    throw std::runtime_error("cannot save the physical record: " + error.message());
  }
}

namespace {
namespace gu = livehd::graph_util;

constexpr std::string_view kSplitter = "__livehd_abc_input_bits_";  // region_writer.cpp: a wide input bus as bits

// A cell of the mapped body: an instance with a name that is not the bus splitter.
bool is_cell(const hhds::Node_class& node) {
  const auto io = node.get_subnode_io();
  return io && !node.get_name().empty() && !io->get_name().starts_with(kSplitter);
}

// The input port bit a driver pin of a mapped body is: a one-bit port itself, a one-bit Get_mask of a bus or an
// output of its splitter.
std::optional<std::string> input_bit(const hhds::Pin_class& driver) {
  const auto node = driver.get_master_node();
  if (node.is_input_node()) {
    return std::string(driver.get_pin_name());
  }
  const auto of = [](const hhds::Pin_class& bus, int64_t bit) -> std::optional<std::string> {
    if (bus.is_invalid() || !bus.get_master_node().is_input_node() || bit < 0) {
      return std::nullopt;
    }
    return std::format("{}[{}]", bus.get_pin_name(), bit);
  };
  if (gu::type_op_of(node) == Ntype_op::Get_mask) {
    const auto lo = gu::get_driver_of_sink_name(node, "lo");
    if (lo.is_invalid() || !lo.is_const() || !gu::const_of(lo).is_just_i64()) {
      return std::nullopt;
    }
    return of(gu::get_driver_of_sink_name(node, "a"), gu::const_of(lo).to_just_i64());
  }
  if (const auto io = node.get_subnode_io(); io && io->get_name().starts_with(kSplitter)) {
    const auto bus = node.try_get_sink_pin(io->get_input_port_id("a"));
    if (bus.is_invalid() || bus.get_driver_pins().empty()) {
      return std::nullopt;
    }
    return of(bus.get_driver_pins().front(), static_cast<int64_t>(driver.get_port_id()) - 2);
  }
  return std::nullopt;
}
}  // namespace

std::vector<Physical_sample::Port> region_ports(hhds::Graph& body) {
  std::vector<Physical_sample::Port> ports;
  const auto driven = [&](const hhds::Pin_class& driver, std::string name) {
    if (!driver.is_invalid() && !driver.is_const() && is_cell(driver.get_master_node())) {
      const auto cell = driver.get_master_node();
      const bool paired = cell.attr(attrs::ware_slot).has();
      ports.push_back({std::move(name), true, std::string(cell.get_name()), paired ? std::string(driver.get_pin_name()) : std::string{}});
    }
  };
  for (const auto& decl : body.get_io()->get_output_pin_decls()) {
    const auto sink = body.get_output_pin(decl.name);
    if (sink.is_invalid() || sink.get_driver_pins().empty()) {
      continue;
    }
    auto driver = sink.get_driver_pins().front();
    if (!driver.is_const() && gu::type_op_of(driver.get_master_node()) == Ntype_op::Sext) {
      driver = gu::get_driver_of_sink_name(driver.get_master_node(), "a");  // a signed bus: the Concat under it
    }
    if (driver.is_invalid() || driver.is_const() || gu::type_op_of(driver.get_master_node()) != Ntype_op::Concat) {
      driven(driver, std::string(decl.name));
      continue;
    }
    // The lanes of the Concat, most significant first: the value of lane k is on port 2 * k.
    std::vector<hhds::Pin_class> lanes;
    for (hhds::Port_id port = 0;; port += 2) {
      const auto lane = driver.get_master_node().try_get_sink_pin(port);
      if (lane.is_invalid() || lane.get_driver_pins().empty()) {
        break;
      }
      lanes.push_back(lane.get_driver_pins().front());
    }
    for (size_t k = 0; k < lanes.size(); ++k) {
      driven(lanes[k], std::format("{}[{}]", decl.name, lanes.size() - 1 - k));
    }
  }
  absl::flat_hash_set<std::string> entered;
  for (auto node : body.body().nodes()) {
    if (!is_cell(node)) {
      continue;
    }
    for (const auto& decl : node.get_subnode_io()->get_input_pin_decls()) {
      const auto sink = node.try_get_sink_pin(static_cast<hhds::Port_id>(decl.port_id));
      if (sink.is_invalid() || sink.get_driver_pins().empty() || sink.get_driver_pins().front().is_const()) {
        continue;
      }
      if (auto name = input_bit(sink.get_driver_pins().front()); name && entered.insert(*name).second) {  // one cell stands for the bit
        ports.push_back({std::move(*name), false, std::string(node.get_name()), std::string(decl.name)});
      }
    }
  }
  return ports;
}

std::vector<std::pair<std::string, std::string>> passed_bits(hhds::Graph& body) {
  const auto& io = *body.get_io();
  const auto name_of = [](std::string_view port, int bits, int bit) { return bits == 1 ? std::string(port) : std::format("{}[{}]", port, bit); };
  gu::Mask_tracer tracer;
  absl::flat_hash_map<int, std::string> inputs;
  for (const auto& decl : io.get_input_pin_decls()) {
    const auto pin = body.get_input_pin(decl.name);
    const int bits = std::max(1, static_cast<int>(io.get_bits(decl.name)));
    if (pin.is_invalid() || std::max(1, gu::bits_of(pin)) != bits) {  // the tracer reads the width of the pin
      continue;
    }
    for (int bit = 0; bit < bits; ++bit) {
      inputs.emplace(tracer.trace(pin, bit), name_of(decl.name, bits, bit));
    }
  }
  std::vector<std::pair<std::string, std::string>> passed;
  for (const auto& decl : io.get_output_pin_decls()) {
    const auto sink = body.get_output_pin(decl.name);
    if (sink.is_invalid() || sink.get_driver_pins().empty()) {
      continue;
    }
    const auto driver = sink.get_driver_pins().front();
    const int bits = std::max(1, static_cast<int>(io.get_bits(decl.name)));
    for (int bit = 0; bit < bits; ++bit) {
      if (const auto from = inputs.find(tracer.trace(driver, bit)); from != inputs.end()) {
        passed.emplace_back(name_of(decl.name, bits, bit), from->second);
      }
    }
  }
  return passed;
}

std::string memory_port(const hhds::Node_class& memory, uint32_t port, bool input) {
  const auto name = gu::node_name_of(memory);
  return name.empty() ? std::string{} : std::format("{}:{}_{}", name, input ? "in" : "out", port);
}

}  // namespace livehd::synth
