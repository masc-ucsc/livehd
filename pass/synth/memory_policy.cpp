// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "memory_policy.hpp"

#include <algorithm>
#include <map>
#include <set>

#include "node_util.hpp"
#include "synth_policy.hpp"

namespace gu = livehd::graph_util;
namespace livehd::synth {
namespace {
// Distinct runtime clocks among `mem`'s WRITE ports. A port block without its
// own `clock_pin` shares the cell-global one (block 0's). A constant clock is a
// clockless write port (yosys `memory_map` folds a constant-address one into a
// static entry), so it does not count as a clock.
size_t write_clock_count(const hhds::Node_class& mem) {
  std::map<int, bool> read;
  std::map<int, hhds::Pin_class> clocks;
  for (const auto& in_pin : mem.inp_sorted_pins()) {
    const int pid = in_pin.get_port_id(), off = pid % Ntype::Memory_port_stride;
    if (off == 10) {
      read[pid / Ntype::Memory_port_stride] = !gu::const_of(in_pin.get_driver_pin()).is_known_zero();
    } else if (off == 2) {
      clocks[pid / Ntype::Memory_port_stride] = in_pin.get_driver_pin();
    }
  }
  std::vector<hhds::Pin_class> distinct;
  for (const auto& [port, rd] : read) {
    if (rd) {
      continue;
    }
    auto it = clocks.find(port);
    if (it == clocks.end()) {
      it = clocks.find(0);
    }
    if (it == clocks.end() || it->second.is_invalid() || it->second.is_const()) {
      continue;
    }
    if (std::ranges::find(distinct, it->second) == distinct.end()) {
      distinct.push_back(it->second);
    }
  }
  return distinct.size();
}
}  // namespace

// `drop_contents` (synth.drop_init) ignores the power-on contents of an array the design writes. One that nothing
// writes is a ROM, whose contents are its function.
Sram_shape sram_shape(const hhds::Node_class& memory, bool drop_contents) {
  Sram_shape s;
  if (gu::memory_image_of(memory)) {
    s.refuse = "loader image";
    return s;
  }
  std::map<int, int> rdport;  // port block -> 0 write, 1 async read, 2 sync read
  std::set<int> disabled;     // port blocks whose enable is a constant 0
  for (const auto& in_pin : memory.inp_sorted_pins()) {
    const auto drv = in_pin.get_driver_pin();
    const int pid = static_cast<int>(in_pin.get_port_id()), off = pid % Ntype::Memory_port_stride;
    const auto cst = [&]() -> std::optional<int64_t> {
      if (drv.is_invalid() || !drv.is_const() || gu::const_of(drv).has_unknowns() || !gu::const_of(drv).is_integer()) {
        return std::nullopt;
      }
      return gu::const_of(drv).to_just_i64();
    };
    switch (off) {
      case 1: s.bits = static_cast<uint64_t>(cst().value_or(0)); break;
      case 9: s.size = static_cast<uint64_t>(cst().value_or(0)); break;
      case 8: s.wensize = static_cast<uint64_t>(std::max<int64_t>(cst().value_or(1), 1)); break;
      case 4:
        if (cst() == 0) {
          disabled.insert(pid / Ntype::Memory_port_stride);
        }
        break;
      case 5:
        if (cst().value_or(1) != 0) {
          s.refuse = "forwarding between ports";
        }
        break;
      case 6 : s.gateable_clock &= cst() == 1; break;
      case 10: {
        const auto kind = cst();
        s.gateable_clock &= kind == Ntype::Memory_rdport_write || kind == Ntype::Memory_rdport_async || kind == Ntype::Memory_rdport_sync;
        rdport[pid / Ntype::Memory_port_stride] = static_cast<int>(kind.value_or(Ntype::Memory_rdport_async));
        break;
      }
      case 11: s.contents = !cst() || *cst() != 0; break;
      case 12:
      case 14: s.refuse = "whole-array update or reset"; break;
      case 7:
        if (cst().value_or(0) == Ntype::Memory_type_array) {
          s.refuse = "combinational array";
        }
        break;
      default: break;
    }
  }
  for (const auto& out_pin : memory.out_sorted_pins()) {
    if (out_pin.get_port_id() == Ntype::Memory_readall_pid) {
      s.refuse = "whole-array read";
    }
  }
  bool written = false;
  for (const auto& [block, kind] : rdport) {
    if (kind == 0) {
      ++s.writes;
      written |= !disabled.contains(block);
    } else {
      s.read_sync.push_back(kind == Ntype::Memory_rdport_sync);
    }
  }
  if (s.refuse.empty() && s.contents && !(drop_contents && written)) {
    s.refuse = "power-on contents";
  }
  if (s.refuse.empty() && (s.bits == 0 || s.size == 0)) {
    s.refuse = "unknown width or depth";
  }
  return s;
}

Memory_decision memory_decision(const hhds::Node_class& mem, Memory_fold pass_mode, uint64_t max_bits, bool drop_init) {
  if (gu::memory_image_of(mem)) {
    Memory_decision image;
    image.mode = Memory_fold::Never;
    image.reason = "loader-image";
    return image;
  }
  Memory_decision result;
  auto& [bits, size, ports, wr_clocks, inline_array, mode, map, oversized, reason] = result;
  // Every read/write port block carries exactly one address pin (offset 0
  // of its Memory_port_stride block), so counting those edges counts ports.
  for (const auto& in_pin : mem.inp_sorted_pins()) {
    const auto in_drv = in_pin.get_driver_pin();
    auto off = in_pin.get_port_id() % Ntype::Memory_port_stride;
    if (off == 0) {
      ++ports;
    }
    if (off == 1 && in_drv.is_const()) {
      bits = gu::const_of(in_drv).to_just_i64();
    }
    if (off == 9 && in_drv.is_const()) {
      size = gu::const_of(in_drv).to_just_i64();
    }
    if (off == 7 && in_drv.is_const() && gu::const_of(in_drv).to_just_i64() == 2) {
      inline_array = true;
    }
    if (off == 12) {
      inline_array = true;
    }
    if (off == 14) {
      // A whole-array `reset` (every `reg m:[N]T = <const>` with a reset)
      // has no cgen_memory_* wrapper either: cgen emits it as an inline
      // reg array, so it takes the same instance-module boundary as a
      // bulk-update cell whether or not it is bit-blasted.
      inline_array = true;
    }
  }
  for (const auto& out_pin : mem.out_sorted_pins()) {  // a port test: pins, not consumers
    if (out_pin.get_port_id() == Ntype::Memory_readall_pid) {
      inline_array = true;
    }
  }
  // A source `synth.memory` pin (flops|macro|auto) overrides the pass-wide
  // fold mode for this one memory.
  mode = pass_mode;
  reason = "pass memory=" + std::string(memory_fold_name(pass_mode));
  if (const auto a = mem.attr(attrs::synth_policy); a.has()) {
    const auto pin = livehd::synth_attr::get(livehd::synth_attr::read(a.get()), "memory", "auto");
    if (pin == "flops") {
      mode = Memory_fold::Always;
      reason = "pin synth.memory=flops";
    } else if (pin == "macro") {
      mode = Memory_fold::Never;
      reason = "pin synth.memory=macro";
    }
  }
  wr_clocks = write_clock_count(mem);
  // More than one write clock precludes a flop implementation.
  if (wr_clocks > 1) {
    reason = "multiclock write ports (" + std::to_string(wr_clocks) + " clocks)";
    return result;
  }
  // The division form never overflows; an unknown `bits` is not oversized.
  oversized = max_bits && bits && size > max_bits / bits;
  const bool many_ports = ports > kAutoFoldPortsAbove;
  map = mode == Memory_fold::Always;
  if (generates_sram(mode)) {
    // The synth.memory=sram flow: a generated macro has any number of ports, so neither `oversized` nor
    // `many_ports` applies. A memory folds when it is below the smallest macro (memory_max_bits)
    // or when no macro can realize it.
    const auto why_not = sram_shape(mem, drop_init).refuse;
    const bool tiny = max_bits && bits && size <= (max_bits - 1) / bits;
    // sram_fit (placed `auto`): only a shape an SRAM macro generator would produce becomes a macro; a shallow or
    // many-ported array (a register file) is cheaper and placeable as flops.
    const bool shallow = mode == Memory_fold::SramFit && size < kSramFitMinDepth;
    const bool ported = mode == Memory_fold::SramFit && ports > kSramFitMaxPorts;
    map = tiny || shallow || ported || !why_not.empty();
    const std::string tag = std::string(memory_fold_name(mode)) + ": ";
    reason = tiny               ? tag + std::to_string(size * bits) + " bits < macro minimum " + std::to_string(max_bits)
             : shallow          ? tag + std::to_string(size) + " entries < " + std::to_string(kSramFitMinDepth) + " (no SRAM macro shape)"
             : ported           ? tag + std::to_string(ports) + " ports > " + std::to_string(kSramFitMaxPorts) + " (no SRAM macro shape)"
             : !why_not.empty() ? tag + "no macro (" + why_not + ")"
                                : tag + "becomes a macro";
  } else if (mode == Memory_fold::Auto) {
    // A multiported register file has no macro implementation even when it exceeds the size limit.
    map = !oversized || many_ports;
    reason = map ? (oversized ? "auto: " + std::to_string(ports) + " ports > " + std::to_string(kAutoFoldPortsAbove) + " has no macro"
                              : "auto: " + std::to_string(size * bits) + " bits <= memory_max_bits")
                 : "auto: " + std::to_string(size * bits) + " bits > memory_max_bits=" + std::to_string(max_bits);
  }
  return result;
}
}  // namespace livehd::synth
