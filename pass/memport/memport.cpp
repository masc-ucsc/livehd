// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "memport.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "attr_carry.hpp"
#include "diag.hpp"
#include "memory_view.hpp"
#include "node_util.hpp"
#include "port_reach.hpp"
#include "property_types.hpp"
#include "prove.hpp"
#include "same_value.hpp"

namespace livehd::memport {
namespace {

namespace gu = livehd::graph_util;
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;
using Budget = gu::Memory_port_budget;
using Sources = gu::Memory_port_sources;
using Verdict = livehd::formal::Verdict;

constexpr std::string_view kPass = "pass.memport";

// Three-valued: a question the prover did not settle is not an answer.
enum class Answer : uint8_t { no, unknown, yes };

Answer answer_of(Verdict v) { return v == Verdict::Proven ? Answer::yes : v == Verdict::Refuted ? Answer::no : Answer::unknown; }

// The bits of an unsigned value; a negative constant keeps its sign bit.
int width_of(const Pin& p) {
  if (!p.is_const()) {
    return std::max(1, gu::real_width(p));
  }
  const auto& v = gu::const_of(p);
  return std::max(1, static_cast<int>(v.get_signed_bits()) - (v.is_negative() ? 0 : 1));
}

// Cells of a rebuilt port take the source and color of their memory.
struct Build {
  hhds::Graph& g;
  Node mem;

  Node node(Ntype_op op) {
    auto n = gu::create_typed_node(g, op);
    if (gu::has_color(mem)) {
      gu::set_color(n, gu::color_of(mem));
    }
    gu::carry_srcid(mem, n);
    return n;
  }
  static Pin output(const Node& n, int width) {
    auto p = n.create_driver_pin(0);
    gu::set_ubits(p, width);
    return p;
  }
  Pin number(int64_t v) { return gu::create_const(g, *Dlop::create_integer(v)); }
  Pin ones(int width) { return gu::create_const(g, *Dlop::get_mask_value(width)); }
  Pin binary(Ntype_op op, const Pin& a, const Pin& b, int width) {
    auto n = node(op);
    a.connect_sink(gu::setup_sink_pid(n, 0));
    b.connect_sink(gu::setup_sink_pid(n, 0));  // a banked op: each call appends an operand
    return output(n, width);
  }
  Pin both(const Pin& a, const Pin& b, int width) { return binary(Ntype_op::And, a, b, width); }
  Pin either(const Pin& a, const Pin& b, int width) { return binary(Ntype_op::Or, a, b, width); }
  Pin invert(const Pin& a, int width) { return binary(Ntype_op::Xor, a, ones(width), width); }
  // Nonzero, as one unsigned bit.
  Pin boolean(const Pin& a) {
    if (a.is_const()) {
      return number(gu::const_of(a).is_known_zero() ? 0 : 1);
    }
    if (width_of(a) == 1 && gu::is_unsign(a)) {
      return a;
    }
    auto n = node(Ntype_op::Ror);
    a.connect_sink(gu::setup_sink_pid(n, 0));
    return output(n, 1);
  }
  Pin slice(const Pin& a, int lo, int width) {
    if (a.is_const()) {
      return gu::create_const(g, *gu::const_of(a).get_mask_op_opt(lo, lo + width));
    }
    if (gu::is_unsign(a) && lo >= width_of(a)) {
      return number(0);
    }
    if (gu::is_unsign(a) && lo == 0 && width >= width_of(a)) {
      return a;
    }
    // A lane of a value that was only moved there is the value itself.
    if (!gu::is_graph_input_pin(a) && lo + width <= width_of(a)) {
      const auto from = a.get_master_node();
      if (gu::type_op_of(from) == Ntype_op::Concat) {
        for (const auto& lane : gu::concat_lanes(from)) {
          if (lo >= lane.offset && lo + width <= lane.offset + lane.width) {
            return slice(lane.value, lo - static_cast<int>(lane.offset), width);
          }
        }
      } else if (gu::type_op_of(from) == Ntype_op::SHL) {
        const auto value = gu::get_driver_of_sink_name(from, "a"), by = gu::get_driver_of_sink_name(from, "b");
        if (by.is_const() && gu::const_of(by).is_just_i64() && gu::const_of(by).to_just_i64() <= lo) {
          return slice(value, lo - static_cast<int>(gu::const_of(by).to_just_i64()), width);
        }
      }
    }
    auto n = gu::create_get_mask(g, a, lo, lo + width);
    if (gu::has_color(mem)) {
      gu::set_color(n, gu::color_of(mem));
    }
    gu::carry_srcid(mem, n);
    return output(n, width);
  }
  // `s` ? b : a.
  Pin mux(const Pin& s, const Pin& a, const Pin& b, int width) {
    if (a == b) {
      return a;
    }
    if (s.is_const()) {
      return gu::const_of(s).is_known_zero() ? a : b;
    }
    auto n = node(Ntype_op::Mux);
    s.connect_sink(gu::setup_sink_pid(n, 0));
    a.connect_sink(gu::setup_sink_pid(n, 1));
    b.connect_sink(gu::setup_sink_pid(n, 2));
    return output(n, width);
  }
  // lanes are least significant first: (value, width).
  Pin concat(const std::vector<std::pair<Pin, int>>& lanes) {
    if (lanes.size() == 1) {
      return lanes.front().first;
    }
    auto n = node(Ntype_op::Concat);
    int total = 0;
    for (size_t i = 0; i < lanes.size(); ++i) {
      const auto& [value, w] = lanes[lanes.size() - 1 - i];
      value.connect_sink(gu::setup_sink_pid(n, static_cast<hhds::Port_id>(2 * i)));
      number(w).connect_sink(gu::setup_sink_pid(n, static_cast<hhds::Port_id>(2 * i + 1)));
      total += w;
    }
    return output(n, total);
  }
};

// The lanes `en` can ever enable, read off its structure (true = maybe). The
// enable of a whole-entry write is one condition: any of its bits enables it.
std::vector<bool> possible_lanes(const Pin& en, int lanes, int depth = 8) {
  std::vector<bool> all(static_cast<size_t>(lanes), true);
  if (en.is_invalid() || depth == 0) {
    return all;
  }
  if (lanes == 1 && width_of(en) > 1) {
    all[0] = !en.is_const() || !gu::const_of(en).is_known_zero();
    return all;
  }
  if (en.is_const()) {
    const auto& v = gu::const_of(en);
    if (!v.has_unknowns()) {
      for (int l = 0; l < lanes; ++l) {
        all[l] = v.bit_test(l);
      }
    }
    return all;
  }
  for (int l = width_of(en); gu::is_unsign(en) && l < lanes; ++l) {
    all[l] = false;
  }
  if (gu::is_graph_input_pin(en)) {
    return all;
  }
  const auto node = en.get_master_node();
  const auto op = gu::type_op_of(node);
  const auto merge = [&](const Pin& p, bool any) {
    const auto part = possible_lanes(p, lanes, depth - 1);
    for (int l = 0; l < lanes; ++l) {
      all[l] = any ? all[l] || part[l] : all[l] && part[l];
    }
  };
  if (op == Ntype_op::And) {
    for (const auto& sink : node.inp_sorted_pins()) {
      merge(sink.get_driver_pin(), false);
    }
  } else if (op == Ntype_op::Or || op == Ntype_op::Mux) {
    std::fill(all.begin(), all.end(), false);
    for (const auto& sink : node.inp_sorted_pins()) {
      if (op == Ntype_op::Or || sink.get_port_id() != 0) {
        merge(sink.get_driver_pin(), true);
      }
    }
  } else if (op == Ntype_op::Concat) {
    std::fill(all.begin(), all.end(), false);
    for (const auto& lane : gu::concat_lanes(node)) {
      const auto part = possible_lanes(lane.value, static_cast<int>(lane.width), depth - 1);
      for (int l = 0; l < static_cast<int>(lane.width); ++l) {
        if (const auto at = static_cast<int>(lane.offset) + l; at < lanes) {
          all[at] = part[l];
        }
      }
    }
  }
  return all;
}

bool overlap(const std::vector<bool>& a, const std::vector<bool>& b) {
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i] && b[i]) {
      return true;
    }
  }
  return false;
}

