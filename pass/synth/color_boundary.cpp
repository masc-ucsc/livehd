// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "color_boundary.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "affine_amount.hpp"
#include "bit_facts.hpp"
#include "bit_sources.hpp"
#include "cell.hpp"
#include "inline_sub.hpp"
#include "node_util.hpp"
#include "state_sweep.hpp"

namespace livehd::synth {
namespace gu = livehd::graph_util;

namespace {
constexpr int kMaxWidth = 1 << 20;
constexpr hhds::Port_id kShiftAmount = 1;  // b on SHL and SRA

int color_of(const hhds::Node_class& n) { return gu::has_color(n) ? gu::color_of(n) : 0; }

// A combinational cell whose output is a plain data value.
bool data_cell(const hhds::Node_class& n) {
  if (n.is_invalid() || gu::is_builtin_node(n)) {
    return false;
  }
  const auto op = gu::type_op_of(n);
  return Ntype::is_comb(op) && op != Ntype_op::Sub && op != Ntype_op::Clock_cell && op != Ntype_op::Memory;
}

// A pin that may be handed the rebuilt value: an operand of a combinational cell or a register's D. The amount of a word
// select keeps its driver (the blaster recognizes it by its cells), and so does every clock, reset, enable, instance and
// memory pin.
bool data_reader(const hhds::Pin_class& sink) {
  const auto n = sink.get_master_node();
  const auto op = gu::type_op_of(n);
  if (op == Ntype_op::Flop) {
    static const auto din = Ntype::get_sink_pid(Ntype_op::Flop, "din");
    return sink.get_port_id() == din;
  }
  if (!data_cell(n)) {
    return false;
  }
  if ((op == Ntype_op::SHL || op == Ntype_op::SRA) && sink.get_port_id() == kShiftAmount) {
    return !affine_chain(sink.get_driver_pin());
  }
  return true;
}

// What the cells of one color read of a value that is made outside of it.
struct Crossing {
  struct Reader {
    hhds::Pin_class sink;
    int lo, hi;  // the bits it looks at
  };
  // The bits that are read, from the lowest on, each piece within one run of the value's sources.
  struct Piece {
    int lo, hi;
    size_t run;
    bool take;  // from where they come from, and not from the value
  };
  size_t value;
  std::vector<Reader> readers;
  std::vector<Piece> pieces;
};

// `value` for the cells of `color`, put together from its pieces. A bit that nothing reads is 0.
hhds::Pin_class rewired(hhds::Graph& g, const hhds::Pin_class& value, const bit_sources::Runs& runs, const std::vector<Crossing::Piece>& pieces, int color) {
  const auto mine = [&](const hhds::Pin_class& made) {
    if (color != 0) {
      gu::set_color(made.get_master_node(), color);
    }
    return made;
  };
  const auto window = [&](const hhds::Pin_class& from, int at, int width) {
    if (at == 0 && width == gu::bits_of(from) && gu::is_unsign(from)) {
      return from;
    }
    const auto bits = gu::create_get_mask(g, from, at, at + width).create_driver_pin(0);
    gu::set_ubits(bits, width);
    return mine(bits);
  };
  const int width = gu::bits_of(value);
  const bool unsign = gu::is_unsign(value);
  std::vector<std::pair<hhds::Pin_class, int>> lanes;  // the lowest first, with their widths
  std::string known;                                   // the bits of the constant lane on top of them, the lowest first
  int next = 0;
  const auto constant = [&](bool as_unsigned) {
    const auto size = static_cast<int>(known.size());
    std::ranges::reverse(known);
    lanes.emplace_back(gu::create_const(g, *Dlop::from_binary(known, as_unsigned)), size);
    known.clear();
  };
  const auto lane = [&](const hhds::Pin_class& bits, int size) {
    if (!known.empty()) {
      constant(true);
    }
    lanes.emplace_back(bits, size);
    next += size;
  };
  for (size_t i = 0; i < pieces.size(); ++i) {
    const auto [lo, hi, r, take] = pieces[i];
    const auto& run = runs[r];
    known.append(static_cast<size_t>(lo - next), '0');
    next = lo;
    if (!take) {
      int end = hi;
      while (i + 1 < pieces.size() && !pieces[i + 1].take && pieces[i + 1].lo == end) {
        end = pieces[++i].hi;
      }
      lane(window(value, lo, end - lo), end - lo);
    } else if (run.from.is_invalid()) {
      known.append(static_cast<size_t>(hi - lo), run.at != 0 ? '1' : '0');
      next = hi;
    } else if (!run.repeat) {
      lane(window(run.from, run.source(lo), hi - lo), hi - lo);
    } else {  // a lane fills up with copies of the sign of its value, here its only bit
      lane(mine(gu::fit_to_port(g, window(run.from, run.at, 1), 1, true)), hi - lo);
    }
  }
  known.append(static_cast<size_t>(width - next), '0');
  if (lanes.empty()) {
    constant(unsign);
    return lanes.front().first;
  }
  if (!known.empty()) {
    constant(true);
  }
  auto whole = lanes.front().first;
  if (lanes.size() > 1 || !gu::is_unsign(whole)) {
    auto node = gu::create_typed_node(g, Ntype_op::Concat);
    for (size_t i = 0; i < lanes.size(); ++i) {  // the highest lane has the lowest ports
      const auto port = static_cast<hhds::Port_id>(2 * (lanes.size() - 1 - i));
      lanes[i].first.connect_sink(node.create_sink_pin(port));
      gu::create_const(g, *Dlop::create_integer(lanes[i].second)).connect_sink(node.create_sink_pin(port + 1));
    }
    whole = node.create_driver_pin(0);
    gu::set_ubits(whole, width);
    mine(whole);
  }
  return unsign ? whole : mine(gu::fit_to_port(g, whole, width, true));
}

// Which pieces of `crossings`, all that one color reads, it has to read from where they come from: constants, and bits that
// reach it in more than one place or are made in it.
void take_known(std::vector<Crossing>& crossings, const std::vector<hhds::Pin_class>& values, const std::vector<bit_sources::Runs>& runs, int color) {
  absl::flat_hash_map<hhds::Pin_class, size_t> carried;  // values with bits that another one passes on
  for (const auto& c : crossings) {
    for (const auto& piece : c.pieces) {
      if (const auto& from = runs[c.value][piece.run].from; !from.is_invalid() && from != values[c.value]) {
        carried.try_emplace(from, carried.size());
      }
    }
  }
  struct Place {  // where bits [lo, hi) of a carried value reach this color
    size_t from;
    int lo, hi;
    size_t crossing, piece;
  };
  std::vector<Place> places;
  for (size_t c = 0; c < crossings.size(); ++c) {
    for (size_t p = 0; p < crossings[c].pieces.size(); ++p) {
      auto& piece = crossings[c].pieces[p];
      const auto& run = runs[crossings[c].value][piece.run];
      if (run.from.is_invalid()) {
        piece.take = true;
      } else if (const auto from = carried.find(run.from); from != carried.end()) {
        const bool made_here = !gu::is_graph_input_pin(run.from) && color_of(run.from.get_master_node()) == color;
        piece.take = made_here || (run.repeat && piece.hi - piece.lo > 1);
        places.push_back({.from = from->second, .lo = run.source(piece.lo), .hi = run.source(piece.hi - 1) + 1, .crossing = c, .piece = p});
      }
    }
  }
  // In this order a place overlaps another one when the next begins before it ends, or it begins before an earlier one ends.
  std::ranges::sort(places, {}, [](const Place& p) { return std::tuple{p.from, p.lo, p.hi, p.crossing, p.piece}; });
  int end = 0;
  for (size_t i = 0; i < places.size(); ++i) {
    const auto& p = places[i];
    const bool first = i == 0 || places[i - 1].from != p.from, last = i + 1 == places.size() || places[i + 1].from != p.from;
    if (auto& c = crossings[p.crossing]; (!first && p.lo < end) || (!last && places[i + 1].lo < p.hi)) {
      auto& piece = c.pieces[p.piece];
      piece.take = piece.take || runs[c.value][piece.run].from != values[c.value];
    }
    end = first ? p.hi : std::max(end, p.hi);
  }
}

// A region reads the values of other colors as free inputs. So a bit that is constant is read as a constant, and one that
// reaches the color twice is read once. The next state of a wide record, made in another color, is the old state but for one
// field: a color that sees two unrelated words there builds a multiplexer per bit, most of them between a signal and itself.
void read_sources(hhds::Graph& g, Color_boundary_stats& stats) {
  std::vector<hhds::Pin_class> values;
  absl::flat_hash_map<hhds::Pin_class, size_t> number;
  std::map<int, std::vector<Crossing>> colors;
  absl::flat_hash_map<std::pair<int, hhds::Pin_class>, size_t> index;
  for (auto node : g.body().nodes()) {
    if (!data_cell(node) && gu::type_op_of(node) != Ntype_op::Flop) {
      continue;
    }
    const int color = color_of(node);
    for (const auto& sink : node.inp_sorted_pins()) {
      if (!data_reader(sink)) {
        continue;
      }
      for (const auto& value : sink.get_driver_pins()) {
        const int width = value.is_const() ? 0 : gu::bits_of(value);
        if (width <= 0 || width > kMaxWidth || (!gu::is_graph_input_pin(value) && color_of(value.get_master_node()) == color)) {
          continue;
        }
        auto& crossings = colors[color];
        const auto [it, fresh] = index.try_emplace(std::pair{color, value}, crossings.size());
        if (fresh) {
          const auto [n, first] = number.try_emplace(value, values.size());
          if (first) {
            values.push_back(value);
          }
          crossings.push_back({.value = n->second, .readers = {}, .pieces = {}});
        }
        Crossing::Reader reader{.sink = sink, .lo = 0, .hi = width};
        if (const auto range = gu::type_op_of(node) == Ntype_op::Get_mask ? gu::bit_range(node) : std::nullopt) {
          reader.lo = std::min(range->first, width - 1);  // above the width is the sign, or nothing
          reader.hi = std::clamp(range->second, reader.lo + 1, width);
        }
        crossings[it->second].readers.push_back(reader);
      }
    }
  }
  bit_facts::Facts facts;
  bit_sources::Sources sources(facts);
  std::vector<bit_sources::Runs> runs;
  runs.reserve(values.size());
  bool any = false;
  for (const auto& value : values) {
    runs.push_back(sources.of(value, gu::bits_of(value)));
    any = any || runs.back().size() > 1 || runs.back().front().from != value;
  }
  const auto read = any ? read_bits(&g, values) : std::nullopt;
  if (!read) {
    return;
  }
  // Every rewrite keeps every value, so what holds on the unmodified graph holds for all of them together.
  for (auto& [color, crossings] : colors) {
    for (auto& c : crossings) {
      std::vector<std::pair<int, int>> windows;
      for (const auto& reader : c.readers) {
        windows.emplace_back(reader.lo, reader.hi);
      }
      std::ranges::sort(windows);
      size_t run = 0;
      for (int done = 0; const auto& window : windows) {
        for (int bit = std::max(window.first, done); bit < window.second; ++bit) {
          while (runs[c.value][run].lo + runs[c.value][run].width <= bit) {
            ++run;
          }
          if (!(*read)[c.value][static_cast<size_t>(bit)]) {
            continue;
          }
          if (!c.pieces.empty() && c.pieces.back().run == run && c.pieces.back().hi == bit) {
            ++c.pieces.back().hi;
          } else {
            c.pieces.push_back({.lo = bit, .hi = bit + 1, .run = run, .take = false});
          }
        }
        done = std::max(done, window.second);
      }
    }
    take_known(crossings, values, runs, color);
    for (const auto& c : crossings) {
      const auto& value = values[c.value];
      std::vector<size_t> taken{0};  // before each piece
      uint64_t constants = 0, wires = 0;
      for (const auto& piece : c.pieces) {
        taken.push_back(taken.back() + (piece.take ? 1 : 0));
        (runs[c.value][piece.run].from.is_invalid() ? constants : wires) += piece.take ? static_cast<uint64_t>(piece.hi - piece.lo) : 0;
      }
      if (taken.back() == 0) {
        continue;
      }
      stats.constant_values += constants > 0 ? 1 : 0;
      stats.constant_bits += constants;
      stats.wire_values += wires > 0 ? 1 : 0;
      stats.wire_bits += wires;
      const auto whole = rewired(g, value, runs[c.value], c.pieces, color);
      for (const auto& reader : c.readers) {
        const auto from = std::ranges::upper_bound(c.pieces, reader.lo, {}, &Crossing::Piece::hi) - c.pieces.begin();
        const auto to = std::ranges::lower_bound(c.pieces, reader.hi, {}, &Crossing::Piece::lo) - c.pieces.begin();
        if (from < to && taken[static_cast<size_t>(to)] > taken[static_cast<size_t>(from)]) {
          reader.sink.del_sink(value);
          whole.connect_sink(reader.sink);
        }
      }
    }
  }
}

// `node` with its operand `from` replaced by `to`, as a cell of `color`.
hhds::Pin_class copy_link(hhds::Graph& g, const hhds::Pin_class& link, const hhds::Pin_class& from, const hhds::Pin_class& to, int color) {
  const auto node = link.get_master_node();
  auto twin = gu::create_typed_node(g, gu::type_op_of(node));
  gu::set_color(twin, color);
  for (const auto& sink : node.inp_pins_snapshot()) {
    for (const auto& drv : sink.get_driver_pins()) {
      (drv == from ? to : drv).connect_sink(twin.create_sink_pin(sink.get_port_id()));
    }
  }
  auto out = twin.create_driver_pin(link.get_port_id());
  if (gu::is_unsign(link)) {
    gu::set_ubits(out, gu::bits_of(link));
  } else {
    gu::set_sbits(out, gu::bits_of(link));
  }
  return out;
}

void localize_amounts(hhds::Graph& g, Color_boundary_stats& stats) {
  std::vector<hhds::Pin_class> amounts;
  for (auto node : g.body().nodes()) {
    if (const auto op = gu::type_op_of(node); (op == Ntype_op::SHL || op == Ntype_op::SRA) && color_of(node) != 0) {
      // Constant shifts can themselves be links retired below.
      const auto sink = node.try_get_sink_pin(kShiftAmount);
      if (!sink.is_invalid() && sink.has_driver() && !sink.get_driver_pin().is_const()) {
        amounts.push_back(sink);
      }
    }
  }
  absl::flat_hash_map<std::pair<hhds::Pin_class, int>, hhds::Pin_class> copies;  // one per reading color
  for (auto sink : amounts) {
    const auto amount = sink.get_driver_pin();
    const int color = color_of(sink.get_master_node());
    const auto chain = affine_chain(amount);
    if (!chain || std::ranges::all_of(chain->links, [&](const auto& l) { return color_of(l.first) == color; })) {
      continue;
    }
    auto from = chain->index, to = chain->index;
    for (const auto& [node, link] : chain->links) {
      if (to != from || color_of(node) != color) {
        auto& copy = copies[{link, color}];
        if (copy.is_invalid()) {
          copy = copy_link(g, link, from, to, color);
          ++stats.amount_cells;
        }
        to = copy;
      } else {
        to = link;
      }
      from = link;
    }
    sink.del_sink(amount);
    to.connect_sink(sink);
    // A boundary mask may have been the last reader of another color's
    // sum. Leaving the old chain exports the sum even after localization.
    for (auto it = chain->links.rbegin(); it != chain->links.rend(); ++it) {
      auto link = it->first;
      if (link.has_out_edges()) {
        break;
      }
      link.del_node();
    }
  }
}
}  // namespace

Color_boundary_stats trim_color_boundaries(hhds::Graph* graph) {
  Color_boundary_stats stats;
  if (graph == nullptr) {
    return stats;
  }
  bool colored = false;
  for (auto node : graph->body().nodes()) {
    if (color_of(node) != 0) {
      colored = true;
      break;
    }
  }
  if (!colored) {
    return stats;  // one region: nothing crosses
  }
  localize_amounts(*graph, stats);
  read_sources(*graph, stats);
  if (const auto unread = mask_unread_color_outputs(graph)) {
    stats.unread_values = unread->values;
    stats.unread_bits = unread->bits;
  }
  return stats;
}

}  // namespace livehd::synth
