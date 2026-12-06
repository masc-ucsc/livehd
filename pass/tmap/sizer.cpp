// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sizer.hpp"

#include <algorithm>
#include <limits>

namespace livehd::tmap {
namespace {

using Cells                  = synth::Cell_netlist;
constexpr double   kEps      = 1e-3;
constexpr double   kInf      = std::numeric_limits<double>::infinity();
constexpr uint32_t kBoundary = Cells::kNone - 1;  // a "reader" that is an output or a latch input

class Sizer {
public:
  Sizer(Cells& net, const Match_library& lib, const Size_options& opt) : net_(net), lib_(lib), opt_(opt) {}
  Size_stats run();

private:
  struct Arc {
    double delay = 0, slew = 0;
  };
  // The tightest required time a reader puts on a signal, and the tightest of every other reader.
  struct Need {
    double   first = kInf, second = kInf;
    uint32_t who = Cells::kNone;
  };

  [[nodiscard]] Arc arc(uint32_t gate, uint32_t pin, double in_slew, double load) const {
    const auto& g = lib_.gate(gate);
    if (g.arcs[pin].delay.empty()) {
      return {g.delay[pin], lib_.reference_slew_ps()};
    }
    liberty::timing::Query query;
    query.input_slew_ps  = in_slew;
    query.output_load_ff = load;
    Arc out;
    for (const auto& table : g.arcs[pin].delay) {
      out.delay = std::max(out.delay, table.lookup(query));
    }
    for (const auto& table : g.arcs[pin].slew) {
      out.slew = std::max(out.slew, table.lookup(query));
    }
    if (out.slew <= 0) {
      out.slew = lib_.reference_slew_ps();
    }
    return out;
  }
  [[nodiscard]] bool   is_cell(uint32_t signal) const { return net_.signals[signal].kind == Cells::Kind::cell; }
  [[nodiscard]] double source_arrival(uint32_t signal) const {
    // A boundary driver is not sized here: what a larger pin costs it is charged at the slope of the inverter.
    return entry_[signal] + source_slope_ * std::max(0.0, load_[signal] - base_load_[signal]);
  }
  void                 order();
  void                 loads();
  void                 refresh(uint32_t c);
  void                 forward();
  void                 backward();
  void                 note(uint32_t signal, double required, uint32_t who);
  [[nodiscard]] double wanted(size_t boundary) const { return boundary < opt_.required.size() ? opt_.required[boundary] : target_; }
  [[nodiscard]] double worst_slack() const;
  // The worst slack around cell `c` if it were `gate` with the nets of pins `a` and `b` exchanged (a == b: as
  // connected): its output, and every net that drives it.
  [[nodiscard]] double local(uint32_t c, uint32_t gate, uint32_t a = 0, uint32_t b = 0) const;
  void                 apply(uint32_t c, uint32_t gate, uint32_t a = 0, uint32_t b = 0);
  [[nodiscard]] bool   admitted() {
    if ((++polled_ & 0xfffU) == 0 && opt_.admit && !opt_.admit()) {
      stats_.refused = true;
    }
    return !stats_.refused;
  }
  bool delay_sweep(bool swaps);
  bool area_sweep();