// TRUE when one of the two conditions always holds: an `if` and its `else`, or
// a write with no condition. Read off the structure; a condition is nonzero.
bool one_always_holds(const Pin& a, const Pin& b) {
  const auto truth = [](Pin p) {
    while (!p.is_const() && !gu::is_graph_input_pin(p) && gu::type_op_of(p.get_master_node()) == Ntype_op::Ror) {
      p = p.get_master_node().inp_sorted_pins().front().get_driver_pin();
    }
    return p;
  };
  // `x` when `p` is `x == 0` or, for one bit, `x ^ 1`.
  const auto negated = [](const Pin& p) -> Pin {
    if (p.is_const() || gu::is_graph_input_pin(p)) {
      return {};
    }
    const auto op = gu::type_op_of(p.get_master_node());
    if (op != Ntype_op::EQ && op != Ntype_op::Xor) {
      return {};
    }
    std::vector<Pin> consts, values;
    for (const auto& sink : p.get_master_node().inp_sorted_pins()) {
      for (const auto& d : sink.get_driver_pins()) {
        (d.is_const() ? consts : values).push_back(d);
      }
    }
    if (consts.size() != 1 || values.size() != 1) {
      return {};
    }
    const auto& c = gu::const_of(consts.front());
    if (op == Ntype_op::EQ) {
      return c.is_known_zero() ? values.front() : Pin{};
    }
    return width_of(values.front()) == 1 && gu::is_unsign(values.front()) && c.is_just_i64() && c.to_just_i64() == 1 ? values.front() : Pin{};
  };
  const auto one = [&](const Pin& p, const Pin& q) {
    if (p.is_const() && !gu::const_of(p).has_unknowns() && !gu::const_of(p).is_known_zero()) {
      return true;
    }
    const auto n = negated(truth(p));
    return !n.is_invalid() && gu::same_value(truth(n), truth(q), 8, false);
  };
  return one(a, b) || one(b, a);
}

// One access of the source: a read or a write of the cell being rebuilt.
struct Access {
  bool write = false;
  bool sync = false;  // a read registered inside the cell
  Pin addr, din, enable, clock;
  std::vector<int> blocks;  // the blocks of the old cell it came from
  int read = -1;            // its ordinal among the old reads
};

// A row of a (read x write) matrix, one bit per write.
using Row = std::vector<bool>;

struct Port_plan {
  std::vector<int> reads, writes;  // access ordinals; both = a read-write port
};

struct Cell {
  hhds::Graph& g;
  Node mem;
  gu::Memory_view view;
  Build build;
  int lanes = 1, lane_width = 0;
  std::vector<Access> reads, writes;
  std::vector<Row> fwd, undef;  // [read][write]

  Cell(hhds::Graph& graph, const Node& node) : g(graph), mem(node), view(gu::memory_view(node)), build{graph, node} {}

  // A cell with symbolic geometry or matrices keeps its ports.
  bool decode() {
    if (view.is_array() || view.bits <= 0 || view.bits > std::numeric_limits<int>::max() || view.size <= 0 || view.bits % view.wensize != 0) {
      return false;
    }
    lanes = static_cast<int>(view.wensize);
    lane_width = static_cast<int>(view.bits / view.wensize);
    for (const auto& port : view.reads) {
      reads.push_back({false, port.sync, port.addr, {}, port.enable, port.clock, {port.block}, port.ordinal});
    }
    for (const auto& port : view.writes) {
      if (port.din.is_invalid()) {
        return false;
      }
      writes.push_back({true, false, port.addr, port.din, port.enable, port.clock, {port.block}, -1});
    }
    for (auto* accesses : {&reads, &writes}) {
      for (auto& a : *accesses) {
        if (a.enable.is_invalid()) {
          a.enable = a.write ? build.ones(lanes) : build.number(1);
        }
      }
    }
    fwd.assign(reads.size(), Row(writes.size()));
    undef = fwd;
    for (size_t r = 0; r < reads.size(); ++r) {
      for (size_t w = 0; w < writes.size(); ++w) {
        const auto f = gu::Memory_view::matrix_bit(view.fwd, r * writes.size() + w);
        const auto u = gu::Memory_view::matrix_bit(view.undef, r * writes.size() + w);
        if (!f || !u) {
          return false;
        }
        fwd[r][w] = *f;
        undef[r][w] = *u;
      }
    }
    return true;
  }

  [[nodiscard]] std::string name() const {
    const auto n = gu::node_name_of(mem);
    return n.empty() ? gu::default_instance_name(mem) : std::string(n);
  }

  // The write that does `early` and then `late` when both hold: `late` wins a
  // lane both enable. Exact while the two never hold at different addresses.
  Access join_writes(const Access& early, const Access& late, bool same_row) {
    Access out = early;
    const auto early_may = possible_lanes(early.enable, lanes);
    const auto late_may = possible_lanes(late.enable, lanes);
    const auto source_of = [&](int l) { return !late_may[l] ? 0 : !early_may[l] ? 1 : 2; };  // early, late, chosen by the enable
    const int bits = lanes * lane_width;
    if (same_row || early.addr == late.addr) {
      out.addr = early.addr;
    } else {
      out.addr = build.mux(build.boolean(late.enable), early.addr, late.addr, std::max(width_of(early.addr), width_of(late.addr)));
    }
    std::vector<std::pair<Pin, int>> parts;
    for (int l = 0; l < lanes;) {
      const int source = source_of(l);
      int end = l + 1;
      while (source != 2 && end < lanes && source_of(end) == source) {
        ++end;
      }
      const int lo = l * lane_width, w = (end - l) * lane_width;
      const auto cut = [&](const Pin& p) { return w == bits ? p : build.slice(p, lo, w); };
      if (source == 0) {
        parts.emplace_back(cut(early.din), w);
      } else if (source == 1) {
        parts.emplace_back(cut(late.din), w);
      } else {
        const auto pick = lanes == 1 ? build.boolean(late.enable) : build.slice(late.enable, l, 1);
        parts.emplace_back(build.mux(pick, cut(early.din), cut(late.din), w), w);
      }
      l = end;
    }
    out.din = build.concat(parts);
    if (lanes != 1) {
      out.enable = build.either(early.enable, late.enable, lanes);
    } else if (one_always_holds(early.enable, late.enable)) {
      out.enable = build.number(1);
    } else {
      out.enable = build.either(build.boolean(early.enable), build.boolean(late.enable), 1);
    }
    out.blocks.insert(out.blocks.end(), late.blocks.begin(), late.blocks.end());
    return out;
  }

