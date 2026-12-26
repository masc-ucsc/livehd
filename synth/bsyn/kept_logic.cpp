// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "kept_logic.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <map>
#include <ranges>
#include <utility>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attr_carry.hpp"
#include "cell.hpp"
#include "graph_library_singleton.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/synth/cell_netlist.hpp"

namespace livehd::bsyn {
namespace gu = graph_util;

namespace {
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;

// One comparison reads at most this many nets, and passes this many cells of `finished`.
constexpr size_t kMaxNets = 12, kMaxCells = 64;
using Table = std::array<uint64_t, (size_t{1} << kMaxNets) / 64>;

// The net of `now` for each net of `mapped`, by the cells: the same cell behind paired nets, or in front of them. What is left
// is paired by its place, whatever computes it: an edited cell still drives the inputs that the old one did.
std::vector<uint32_t> pair_nets(const Gate_view& mapped, const Gate_view& now) {
  std::vector<uint32_t> to(mapped.nets.size(), no_net), from(now.nets.size(), no_net);
  const auto pair = [&](uint32_t old, uint32_t net) {
    to[old] = net;
    from[net] = old;
  };
  for (const auto& [name, net] : now.sources) {
    if (const auto old = mapped.source_of(name); net != no_net && old != no_net) {
      pair(old, net);
    }
  }
  for (uint32_t old = 0; old < mapped.nets.size(); ++old) {
    for (uint32_t net = 0; mapped.nets[old].value >= 0 && net < now.nets.size(); ++net) {
      if (now.nets[net].value == mapped.nets[old].value) {
        pair(old, net);
      }
    }
  }
  const auto alike_gates = [&](uint32_t old, uint32_t net) {
    return mapped.gates[mapped.nets[old].gate].function == now.gates[now.nets[net].gate].function;
  };
  bool by_place = false;
  const auto open = [&](uint32_t old, uint32_t net) {
    return mapped.nets[old].gate != no_net && now.nets[net].gate != no_net && to[old] == no_net && from[net] == no_net && (by_place || alike_gates(old, net));
  };
  std::vector<std::pair<uint32_t, uint32_t>> behind;  // paired, with inputs to look at
  const auto backward = [&] {
    for (size_t i = 0; i < behind.size(); ++i) {
      const auto [old, net] = behind[i];
      if (!alike_gates(old, net)) {
        continue;
      }
      const auto &a = mapped.gates[mapped.nets[old].gate].inputs, &b = now.gates[now.nets[net].gate].inputs;
      for (size_t pin = 0; pin < a.size(); ++pin) {
        if (open(a[pin], b[pin])) {
          pair(a[pin], b[pin]);
          behind.emplace_back(a[pin], b[pin]);
        }
      }
    }
    behind.clear();
  };
  absl::flat_hash_map<std::vector<uint32_t>, std::vector<uint32_t>> alike;  // function and inputs, of `mapped`
  for (const auto g : mapped.order) {
    auto key = mapped.gates[g].inputs;
    key.push_back(mapped.gates[g].function);
    alike[std::move(key)].push_back(mapped.gates[g].output);
  }
  const auto forward = [&] {
    bool found = false;
    for (const auto g : now.order) {
      const auto& gate = now.gates[g];
      if (from[gate.output] != no_net) {
        continue;
      }
      std::vector<uint32_t> key;
      for (const auto net : gate.inputs) {
        key.push_back(from[net]);
      }
      key.push_back(gate.function);
      if (const auto at = alike.find(key); at != alike.end()) {
        const auto old = std::ranges::find_if(at->second, [&](uint32_t net) { return to[net] == no_net; });
        if (old != at->second.end()) {
          pair(*old, gate.output);
          found = true;
        }
      }
    }
    return found;
  };
  // What is alike from the sources on is the same net. Only then follow the rest back from where it goes.
  forward();
  for (const bool place : {false, true}) {
    by_place = place;
    for (const auto& [name, at] : now.ended) {
      const auto old = mapped.end_of(name);
      if (at != no_net && old != no_net && open(mapped.ends[old].net, now.ends[at].net)) {
        pair(mapped.ends[old].net, now.ends[at].net);
      }
    }
    do {
      for (const auto& gate : now.gates) {
        if (from[gate.output] != no_net) {
          behind.emplace_back(from[gate.output], gate.output);
        }
      }
      backward();
    } while (forward());
  }
  return to;
}

// What a net of `finished` is of its mate, a net of `now`.
enum class Found : uint8_t { other, same, inverse };

class Comparison {
public:
  std::vector<Found> found;  // [net of finished]