  Cells&                net_;
  const Match_library&  lib_;
  const Size_options&   opt_;
  Size_stats            stats_;
  std::vector<uint32_t> order_;                     // the cells, fanins first
  std::vector<double>   load_, base_load_, entry_;  // per signal; entry_: the given arrival of a source
  std::vector<double>   arr_, slew_;                // per signal
  std::vector<Need>     need_;                      // per signal
  std::vector<uint8_t>  critical_pin_;              // per cell
  double                target_ = 0, source_slope_ = 0;
  uint32_t              polled_ = 0;
};

void Sizer::order() {
  std::vector<uint32_t>              pending(net_.cells.size(), 0);
  std::vector<std::vector<uint32_t>> readers(net_.signals.size());
  for (uint32_t c = 0; c < net_.cells.size(); ++c) {
    for (const auto s : net_.cells[c].fanins) {
      if (s != Cells::kNone && is_cell(s)) {
        ++pending[c];
        readers[s].push_back(c);
      }
    }
  }
  std::vector<uint32_t> ready;
  for (uint32_t c = 0; c < net_.cells.size(); ++c) {
    if (pending[c] == 0) {
      ready.push_back(c);
    }
  }
  while (!ready.empty()) {
    const auto c = ready.back();
    ready.pop_back();
    order_.push_back(c);
    for (const auto reader : readers[net_.cells[c].output]) {
      if (--pending[reader] == 0) {
        ready.push_back(reader);
      }
    }
  }
}

void Sizer::loads() {
  std::fill(load_.begin(), load_.end(), 0.0);
  for (size_t c = 0; c < opt_.wire_ff.size() && c < net_.cells.size(); ++c) {
    load_[net_.cells[c].output] += opt_.wire_ff[c];
  }
  for (const auto& cell : net_.cells) {
    for (uint32_t p = 0; p < cell.fanins.size(); ++p) {
      if (const auto s = cell.fanins[p]; s != Cells::kNone) {
        load_[s] += lib_.gate(cell.type).cap[p];
      }
    }
  }
  size_t     boundary = 0;
  const auto outside  = [&](uint32_t s) {
    const auto at = boundary++;
    if (s != Cells::kNone) {
      load_[s] += at < opt_.output_load_ff.size() ? opt_.output_load_ff[at] : lib_.reference_load_ff();
    }
  };
  for (const auto s : net_.outputs) {
    outside(s);
  }
  for (const auto& latch : net_.latches) {
    outside(latch.d);
  }
}

void Sizer::refresh(uint32_t c) {
  const auto& cell = net_.cells[c];
  double      a = 0, s = 0;
  for (uint32_t p = 0; p < cell.fanins.size(); ++p) {
    const auto in = cell.fanins[p];
    if (in == Cells::kNone) {
      continue;
    }
    const auto t = arc(cell.type, p, slew_[in], load_[cell.output]);
    if (arr_[in] + t.delay >= a) {
      a                = arr_[in] + t.delay;
      critical_pin_[c] = static_cast<uint8_t>(p);
    }
    s = std::max(s, t.slew);
  }
  arr_[cell.output]  = a;
  slew_[cell.output] = s > 0 ? s : lib_.reference_slew_ps();
}

void Sizer::forward() {
  for (uint32_t s = 0; s < net_.signals.size(); ++s) {
    if (!is_cell(s)) {
      arr_[s] = source_arrival(s);
      // Boundary slews are installed once in run() and stay fixed across sweeps.
    }
  }
  for (const auto c : order_) {
    refresh(c);
  }
}

void Sizer::note(uint32_t signal, double required, uint32_t who) {
  auto& need = need_[signal];
  if (who == need.who) {
    need.first = std::min(need.first, required);
  } else if (required < need.first) {
    need.second = need.first;
    need.first  = required;
    need.who    = who;
  } else {
    need.second = std::min(need.second, required);
  }
}

void Sizer::backward() {
  std::fill(need_.begin(), need_.end(), Need{});
  size_t boundary = 0;
  for (const auto s : net_.outputs) {
    const auto at = boundary++;
    if (s != Cells::kNone) {
      note(s, wanted(at), kBoundary);
    }
  }
  for (const auto& latch : net_.latches) {
    const auto at = boundary++;
    if (latch.d != Cells::kNone) {
      note(latch.d, wanted(at), kBoundary);
    }
  }
  for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
    const auto& cell     = net_.cells[*it];
    const auto  required = need_[cell.output].first;
    if (required == kInf) {
      continue;  // nothing reads it
    }
    for (uint32_t p = 0; p < cell.fanins.size(); ++p) {
      if (const auto in = cell.fanins[p]; in != Cells::kNone) {
        note(in, required - arc(cell.type, p, slew_[in], load_[cell.output]).delay, *it);
      }
    }
  }
}

double Sizer::worst_slack() const {
  double     worst = kInf;
  size_t     at    = 0;
  const auto see   = [&](uint32_t s) {
    const auto required = wanted(at++);
    if (s != Cells::kNone) {
      worst = std::min(worst, required - arr_[s]);
    }
  };
  for (const auto s : net_.outputs) {
    see(s);
  }
  for (const auto& latch : net_.latches) {
    see(latch.d);
  }
  return worst;
}

double Sizer::local(uint32_t c, uint32_t gate, uint32_t a, uint32_t b) const {
  const auto& cell  = net_.cells[c];
  const auto& now   = lib_.gate(cell.type);
  const auto& then  = lib_.gate(gate);
  const auto  net   = [&](uint32_t p) { return cell.fanins[p == a ? b : p == b ? a : p]; };
  double      worst = kInf, arrival = 0;
  for (uint32_t p = 0; p < cell.fanins.size(); ++p) {
    const auto in = net(p);
    if (in == Cells::kNone) {
      continue;
    }
    double delta = 0;  // what the net gains over every pin of this cell that reads it
    for (uint32_t q = 0; q < cell.fanins.size(); ++q) {
      delta += (net(q) == in ? then.cap[q] : 0.0) - (cell.fanins[q] == in ? now.cap[q] : 0.0);
    }
    double in_arrival = arr_[in], in_slew = slew_[in];
    if (delta != 0) {
      if (is_cell(in)) {
        const auto  driver = net_.signals[in].index;
        const auto& from   = net_.cells[driver];
        if (!from.fanins.empty() && from.fanins[critical_pin_[driver]] != Cells::kNone) {
          const auto before = from.fanins[critical_pin_[driver]];
          const auto t      = arc(from.type, critical_pin_[driver], slew_[before], load_[in] + delta);
          in_arrival        = arr_[before] + t.delay;
          in_slew           = t.slew;
        }
      } else {
        in_arrival = entry_[in] + source_slope_ * std::max(0.0, load_[in] + delta - base_load_[in]);
      }
    }
    const auto& need = need_[in];
    worst            = std::min(worst, (need.who == c ? need.second : need.first) - in_arrival);  // its other readers
    arrival          = std::max(arrival, in_arrival + arc(gate, p, in_slew, load_[cell.output]).delay);
  }
  return std::min(worst, need_[cell.output].first - arrival);
}

void Sizer::apply(uint32_t c, uint32_t gate, uint32_t a, uint32_t b) {
  auto&       cell = net_.cells[c];
  const auto& now  = lib_.gate(cell.type);
  const auto& then = lib_.gate(gate);
  for (uint32_t p = 0; p < cell.fanins.size(); ++p) {
    if (const auto in = cell.fanins[p]; in != Cells::kNone) {
      load_[in] -= now.cap[p];
    }
  }
  std::swap(cell.fanins[a], cell.fanins[b]);
  for (uint32_t p = 0; p < cell.fanins.size(); ++p) {
    if (const auto in = cell.fanins[p]; in != Cells::kNone) {
      load_[in] += then.cap[p];
    }
  }
  stats_.area_delta += then.area - now.area;
  cell.type          = gate;
  for (const auto in : cell.fanins) {  // the nets that drive it see another load
    if (in == Cells::kNone) {
      continue;
    }
    if (is_cell(in)) {
      refresh(net_.signals[in].index);
    } else {
      arr_[in] = source_arrival(in);
    }
  }
  refresh(c);
}

bool Sizer::delay_sweep(bool swaps) {
  loads();
  forward();
  backward();
  if (worst_slack() >= -kEps) {
    return false;
  }
  bool moved = false;
  for (const auto c : order_) {
    if (!admitted()) {
      return false;
    }
    const auto& cell = net_.cells[c];
    if (cell.fanins.empty()) {
      continue;
    }
    refresh(c);  // what the sweep changed before it
    if (need_[cell.output].first - arr_[cell.output] >= -kEps) {
      continue;
    }
    if (swaps) {  // the latest input on the pin that suits it, among the pins that read the same way
      const auto  late = uint32_t{critical_pin_[c]};
      const auto& g    = lib_.gate(cell.type);
      double      best = local(c, cell.type) + kEps;
      uint32_t    to   = late;
      for (uint32_t other = 0; other < cell.fanins.size(); ++other) {
        if (other == late || cell.fanins[other] == cell.fanins[late] || cell.fanins[other] == Cells::kNone
            || swap_vars(g.truth, std::min(late, other), std::max(late, other)) != g.truth) {
          continue;
        }
        if (const auto slack = local(c, cell.type, late, other); slack > best) {
          best = slack;
          to   = other;
        }
      }
      if (to != late) {
        apply(c, cell.type, late, to);
        ++stats_.swapped;
        moved = true;
      }
      continue;
    }
    const auto sizes = lib_.sizes(cell.type);
    const auto at    = static_cast<size_t>(std::find(sizes.begin(), sizes.end(), cell.type) - sizes.begin());
    if (at + 1 < sizes.size() && local(c, sizes[at + 1]) > local(c, cell.type) + kEps) {
      apply(c, sizes[at + 1]);
      ++stats_.upsized;
      moved = true;
    }
  }
  return moved;
}

bool Sizer::area_sweep() {
  loads();
  forward();
  backward();
  bool moved = false;
  for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
    if (!admitted()) {
      return false;
    }
    const auto  c    = *it;
    const auto& cell = net_.cells[c];
    if (cell.fanins.empty()) {
      continue;
    }
    const auto sizes = lib_.sizes(cell.type);
    const auto at    = static_cast<size_t>(std::find(sizes.begin(), sizes.end(), cell.type) - sizes.begin());
    if (at == 0) {
      continue;
    }
    // A slack that is negative may not get worse, one that is not may not become negative.
    const auto floor = std::min(0.0, local(c, cell.type)) - kEps;
    if (local(c, sizes[at - 1]) >= floor) {
      apply(c, sizes[at - 1]);
      ++stats_.downsized;
      moved = true;
    }
  }
  return moved;
}