  // Two writes at the same address are one masked write: the lanes of the later
  // one win. Structure decides, so every compile of one source agrees. The
  // earlier write moves to the place of the later one, which is exact when no
  // write in between can touch its lanes of that row, and when every read sees
  // the two the same way. A write at a constant address is the logic of one
  // entry, not a port: a merge of two that share a lane puts a data mux before
  // the entry, so it is done only to fit a declared port count, or when it
  // leaves the entry with no enable (an `if` and its `else`).
  size_t merge_rows() {
    size_t merged = 0;
    const auto columns = [&](size_t a, size_t b) {
      for (size_t r = 0; r < reads.size(); ++r) {
        if (fwd[r][a] != fwd[r][b] || undef[r][a] != undef[r][b]) {
          return false;
        }
      }
      return true;
    };
    const auto apart = [&](const Access& a, const Access& b) {
      if (a.addr.is_const() && b.addr.is_const()) {
        const auto &x = gu::const_of(a.addr), &y = gu::const_of(b.addr);
        if (!x.has_unknowns() && !y.has_unknowns()) {
          return !x.is_known_eq(y);
        }
      }
      return !overlap(possible_lanes(a.enable, lanes), possible_lanes(b.enable, lanes));
    };
    // Constant addresses (one write per entry) are matched by value.
    std::map<std::string, std::vector<size_t>> fixed;
    std::vector<size_t> computed;
    std::vector<bool> gone(writes.size(), false);
    for (size_t b = 0; b < writes.size(); ++b) {
      auto& peers = writes[b].addr.is_const() ? fixed[gu::const_of(writes[b].addr).to_pyrope()] : computed;
      for (auto it = peers.rbegin(); it != peers.rend(); ++it) {
        const auto a = *it;
        if (gone[a] || writes[a].clock != writes[b].clock || !gu::same_value(writes[a].addr, writes[b].addr, 8, false) || !columns(a, b)) {
          continue;
        }
        if (writes[b].addr.is_const() && !view.spec.ports && overlap(possible_lanes(writes[a].enable, lanes), possible_lanes(writes[b].enable, lanes))
            && (lanes != 1 || !one_always_holds(writes[a].enable, writes[b].enable))) {
          break;
        }
        bool clear = true;
        for (size_t m = a + 1; m < b && clear; ++m) {
          clear = gone[m] || apart(writes[a], writes[m]);
        }
        if (!clear) {
          break;  // an older write of the row would also pass this one
        }
        writes[b] = join_writes(writes[a], writes[b], true);
        gone[a] = true;
        ++merged;
      }
      peers.push_back(b);
    }
    if (merged == 0) {
      return 0;
    }
    for (size_t w = writes.size(); w-- > 0;) {
      if (!gone[w]) {
        continue;
      }
      writes.erase(writes.begin() + static_cast<std::ptrdiff_t>(w));
      for (auto* matrix : {&fwd, &undef}) {
        for (auto& row : *matrix) {
          row.erase(row.begin() + static_cast<std::ptrdiff_t>(w));
        }
      }
    }
    return merged;
  }

  // One read per access and one port per write, as decoded.
  void rebuild_unshared() {
    std::vector<Port_plan> plan;
    for (size_t w = 0; w < writes.size(); ++w) {
      plan.push_back({{}, {static_cast<int>(w)}});
    }
    for (size_t r = 0; r < reads.size(); ++r) {
      plan.push_back({{static_cast<int>(r)}, {}});
    }
    rebuild(plan, {}, {}, view.spec);
  }

