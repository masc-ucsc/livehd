// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backedit.hpp"

#include <algorithm>
#include <charconv>
#include <format>
#include <limits>
#include <set>

#include "attr_carry.hpp"
#include "attrs.hpp"
#include "backcross.hpp"
#include "cell.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "truth.hpp"

namespace livehd::bsyn {
namespace gu = graph_util;

std::optional<Cut> read_cut(const std::vector<Node>& nodes, const std::vector<Instance>& cone, const tmap::Match_library& cells, Pin input) {
  // HHDS class pin IDs are local to a graph. Equal numeric IDs on
  // opposite sides of a color boundary need not denote the same wire.
  const auto find_pin = [](const auto& pins, Pin p) { return std::ranges::find_if(pins, [&](Pin q) { return q.get_graph() == p.get_graph() && q == p; }); };
  Cut cut;
  if (nodes.empty() || nodes.size() > kMaxCone || nodes.size() != cone.size()) {
    return {};
  }
  for (size_t i = 0; i < nodes.size(); ++i) {
    if (cone[i].gate >= cells.size() || nodes[i].is_invalid() || gu::type_op_of(nodes[i]) != Ntype_op::Sub) {
      return {};
    }
    const auto& type = cells.cells().type(cone[i].gate);
    const auto io = nodes[i].get_subnode_io();
    if (!io || io->get_graph() || io->get_name() != type.name || type.inputs.size() > tmap::kMaxGatePins || type.inputs.empty()) {
      return {};
    }
    auto out = nodes[i].get_driver_pin(type.output);
    if (out.is_invalid() || out.out_edges().empty() || gu::signal_roles_of(out) || gu::preroute_net_excluded(out)
        || find_pin(cut.outputs, out) != cut.outputs.end()) {
      return {};
    }
    cut.outputs.push_back(out);
    cut.exported.push_back(std::ranges::any_of(out.out_edges(), [](const auto& edge) {
      const auto reader = edge.sink.get_master_node();
      return reader.is_invalid() || gu::type_op_of(reader) != Ntype_op::Sub || reader.get_subnode_io()->get_graph();
    }));
  }
  std::vector<std::vector<Pin>> inputs;
  for (size_t i = 0; i < nodes.size(); ++i) {
    auto& pins = inputs.emplace_back();
    for (const auto& name : cells.cells().type(cone[i].gate).inputs) {
      const auto sink = nodes[i].get_sink_pin(name);
      if (sink.is_invalid() || sink.get_driver_pins().size() != 1) {
        return {};
      }
      auto p = sink.get_driver_pin();
      if (i == 1 && !input.is_invalid() && input == p && input.get_graph() == p.get_graph()) {
        p = cut.outputs.front();
      }
      if (p.is_invalid() || p.is_const() || gu::signal_roles_of(p) || gu::preroute_net_excluded(p)) {
        return {};
      }
      pins.push_back(p);
      if (find_pin(cut.outputs, p) == cut.outputs.end() && find_pin(cut.leaves, p) == cut.leaves.end()) {
        if (cut.leaves.size() == tmap::kMaxGatePins) {
          return {};
        }
        cut.leaves.push_back(p);
        cut.values.push_back(cut.values.size() < tmap::kMaxLeaves ? tmap::kVar[cut.values.size()] : 0);
      }
    }
  }
  for (size_t i = 0; i < nodes.size(); ++i) {
    auto& refs = cut.inputs.emplace_back();
    for (const auto& p : inputs[i]) {
      auto leaf = find_pin(cut.leaves, p);
      const auto index
          = leaf != cut.leaves.end() ? size_t(leaf - cut.leaves.begin()) : cut.leaves.size() + size_t(find_pin(cut.outputs, p) - cut.outputs.begin());
      if (index >= cut.values.size()) {
        return {};
      }
      refs.push_back(static_cast<unsigned>(index));
    }
    const auto& type = cells.cells().type(cone[i].gate);
    uint64_t truth = 0;
    for (unsigned row = 0; row < 64; ++row) {
      unsigned pattern = 0;
      for (unsigned k = 0; k < refs.size(); ++k) {
        pattern |= unsigned((cut.values[refs[k]] >> row) & 1) << k;
      }
      truth |= uint64_t(type.evaluate(pattern)) << row;
    }
    cut.values.push_back(truth);
  }
  for (unsigned word = 1; word < (1u << cut.leaves.size()) / 64; ++word) {
    uint64_t truth = 0;
    for (unsigned bit = 0; bit < 64; ++bit) {
      unsigned row = word * 64 + bit;
      for (size_t i = 0; i < nodes.size(); ++i) {
        unsigned pattern = 0, pos = 0;
        for (auto ref : cut.inputs[i]) {
          pattern |= ((row >> ref) & 1u) << pos++;
        }
        row |= unsigned(cells.cells().type(cone[i].gate).evaluate(pattern)) << (cut.leaves.size() + i);
      }
      truth |= uint64_t((row >> (cut.values.size() - 1)) & 1u) << bit;
    }
    cut.high.push_back(truth);
  }
  return cut;
}

std::vector<std::string> support_keys(const Cut& cut, const Edit& edit, const Backseed& seed, const tmap::Match_library& cells, Pin skip) {
  std::vector<std::string> keys;
  for (unsigned i = 0; i < cut.leaves.size(); ++i) {
    const auto& leaf = cut.leaves[i];
    if (!skip.is_invalid() && leaf.get_graph() == skip.get_graph() && leaf == skip) {
      continue;
    }
    const auto node = leaf.get_master_node();
    const auto name = std::string(node.get_name());
    // A later edit can resize/split a cell built by an earlier transaction. There is then no seed
    // consumer to identify which bit of a bus drives it. Bind the exact slice to the declared input.
    if (gu::type_op_of(node) == Ntype_op::Get_mask && gu::bits_of(leaf) == 1 && !seed.structure.empty()) {
      const auto range = gu::bit_range(node);
      const auto bus = gu::get_driver_of_sink_name(node, "a");
      if (range && range->second - range->first == 1 && !bus.is_invalid() && gu::is_graph_input_pin(bus)) {
        const auto& ports = bus.get_graph()->get_io()->get_input_pin_decls();
        const auto port = std::ranges::find_if(ports, [&](const auto& p) { return p.port_id == bus.get_port_id(); });
        if (port == ports.end() || port->loop_break || range->second > static_cast<int>(port->bits)) {
          return {};
        }
        keys.push_back(std::format("input-bit/{}/{}/{}/{}/{}", seed.structure, port->port_id, port->bits, range->first, port->name));
        continue;
      }
    }
    // A physical locator disambiguates multiple producers of one value.
    // Never persist graph handles, net numbers or timing pin indices.
    auto port = std::string(gu::pin_name_of(leaf));
    if (gu::type_op_of(node) == Ntype_op::Sub) {
      for (const auto& decl : node.get_subnode_io()->get_output_pin_decls()) {
        if (decl.port_id == leaf.get_port_id()) {
          port = decl.name;
          break;
        }
      }
    }
    if (name.starts_with("bs") && name.find('_') != std::string::npos) {
      keys.push_back("transaction/" + name.substr(2) + "/" + port);
      continue;
    }
    uint32_t lit = tmap::Map_result::kNoRoot;
    if (auto index = seed.instance(name)) {
      lit = seed.cover[*index];
      const auto io = node.get_subnode_io();
      if (io && lit != tmap::Map_result::kNoRoot) {
        if (seed.types.at(*index) >= cells.size()) {
          return {};
        }
        const auto& original = cells.cells().type(seed.types.at(*index));
        if (io->get_name() != original.name) {
          if (auto twin = cells.cells().inverting_twin(seed.types.at(*index)); twin && cells.gate(*twin).name == io->get_name()) {
            lit ^= 1;
          }
        }
      }
    }
    // The region driver can insert fanout buffers after bind_cover. A
    // boundary signal feeding a tree has no original cell of its own.
    // Follow the tree inside the cut to a mapped consumer, transporting
    // the phase through any unary stages. Never infer a multi-input root.
    if (lit == tmap::Map_result::kNoRoot) {
      bool clash = false;
      std::vector<int> phase(cut.leaves.size() + cut.inputs.size(), -1);
      phase[i] = 0;
      for (unsigned k = 0; k < cut.inputs.size(); ++k) {
        const auto& inst = edit.cone[k];
        const auto& pins = cut.inputs[k];
        if (auto at = seed.instance(inst.name)) {
          for (unsigned pos = 0; pos < pins.size() && pos < seed.inputs.at(*at).size(); ++pos) {
            const auto polarity = phase[pins[pos]];
            if (polarity < 0) {
              continue;
            }
            const auto candidate = seed.inputs[*at][pos] ^ static_cast<uint32_t>(polarity);
            clash |= lit != tmap::Map_result::kNoRoot && candidate != lit;
            lit = candidate;
          }
        } else if (pins.size() == 1 && phase[pins[0]] >= 0 && (cells.cells().is_identity(inst.gate) || cells.cells().is_inverter(inst.gate))) {
          phase[cut.leaves.size() + k] = phase[pins[0]] ^ int(cells.cells().is_inverter(inst.gate));
        }
      }
      if (clash) {
        lit = tmap::Map_result::kNoRoot;
      }
    }
    // A post-cover buffer can itself be the entire cut. With no mapped
    // consumer inside the cut, bind a scalar PI to its declared interface.
    // Recheck the exact declaration on replay, under the same seed digest.
    if (lit == tmap::Map_result::kNoRoot && gu::is_graph_input_pin(leaf)) {
      const auto io = leaf.get_graph()->get_io();
      const auto input = leaf.get_pin_name();
      if (!input.empty() && io->get_bits(input) == 1 && !seed.structure.empty()) {
        keys.push_back(std::format("input/{}/{}/{}", seed.structure, leaf.get_port_id(), input));
        continue;
      }
    }
    if (lit == tmap::Map_result::kNoRoot || lit / 2 >= seed.subject_size()) {
      // A cell that sizing or fanout added after the cover, in front of a cone that has no mapped gate. Its name in this
      // structure identifies it. The exact truth of the live cone is checked on every install in any case.
      if (gu::type_op_of(node) == Ntype_op::Sub && !name.empty() && !seed.structure.empty()) {
        keys.push_back(std::format("cell/{}/{}/{}/{}", seed.structure, node.get_subnode_io()->get_name(), name, port));
        continue;
      }
      return {};
    }
    keys.push_back(std::format("seed/{}/{}/{}/{}", seed.structure, lit, name, port));
  }
  return keys;
}

std::optional<unsigned> built_by(std::string_view name) {
  unsigned revision = 0;
  if (!name.starts_with("bs")) {
    return {};
  }
  const auto [end, error] = std::from_chars(name.data() + 2, name.data() + name.size(), revision);
  return error == std::errc{} && end != name.data() + name.size() && *end == '_' ? std::optional{revision} : std::nullopt;
}

bool install(hhds::GraphLibrary& library, const Edit& edit, const tmap::Match_library& cells, unsigned revision, const Backseed* seed, const Backseed* source,
             std::vector<std::string>* found_support) {
  auto io = library.find_io(edit.module);
  if (!io || !io->get_graph() || edit.cone.empty()) {
    return false;
  }
  auto& graph = *io->get_graph();
  // Only the cone and explicitly moved readers need a name lookup.
  // Reserve names in the transaction's namespace for collision checks.
  const auto prefix = std::format("bs{}_", revision);
  std::set<std::string_view> wanted;
  for (const auto& inst : edit.cone) {
    wanted.insert(inst.name);
  }
  for (const auto& move : edit.move) {
    wanted.insert(move.instance);
  }
  std::map<std::string, Node, std::less<>> named;
  for (auto n : graph.body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    const auto name = n.get_name();
    if (name.empty() || (!wanted.contains(name) && !name.starts_with(prefix))) {
      continue;
    }
    if (!named.try_emplace(std::string(name), n).second) {
      named.at(std::string(name)) = Node{};
    }
  }
  std::vector<Node> nodes;
  std::optional<Link> link;
  if (edit.cross) {
    const auto& cross = *edit.cross;
    auto producer = library.find_io(cross.source);
    if (!producer || !producer->get_graph() || edit.cone.size() != 2 || edit.pair || !edit.move.empty()
        || edit.request.available.size() != edit.request.variables || edit.cone.front().gate >= cells.size()) {
      return false;
    }
    const auto& first = edit.cone.front();
    for (auto n : producer->get_graph()->body().nodes()) {
      if (gu::type_op_of(n) == Ntype_op::Sub && n.get_name() == first.name) {
        nodes.push_back(n);
      }
    }
    if (nodes.size() != 1 || nodes.front().get_subnode_io()->get_name() != cells.gate(first.gate).name) {
      return false;
    }
  }
  for (const auto& inst : std::span(edit.cone).subspan(nodes.size())) {
    auto found = named.find(inst.name);
    if (found == named.end()) {
      return false;
    }
    nodes.push_back(found->second);
  }
  if (edit.cross) {
    if (nodes.back().is_invalid() || edit.cone.back().gate >= cells.size()) {
      return false;
    }
    const auto& type = cells.cells().type(edit.cone.back().gate);
    if (nodes.back().get_subnode_io()->get_name() != type.name || std::ranges::find(type.inputs, edit.cross->input) == type.inputs.end()) {
      return false;
    }
    auto sink = nodes.back().get_sink_pin(edit.cross->input);
    if (sink.is_invalid() || sink.get_driver_pins().size() != 1) {
      return false;
    }
    auto output = nodes.front().get_driver_pin(cells.cells().type(edit.cone.front().gate).output);
    link = bind_link(library, *edit.cross, output, sink.get_driver_pin());
    if (!link) {
      return false;
    }
  }
  const auto cut = read_cut(nodes, edit.cone, cells, link ? link->in : Pin{});
  const auto& r = edit.request;
  if (!cut || r.variables != cut->leaves.size() || cut->values.back() != r.truth || cut->high != r.high || r.available.size() < r.variables
      || r.available.size() >= cut->values.size()) {
    return false;
  }
  if (link && std::ranges::find(cut->inputs.back(), r.variables) == cut->inputs.back().end()) {
    return false;
  }
  if (seed) {
    if (edit.structure != seed->structure || edit.support.empty() || (link && (!source || source->structure != edit.cross->structure))) {
      return false;
    }
    auto keys = link ? crossing_support(*cut, edit, *source, *seed, cells, link->in) : support_keys(*cut, edit, *seed, cells);
    if (found_support) {
      if (keys.size() != r.variables) {
        return false;
      }
      *found_support = std::move(keys);
    } else if (keys != edit.support) {
      return false;
    }
  }
  std::vector<Pin> values = cut->leaves;
  for (unsigned i = 0; i < r.available.size(); ++i) {
    if (cut->values[i] != r.available[i].truth) {
      return false;
    }
    if (i >= r.variables) {
      values.push_back(cut->outputs[i - r.variables]);
    }
  }
  // A load that stays on the driver of a planned tree is there for its slack. What takes its place stays there too, or the edit would
  // pay for the stages of the tree (Trial_session::place does the same).
  std::vector<uint8_t> direct(cut->leaves.size() + cut->outputs.size());
  for (size_t i = 0; i < nodes.size(); ++i) {
    const auto& names = cells.cells().type(edit.cone[i].gate).inputs;
    for (size_t k = 0; k < names.size(); ++k) {
      direct[cut->inputs[i][k]] |= nodes[i].get_sink_pin(names[k]).attr(attrs::tree_direct).has();
    }
  }
  const auto read = [&](const Pin& from, const Pin& sink, unsigned value) {
    from.connect_sink(sink);
    if (value < direct.size() && value < r.available.size() && direct[value]) {
      sink.attr(attrs::tree_direct).set();
    }
  };
  std::vector<Pin> moved;
  const auto old = cut->outputs.back();
  for (const auto& move : edit.move) {
    const auto found = named.find(move.instance);
    if (found == named.end() || found->second.is_invalid()) {
      return false;
    }
    auto p = found->second.get_sink_pin(move.pin);
    if (p.is_invalid() || p.get_driver_pins().size() != 1 || p.get_driver_pin() != old || std::ranges::find(moved, p) != moved.end()) {
      return false;
    }
    moved.push_back(p);
  }
  if (moved.size() >= old.out_edges().size()) {
    return false;
  }
  const auto replace = [&](Pin from, Pin to) {
    std::vector<Pin> sinks = moved;
    if (sinks.empty()) {
      for (auto edge : from.out_edges()) {
        sinks.push_back(edge.sink);
      }
    }
    for (auto sink : sinks) {
      sink.del_sink(from);
      to.connect_sink(sink);
    }
  };
  unsigned id = 0;
  const auto create = [&](auto decl) {
    auto n = gu::create_typed_node(graph, Ntype_op::Sub);
    n.set_subnode(decl);
    gu::carry_node_attrs(nodes.back(), n, {.names = false});
    std::string name;
    do {
      name = std::format("bs{}_{}", revision, id++);
    } while (named.contains(name));
    n.attr(hhds::attrs::name).set(name);
    return n;
  };
  if (edit.pair) {
    const auto& pair = *edit.pair;
    if (!moved.empty() || nodes.size() < 2 || cut->values[cut->values.size() - 2] != edit.companion) {
      return false;
    }
    xag::Budget check{100000};
    const auto legal = bind_pair(pair, {r.truth, edit.companion}, r.variables, check);
    if (!std::ranges::contains(legal, edit.binding)
        || (edit.binding.inverters() && (edit.inverter >= cells.size() || !cells.cells().is_inverter(edit.inverter)))) {
      return false;
    }
    auto decl = library.find_io(pair.name);
    if (!decl) {
      decl = library.create_io(pair.name);
      hhds::Port_id pid = 1;
      for (const auto& name : pair.inputs) {
        decl->add_input(name, pid++);
        decl->set_bits(name, 1);
      }
      for (const auto& lane : pair.lanes) {
        decl->add_output(lane.output, pid++);
        decl->set_bits(lane.output, 1);
      }
    }
    if (decl->get_graph()
        || !std::ranges::equal(decl->get_input_pin_decls(), pair.inputs, [](const auto& d, const auto& name) { return d.bits == 1 && d.name == name; })
        || !std::ranges::equal(decl->get_output_pin_decls(), pair.lanes,
                               [](const auto& d, const auto& lane) { return d.bits == 1 && d.name == lane.output; })) {
      return false;
    }
    constexpr auto fresh = std::numeric_limits<unsigned>::max();  // not a value of the cone
    const auto invert = [&](const Pin& from, unsigned value) {
      auto stage = synth::declare_cell(library, cells.cells().type(edit.inverter));
      auto inverter = create(stage.io);
      read(from, inverter.create_sink_pin(stage.input_names[0]), value);
      return inverter.create_driver_pin(stage.output_name);
    };
    auto n = create(decl);
    for (unsigned k = 0; k < pair.inputs.size(); ++k) {
      auto value = static_cast<unsigned>(edit.binding.inputs[k]);
      auto from = values[value];
      if ((edit.binding.negated >> k) & 1U) {
        from = invert(from, value);
        gu::set_ubits(from, 1);
        value = fresh;
      }
      read(from, n.create_sink_pin(pair.inputs[k]), value);
    }
    for (unsigned l = 0; l < 2; ++l) {
      auto output = n.create_driver_pin(pair.lanes[l].output);
      auto from = cut->outputs[nodes.size() - 1 - (l ^ edit.binding.first)];
      const bool flipped = ((edit.binding.flipped >> l) & 1U) != 0;
      if (!pair.lanes[l].fits(flipped ? 1 : from.out_edges().size())) {
        return false;
      }
      if (flipped) {
        gu::set_ubits(output, 1);
        output = invert(output, fresh);
      }
      gu::carry_pin_attrs(from, output, {.names = false});
      synth::keep_mapped_net(from, output);
      gu::set_ubits(output, 1);
      replace(from, output);
    }
  } else {
    if (!verify(r, cells, edit.plan)) {
      return false;
    }
    if (link && !route_link(*link, values, revision)) {
      return false;
    }
    // The members of a tied transaction ask for the same cells. One that reads only nets they have in common (a
    // select and its complement in front of every bit of a bus) is built once and read by up to `share` of them.
    // Only cells of this transaction qualify: their load is part of the trial being timed. A member keeps its own
    // root. The name slot of the step is consumed either way, so later edits name the same cells whether the
    // step was shared or built.
    const auto shared = [&](const Step& step) -> std::optional<Pin> {
      if (!edit.share || !edit.group || edit.group > revision || step.inputs.empty()) {
        return {};
      }
      const auto& type = cells.cells().type(step.gate);
      std::optional<Pin> best;
      std::string best_name;
      for (auto edge : values[step.inputs[0]].out_edges()) {
        const auto reader = edge.sink.get_master_node();
        if (reader.is_invalid() || gu::type_op_of(reader) != Ntype_op::Sub) {
          continue;
        }
        const std::string name(reader.get_name());
        if (!name.starts_with("bs") || (best && best_name <= name)) {
          continue;
        }
        unsigned owner = 0;
        const auto end = name.data() + name.size();
        const auto [stop, error] = std::from_chars(name.data() + 2, end, owner);
        const auto master = reader.get_subnode_io();
        if (error != std::errc{} || stop == end || *stop != '_' || owner >= revision || owner + edit.group < revision || !master
            || master->get_name() != type.name) {
          continue;
        }
        bool same = true;
        for (unsigned k = 0; same && k < step.inputs.size(); ++k) {
          const auto sink = reader.get_sink_pin(type.inputs[k]);
          same = !sink.is_invalid() && sink.get_driver_pins().size() == 1 && sink.get_driver_pin() == values[step.inputs[k]];
        }
        auto out = reader.get_driver_pin(type.output);
        if (!same || out.is_invalid() || out.out_edges().size() >= edit.share) {
          continue;
        }
        best = out;
        best_name = name;
      }
      return best;
    };
    for (unsigned at = 0; at < edit.plan.steps.size(); ++at) {
      const auto& step = edit.plan.steps[at];
      if (auto built = at + r.available.size() == edit.plan.output ? std::nullopt : shared(step)) {
        values.push_back(*built);
        ++id;
        continue;
      }
      auto decl = synth::declare_cell(library, cells.cells().type(step.gate));
      auto n = create(decl.io);
      for (unsigned k = 0; k < step.inputs.size(); ++k) {
        read(values[step.inputs[k]], n.create_sink_pin(decl.input_names[k]), step.inputs[k]);
      }
      auto output = n.create_driver_pin(decl.output_name);
      gu::set_ubits(output, 1);
      values.push_back(output);
    }
    auto out = values.at(edit.plan.output);
    if (edit.plan.output >= r.available.size()) {
      gu::carry_pin_attrs(old, out, {.names = false});
      synth::keep_mapped_net(old, out);
    }
    replace(old, out);
  }
  // Release exactly the instances that lost their final reader. A shared
  // internal node, or a reused divisor of the new cover, stays in place.
  for (size_t i = nodes.size(); i--;) {
    if (cut->outputs[i].out_edges().empty()) {
      nodes[i].del_node();
    }
  }
  return true;
}
}  // namespace livehd::bsyn
