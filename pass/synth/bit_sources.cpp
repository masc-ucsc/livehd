// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "bit_sources.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>

#include "cell.hpp"
#include "node_util.hpp"

namespace livehd::synth::bit_sources {
namespace gu = livehd::graph_util;

namespace {
// What one object may keep. Past it a value is its own source, which is always true.
constexpr size_t kMostRuns = size_t{1} << 22;

// Bits that are nobody's: more than one operand decides them.
constexpr int kMixed = 2;
const Run kMixedRun{.lo = 0, .width = 0, .from = {}, .at = kMixed, .repeat = true};
const Run kZeroRun{.lo = 0, .width = 0, .from = {}, .at = 0, .repeat = true};

bool constant(const Run& r, int value) { return r.from.is_invalid() && r.at == value; }

bool unknown(const Run& r) { return !r.from.is_invalid() && r.from.is_const(); }  // a ? of a constant

int end_of(const Run& r) { return r.lo + r.width; }

// `width` more bits on top: like bit `bit` of `r` and those above it. They extend the last run when they go on with it.
void add(Runs& runs, int width, const Run& r, int bit) {
  if (width <= 0) {
    return;
  }
  Run next{.lo = runs.empty() ? 0 : end_of(runs.back()),
           .width = width,
           .from = r.from,
           .at = r.source(bit),
           .repeat = r.from.is_invalid() || (r.repeat && width > 1)};
  if (!runs.empty() && runs.back().from == next.from) {
    auto& last = runs.back();
    const bool copies = last.at == next.at && (last.repeat || last.width == 1) && (next.repeat || width == 1);
    if (copies || (!last.repeat && !next.repeat && last.at + last.width == next.at)) {
      last.width += width;
      last.repeat = copies;
      return;
    }
  }
  runs.push_back(next);
}

void add(Runs& runs, const Runs& more) {
  for (const auto& r : more) {
    add(runs, r.width, r, r.lo);
  }
}

// Bits [lo, lo + n) of two values are the same bits. Nobody knows what a ? is, so it is not even like itself.
bool alike(const Run& a, const Run& b, int lo, int n) {
  return a.from == b.from && !unknown(a) && a.source(lo) == b.source(lo) && (n == 1 || a.repeat == b.repeat);
}

// One operand more: the bits of `a op b`, or of a choice between the two.
Runs both(Ntype_op op, const Runs& a, const Runs& b) {
  Runs out;
  for (size_t i = 0, j = 0; i < a.size() && j < b.size();) {
    const auto &x = a[i], &y = b[j];
    const int lo = out.empty() ? 0 : end_of(out.back()), hi = std::min(end_of(x), end_of(y));
    const Run* r = &kMixedRun;
    const bool same = alike(x, y, lo, hi - lo);
    if (op == Ntype_op::And || op == Ntype_op::Or) {
      const int wins = op == Ntype_op::Or ? 1 : 0;  // over whatever the other one is
      r = constant(x, wins) || constant(y, 1 - wins) || same ? &x : constant(y, wins) || constant(x, 1 - wins) ? &y : r;
    } else if (op == Ntype_op::Xor) {
      r = constant(x, kMixed) ? r : same ? &kZeroRun : constant(y, 0) ? &x : constant(x, 0) ? &y : r;
    } else if (same) {
      r = &x;
    }
    add(out, hi - lo, *r, lo);
    i += end_of(x) == hi ? 1 : 0;
    j += end_of(y) == hi ? 1 : 0;
  }
  return out;
}

Runs whole(const hhds::Pin_class& pin, int width) {
  return {
      Run{.lo = 0, .width = width, .from = pin, .at = 0, .repeat = false}
  };
}

// The values that a cell of this kind passes on, for the ones wires() knows.
std::vector<hhds::Pin_class> passed(const hhds::Node_class& node) {
  std::vector<hhds::Pin_class> in;
  switch (gu::type_op_of(node)) {
    case Ntype_op::And:
    case Ntype_op::Or:
    case Ntype_op::Xor:
    case Ntype_op::Mux:
      for (const auto& sink : node.inp_sorted_pins()) {
        if (gu::type_op_of(node) == Ntype_op::Mux && sink.get_port_id() == 0) {
          continue;  // the select
        }
        for (const auto& d : sink.get_driver_pins()) {
          in.push_back(d);
        }
      }
      break;
    case Ntype_op::Hotmux: {
      const auto choices = gu::hotmux_inputs(node);
      for (const auto& [control, arm] : choices.arms) {
        in.push_back(arm);
      }
      if (!choices.fallback.is_invalid()) {
        in.push_back(choices.fallback);
      }
      break;
    }
    case Ntype_op::Concat:
      for (const auto& lane : gu::concat_lanes(node)) {
        in.push_back(lane.value);
      }
      break;
    case Ntype_op::Set_mask:
    case Ntype_op::Get_mask:
    case Ntype_op::Sext:
    case Ntype_op::SHL:
    case Ntype_op::SRA:
      in.push_back(gu::get_driver_of_sink_name(node, "a"));
      if (gu::type_op_of(node) == Ntype_op::Set_mask) {
        in.push_back(gu::get_driver_of_sink_name(node, "value"));
      }
      break;
    default: break;
  }
  std::erase_if(in, [](const auto& pin) { return pin.is_invalid(); });
  return in;
}

// A constant operand that counts bits.
std::optional<int> count(const hhds::Pin_class& pin, int most) {
  if (pin.is_invalid() || !pin.is_const()) {
    return std::nullopt;
  }
  const auto& c = gu::const_of(pin);
  if (!c.is_numeric() || c.has_unknowns() || !c.is_just_i64() || c.to_just_i64() < 0) {
    return std::nullopt;
  }
  return static_cast<int>(std::min<int64_t>(c.to_just_i64(), most));
}
}  // namespace

// The bits [lo, hi) of what the readers of `pin` see. Above its declared width it has zeros, or copies of its sign.
Runs Sources::window(const hhds::Pin_class& pin, int lo, int hi) const {
  Runs out;
  if (pin.is_const()) {
    const auto& c = gu::const_of(pin);
    for (int i = lo; i < hi; ++i) {
      const bool known = c.is_numeric() && !c.unknown_bit_test(i);
      add(out, 1,
          known ? Run{.lo = i, .width = 1, .from = {}, .at = c.bit_test(i) ? 1 : 0, .repeat = true}
                : Run{.lo = i, .width = 1, .from = pin, .at = i, .repeat = false},
          i);
    }
    return out;
  }
  const int bits = gu::bits_of(pin);
  const auto it = found_.find(pin);
  const auto itself = whole(pin, bits > 0 ? bits : hi);
  const auto& runs = bits > 0 && it != found_.end() && it->second ? *it->second : itself;
  for (auto r = std::ranges::upper_bound(runs, lo, {}, end_of); r != runs.end() && r->lo < hi; ++r) {
    const int from = std::max(lo, r->lo);
    add(out, std::min(hi, end_of(*r)) - from, *r, from);
  }
  if (const int above = hi - std::max(lo, end_of(runs.back())); above > 0) {
    const auto& top = runs.back();
    const Run sign{.lo = 0, .width = above, .from = top.from, .at = top.source(end_of(top) - 1), .repeat = true};
    add(out, above, gu::is_unsign(pin) ? kZeroRun : sign, 0);
  }
  return out;
}

// By the definition of the cell (graph/cell.hpp), when it passes bits on.
std::optional<Runs> Sources::wires(const hhds::Pin_class& pin, int width) const {
  const auto node = pin.get_master_node();
  const auto op = gu::type_op_of(node);
  const auto in = passed(node);
  if (in.empty()) {
    return std::nullopt;
  }
  switch (op) {
    case Ntype_op::And:
    case Ntype_op::Or:
    case Ntype_op::Xor:
    case Ntype_op::Mux:
    case Ntype_op::Hotmux: {
      auto runs = window(in.front(), 0, width);
      for (size_t i = 1; i < in.size(); ++i) {
        runs = both(op, runs, window(in[i], 0, width));
      }
      if (op == Ntype_op::Hotmux && gu::hotmux_inputs(node).fallback.is_invalid()) {
        Runs none;  // without an active control it reads 0
        add(none, width, kZeroRun, 0);
        runs = both(op, runs, none);
      }
      return runs;
    }
    case Ntype_op::Concat: {
      Runs runs;
      const auto lanes = gu::concat_lanes(node);
      for (auto lane = lanes.rbegin(); lane != lanes.rend() && lane->offset < width; ++lane) {
        add(runs, window(lane->value, 0, std::min(lane->width, width - lane->offset)));
      }
      add(runs, width - end_of(runs.back()), kZeroRun, 0);
      return runs;
    }
    case Ntype_op::Get_mask: {
      const auto range = gu::bit_range(node);
      if (!range) {
        return std::nullopt;
      }
      const auto [lo, hi] = *range;
      auto runs = window(in.front(), lo, lo + std::min(width, hi - lo));
      add(runs, width - (hi - lo), kZeroRun, 0);
      return runs;
    }
    case Ntype_op::Set_mask: {
      const auto range = gu::bit_range(node);
      if (!range || in.size() != 2) {
        return std::nullopt;
      }
      const auto [lo, hi] = *range;
      auto runs = window(in[0], 0, std::min(lo, width));
      add(runs, window(in[1], 0, std::max(std::min(hi, width) - lo, 0)));
      add(runs, window(in[0], std::min(hi, width), width));
      return runs;
    }
    case Ntype_op::Sext: {
      const auto bits = count(gu::get_driver_of_sink_name(node, "b"), width);
      if (!bits || *bits == 0) {
        return std::nullopt;
      }
      auto runs = window(in.front(), 0, *bits);
      const auto top = runs.back();
      add(runs, width - *bits, Run{.lo = 0, .width = width, .from = top.from, .at = top.source(*bits - 1), .repeat = true}, 0);
      return runs;
    }
    case Ntype_op::SHL: {
      const auto by = count(gu::get_driver_of_sink_name(node, "b"), width);
      if (!by) {
        return std::nullopt;
      }
      Runs runs;
      add(runs, *by, kZeroRun, 0);
      add(runs, window(in.front(), 0, width - *by));
      return runs;
    }
    case Ntype_op::SRA: {
      const auto by = count(gu::get_driver_of_sink_name(node, "b"), 1 << 24);
      return by ? std::optional{window(in.front(), *by, *by + width)} : std::nullopt;
    }
    default: return std::nullopt;
  }
}

Runs Sources::work_out(const hhds::Pin_class& pin) {
  const int width = gu::bits_of(pin);
  auto runs = runs_ < kMostRuns ? wires(pin, width).value_or(whole(pin, width)) : whole(pin, width);
  // What no operand decides alone is this value's own, and so is a ?: whoever reads it here has to read what others read.
  // Some of these bits are known all the same.
  Runs out;
  std::optional<bit_facts::Known> known;
  for (const auto& r : runs) {
    if (!constant(r, kMixed) && !unknown(r) && r.from != pin) {
      add(out, r.width, r, r.lo);
      continue;
    }
    known = known ? std::move(known) : facts_.known(pin, width);
    for (int bit = r.lo; bit < end_of(r); ++bit) {
      const auto i = static_cast<size_t>(bit);
      const bool is_constant = known->zero[i] || known->one[i];
      add(out, 1, Run{.lo = bit, .width = 1, .from = is_constant ? hhds::Pin_class{} : pin, .at = is_constant ? int{known->one[i]} : bit, .repeat = false},
          bit);
    }
  }
  runs_ += out.size();
  return out;
}

Runs Sources::of(const hhds::Pin_class& pin, int width) {
  // Operands first. One that is still open when its reader is worked out closes a combinational loop, and is its own source.
  std::vector<hhds::Pin_class> open;
  const auto ask = [&](const hhds::Pin_class& p) {
    if (!p.is_const() && gu::bits_of(p) > 0 && !found_.contains(p)) {
      open.push_back(p);
    }
  };
  ask(pin);
  while (!open.empty()) {
    const auto next = open.back();
    const auto [it, fresh] = found_.try_emplace(next, std::nullopt);
    if (fresh) {
      for (const auto& in : passed(next.get_master_node())) {
        ask(in);
      }
      continue;
    }
    open.pop_back();
    if (!it->second) {
      auto runs = work_out(next);
      found_[next] = std::move(runs);
    }
  }
  return width > 0 ? window(pin, 0, width) : Runs{};
}

}  // namespace livehd::synth::bit_sources