  // Replaces the cell by one with the ports of `plan`. `apart[r][w]` marks a
  // read and a write that are never active together; `ordered(a, b)` tells
  // that write `a` cannot be overwritten by write `b` in one cycle.
  void rebuild(const std::vector<Port_plan>& plan, const std::vector<Row>& apart, const std::function<bool(size_t, size_t)>& ordered,
               const gu::Memory_spec& spec) {
    // Write priority is the block order. A port with several writes sits at the
    // place of its last one; an earlier access of a port that moved past a
    // write it should lose to gives up the lanes that write takes.
    std::vector<const Port_plan*> write_ports, read_ports;
    for (const auto& port : plan) {
      if (!port.writes.empty()) {
        write_ports.push_back(&port);
      }
      if (!port.reads.empty()) {
        read_ports.push_back(&port);
      }
    }
    std::ranges::stable_sort(write_ports, {}, [](const Port_plan* p) { return p->writes.back(); });
    std::ranges::stable_sort(read_ports, {}, [](const Port_plan* p) { return p->reads.front(); });
    std::vector<size_t> place(writes.size());
    for (size_t p = 0; p < write_ports.size(); ++p) {
      for (const auto w : write_ports[p]->writes) {
        place[static_cast<size_t>(w)] = p;
      }
    }
    std::vector<Access> gated = writes;
    for (size_t a = 0; a < writes.size(); ++a) {
      for (size_t b = a + 1; b < writes.size(); ++b) {
        if (place[a] <= place[b] || (ordered && ordered(a, b))) {
          continue;
        }
        const auto hit = build.binary(Ntype_op::EQ, writes[a].addr, writes[b].addr, 1);
        const auto taken = lanes == 1 ? build.both(hit, build.boolean(writes[b].enable), 1) : build.mux(hit, build.number(0), writes[b].enable, lanes);
        const auto enable = lanes == 1 ? build.boolean(gated[a].enable) : gated[a].enable;
        gated[a].enable = build.both(enable, build.invert(taken, lanes), lanes);
      }
    }

    std::vector<Access> new_writes, new_reads;
    for (const auto* port : write_ports) {
      auto joined = gated[static_cast<size_t>(port->writes.front())];
      for (size_t i = 1; i < port->writes.size(); ++i) {
        const auto& next = gated[static_cast<size_t>(port->writes[i])];
        joined = join_writes(joined, next, gu::same_value(joined.addr, next.addr, 8, false));
      }
      new_writes.push_back(std::move(joined));
    }
    for (const auto* port : read_ports) {
      auto joined = reads[static_cast<size_t>(port->reads.front())];
      for (size_t i = 1; i < port->reads.size(); ++i) {
        const auto& next = reads[static_cast<size_t>(port->reads[i])];
        if (!gu::same_value(joined.addr, next.addr, 8, false)) {
          joined.addr = build.mux(build.boolean(next.enable), joined.addr, next.addr, std::max(width_of(joined.addr), width_of(next.addr)));
        }
        joined.enable = build.either(build.boolean(joined.enable), build.boolean(next.enable), 1);
        joined.blocks.insert(joined.blocks.end(), next.blocks.begin(), next.blocks.end());
      }
      new_reads.push_back(std::move(joined));
    }
    // A read-write port has ONE address pin. The read enable selects it: the
    // write enable may depend on the data another port reads.
    for (size_t r = 0; r < read_ports.size(); ++r) {
      if (read_ports[r]->writes.empty()) {
        continue;
      }
      auto& read = new_reads[r];
      auto& write = new_writes[place[static_cast<size_t>(read_ports[r]->writes.front())]];
      if (!gu::same_value(read.addr, write.addr, 8, false)) {
        read.addr = build.mux(build.boolean(read.enable), write.addr, read.addr, std::max(width_of(read.addr), width_of(write.addr)));
      }
      write.addr = read.addr;
    }

    // The cell forwards a write to a read port or it does not. Where the
    // accesses of the port disagree, or where the forwarded writes would not be
    // the first ones (the only order the cell's consumers model), the port
    // reads the stored entry and each access gets its own bypass.
    const size_t nr = new_reads.size(), nw = new_writes.size();
    std::vector<Row> new_fwd(nr, Row(nw)), new_undef = new_fwd;
    std::vector<bool> bypass(nr, false);
    for (size_t r = 0; r < nr; ++r) {
      for (size_t w = 0; w < nw; ++w) {
        size_t together = 0, forwarded = 0, undefined = 0;
        for (const auto rr : read_ports[r]->reads) {
          for (const auto ww : write_ports[w]->writes) {
            if (!apart.empty() && apart[static_cast<size_t>(rr)][static_cast<size_t>(ww)]) {
              continue;
            }
            ++together;
            forwarded += fwd[static_cast<size_t>(rr)][static_cast<size_t>(ww)];
            undefined += undef[static_cast<size_t>(rr)][static_cast<size_t>(ww)];
          }
        }
        new_fwd[r][w] = together > 0 && forwarded == together;
        new_undef[r][w] = together > 0 && undefined == together;
        bypass[r] = bypass[r] || (forwarded != 0 && forwarded != together);
      }
      const bool shared = read_ports[r]->reads.size() > 1 || !apart.empty();
      if (shared && !std::ranges::is_sorted(new_fwd[r], std::greater<bool>{})) {
        bypass[r] = true;
      }
      if (bypass[r]) {
        std::fill(new_fwd[r].begin(), new_fwd[r].end(), false);
      }
    }

    auto result = build.node(Ntype_op::Memory);
    gu::carry_node_attrs(mem, result);
    gu::carry_srcid(mem, result);
    const auto pid_of = [](std::string_view name) { return Ntype::get_sink_pid(Ntype_op::Memory, name); };
    for (const auto& sink : mem.inp_pins_snapshot()) {  // the pins of the cell, not of a port
      const auto pid = sink.get_port_id();
      const auto off = pid % Ntype::Memory_port_stride;
      if (off == pid_of("addr") || off == pid_of("clock_pin") || off == pid_of("din") || off == pid_of("enable") || off == pid_of("rdport")
          || off == pid_of("fwd") || off == pid_of("undef")) {
        continue;
      }
      sink.get_driver_pin().connect_sink(result.create_sink_pin(off));
    }
    Sources sources;
    sources.merge_whole(view.sources);
    const auto connect = [&](const Access& a, int block) {
      const auto sink
          = [&](std::string_view name) { return result.create_sink_pin(static_cast<hhds::Port_id>(block * Ntype::Memory_port_stride) + pid_of(name)); };
      a.addr.connect_sink(sink("addr"));
      if (!a.clock.is_invalid()) {
        a.clock.connect_sink(sink("clock_pin"));
      }
      a.enable.connect_sink(sink("enable"));
      if (a.write) {
        a.din.connect_sink(sink("din"));
      }
      build.number(a.write ? Ntype::Memory_rdport_write : a.sync ? Ntype::Memory_rdport_sync : Ntype::Memory_rdport_async).connect_sink(sink("rdport"));
      for (const auto old : a.blocks) {
        sources.merge(block, view.sources, old);
      }
    };
    for (size_t w = 0; w < nw; ++w) {
      connect(new_writes[w], static_cast<int>(w));
    }
    for (size_t r = 0; r < nr; ++r) {
      connect(new_reads[r], static_cast<int>(nw + r));
    }
    const auto matrix = [&](const std::vector<Row>& rows, std::string_view name) {
      std::string bits(std::max<size_t>(1, nr * nw), '0');
      for (size_t r = 0; r < nr; ++r) {
        for (size_t w = 0; w < nw; ++w) {
          bits[bits.size() - 1 - (r * nw + w)] = rows[r][w] ? '1' : '0';
        }
      }
      gu::create_const(g, *Dlop::from_binary(bits, true)).connect_sink(result.create_sink_pin(pid_of(name)));
    };
    matrix(new_fwd, "fwd");
    matrix(new_undef, "undef");
    if (!spec.empty()) {
      result.attr(livehd::attrs::memory_spec).set(spec.text());
    }
    if (!sources.empty()) {
      result.attr(livehd::attrs::memory_port_src).set(sources.text());
    }

    // Move the consumers. The bypasses read the new cell, so they are built
    // from accesses whose own pins may still be old data outputs; those sinks
    // move with every other consumer.
    std::vector<Pin> old_data(view.reads.size());
    std::vector<int> port_of(view.reads.size(), -1);
    for (size_t r = 0; r < nr; ++r) {
      for (const auto rr : read_ports[r]->reads) {
        port_of[static_cast<size_t>(reads[static_cast<size_t>(rr)].read)] = static_cast<int>(r);
      }
    }
    struct Move {
      Pin from, to;
    };
    std::vector<Move> moves;
    std::vector<Pin> data(nr);
    const auto old_writes = static_cast<int>(view.writes.size());
    for (const auto& out : mem.out_pins_snapshot()) {
      const auto pid = out.get_port_id();
      if (pid == Ntype::Memory_readall_pid) {
        auto to = result.create_driver_pin(pid);
        gu::carry_pin_attrs(out, to);
        moves.push_back({out, to});
        continue;
      }
      const int ordinal = static_cast<int>(pid) - old_writes;
      if (ordinal < 0 || ordinal >= static_cast<int>(port_of.size()) || port_of[static_cast<size_t>(ordinal)] < 0) {
        continue;
      }
      const auto port = static_cast<size_t>(port_of[static_cast<size_t>(ordinal)]);
      if (data[port].is_invalid()) {
        data[port] = result.create_driver_pin(static_cast<hhds::Port_id>(nw + port));
        gu::carry_pin_attrs(out, data[port]);
      }
      auto value = data[port];
      if (bypass[port]) {
        const auto r = static_cast<size_t>(std::ranges::find_if(reads, [&](const Access& a) { return a.read == ordinal; }) - reads.begin());
        value = forwarded(r, value, apart);
      }
      moves.push_back({out, value});
    }
    for (const auto& move : moves) {
      std::vector<Pin> consumers;
      for (const auto& e : move.from.out_edges()) {
        consumers.push_back(e.sink);
      }
      for (const auto& sink : consumers) {
        move.to.connect_sink(sink);
      }
    }
    mem.del_node();
    mem = result;
  }

  // Read `r` as its accesses see it: the stored entry, then every write it
  // forwards, in order.
  Pin forwarded(size_t r, Pin value, const std::vector<Row>& apart) {
    const int bits = lanes * lane_width;
    for (size_t w = 0; w < writes.size(); ++w) {
      if (!fwd[r][w] || (!apart.empty() && apart[r][w])) {
        continue;
      }
      const auto hit = build.binary(Ntype_op::EQ, reads[r].addr, writes[w].addr, 1);
      if (lanes == 1) {
        value = build.mux(build.both(hit, build.boolean(writes[w].enable), 1), value, writes[w].din, bits);
        continue;
      }
      std::vector<std::pair<Pin, int>> parts;
      for (int l = 0; l < lanes; ++l) {
        const auto pick = build.both(hit, build.slice(writes[w].enable, l, 1), 1);
        parts.emplace_back(build.mux(pick, build.slice(value, l * lane_width, lane_width), build.slice(writes[w].din, l * lane_width, lane_width), lane_width),
                           lane_width);
      }
      value = build.concat(parts);
    }
    return value;
  }
};

// Which accesses of one memory can use one port.
struct Relations {
  size_t nr = 0, nw = 0;
  std::vector<std::vector<Answer>> share;    // [access][access]; reads first
  std::vector<Row> apart;                    // [read][write]: proven never active together
  bool free_state = false;                   // a refutation chose register or instance values
  std::vector<std::vector<int>> needs;       // access -> reads its address or enable depends on, in the same cycle
  std::vector<std::vector<int>> data_needs;  // read -> reads whose data reaches it through a forwarded write

  [[nodiscard]] size_t size() const { return nr + nw; }
  [[nodiscard]] bool is_read(int a) const { return a < static_cast<int>(nr); }
};