Size_stats Sizer::run() {
  if (!lib_.timed() || net_.cells.empty()) {
    return stats_;
  }
  const auto signals = net_.signals.size();
  load_.assign(signals, 0);
  entry_.assign(signals, 0);
  arr_.assign(signals, 0);
  slew_.assign(signals, lib_.reference_slew_ps());
  for (size_t i = 0; i < opt_.input_slew_ps.size() && i < net_.sources.size() + net_.latches.size(); ++i) {
    const auto signal = i < net_.sources.size() ? net_.sources[i] : net_.latches[i - net_.sources.size()].q;
    slew_[signal]     = opt_.input_slew_ps[i];
  }
  need_.assign(signals, {});
  critical_pin_.assign(net_.cells.size(), 0);
  for (size_t i = 0; i < net_.sources.size() && i < opt_.arrival.size(); ++i) {
    entry_[net_.sources[i]] = opt_.arrival[i];
  }
  for (size_t i = 0; i < net_.latches.size() && net_.sources.size() + i < opt_.arrival.size(); ++i) {
    entry_[net_.latches[i].q] = opt_.arrival[net_.sources.size() + i];
  }
  {
    const auto& inverter = lib_.gate(lib_.inverter());
    const auto  load     = static_cast<double>(lib_.reference_load_ff());
    const auto  near     = arc(lib_.inverter(), 0, lib_.reference_slew_ps(), load).delay;
    const auto  far      = arc(lib_.inverter(), 0, lib_.reference_slew_ps(), 2 * load).delay;
    source_slope_        = inverter.arcs[0].delay.empty() || load <= 0 ? 0 : std::max(0.0, (far - near) / load);
  }
  order();
  loads();
  base_load_ = load_;
  forward();
  target_ = opt_.target;
  if (target_ <= 0) {  // no target: what the netlist reaches now
    target_ = 0;
    for (const auto s : net_.outputs) {
      target_ = s == Cells::kNone ? target_ : std::max(target_, arr_[s]);
    }
    for (const auto& latch : net_.latches) {
      target_ = latch.d == Cells::kNone ? target_ : std::max(target_, arr_[latch.d]);
    }
  }
  if (opt_.delay_sweeps > 0) {
    delay_sweep(true);  // the pins first: sizing then starts from the inputs where they suit
  }
  for (uint32_t sweep = 0; sweep < opt_.delay_sweeps && !stats_.refused; ++sweep) {
    if (!delay_sweep(false)) {
      break;
    }
  }
  bool shrinkable = stats_.upsized > 0;  // else only a netlist that arrived with larger cells has area to give back
  for (size_t c = 0; c < net_.cells.size() && !shrinkable; ++c) {
    shrinkable = !net_.cells[c].fanins.empty() && lib_.sizes(net_.cells[c].type).front() != net_.cells[c].type;
  }
  for (uint32_t sweep = 0; sweep < opt_.area_sweeps && !stats_.refused && shrinkable; ++sweep) {
    if (!area_sweep()) {
      break;
    }
  }
  return stats_;
}

}  // namespace

Size_stats size_netlist(synth::Cell_netlist& netlist, const Match_library& library, const Size_options& options) {
  return Sizer(netlist, library, options).run();
}

}  // namespace livehd::tmap