  Comparison(const Gate_view& finished, const Gate_view& now, const std::vector<uint32_t>& mate, const Cell_functions& functions)
      : found(finished.nets.size())
      , finished_(finished)
      , now_(now)
      , mate_(mate)
      , functions_(functions)
      , old_(finished.nets.size(), no_net)
      , new_(now.nets.size(), no_net) {
    for (const auto g : finished.order) {
      const auto net = finished.gates[g].output;
      if (mate[net] != no_net) {
        found[net] = check(net, mate[net], false);
      }
    }
  }
  // An end that `finished` drives with one net and `now` with the other.
  bool end(uint32_t old, uint32_t net) { return check(old, net, true) == Found::same; }

private:
  // The logic up to the nearest nets with a mate. One of them that `now` does not read there gives way to its own logic.
  Found check(uint32_t old, uint32_t net, bool end) {
    through_.clear();
    root_ = end ? no_net : old;
    for (unsigned tries = 0; tries < 4; ++tries) {
      const bool complete = behind(old);
      const bool all = complete && in_front(net) && reached_ == (uint64_t{1} << mates_.size()) - 1;
      const auto result = all ? compare(old, net) : Found::other;
      const auto stops = stops_;
      const auto reached = reached_;
      forget();
      if (all || !complete) {
        return result;
      }
      const auto before = through_.size();
      for (const auto& [stop, place] : stops) {
        if (!((reached >> place) & 1U) && finished_.nets[stop].gate != no_net && found[stop] != Found::other) {
          through_.push_back(stop);
        }
      }
      if (through_.size() == before) {
        break;
      }
    }
    return Found::other;
  }
  // The cells of `finished` in front of `net`, each behind its inputs, and the nets they stop at.
  bool behind(uint32_t net) {
    if (old_[net] != no_net) {
      return true;
    }
    if (const auto mate = mate_[net]; mate != no_net && net != root_ && !std::ranges::contains(through_, net)) {
      auto at = std::ranges::find(mates_, mate);
      if (at == mates_.end()) {
        if (mates_.size() == kMaxNets) {
          return false;
        }
        new_[mate] = static_cast<uint32_t>(mates_.size());
        at = mates_.insert(at, mate);
      }
      const auto place = static_cast<uint32_t>(at - mates_.begin());
      old_[net] = place + (found[net] == Found::inverse ? kMaxNets : 0);
      stops_.emplace_back(net, place);
      return true;
    }
    if (finished_.nets[net].value < 0) {
      const auto gate = finished_.nets[net].gate;
      if (gate == no_net || ++cells_ > kMaxCells || !std::ranges::all_of(finished_.gates[gate].inputs, [&](uint32_t input) { return behind(input); })) {
        return false;
      }
    }
    old_[net] = kInner;
    old_cells_.push_back(net);
    return true;
  }
  // The same of `now`, up to those nets.
  bool in_front(uint32_t net) {
    if (new_[net] < kMaxNets) {
      reached_ |= uint64_t{1} << new_[net];
      return true;
    }
    if (new_[net] != no_net) {
      return true;
    }
    if (now_.nets[net].value < 0) {
      const auto gate = now_.nets[net].gate;
      if (gate == no_net || ++cells_ > 2 * kMaxCells || !std::ranges::all_of(now_.gates[gate].inputs, [&](uint32_t input) { return in_front(input); })) {
        return false;
      }
    }
    new_[net] = kInner;
    new_cells_.push_back(net);
    return true;
  }
  Found compare(uint32_t old, uint32_t net) {
    const size_t words = mates_.size() <= 6 ? 1 : size_t{1} << (mates_.size() - 6);
    tables_.resize(2 * kMaxNets + old_cells_.size() + new_cells_.size());
    for (unsigned i = 0; i < mates_.size(); ++i) {
      for (size_t word = 0; word < words; ++word) {
        tables_[i][word] = i < 6 ? tmap::kVar[i] : (word >> (i - 6)) & 1U ? ~uint64_t{0} : 0;
        tables_[kMaxNets + i][word] = ~tables_[i][word];
      }
    }
    auto next = static_cast<uint32_t>(2 * kMaxNets);
    const auto run = [&](const Gate_view& view, std::vector<uint32_t>& slot, const std::vector<uint32_t>& cells) {
      for (const auto cell : cells) {
        if (const auto value = view.nets[cell].value; value >= 0) {
          tables_[next].fill(value ? ~uint64_t{0} : 0);
        } else {
          evaluate(view.gates[view.nets[cell].gate], slot, words, tables_[next]);
        }
        slot[cell] = next++;
      }
    };
    run(finished_, old_, old_cells_);
    run(now_, new_, new_cells_);
    const auto &a = tables_[old_[old]], &b = tables_[new_[net]];  // up to six nets a word repeats the table
    const auto all = std::views::iota(size_t{0}, words);
    return std::ranges::all_of(all, [&](size_t word) { return a[word] == b[word]; })    ? Found::same
           : std::ranges::all_of(all, [&](size_t word) { return a[word] == ~b[word]; }) ? Found::inverse
                                                                                        : Found::other;
  }
  void evaluate(const Gate_view::Gate& gate, const std::vector<uint32_t>& slot, size_t words, Table& out) {
    const auto count = size_t{1} << gate.inputs.size();
    std::array<uint64_t, size_t{1} << tmap::kMaxGatePins> function, rows;
    for (unsigned row = 0; row < count; ++row) {
      function[row] = functions_.value(gate.function, row) ? ~uint64_t{0} : 0;
    }
    for (size_t word = 0; word < words; ++word) {
      std::copy_n(function.begin(), count, rows.begin());
      auto left = count;
      for (const auto input : gate.inputs) {
        left /= 2;
        const auto x = tables_[slot[input]][word];
        for (size_t row = 0; row < left; ++row) {
          rows[row] = (rows[2 * row] & ~x) | (rows[2 * row + 1] & x);
        }
      }
      out[word] = rows[0];
    }
  }
  void forget() {
    for (const auto& [net, place] : stops_) {
      old_[net] = no_net;
    }
    for (const auto net : old_cells_) {
      old_[net] = no_net;
    }
    for (const auto* nets : {&mates_, &new_cells_}) {
      for (const auto net : *nets) {
        new_[net] = no_net;
      }
    }
    stops_.clear();
    mates_.clear();
    old_cells_.clear();
    new_cells_.clear();
    cells_ = 0;
    reached_ = 0;
  }