// Assignment of accesses to ports, by backtracking. Kinds: read, write, both.
class Assignment {
public:
  Assignment(const Relations& rel, const Budget& budget, std::vector<int> accesses, Answer enough, uint64_t max_steps, bool loops)
      : rel_(rel), accesses_(std::move(accesses)), enough_(enough), steps_(max_steps), loops_(loops) {
    ports_.resize(static_cast<size_t>(budget.read + budget.write + budget.read_write));
    for (int i = 0; i < static_cast<int>(ports_.size()); ++i) {
      kinds_.push_back(i < budget.read ? 0 : i < budget.read + budget.write ? 1 : 2);
    }
  }

  [[nodiscard]] Answer solve() {
    if (place(0)) {
      return Answer::yes;
    }
    return steps_ == 0 ? Answer::unknown : Answer::no;
  }

  [[nodiscard]] std::vector<Port_plan> plan() const {
    std::vector<Port_plan> out;
    for (const auto& port : ports_) {
      Port_plan p;
      for (const auto a : port) {
        (rel_.is_read(a) ? p.reads : p.writes).push_back(rel_.is_read(a) ? a : a - static_cast<int>(rel_.nr));
      }
      if (!port.empty()) {
        out.push_back(std::move(p));
      }
    }
    return out;
  }

private:
  const Relations& rel_;
  std::vector<int> accesses_;
  Answer enough_;
  uint64_t steps_;
  bool loops_;  // accept a combinational loop through the shared ports
  std::vector<std::vector<int>> ports_;
  std::vector<int> kinds_;

  bool place(size_t i) {
    if (i == accesses_.size()) {
      return loops_ || orderly();
    }
    const int a = accesses_[i];
    bool tried[3] = {false, false, false};  // an empty port of a kind stands for all of them
    for (size_t p = 0; p < ports_.size(); ++p) {
      if (kinds_[p] == (rel_.is_read(a) ? 1 : 0) || (ports_[p].empty() && std::exchange(tried[kinds_[p]], true))) {
        continue;
      }
      if (!std::ranges::all_of(ports_[p], [&](int b) { return rel_.share[static_cast<size_t>(a)][static_cast<size_t>(b)] >= enough_; })) {
        continue;
      }
      if (steps_ == 0) {
        return false;
      }
      --steps_;
      ports_[p].push_back(a);
      if (place(i + 1)) {
        return true;
      }
      ports_[p].pop_back();
    }
    return false;
  }

  // The data of a port must not reach the address of the same port in one
  // cycle, neither directly nor through the other ports.
  [[nodiscard]] bool orderly() const {
    const size_t first_port = rel_.nr;
    std::vector<std::vector<int>> next(rel_.nr + ports_.size());  // reads' data, then ports
    std::vector<int> port_of(rel_.size(), -1);
    for (size_t p = 0; p < ports_.size(); ++p) {
      for (const auto a : ports_[p]) {
        port_of[static_cast<size_t>(a)] = static_cast<int>(p);
        for (const auto r : rel_.needs[static_cast<size_t>(a)]) {
          next[static_cast<size_t>(r)].push_back(static_cast<int>(first_port + p));
        }
        if (rel_.is_read(a)) {
          next[first_port + p].push_back(a);
        }
      }
    }
    for (size_t r = 0; r < rel_.nr; ++r) {
      for (const auto from : rel_.data_needs[r]) {
        next[static_cast<size_t>(from)].push_back(static_cast<int>(r));
      }
    }
    std::vector<int> open(next.size(), 0);
    for (const auto& edges : next) {
      for (const auto to : edges) {
        ++open[static_cast<size_t>(to)];
      }
    }
    std::vector<int> ready;
    for (size_t i = 0; i < open.size(); ++i) {
      if (open[i] == 0) {
        ready.push_back(static_cast<int>(i));
      }
    }
    size_t done = 0;
    while (!ready.empty()) {
      const auto at = static_cast<size_t>(ready.back());
      ready.pop_back();
      ++done;
      for (const auto to : next[at]) {
        if (--open[static_cast<size_t>(to)] == 0) {
          ready.push_back(to);
        }
      }
    }
    return done == next.size();
  }
};

class Checker {
public:
  Checker(hhds::Graph& g, const Options& options, Stats& stats) : g_(g), options_(options), stats_(stats) {}

  void run(const Node& node) {
    Cell cell(g_, node);
    if (!cell.decode()) {
      if (!cell.view.is_array() && cell.view.spec.ports && !cell.view.spec.checked) {
        report(cell, "memory-port-limit", "type", {})
            .msg("memory '{}' declares ports=\"{}\", but its accesses cannot be read off the cell", cell.name(), cell.view.spec.ports->text())
            .hint("a memory with a runtime shape or forwarding policy cannot take a port spec")
            .emit();
      }
      return;
    }
    const auto& spec = cell.view.spec;
    const auto merged = cell.merge_rows();
    const bool pending = !spec.empty() && !spec.checked;
    stats_.merged_writes += merged;
    bool holds = true;
    if (pending) {
      holds &= check_lanes(cell);
      holds &= check_latency(cell);
      if (spec.ports) {
        holds &= check_ports(cell);
        (holds ? stats_.checked : stats_.broken) += 1;
        if (cell.mem != node) {
          return;  // rebuilt with the declared ports
        }
      } else {
        (holds ? stats_.checked : stats_.broken) += 1;
      }
    }
    if (merged != 0) {
      cell.rebuild_unshared();
    }
    if (pending && holds) {
      auto checked = spec;
      checked.checked = true;
      cell.mem.attr(livehd::attrs::memory_spec).set(checked.text());
    }
  }

private:
  hhds::Graph& g_;
  const Options& options_;
  Stats& stats_;
  std::unique_ptr<livehd::formal::Prover> prover_;

  static hhds::Source_span span_of(const Sources::Site& site) {
    hhds::Source_span span;
    span.file = site.file;
    span.start_line = static_cast<uint32_t>(site.line);
    if (site.column != 0) {
      span.start_col = static_cast<uint32_t>(site.column);
    }
    return span;
  }

  static std::vector<hhds::Source_span> spans_of(const Cell& cell, const Access& a) {
    std::vector<hhds::Source_span> out;
    for (const auto block : a.blocks) {
      for (const auto& site : cell.view.sources.of(block)) {
        out.push_back(span_of(site));
      }
    }
    return out;
  }

  // The record stands at an access; without one it stands at the declaration.
  livehd::diag::Builder report(const Cell& cell, std::string_view code, std::string_view category, std::optional<hhds::Source_span> at) {
    livehd::diag::Builder record(options_.warn ? livehd::diag::Severity::warning : livehd::diag::Severity::error, kPass, code, category);
    record.at(at ? *at : gu::source_span_of(cell.mem)).attr("graph", g_.get_name());
    return record;
  }

  bool check_lanes(const Cell& cell) {
    const auto& spec = cell.view.spec;
    if (spec.split_lanes.empty()) {
      return true;
    }
    const auto lane = spec.wensize ? cell.view.bits / *spec.wensize : cell.view.bits;
    auto record = report(cell, "memory-port-mask", "type", span_of(spec.split_lanes.front()));
    record.msg("memory '{}' has {} lanes of {} bits (wensize={}), and this write covers part of a lane", cell.name(), spec.wensize.value_or(1), lane,
               spec.wensize.value_or(1));
    for (size_t i = 1; i < spec.split_lanes.size() && i < 4; ++i) {
      record.note("another partial lane write", span_of(spec.split_lanes[i]));
    }
    record.hint(
        std::format("write whole lanes: a bit range that starts and ends at multiples of {}, with a start the compiler can read as `index * {}`", lane, lane));
    record.emit();
    return false;
  }

  // ---- lat ------------------------------------------------------------------

