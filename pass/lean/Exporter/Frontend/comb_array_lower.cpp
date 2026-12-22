// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "comb_array_lower.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "graph_access.hpp"
#include "memory_ports.hpp"
#include "node_util.hpp"

namespace lean_export {

namespace {

namespace gu = livehd::graph_util;

[[noreturn]] void refuse(const hhds::Node_class& node, const std::string& why) {
  throw lean_pass::Emit_error("[ERROR] pass.lean: combinational array (type=2) memory node n_" + std::to_string(node.get_debug_nid()) + ": " + why
                              + ". No certificate lowering covers this shape, so the design is refused.");
}

hhds::Port_id pin_of(std::string_view name, int port) {
  return static_cast<hhds::Port_id>(Ntype::get_sink_pid(Ntype_op::Memory, name) + static_cast<hhds::Port_id>(port) * Ntype::Memory_port_stride);
}

std::optional<int64_t> known_i64(const hhds::Pin_class& p) {
  if (p.is_invalid()) {
    return std::nullopt;
  }
  const Dlop* v = p.const_value();
  if (v == nullptr || v->has_unknowns() || !v->is_just_i64()) {
    return std::nullopt;
  }
  return v->to_just_i64();
}

bool is_comb_array(const hhds::Node_class& node) {
  if (gu::type_op_of(node) != Ntype_op::Memory) {
    return false;
  }
  const auto t = known_i64(gu::get_driver_of_sink_name(node, "type"));
  return t && *t == Ntype::Memory_type_array;
}

int64_t width_of(hhds::Graph& g, const hhds::Pin_class& pin) {
  if (gu::is_graph_input_pin(pin)) {
    const auto gio = g.get_io();
    return gio ? gu::bits_of(pin, *gio, gu::pin_name_of(pin)) : 0;
  }
  return gu::bits_of(pin);
}

hhds::Pin_class konst(hhds::Graph& g, int64_t v) { return gu::create_const(g, *Dlop::create_integer(v)); }

hhds::Pin_class get_mask(hhds::Graph& g, const hhds::Pin_class& value, int64_t lo, int64_t hi) {
  auto n = gu::create_get_mask(g, value, static_cast<int>(lo), static_cast<int>(hi));
  auto o = n.create_driver_pin(0);
  gu::set_ubits(o, static_cast<int32_t>(hi - lo));
  return o;
}

hhds::Pin_class eq(hhds::Graph& g, const hhds::Pin_class& a, const hhds::Pin_class& b) {
  auto n = gu::create_typed_node(g, Ntype_op::EQ);
  a.connect_sink(gu::setup_sink_by_name(n, "as"));
  b.connect_sink(gu::setup_sink_by_name(n, "as"));
  auto o = n.create_driver_pin(0);
  gu::set_ubits(o, 1);
  return o;
}

hhds::Pin_class mux(hhds::Graph& g, const hhds::Pin_class& s, const hhds::Pin_class& if0, const hhds::Pin_class& if1, int64_t bits) {
  auto n = gu::create_typed_node(g, Ntype_op::Mux);
  s.connect_sink(gu::setup_sink_pid(n, 0));
  if0.connect_sink(gu::setup_sink_pid(n, 1));
  if1.connect_sink(gu::setup_sink_pid(n, 2));
  auto o = n.create_driver_pin(0);
  gu::set_ubits(o, static_cast<int32_t>(bits));
  return o;
}

// The same value on a pin of its own: an Or with one input.
hhds::Pin_class copy_of(hhds::Graph& g, const hhds::Pin_class& pin) {
  auto n = gu::create_typed_node(g, Ntype_op::Or);
  pin.connect_sink(gu::setup_sink_by_name(n, "as"));
  auto o = n.create_driver_pin(0);
  if (gu::is_unsign(pin)) {
    gu::set_ubits(o, gu::bits_of(pin));
  } else {
    gu::set_sbits(o, gu::bits_of(pin));
  }
  return o;
}

struct Port {
  int block = 0;
  int64_t kind = Ntype::Memory_rdport_write;
  hhds::Pin_class addr, din, en;
};

void lower_one(hhds::Graph& g, const hhds::Node_class& node) {
  std::map<hhds::Port_id, hhds::Pin_class> drivers;
  int n_blocks = 0;
  for (auto sink : node.inp_sorted_pins()) {
    const auto ds = sink.get_driver_pins();
    if (ds.size() > 1) {
      refuse(node, "sink pin " + std::to_string(sink.get_port_id()) + " has more than one driver");
    }
    if (ds.size() == 1) {
      drivers.emplace(sink.get_port_id(), ds.front());
      n_blocks = std::max(n_blocks, static_cast<int>(sink.get_port_id() / Ntype::Memory_port_stride) + 1);
    }
  }
  const auto drv = [&](std::string_view name, int block) -> hhds::Pin_class {
    const auto it = drivers.find(pin_of(name, block));
    return it == drivers.end() ? hhds::Pin_class{} : it->second;
  };

  const auto bits = known_i64(drv("bits", 0));
  const auto size = known_i64(drv("size", 0));
  if (!bits || !size || *bits <= 0 || *size <= 0 || *bits > (int64_t{1} << 24) || *size > (int64_t{1} << 24)) {
    refuse(node, "its `bits` or `size` is not a positive constant of a supported size");
  }
  const int64_t B = *bits;
  const int64_t S = *size;
  const int64_t total = S * B;
  if (total > (int64_t{1} << 22)) {
    refuse(node, "it holds more bits than this entry-by-entry lowering builds");
  }
  if (!drv("reset", 0).is_invalid()) {
    refuse(node, "it has a `reset` (lg2lnast refuses it too)");
  }
  if (!drv("update_enable", 0).is_invalid()) {
    refuse(node, "it has an `update_enable` (lg2lnast refuses it too)");
  }
  if (const auto w = drv("wensize", 0); !w.is_invalid() && known_i64(w) != std::optional<int64_t>{1}) {
    refuse(node, "it has byte-enable lanes or a runtime `wensize` (lg2lnast refuses it too)");
  }
  if (const auto u = drv("undef", 0); !u.is_invalid() && !(u.const_value() != nullptr && u.const_value()->is_known_zero())) {
    refuse(node, "its `undef` matrix is driven, and not by a known zero");
  }

  const auto update = drv("update", 0);
  const auto initial = drv("initial", 0);
  if (!update.is_invalid()) {
    if (update.get_master_node() == node) {
      refuse(node, "its `update` bus is its own output");
    }
    if (!gu::is_unsign(update)) {
      refuse(node, "its `update` bus is signed");
    }
    const auto w = width_of(g, update);
    if (w <= 0 || w > total) {
      refuse(node, "its `update` bus has no declared width or is wider than the array");
    }
  } else if (!initial.is_invalid()) {
    const Dlop* iv = initial.const_value();
    if (iv == nullptr) {
      refuse(node, "its `initial` contents are a runtime value (lg2lnast refuses it too)");
    }
    if (gu::memory_image_of(node)) {
      refuse(node, "its `initial` contents are a file preload");
    }
    if (!iv->is_integer() || iv->has_unknowns() || iv->is_negative() || iv->get_payload_bits() > total) {
      refuse(node, "its `initial` contents are not a known non-negative integer that fits the array");
    }
  }

  int position_bits = 1;
  while ((static_cast<__int128>(1) << position_bits) <= static_cast<__int128>(total)) {
    ++position_bits;
  }

  std::vector<Port> ports;
  for (int i = 0; i < n_blocks; ++i) {
    Port p;
    p.block = i;
    p.addr = drv("addr", i);
    p.din = drv("din", i);
    p.en = drv("enable", i);
    if (p.addr.is_invalid() && p.din.is_invalid() && p.en.is_invalid()) {
      continue;
    }
    const auto at = "port " + std::to_string(i);
    // An access that reads the array itself gets a copy, so its value is rewired with the output's other readers.
    for (auto* pin : {&p.addr, &p.din, &p.en}) {
      if (!pin->is_invalid() && pin->get_master_node() == node) {
        if (gu::bits_of(*pin) == 0) {
          refuse(node, at + " reads the array's own output, which has no declared width");
        }
        *pin = copy_of(g, *pin);
      }
    }
    if (p.addr.is_invalid()) {
      refuse(node, at + " has no address (lg2lnast refuses it too)");
    }
    if (const auto rd = drv("rdport", i); !rd.is_invalid()) {
      const auto k = known_i64(rd);
      if (!k) {
        refuse(node, at + "'s `rdport` is not a known constant");
      }
      p.kind = *k;
    }
    if (p.kind == Ntype::Memory_rdport_sync) {
      refuse(node, at + " is a synchronous read (lg2lnast refuses it too)");
    }
    if (p.kind != Ntype::Memory_rdport_write && p.kind != Ntype::Memory_rdport_async) {
      refuse(node, at + " has an unknown `rdport` kind");
    }
    if (p.kind == Ntype::Memory_rdport_write && (p.din.is_invalid() || p.en.is_invalid())) {
      refuse(node, "write " + at + " has no data or no enable");
    }
    if (p.kind == Ntype::Memory_rdport_async && !p.en.is_known_true()) {
      refuse(node,
             "read " + at + "'s `enable` is not tied on, and lhd sim, the generated Verilog and Lean do not agree on what a read returns while it is off");
    }
    int64_t amax = 0;
    if (p.addr.const_value() != nullptr) {
      const auto a = known_i64(p.addr);
      if (!a || *a < 0) {
        refuse(node, at + "'s constant address is negative or not a known integer");
      }
      amax = *a;
    } else {
      if (!gu::is_unsign(p.addr)) {
        refuse(node, at + "'s address is signed");
      }
      const auto aw = width_of(g, p.addr);
      if (aw <= 0 || aw > 62) {
        refuse(node, at + "'s address has no declared width or is too wide");
      }
      amax = (int64_t{1} << aw) - 1;
    }
    if (static_cast<__int128>(amax) * B >= (static_cast<__int128>(1) << position_bits)) {
      refuse(node, at + "'s address can reach past lg2lnast's position width, where `addr * bits` wraps");
    }
    ports.push_back(p);
  }
  std::vector<size_t> reads;
  std::vector<size_t> writes;
  for (size_t k = 0; k < ports.size(); ++k) {
    (ports[k].kind == Ntype::Memory_rdport_write ? writes : reads).push_back(k);
  }
  const auto n_wr = static_cast<int>(writes.size());

  std::vector<int> prefix(reads.size(), n_wr);
  if (const auto f = drv("fwd", 0); !f.is_invalid() && !reads.empty()) {
    const Dlop* mat = f.const_value();
    if (mat == nullptr || mat->has_unknowns()) {
      refuse(node, "its forwarding matrix is not a known constant (lg2lnast refuses a runtime one too)");
    }
    for (size_t r = 0; r < reads.size(); ++r) {
      const auto pre = gu::Memory_forwarding_row(*mat, n_wr, static_cast<int>(r)).prefix();
      if (!pre) {
        refuse(node, "read " + std::to_string(r) + "'s forwarding row is not a prefix of the writes (lg2lnast refuses it too)");
      }
      prefix[r] = *pre;
    }
  }

  std::map<hhds::Port_id, std::vector<hhds::Pin_class>> out_sinks;
  std::map<hhds::Port_id, hhds::Pin_class> out_driver;
  for (const auto& e : node.out_edges()) {
    const auto pid = e.driver.get_port_id();
    const bool is_read = pid >= gu::memory_read_output(n_wr, 0) && pid < gu::memory_read_output(n_wr, static_cast<int>(reads.size()));
    if (!is_read && pid != Ntype::Memory_readall_pid) {
      refuse(node, "output pin " + std::to_string(pid) + " is neither a read port's nor read_all");
    }
    out_sinks[pid].push_back(e.sink);
    out_driver.emplace(pid, e.driver);
  }
  if (const auto it = out_driver.find(Ntype::Memory_readall_pid); it != out_driver.end()) {
    if (!gu::is_unsign(it->second)) {
      refuse(node, "its read_all output is signed");
    }
    if (const auto w = gu::bits_of(it->second); w != 0 && w < total) {
      refuse(node, "its read_all output is narrower than the array");
    }
  }
  bool uns = true;
  for (size_t r = 0; r < reads.size(); ++r) {
    if (const auto it = out_driver.find(gu::memory_read_output(n_wr, static_cast<int>(r))); it != out_driver.end()) {
      uns = gu::is_unsign(it->second);
      if (const auto w = gu::bits_of(it->second); w != 0 && w < B) {
        refuse(node, "read " + std::to_string(r) + "'s output is narrower than an entry");
      }
    }
  }

  const auto zero = konst(g, 0);
  std::vector<std::vector<hhds::Pin_class>> after(static_cast<size_t>(n_wr) + 1, std::vector<hhds::Pin_class>(static_cast<size_t>(S)));
  for (int64_t i = 0; i < S; ++i) {
    if (!update.is_invalid()) {
      after[0][i] = get_mask(g, update, i * B, (i + 1) * B);
    } else if (!initial.is_invalid()) {
      after[0][i] = get_mask(g, initial, i * B, (i + 1) * B);
    } else {
      after[0][i] = zero;
    }
  }
  for (int k = 0; k < n_wr; ++k) {
    const auto& p = ports[writes[k]];
    const auto& cur = after[k];
    const auto data = get_mask(g, p.din, 0, B);
    const auto off = eq(g, p.en, zero);
    for (int64_t i = 0; i < S; ++i) {
      const auto taken = mux(g, eq(g, p.addr, konst(g, i)), cur[i], data, B);
      after[k + 1][i] = mux(g, off, taken, cur[i], B);
    }
  }
  std::map<hhds::Port_id, hhds::Pin_class> replacement;
  for (size_t r = 0; r < reads.size(); ++r) {
    const auto pid = gu::memory_read_output(n_wr, static_cast<int>(r));
    if (!out_sinks.contains(pid)) {
      continue;
    }
    const auto& p = ports[reads[r]];
    const auto& seen = after[static_cast<size_t>(prefix[r])];
    hhds::Pin_class acc = zero;
    for (int64_t i = 0; i < S; ++i) {
      acc = mux(g, eq(g, p.addr, konst(g, i)), acc, seen[i], B);
    }
    if (!uns) {
      auto sx = gu::create_typed_node(g, Ntype_op::Sext);
      acc.connect_sink(gu::setup_sink_by_name(sx, "a"));
      konst(g, B).connect_sink(gu::setup_sink_by_name(sx, "b"));
      acc = sx.create_driver_pin(0);
      gu::set_sbits(acc, static_cast<int32_t>(B));
    }
    replacement[pid] = acc;
  }
  if (out_sinks.contains(Ntype::Memory_readall_pid)) {
    const auto& last = after.back();
    auto orn = gu::create_typed_node(g, Ntype_op::Or);
    for (int64_t i = 0; i < S; ++i) {
      hhds::Pin_class lane = last[i];
      if (i > 0) {
        auto sh = gu::create_typed_node(g, Ntype_op::SHL);
        last[i].connect_sink(gu::setup_sink_by_name(sh, "a"));
        konst(g, i * B).connect_sink(gu::setup_sink_by_name(sh, "b"));
        lane = sh.create_driver_pin(0);
        gu::set_ubits(lane, static_cast<int32_t>((i + 1) * B));
      }
      lane.connect_sink(gu::setup_sink_by_name(orn, "as"));
    }
    auto bus = orn.create_driver_pin(0);
    gu::set_ubits(bus, static_cast<int32_t>(total));
    replacement[Ntype::Memory_readall_pid] = bus;
  }
  for (const auto& [pid, sinks] : out_sinks) {
    for (const auto& s : sinks) {
      replacement.at(pid).connect_sink(s);
    }
  }
  node.del_node();
}

}

std::shared_ptr<hhds::Graph> lower_comb_arrays_copy(const std::shared_ptr<hhds::Graph>& graph, hhds::GraphLibrary& scratch, size_t* lowered) {
  if (lowered != nullptr) {
    *lowered = 0;
  }
  if (!graph) {
    return graph;
  }
  bool needed = false;
  for (auto node : graph->body().nodes()) {
    needed = needed || is_comb_array(node);
  }
  if (!needed) {
    return graph;
  }
  const auto io = graph->get_io();
  const auto* lib = io ? io->get_library() : nullptr;
  if (lib == nullptr || !scratch.copy_from(*lib, graph->get_name())) {
    throw lean_pass::Emit_error("[ERROR] pass.lean: could not copy '" + std::string(graph->get_name()) + "' to lower its combinational arrays");
  }
  auto result = scratch.find_graph_rw(graph->get_name());
  if (!result) {
    throw lean_pass::Emit_error("[ERROR] pass.lean: could not find the copy of '" + std::string(graph->get_name())
                                + "' made to lower its combinational arrays");
  }
  std::vector<hhds::Node_class> cells;
  for (auto node : result->body().nodes()) {
    if (is_comb_array(node)) {
      cells.push_back(node);
    }
  }
  for (const auto& node : cells) {
    lower_one(*result, node);
    if (lowered != nullptr) {
      ++*lowered;
    }
  }
  return result;
}

}