  static constexpr uint32_t kInner = no_net - 1;
  const Gate_view &finished_, &now_;
  const std::vector<uint32_t>& mate_;
  const Cell_functions& functions_;
  std::vector<uint32_t> old_, new_;                   // the table of a net in this comparison
  std::vector<std::pair<uint32_t, uint32_t>> stops_;  // nets of `finished`, and the place of their mate
  std::vector<uint32_t> mates_, old_cells_, new_cells_, through_;
  std::vector<Table> tables_;
  uint64_t reached_ = 0;
  uint32_t root_ = no_net;
  size_t cells_ = 0;
};

// The mapper gives each register the same strength. Take back the one that sizing chose.
void keep_strengths(hhds::GraphLibrary& library, hhds::Graph& now, hhds::Graph& finished, std::span<const std::vector<liberty::Dff_cell>> registers) {
  const auto ladder_of = [&](std::string_view type) {
    return std::ranges::find_if(registers, [&](const auto& ladder) { return std::ranges::contains(ladder, type, &liberty::Dff_cell::name); });
  };
  const auto each = [&](hhds::Graph& graph, const auto& visit) {
    for (const auto node : graph.body().nodes()) {
      const auto io = gu::type_op_of(node) == Ntype_op::Sub && !node.attr(attrs::user_cell).has() ? node.get_subnode_io() : nullptr;
      if (const auto ladder = io && !io->has_graph() && !node.get_name().empty() ? ladder_of(io->get_name()) : registers.end(); ladder != registers.end()) {
        visit(node, *io, ladder);
      }
    }
  };
  std::map<std::string, std::string, std::less<>> sized;
  each(finished, [&](const Node& node, const hhds::GraphIO& io, auto) { sized.try_emplace(std::string(node.get_name()), io.get_name()); });
  std::vector<std::pair<Node, std::shared_ptr<hhds::GraphIO>>> changes;
  each(now, [&](const Node& node, const hhds::GraphIO& io, auto ladder) {
    const auto before = sized.find(node.get_name());
    const auto strength = before == sized.end() || before->second == io.get_name() ? ladder->end()
                                                                                    : std::ranges::find(*ladder, before->second, &liberty::Dff_cell::name);
    if (strength != ladder->end()) {
      if (auto type = liberty::create_dff_io(library, *strength); same_ports(*type, io)) {
        changes.emplace_back(node, std::move(type));
      }
    }
  });
  for (auto& [node, type] : changes) {
    node.set_subnode(type);
  }
}
}  // namespace

std::optional<Kept_logic> keep_logic(hhds::GraphLibrary& library, hhds::Graph& now_graph, hhds::Graph& mapped_graph, hhds::Graph& finished_graph,
                                     const Cell_functions& functions, std::span<const std::vector<liberty::Dff_cell>> registers) {
  Gate_view now(now_graph, functions);
  const Gate_view mapped(mapped_graph, functions), finished(finished_graph, functions);
  if (!now.plain() || !mapped.plain() || !finished.plain()) {
    return {};
  }
  // The net of `now` that a net of `finished` may be.
  std::vector<uint32_t> mate(finished.nets.size(), no_net);
  for (const auto& [name, net] : finished.sources) {
    if (net != no_net) {
      mate[net] = now.source_of(name);
    }
  }
  {
    const auto to = pair_nets(mapped, now);
    absl::flat_hash_map<std::string, uint32_t> named;
    for (const auto& gate : mapped.gates) {
      named.try_emplace(synth::mapped_net_of(mapped.nets[gate.output].pin), gate.output);
    }
    for (const auto& gate : finished.gates) {
      if (const auto at = named.find(synth::mapped_net_of(finished.nets[gate.output].pin)); at != named.end()) {
        mate[gate.output] = to[at->second];
      }
    }
  }
  Comparison comparison(finished, now, mate, functions);
  const auto& found = comparison.found;

  // The driver of a reader: a net of `finished` or one of `now`. The cell in front of it is needed then.
  struct Driver {
    uint32_t net;
    bool old;
    bool operator==(const Driver&) const = default;
  };
  std::vector<uint32_t> chosen(now.nets.size(), no_net);
  for (const auto g : finished.order) {
    if (const auto net = finished.gates[g].output; found[net] == Found::same && chosen[mate[net]] == no_net) {
      chosen[mate[net]] = net;
    }
  }
  const auto of_now = [&](uint32_t net) { return chosen[net] != no_net ? Driver{chosen[net], true} : Driver{net, false}; };
  const auto of_finished = [&](uint32_t net) { return mate[net] == no_net || found[net] != Found::other ? Driver{net, true} : of_now(mate[net]); };
  const auto gate_of = [&](const Driver& driver) { return (driver.old ? finished : now).nets[driver.net].gate; };

  std::vector<Driver> ends;
  {
    std::vector<uint32_t> before(now.ends.size(), no_net);
    for (const auto& [name, at] : now.ended) {
      if (const auto old = finished.end_of(name); at != no_net && old != no_net) {
        before[at] = finished.ends[old].net;
      }
    }
    for (size_t i = 0; i < before.size(); ++i) {
      const auto net = now.ends[i].net;
      ends.push_back(before[i] != no_net && comparison.end(before[i], net) ? of_finished(before[i]) : of_now(net));
    }
  }
  // The gates that are needed, those of `now` behind those of `finished`.
  const auto first_now = finished.gates.size();
  const auto place = [&](const Driver& driver) { return static_cast<uint32_t>(gate_of(driver) + (driver.old ? 0 : first_now)); };
  std::vector<std::vector<Driver>> inputs(first_now + now.gates.size());
  std::vector<uint8_t> needed(inputs.size());
  std::vector<uint32_t> cells;
  const auto need = [&](const Driver& driver) {
    if (gate_of(driver) != no_net && !std::exchange(needed[place(driver)], 1)) {
      cells.push_back(place(driver));
    }
  };
  std::ranges::for_each(ends, need);
  for (size_t i = 0; i < cells.size(); ++i) {
    const auto g = cells[i];
    for (const auto net : g < first_now ? finished.gates[g].inputs : now.gates[g - first_now].inputs) {
      inputs[g].push_back(g < first_now ? of_finished(net) : of_now(net));
      need(inputs[g].back());
    }
  }
  if (!std::ranges::any_of(cells, [&](uint32_t g) { return g < first_now; })) {
    return {};
  }
  // Logic that both kinds of cells need is there twice. That must not make the module larger than its new mapping would
  // become, if the later steps gain as much on that one and on the new cells here as they did in the last run.
  constexpr double kMargin = .005;
  const auto area_of = [&](const Gate_view& view, const auto& counts) {
    double area = 0;
    for (uint32_t g = 0; g < view.gates.size(); ++g) {
      area += counts(g) ? functions.area(view.gates[g].function) : 0;
    }
    return area;
  };
  constexpr auto all = [](uint32_t) { return true; };
  // Sizing and buffering may have grown the previous mapping. Keep that
  // overhead in the baseline, and estimate savings only on the edit.
  const auto before = area_of(mapped, all), after = area_of(finished, all);
  const auto gain = before > 0 ? std::min(1., after / before) : 1;
  const auto estimate = after + gain * (area_of(now, all) - before);
  const auto old_area = area_of(finished, [&](uint32_t g) { return needed[g] != 0; });
  const auto new_area = area_of(now, [&](uint32_t g) { return needed[first_now + g] != 0; });
  // A cell only reads what `now` computes in front of the net it drives, so there is no loop. All of the above counts on that.
  std::vector<std::vector<uint32_t>> readers(inputs.size());
  {
    std::vector<uint32_t> waits(inputs.size()), order;
    for (const auto g : cells) {
      for (const auto& input : inputs[g]) {
        if (gate_of(input) != no_net) {
          ++waits[g];
          readers[place(input)].push_back(g);
        }
      }
      if (!waits[g]) {
        order.push_back(g);
      }
    }
    for (size_t i = 0; i < order.size(); ++i) {
      for (const auto g : readers[order[i]]) {
        if (!--waits[g]) {
          order.push_back(g);
        }
      }
    }
    if (order.size() != cells.size()) {
      return {};
    }
  }

  Kept_logic result;
  // Count the cells of the trial even when its area rules out skipping the search.
  result.exceeds_area = old_area + gain * new_area > (1 + kMargin) * estimate;
  // A cell of `finished` goes by the name that the mapper gave its net, unless another one does.
  absl::flat_hash_set<hhds::Class_index> stays;
  std::set<std::string, std::less<>> names;
  for (uint32_t g = 0; g < now.gates.size(); ++g) {
    if (needed[first_now + g] && stays.insert(now.gates[g].node.get_class_index()).second) {
      ++result.fresh;
    }
  }
  absl::flat_hash_set<hhds::Class_index> gates;
  for (const auto& gate : now.gates) {
    gates.insert(gate.node.get_class_index());
  }
  for (const auto node : now_graph.body().nodes()) {
    if (!gates.contains(node.get_class_index()) || stays.contains(node.get_class_index())) {
      names.emplace(node.get_name());
    }
  }
  absl::flat_hash_map<hhds::Class_index, Node> built;  // two gates of one cell are one node
  std::vector<Pin> outputs(first_now);
  const auto node_of = [&](uint32_t g) { return g < first_now ? built.at(finished.gates[g].node.get_class_index()) : now.gates[g - first_now].node; };
  for (const auto g : finished.order) {
    if (!needed[g]) {
      continue;
    }
    const auto& gate = finished.gates[g];
    const auto twin = found[gate.output] != Found::other ? now.nets[mate[gate.output]].pin : Pin{};
    const auto [at, fresh] = built.try_emplace(gate.node.get_class_index());
    if (fresh) {
      auto node = gu::create_typed_node(now_graph, Ntype_op::Sub);
      const auto io = functions.declare(library, gate.function);
      node.set_subnode(io);
      gu::carry_node_attrs(twin.is_valid() ? twin.get_master_node() : now.gates.empty() ? gate.node : now.gates.front().node, node, {.names = false});
      auto name = twin.is_valid() ? std::string(twin.get_master_node().get_name()) : std::string{};
      if (name.empty() || !names.insert(name).second) {
        name = std::format("k{}_{}", node.get_debug_nid(), io->get_name());
        names.insert(name);
      }
      node.attr(hhds::attrs::name).set(name);
      at->second = node;
      ++result.kept;
    }
    auto output = at->second.create_driver_pin(functions[gate.function].output);
    gu::carry_pin_attrs(twin.is_valid() ? twin : finished.nets[gate.output].pin, output, {.names = false});
    gu::set_ubits(output, 1);
    // From here on the mapping of this run counts.
    if (output.attr(attrs::mapped_net).has()) {
      output.attr(attrs::mapped_net).del();
    }
    if (twin.is_valid() && synth::mapped_net_of(output) != synth::mapped_net_of(twin)) {
      synth::keep_mapped_net(twin, output);
    }
    outputs[g] = output;
  }
  const auto pin_of = [&](const Driver& driver) {
    if (!driver.old) {
      return now.nets[driver.net].pin;
    }
    const auto& net = finished.nets[driver.net];
    return net.gate == no_net ? gu::create_const(now_graph, *Dlop::create_integer(net.value)) : outputs[net.gate];
  };
  absl::flat_hash_set<hhds::Class_index> connected;  // of one module: the index says nothing about it
  for (const auto g : finished.order) {
    if (needed[g] && connected.insert(finished.gates[g].node.get_class_index()).second) {
      for (size_t i = 0; i < inputs[g].size(); ++i) {
        pin_of(inputs[g][i]).connect_sink(node_of(g).create_sink_pin((*functions[finished.gates[g].function].inputs)[i]));
      }
    }
  }
  const auto drive = [&](Pin sink, uint32_t net, const Driver& driver) {
    if (driver != Driver{net, false}) {
      sink.del_sink(now.nets[net].pin);
      pin_of(driver).connect_sink(sink);
    }
  };
  for (size_t i = 0; i < ends.size(); ++i) {
    drive(now.ends[i].sink, now.ends[i].net, ends[i]);
  }
  connected.clear();
  for (uint32_t g = 0; g < now.gates.size(); ++g) {
    const auto& gate = now.gates[g];
    if (needed[first_now + g] && connected.insert(gate.node.get_class_index()).second) {
      for (size_t i = 0; i < gate.inputs.size(); ++i) {
        drive(gate.node.get_sink_pin((*functions[gate.function].inputs)[i]), gate.inputs[i], inputs[first_now + g][i]);
      }
    }
  }
  for (const auto g : now.order | std::views::reverse) {
    if (auto node = now.gates[g].node; gates.erase(node.get_class_index()) && !stays.contains(node.get_class_index())) {
      node.del_node();
    }
  }
  keep_strengths(library, now_graph, finished_graph, registers);

  // The later steps look at what is new and at the cells around it.
  constexpr unsigned reach = 2;
  std::vector<uint8_t> near(inputs.size());
  std::vector<uint32_t> front;
  const auto visit = [&](std::vector<uint32_t>& next, uint32_t g) {
    if (!std::exchange(near[g], 1)) {
      next.push_back(g);
    }
  };
  for (const auto g : cells) {
    if (g >= first_now) {
      visit(front, g);
    }
  }
  for (unsigned step = 0; step < reach; ++step) {
    std::vector<uint32_t> next;
    for (const auto g : front) {
      for (const auto& input : inputs[g]) {
        if (gate_of(input) != no_net) {
          visit(next, place(input));
        }
      }
      for (const auto reader : readers[g]) {
        visit(next, reader);
      }
    }
    front = std::move(next);
  }
  for (const auto g : cells) {
    if (!near[g]) {
      result.settled.emplace(node_of(g).get_name());
    }
  }
  return result;
}

}  // namespace livehd::bsyn