  static bool is_wiring(const Node& node) {
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Get_mask) {
      return gu::bit_range(node).has_value();
    }
    return op == Ntype_op::Concat || op == Ntype_op::Sext;
  }

  // The edge that commits the writes of the memory. A register of another clock,
  // or of the other edge, does not add one cycle.
  struct Clocking {
    Pin clock;
    bool posedge = true;
  };

  static bool is_posedge(const Node& flop) {
    const auto posclk = gu::get_driver_of_sink_name(flop, "posclk");
    return posclk.is_invalid() || !posclk.is_const() || !gu::const_of(posclk).is_known_false();
  }

  static bool is_register(const Node& node, const Clocking& at) {
    return gu::type_op_of(node) == Ntype_op::Flop && gu::get_driver_of_sink_name(node, "clock_pin") == at.clock && is_posedge(node) == at.posedge;
  }

  // Why a Flop is not such a register; empty for any other cell.
  static std::string foreign_register(const Node& node, const Clocking& at) {
    if (gu::type_op_of(node) != Ntype_op::Flop || is_register(node, at)) {
      return {};
    }
    return gu::get_driver_of_sink_name(node, "clock_pin") != at.clock ? "a register of another clock"
                                                                      : std::format("a {} register", at.posedge ? "negedge" : "posedge");
  }

  // A pipeline register (`stage[N]`, `pipe[N]`) is one Flop that stores N cycles.
  static int64_t stages_of(const Node& flop) {
    const auto depth = gu::get_driver_of_sink_name(flop, "pipe_min");
    return depth.is_invalid() || !depth.is_const() ? 1 : std::max<int64_t>(1, gu::const_of(depth).to_just_i64());
  }

  // Registers in a row behind `p`, through wiring only. May exceed `limit`.
  static int64_t registers_before(Pin p, const Clocking& clock, int64_t limit) {
    int64_t count = 0;
    while (count < limit && !p.is_const() && !gu::is_graph_input_pin(p)) {
      const auto node = p.get_master_node();
      if (is_register(node, clock)) {
        count += stages_of(node);
        p = held_data(node);
      } else if (gu::type_op_of(node) == Ntype_op::Get_mask && is_wiring(node)) {
        p = gu::get_driver_of_sink_name(node, "a");
      } else {
        break;
      }
      if (p.is_invalid()) {
        break;
      }
    }
    return count;
  }

  // The data input of a register, past the multiplexer that holds its value.
  static Pin held_data(const Node& flop) {
    auto din = gu::get_driver_of_sink_name(flop, "din");
    while (!din.is_invalid() && !din.is_const() && !gu::is_graph_input_pin(din) && gu::type_op_of(din.get_master_node()) == Ntype_op::Mux) {
      const auto mux = din.get_master_node();
      const auto q = flop.create_driver_pin(0);
      Pin next;
      int arms = 0;
      for (const auto& sink : mux.inp_sorted_pins()) {
        if (sink.get_port_id() != 0 && sink.get_driver_pin() != q) {
          next = sink.get_driver_pin();
          ++arms;
        }
      }
      if (arms != 1) {
        break;
      }
      din = next;
    }
    return din;
  }

  struct Consumer {
    int64_t registers = 0;
    std::string what;
    hhds::Source_span at;
  };

  // The consumer reached through the fewest registers directly after `p`.
  Consumer nearest_consumer(const Pin& p, const Clocking& clock, int64_t limit, int depth = 64) {
    Consumer best{limit, {}, {}};
    if (depth == 0) {
      return {0, "logic", {}};
    }
    for (const auto& edge : p.out_edges()) {
      const auto sink = edge.sink;
      Consumer here;
      if (gu::is_graph_output_pin(sink)) {
        here.what = std::format("output '{}'", sink.get_pin_name());
      } else {
        const auto node = sink.get_master_node();
        const auto sub = gu::type_op_of(node) == Ntype_op::Sub ? node.get_subnode_io() : nullptr;
        if (sub != nullptr && sub->get_name() == gu::fproperty_module_name) {
          continue;  // a property is not hardware
        }
        if (is_wiring(node)) {
          here = nearest_consumer(node.create_driver_pin(0), clock, limit, depth - 1);
        } else if (const auto flop = register_fed_by(node, p, clock); !flop.is_invalid()) {
          const auto stages = stages_of(flop);
          here = limit > stages ? nearest_consumer(flop.create_driver_pin(0), clock, limit - stages, depth - 1) : Consumer{};
          here.registers += stages;
        } else {
          here.at = gu::source_span_of(node);
          here.what = foreign_register(node, clock);
          if (here.what.empty()) {
            here.what = std::format("a {} cell", Ntype::get_name(gu::type_op_of(node)));
          }
        }
      }
      if (here.registers < best.registers) {
        best = std::move(here);
      }
    }
    return best;
  }

  // The register that stores `data` when `node` takes it: the register itself,
  // or the multiplexers in front of its data input that hold the old value.
  static Node register_fed_by(const Node& node, const Pin& data, const Clocking& clock) {
    if (is_register(node, clock)) {
      return held_data(node) == data ? node : Node{};
    }
    auto at = node;
    for (int hops = 0; hops < 4 && gu::type_op_of(at) == Ntype_op::Mux; ++hops) {
      const auto out = at.create_driver_pin(0).out_edges();
      Node next;
      int count = 0;
      for (const auto& edge : out) {
        if (gu::is_graph_output_pin(edge.sink)) {
          return {};
        }
        next = edge.sink.get_master_node();
        ++count;
      }
      if (count != 1) {
        return {};
      }
      if (is_register(next, clock)) {
        return held_data(next) == data ? next : Node{};
      }
      at = next;
    }
    return {};
  }

  bool check_latency(const Cell& cell) {
    const auto lat = cell.view.spec.lat.value_or(0);
    if (lat == 0) {
      return true;
    }
    bool holds = true;
    if (cell.view.read_all) {
      const auto whole = cell.view.sources.of(Sources::whole_read_block);
      report(cell, "memory-port-lat", "time", whole.empty() ? std::nullopt : std::optional(span_of(whole.front())))
          .msg("memory '{}' declares lat={}, and this reads the whole array in the same cycle", cell.name(), lat)
          .hint("a whole-array read has no address to register: read entries, or drop `lat`")
          .emit();
      holds = false;
    }
    Clocking clock{{}, cell.view.posclk != 0};
    for (const auto* accesses : {&cell.writes, &cell.reads}) {
      for (const auto& a : *accesses) {
        if (clock.clock.is_invalid()) {
          clock.clock = a.clock;
        }
      }
    }
    for (const auto& read : cell.reads) {
      const auto data = cell.mem.create_driver_pin(static_cast<hhds::Port_id>(cell.view.writes.size() + static_cast<size_t>(read.read)));
      const auto before = registers_before(read.addr, clock, lat) + (read.sync ? 1 : 0);
      if (before >= lat) {
        continue;
      }
      const auto after = nearest_consumer(data, clock, lat - before);
      if (before + after.registers >= lat) {
        continue;
      }
      const auto at = spans_of(cell, read);
      auto record = report(cell, "memory-port-lat", "time", at.empty() ? std::nullopt : std::optional(at.front()));
      record.msg("memory '{}' declares lat={}, but {} uses the data of this read {} cycle{} after its address", cell.name(), lat, after.what,
                 before + after.registers, before + after.registers == 1 ? "" : "s");
      if (!after.at.is_null()) {
        record.note(std::format("first use of the data, {} register{} after the read", after.registers, after.registers == 1 ? "" : "s"), after.at);
      }
      record.hint(std::format(
          "register the address before the read or the data after it, on the {} of the memory's clock, with only bit selects between the memory and the "
          "registers, or lower `lat`",
          clock.posedge ? "posedge" : "negedge"));
      record.emit();
      holds = false;
    }
    return holds;
  }

  // ---- ports ----------------------------------------------------------------

  // The reads of `cell` whose data reaches `from` in the same cycle.
  std::vector<int> reads_behind(const Cell& cell, const std::vector<Pin>& from) {
    absl::flat_hash_set<Pin> seen;
    std::vector<Pin> work;
    std::vector<int> found;
    const auto push = [&](const Pin& p) {
      if (!p.is_invalid() && !p.is_const() && !gu::is_graph_input_pin(p) && seen.insert(p).second) {
        work.push_back(p);
      }
    };
    for (const auto& p : from) {
      push(p);
    }
    while (!work.empty()) {
      const auto p = work.back();
      work.pop_back();
      const auto node = p.get_master_node();
      const auto op = gu::type_op_of(node);
      if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
        continue;
      }
      if (op == Ntype_op::Memory) {
        if (node == cell.mem) {
          const auto ordinal = static_cast<int>(p.get_port_id()) - static_cast<int>(cell.view.writes.size());
          for (size_t r = 0; r < cell.reads.size(); ++r) {
            if (cell.reads[r].read == ordinal && !cell.reads[r].sync) {
              found.push_back(static_cast<int>(r));
            }
          }
          continue;
        }
        if (livehd::port_reach::Memory_deps(node).deps(p.get_port_id(), push)) {
          continue;
        }
      } else if (op == Ntype_op::Sub && livehd::port_reach::state_output(node, p)) {
        continue;
      }
      // An instance output depends on every input: the callee's body is not
      // part of this definition, whose result must not change with it.
      for (const auto& sink : node.inp_sorted_pins()) {
        for (const auto& driver : sink.get_driver_pins()) {
          push(driver);
        }
      }
    }
    std::ranges::sort(found);
    return found;
  }

  // The design's own `assume` statements are hypotheses: pass.formal proves
  // them, or keeps them as runtime checks, whatever this pass concludes. One
  // that reads the memory under check would argue in a circle.
  void start_prover(const Cell& cell) {
    prover_ = std::make_unique<livehd::formal::Prover>(&g_, livehd::formal::Prove_options{
                                                                .budget_k = options_.budget_k,
                                                                .min_rlimit = static_cast<long long>(options_.budget_k) * 4096,
                                                                .cone_max = options_.cone_max,
                                                                .memory_as_symbols = true,
                                                                .reject_unknown_constants = true,
                                                                .descend_subs = true,
                                                                .subs_as_symbols = true,
                                                            });
    bool any = false;
    for (const auto node : g_.body().nodes()) {
      if (gu::type_op_of(node) != Ntype_op::Sub) {
        continue;
      }
      const auto io = node.get_subnode_io();
      if (io == nullptr || io->get_name() != gu::fproperty_module_name) {
        continue;
      }
      const auto kind = gu::node_name_of(node);
      if (!livehd::lec::is_assume_kind(kind.substr(0, kind.find('\x1f')))) {
        continue;
      }
      const auto cond = gu::get_driver_of_sink_name(node, "cond");
      if (!cond.is_invalid() && reads_behind(cell, {cond}).empty()) {
        any |= prover_->assume(cond);
      }
    }
    if (any && !prover_->assumes_consistent()) {
      prover_->clear_assumes();
    }
  }

  Relations relate(const Cell& cell) {
    Relations rel;
    rel.nr = cell.reads.size();
    rel.nw = cell.writes.size();
    rel.share.assign(rel.size(), std::vector<Answer>(rel.size(), Answer::unknown));
    rel.apart.assign(rel.nr, Row(rel.nw));
    rel.needs.resize(rel.size());
    rel.data_needs.resize(rel.nr);
    const auto access = [&](size_t i) -> const Access& { return i < rel.nr ? cell.reads[i] : cell.writes[i - rel.nr]; };
    std::vector<std::vector<int>> stored(rel.nw);
    for (size_t i = 0; i < rel.size(); ++i) {
      rel.needs[i] = reads_behind(cell, {access(i).addr, access(i).enable});
      if (i >= rel.nr) {
        stored[i - rel.nr] = reads_behind(cell, {access(i).addr, access(i).enable, access(i).din});
      }
    }
    for (size_t r = 0; r < rel.nr; ++r) {
      for (size_t w = 0; w < rel.nw; ++w) {
        if (cell.fwd[r][w]) {
          rel.data_needs[r].insert(rel.data_needs[r].end(), stored[w].begin(), stored[w].end());
        }
      }
    }
    const auto always = [](const Pin& en) { return en.is_const() && !gu::const_of(en).has_unknowns() && !gu::const_of(en).is_known_zero(); };
    size_t asked = 0;
    const auto ask = [&](auto&& question) {
      if (asked >= options_.max_question) {
        return Answer::unknown;
      }
      ++asked;
      const auto out = question();
      rel.free_state |= out.verdict == Verdict::Refuted && out.stateful;
      return answer_of(out.verdict);
    };
    for (size_t i = 0; i < rel.size(); ++i) {
      for (size_t j = i + 1; j < rel.size(); ++j) {
        const auto &a = access(i), &b = access(j);
        Answer result = Answer::no;
        if (a.write != b.write) {  // reads come first: a reads, b writes
          result = always(a.enable) && always(b.enable) ? Answer::no : ask([&] { return prover_->are_exclusive({a.enable, b.enable}); });
          rel.apart[i][j - rel.nr] = result == Answer::yes;
        } else if (a.sync != b.sync || ((a.write || a.sync) && a.clock != b.clock)) {
          result = Answer::no;
        } else if (gu::same_value(a.addr, b.addr, 8, false)) {
          result = Answer::yes;
        } else if (always(a.enable) && always(b.enable) && a.addr.is_const() && b.addr.is_const()) {
          result = Answer::no;
        } else {
          result = ask([&] { return prover_->equal_when(a.addr, b.addr, {a.enable, b.enable}, std::max(width_of(a.addr), width_of(b.addr))); });
        }
        if (!a.write && !b.write && a.sync && result == Answer::yes && (cell.fwd[i] != cell.fwd[j] || cell.undef[i] != cell.undef[j])) {
          result = Answer::no;  // a registered read cannot get a bypass of its own
        }
        rel.share[i][j] = rel.share[j][i] = result;
      }
    }
    return rel;
  }

  [[nodiscard]] Answer fits(const Relations& rel, const Budget& budget, const std::vector<int>& accesses, Answer enough, std::vector<Port_plan>* plan = nullptr,
                            bool loops = false) const {
    // Accesses that conflict pairwise need a port each: the cheap answer.
    for (const bool read : {true, false}) {
      std::vector<int> clique;
      for (const auto a : accesses) {
        if (rel.is_read(a) == read
            && std::ranges::none_of(clique, [&](int b) { return rel.share[static_cast<size_t>(a)][static_cast<size_t>(b)] >= enough; })) {
          clique.push_back(a);
        }
      }
      if (static_cast<int>(clique.size()) > (read ? budget.read : budget.write) + budget.read_write) {
        return Answer::no;
      }
    }
    Assignment search(rel, budget, accesses, enough, options_.max_search, loops);
    const auto found = search.solve();
    if (found == Answer::yes && plan != nullptr) {
      *plan = search.plan();
    }
    return found;
  }

  // The least number of ports of one kind these accesses need.
  [[nodiscard]] int least(const Relations& rel, bool read) const {
    std::vector<int> accesses;
    for (int a = 0; a < static_cast<int>(rel.size()); ++a) {
      if (rel.is_read(a) == read) {
        accesses.push_back(a);
      }
    }
    for (int n = 1; n < static_cast<int>(accesses.size()); ++n) {
      if (fits(rel, read ? Budget{n, 0, 0} : Budget{0, n, 0}, accesses, Answer::yes) == Answer::yes) {
        return n;
      }
    }
    return static_cast<int>(accesses.size());
  }

  // A proof that read the body of a callee holds for that body only: the
  // compile cache rebuilds this graph when the callee changes.
  void note_callees() {
    std::set<std::string> names;
    for (const auto* body : prover_->descended()) {
      names.emplace(body->get_name());
    }
    if (names.empty()) {
      return;
    }
    auto attr = g_.get_input_node().attr(livehd::attrs::legalize_inlined);
    if (attr.has()) {
      std::string_view text{attr.get()};
      while (!text.empty()) {
        const auto end = text.find('\n');
        if (end != 0) {
          names.emplace(text.substr(0, end));
        }
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
      }
    }
    std::string text;
    for (const auto& name : names) {
      text += name + "\n";
    }
    attr.set(std::move(text));
  }

  bool check_ports(Cell& cell) {
    const bool fits = assign_ports(cell);
    if (prover_) {
      note_callees();
      prover_.reset();
    }
    return fits;
  }

  bool assign_ports(Cell& cell) {
    const auto& spec = cell.view.spec;
    const auto& budget = *spec.ports;
    bool whole = false;
    const auto refuse_whole = [&](int block, std::string_view verb, std::string_view fix) {
      const auto sites = cell.view.sources.of(block);
      report(cell, "memory-port-limit", "type", sites.empty() ? std::nullopt : std::optional(span_of(sites.front())))
          .msg("memory '{}' declares ports=\"{}\", and this {} the whole array in one cycle", cell.name(), budget.text(), verb)
          .hint(fix)
          .emit();
      whole = true;
    };
    if (cell.view.read_all) {
      refuse_whole(Sources::whole_read_block, "reads", "a port carries one entry per cycle: read `mem[address]`, or drop `ports`");
    }
    if (!cell.view.update.is_invalid()) {
      refuse_whole(Sources::whole_store_block, "writes",
                   "a port carries one entry per cycle: write `mem[address]` over several cycles, or use the declared reset value");
    }
    if (whole) {
      return false;
    }

    start_prover(cell);
    std::vector<int> all;
    const auto rel = relate(cell);
    for (int a = 0; a < static_cast<int>(rel.size()); ++a) {
      all.push_back(a);
    }
    std::vector<Port_plan> plan;
    const auto found = fits(rel, budget, all, Answer::yes, &plan);
    if (found != Answer::yes) {
      report_limit(cell, rel, budget, all, found);
      return false;
    }

    size_t shared = rel.size();
    for (auto& port : plan) {
      std::ranges::sort(port.reads);
      std::ranges::sort(port.writes);
      --shared;
    }
    stats_.shared += shared;
    const auto ordered = [&](size_t a, size_t b) {
      const auto &x = cell.writes[a], &y = cell.writes[b];
      return !overlap(possible_lanes(x.enable, cell.lanes), possible_lanes(y.enable, cell.lanes))
             || prover_->never_collide(x.addr, y.addr, {x.enable, y.enable}, std::max(width_of(x.addr), width_of(y.addr))).verdict == Verdict::Proven;
    };
    if (shared != 0 || cell.writes.size() != cell.view.writes.size()) {
      auto checked = spec;
      checked.checked = true;
      cell.rebuild(plan, rel.apart, ordered, checked);
    }
    return true;
  }

  void report_limit(const Cell& cell, const Relations& rel, const Budget& budget, std::vector<int> core, Answer found) {
    // The accesses that do not fit even on their own: drop every access the
    // rest does not need to stay in conflict.
    for (size_t i = 0; i < core.size() && core.size() <= 256;) {
      auto rest = core;
      rest.erase(rest.begin() + static_cast<std::ptrdiff_t>(i));
      if (fits(rel, budget, rest, Answer::yes) == Answer::yes) {
        ++i;
      } else {
        core = std::move(rest);
      }
    }
    const bool open = found == Answer::unknown || fits(rel, budget, core, Answer::unknown) != Answer::no;
    size_t nr = 0;
    for (const auto a : core) {
      nr += rel.is_read(a);
    }
    const size_t nw = core.size() - nr;
    const auto accesses = [](size_t n, std::string_view what) { return std::format("{} {}{}", n, what, n == 1 ? "" : "s"); };
    const auto who = nr == 0 ? accesses(nw, "write") : nw == 0 ? accesses(nr, "read") : accesses(nr, "read") + " and " + accesses(nw, "write");
    Budget needed{least(rel, true), least(rel, false), 0};
    const auto needs = needed.text() == budget.text() ? std::string{} : std::format("; it needs ports=\"{}\"", needed.text());

    const auto access
        = [&](int a) -> const Access& { return rel.is_read(a) ? cell.reads[static_cast<size_t>(a)] : cell.writes[static_cast<size_t>(a) - rel.nr]; };
    std::vector<std::pair<std::string, hhds::Source_span>> places;
    for (const auto a : core) {
      for (const auto& span : spans_of(cell, access(a))) {
        places.emplace_back(rel.is_read(a) ? "read" : "write", span);
      }
    }
    auto record = report(cell, "memory-port-limit", "type", places.empty() ? std::nullopt : std::optional(places.back().second));
    if (open) {
      record.msg("memory '{}' declares ports=\"{}\", and there is no proof that {} fit{}: the prover could not decide it within its limits{}", cell.name(),
                 budget.text(), who, core.size() == 1 ? "s" : "", needs);
    } else if (fits(rel, budget, core, Answer::yes, nullptr, true) == Answer::yes) {
      record.msg("memory '{}' declares ports=\"{}\", but {} cannot share a port: the data read in this cycle would choose the address it is read at{}",
                 cell.name(), budget.text(), who, needs);
    } else {
      record.msg("memory '{}' declares ports=\"{}\", but {} {} be active in one cycle{}", cell.name(), budget.text(), who, rel.free_state ? "may" : "can",
                 needs);
    }
    for (size_t i = 0; i < places.size() && i < 4; ++i) {
      record.note(std::format("{} of '{}'", places[i].first, cell.name()), places[i].second);
    }
    if (nr != 0 && nw != 0) {
      record.hint(
          "make them exclusive (`if we { mem[a] = d } else { q = mem[b] }`), state what the callers guarantee with `assume(!(re and we))` "
          "(`assume_nocheck` for what only the environment guarantees), or give the read a port of its own "
          "(\"1r1w\"): reading the old entry in the cycle of a write takes two ports");
    } else if (nw != 0) {
      record.hint(
          "make the writes exclusive (`if`/`elif`), use one address for them (several lanes of one entry are one write), state it with "
          "`assume(!(we1 and we2))`, or declare more write ports");
    } else {
      record.hint("make the reads exclusive (`if`/`elif`), use one address for them, state it with `assume(!(re1 and re2))`, or declare more read ports");
    }
    if (!open && rel.free_state) {
      record.note(
          std::format("register values are free in this check of '{}': an exclusion that follows from the reachable states needs an `assume`", g_.get_name()));
    }
    record.emit();
  }
};

}  // namespace

Stats run(hhds::Graph* g, const Options& options) {
  Stats stats;
  if (g == nullptr) {
    return stats;
  }
  std::vector<Node> memories;
  for (const auto node : g->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Memory) {
      memories.push_back(node);
    }
  }
  if (memories.empty()) {
    return stats;
  }
  livehd::diag::Locator_scope excerpts(&g->source_locator());
  Checker checker(*g, options, stats);
  for (const auto& node : memories) {
    checker.run(node);
  }
  return stats;
}

}  // namespace livehd::memport
