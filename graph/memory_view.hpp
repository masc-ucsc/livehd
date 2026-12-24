// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <charconv>
#include <compare>
#include <cstdint>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "attrs.hpp"
#include "cell.hpp"
#include "node_util.hpp"

// One reading of a Memory cell, shared by the port check (pass/memport) and
// the inventory (`lhd tool memory`): its ports in block order, their pins, the
// declared port spec and where each access was written in the source.
namespace livehd::graph_util {

// `ports="2r1w"`: how many accesses may be active in one cycle, by kind.
struct Memory_port_budget {
  int read = 0;
  int write = 0;
  int read_write = 0;

  bool operator==(const Memory_port_budget&) const = default;

  [[nodiscard]] std::string text() const {
    std::string out;
    const auto add = [&](int count, std::string_view kind) {
      if (count > 0) {
        out += std::format("{}{}", count, kind);
      }
    };
    add(read, "r");
    add(write, "w");
    add(read_write, "rw");
    return out;
  }

  // `<count>r`, `<count>w` and `<count>rw`, each at most once, in any order.
  [[nodiscard]] static std::optional<Memory_port_budget> parse(std::string_view txt) {
    Memory_port_budget budget;
    if (txt.empty()) {
      return std::nullopt;
    }
    while (!txt.empty()) {
      int count = 0;
      const auto got = std::from_chars(txt.data(), txt.data() + txt.size(), count);
      if (got.ec != std::errc{} || count <= 0) {
        return std::nullopt;
      }
      txt.remove_prefix(static_cast<size_t>(got.ptr - txt.data()));
      int* slot = nullptr;
      if (txt.starts_with("rw")) {
        slot = &budget.read_write;
        txt.remove_prefix(2);
      } else if (txt.starts_with("r")) {
        slot = &budget.read;
        txt.remove_prefix(1);
      } else if (txt.starts_with("w")) {
        slot = &budget.write;
        txt.remove_prefix(1);
      }
      if (slot == nullptr || *slot != 0) {
        return std::nullopt;
      }
      *slot = count;
    }
    return budget;
  }
};

// One access in the source text.
struct Memory_site {
  std::string file;
  uint64_t line = 0;
  uint64_t column = 0;

  auto operator<=>(const Memory_site&) const = default;
};

// The `memory_spec` attribute: what the declaration promises. Unset members
// were not declared.
struct Memory_spec {
  std::optional<Memory_port_budget> ports;
  std::optional<int64_t> wensize;
  std::optional<int64_t> lat;
  // Partial writes that cover part of a declared lane: the cell's lanes are
  // then sized by the writes, and pass/memport reports them.
  std::vector<Memory_site> split_lanes;
  // pass/memport checked the declaration and gave the memory its ports: the
  // hypotheses it used are not proven again on the shared ports.
  bool checked = false;

  [[nodiscard]] bool empty() const { return !ports && !wensize && !lat; }

  [[nodiscard]] std::string text() const {
    std::string out;
    if (ports) {
      out += std::format("ports={};", ports->text());
    }
    if (wensize) {
      out += std::format("wensize={};", *wensize);
    }
    if (lat) {
      out += std::format("lat={};", *lat);
    }
    for (const auto& site : split_lanes) {
      out += std::format("split={}:{}:{};", site.line, site.column, site.file);
    }
    if (checked) {
      out += "checked=1;";
    }
    return out;
  }

  [[nodiscard]] static Memory_spec parse(std::string_view txt) {
    Memory_spec spec;
    while (!txt.empty()) {
      const auto end = txt.find(';');
      const auto item = txt.substr(0, end);
      const auto eq = item.find('=');
      const auto key = item.substr(0, eq);
      const auto value = eq == std::string_view::npos ? std::string_view{} : item.substr(eq + 1);
      if (key == "ports") {
        spec.ports = Memory_port_budget::parse(value);
      } else if (key == "wensize" || key == "lat") {
        int64_t num = 0;
        if (std::from_chars(value.data(), value.data() + value.size(), num).ec == std::errc{}) {
          (key == "lat" ? spec.lat : spec.wensize) = num;
        }
      } else if (key == "split") {
        Memory_site site;
        const auto line = std::from_chars(value.data(), value.data() + value.size(), site.line);
        if (line.ec == std::errc{} && line.ptr != value.data() + value.size()) {
          const auto col = std::from_chars(line.ptr + 1, value.data() + value.size(), site.column);
          if (col.ec == std::errc{} && col.ptr != value.data() + value.size()) {
            site.file.assign(col.ptr + 1, value.data() + value.size());
            spec.split_lanes.push_back(std::move(site));
          }
        }
      } else if (key == "checked") {
        spec.checked = true;
      }
      txt.remove_prefix(end == std::string_view::npos ? txt.size() : end + 1);
    }
    return spec;
  }
};

// The `memory_port_src` attribute: port block -> the accesses it serves, one
// line per access (`<block>\t<line>\t<column>\t<file>`). A block merged from
// several accesses lists all of them.
class Memory_port_sources {
public:
  // The whole-array accesses (`x = m`, `m = x`) belong to no port block.
  static constexpr int whole_read_block = static_cast<int>(Ntype::Memory_readall_pid);
  static constexpr int whole_store_block = whole_read_block + 1;

  using Site = Memory_site;

  void add(int block, Site site) {
    auto& sites = sites_[block];
    if (!site.file.empty() && std::find(sites.begin(), sites.end(), site) == sites.end()) {
      sites.push_back(std::move(site));
    }
  }
  void add(int block, const hhds::Source_span& span) {
    if (!span.file.empty() && span.start_line) {
      add(block, Site{std::string(span.file), static_cast<uint64_t>(*span.start_line), static_cast<uint64_t>(span.start_col.value_or(0))});
    }
  }
  // The accesses of `from`'s block `old_block` now go through `block`.
  void merge(int block, const Memory_port_sources& from, int old_block) {
    for (const auto& site : from.of(old_block)) {
      add(block, site);
    }
  }
  [[nodiscard]] const std::vector<Site>& of(int block) const {
    static const std::vector<Site> none;
    const auto it = sites_.find(block);
    return it == sites_.end() ? none : it->second;
  }
  [[nodiscard]] bool empty() const { return sites_.empty(); }
  // A rebuilt memory keeps the accesses that have no port block.
  void merge_whole(const Memory_port_sources& from) {
    merge(whole_read_block, from, whole_read_block);
    merge(whole_store_block, from, whole_store_block);
  }

  [[nodiscard]] std::string text() const {
    std::string out;
    for (const auto& [block, sites] : sites_) {
      for (const auto& site : sites) {
        out += std::format("{}\t{}\t{}\t{}\n", block, site.line, site.column, site.file);
      }
    }
    return out;
  }
  [[nodiscard]] static Memory_port_sources parse(std::string_view txt) {
    Memory_port_sources out;
    while (!txt.empty()) {
      const auto end = txt.find('\n');
      auto line = txt.substr(0, end);
      txt.remove_prefix(end == std::string_view::npos ? txt.size() : end + 1);
      uint64_t num[3] = {};
      bool ok = true;
      for (auto& field : num) {
        const auto got = std::from_chars(line.data(), line.data() + line.size(), field);
        if (got.ec != std::errc{} || got.ptr == line.data() + line.size() || *got.ptr != '\t') {
          ok = false;
          break;
        }
        line.remove_prefix(static_cast<size_t>(got.ptr - line.data()) + 1);
      }
      if (ok) {
        out.add(static_cast<int>(num[0]), Site{std::string(line), num[1], num[2]});
      }
    }
    return out;
  }

private:
  std::map<int, std::vector<Site>> sites_;
};

struct Memory_port {
  int block = 0;    // the pin block: sink pid = block * Memory_port_stride + offset
  int ordinal = 0;  // among the reads or among the writes (the matrix index)
  bool write = false;
  bool sync = false;                         // a read whose data is registered inside the cell
  hhds::Pin_class addr, din, enable, clock;  // driver pins; invalid when not connected
};

struct Memory_view {
  int64_t bits = 0;  // 0: not a known constant
  int64_t size = 0;
  int64_t wensize = 1;
  int64_t type = Ntype::Memory_type_async;
  int64_t posclk = 1;
  hhds::Pin_class fwd, undef, initial, update, update_enable, reset;
  bool read_all = false;                   // some reader takes the whole array
  std::vector<Memory_port> reads, writes;  // each in ordinal order
  Memory_spec spec;
  Memory_port_sources sources;

  // One (read, write) cell of `fwd` or `undef`, bit `read * writes + write`.
  // nullopt: not a known constant.
  [[nodiscard]] static std::optional<bool> matrix_bit(const hhds::Pin_class& matrix, size_t bit) {
    if (matrix.is_invalid()) {
      return false;
    }
    if (!matrix.is_const() || const_of(matrix).unknown_bit_test(static_cast<int>(bit))) {
      return std::nullopt;
    }
    return const_of(matrix).bit_test(static_cast<int>(bit));
  }

  // A combinational array of one cycle, not storage.
  [[nodiscard]] bool is_array() const { return type == Ntype::Memory_type_array; }
};

[[nodiscard]] inline Memory_view memory_view(const hhds::Node_class& mem) {
  constexpr auto stride = Ntype::Memory_port_stride;
  const auto pid_of = [](std::string_view name) { return Ntype::get_sink_pid(Ntype_op::Memory, name); };
  const auto addr = pid_of("addr"), clock = pid_of("clock_pin"), din = pid_of("din"), enable = pid_of("enable"), rdport = pid_of("rdport");
  const auto number = [](const hhds::Pin_class& pin, int64_t fallback) {
    if (pin.is_invalid() || !pin.is_const()) {
      return fallback;
    }
    const auto& value = const_of(pin);
    return value.is_just_i64() && !value.has_unknowns() ? value.to_just_i64() : fallback;
  };

  std::map<hhds::Port_id, hhds::Pin_class> globals;
  std::map<hhds::Port_id, std::map<hhds::Port_id, hhds::Pin_class>> blocks;
  for (const auto& sink : mem.inp_sorted_pins()) {
    const auto pid = sink.get_port_id();
    const auto off = pid % stride;
    auto& slot = off == addr || off == clock || off == din || off == enable || off == rdport ? blocks[pid / stride][off] : globals[off];
    slot = sink.get_driver_pin();
  }

  Memory_view view;
  view.bits = number(globals[pid_of("bits")], 0);
  view.size = number(globals[pid_of("size")], 0);
  view.wensize = std::max<int64_t>(1, number(globals[pid_of("wensize")], 1));
  view.type = number(globals[pid_of("type")], Ntype::Memory_type_async);
  view.posclk = number(globals[pid_of("posclk")], 1);
  view.fwd = globals[pid_of("fwd")];
  view.undef = globals[pid_of("undef")];
  view.initial = globals[pid_of("initial")];
  view.update = globals[pid_of("update")];
  view.update_enable = globals[pid_of("update_enable")];
  view.reset = globals[pid_of("reset")];

  hhds::Pin_class shared_clock;  // one clock_pin may serve every block
  for (auto& [block, pins] : blocks) {
    if (!pins[clock].is_invalid()) {
      shared_clock = pins[clock];
      break;
    }
  }
  for (auto& [block, pins] : blocks) {
    if (pins[addr].is_invalid()) {
      continue;  // a clock-only or idle block is no port
    }
    // Without an `rdport` a block with write data is a write port.
    const auto kind = number(pins[rdport], pins[din].is_invalid() ? Ntype::Memory_rdport_async : Ntype::Memory_rdport_write);
    Memory_port port;
    port.block = static_cast<int>(block);
    port.write = kind == Ntype::Memory_rdport_write;
    port.sync = !port.write && (kind == Ntype::Memory_rdport_sync || view.type == Ntype::Memory_type_sync);
    port.addr = pins[addr];
    port.din = pins[din];
    port.enable = pins[enable];
    port.clock = pins[clock].is_invalid() ? shared_clock : pins[clock];
    auto& list = port.write ? view.writes : view.reads;
    port.ordinal = static_cast<int>(list.size());
    list.push_back(port);
  }
  for (const auto& out : mem.out_sorted_pins()) {
    view.read_all |= out.get_port_id() == Ntype::Memory_readall_pid;
  }
  if (const auto attr = mem.attr(livehd::attrs::memory_spec); attr.has()) {
    view.spec = Memory_spec::parse(attr.get());
  }
  if (const auto attr = mem.attr(livehd::attrs::memory_port_src); attr.has()) {
    view.sources = Memory_port_sources::parse(attr.get());
  }
  return view;
}

// A register-array reset writes every entry through its own write port: a constant
// value at a constant address, enabled by the reset (`if (rst) for (...) mem[i] <= 0;`,
// sync or async). Those ports are the reset, not accesses. `is_active_reset` tells
// the nets of the port's graph that are true while a reset is active: `!rst` is
// false then, and what it enables is an access.
struct Reset_terms {
  bool any = false;  // a term of the condition is an active reset
  bool all = false;  // every term is one
};

template <typename Is_active_reset>
[[nodiscard]] Reset_terms reset_terms(const hhds::Pin_class& pin, Is_active_reset&& is_active_reset, int depth = 0) {
  if (pin.is_invalid() || pin.is_const()) {
    return {};
  }
  if (is_active_reset(pin)) {
    return {.any = true, .all = true};
  }
  if (is_graph_input_pin(pin) || depth == 8) {
    return {};
  }
  const auto src = pin.get_master_node();
  const auto op = type_op_of(src);
  // A condition over the write lanes: one bit repeated or placed (`{4{rst}}`, `rst << 2`), or lanes side by side.
  if (op == Ntype_op::Mult || op == Ntype_op::SHL || op == Ntype_op::Sext) {
    hhds::Pin_class bit;
    for (const auto& sink : src.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        if (!driver.is_const()) {
          if (!bit.is_invalid() || (op != Ntype_op::Mult && sink.get_port_id() != 0)) {
            return {};
          }
          bit = driver;
        }
      }
    }
    return reset_terms(bit, is_active_reset, depth + 1);
  }
  std::vector<hhds::Pin_class> parts;
  if (op == Ntype_op::Concat) {
    for (const auto& lane : concat_lanes(src)) {
      if (!lane.value.is_const() || !const_of(lane.value).is_known_false()) {
        parts.push_back(lane.value);
      }
    }
  } else if (op == Ntype_op::Or) {
    for (const auto& sink : src.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        parts.push_back(driver);
      }
    }
  }
  const bool lanes = op == Ntype_op::Concat;  // each has a condition of its own
  Reset_terms terms{.any = lanes && !parts.empty(), .all = !parts.empty()};
  for (const auto& part : parts) {
    const auto term = reset_terms(part, is_active_reset, depth + 1);
    terms.any = lanes ? terms.any && term.any : terms.any || term.any;
    terms.all &= term.all;
  }
  return terms;
}

[[nodiscard]] inline bool is_entry_write(const Memory_port& port) {
  return port.write && port.addr.is_const() && !const_of(port.addr).has_unknowns() && !port.din.is_invalid() && port.din.is_const();
}

// Whether the whole-array write is the reset: `if (rst) mem <= 0;` on a packed array.
template <typename Is_active_reset>
[[nodiscard]] bool is_whole_reset(const Memory_view& view, Is_active_reset&& is_active_reset) {
  return !view.update.is_invalid() && view.update.is_const() && reset_terms(view.update_enable, is_active_reset).any;
}

// Which writes, by ordinal, are the reset. One that shares its condition with
// another event (`rst || flush`) is when that condition clears every entry;
// otherwise the other event writes an entry of its own (`rst || we`).
template <typename Is_active_reset>
[[nodiscard]] std::vector<bool> reset_writes(const Memory_view& view, Is_active_reset&& is_active_reset) {
  std::vector<bool> out(view.writes.size(), false);
  absl::flat_hash_map<hhds::Pin_class, std::vector<size_t>> shared;
  for (size_t i = 0; i < view.writes.size(); ++i) {
    const auto& port = view.writes[i];
    if (!is_entry_write(port)) {
      continue;
    }
    const auto terms = reset_terms(port.enable, is_active_reset);
    out[i] = terms.all;
    if (terms.any && !terms.all) {
      shared[port.enable].push_back(i);
    }
  }
  for (const auto& [enable, ports] : shared) {
    std::set<int64_t> entries;
    for (const auto i : ports) {
      if (const auto& entry = const_of(view.writes[i].addr); entry.is_just_i64()) {
        entries.insert(entry.to_just_i64());
      }
    }
    if (view.size > 0 && static_cast<int64_t>(entries.size()) == view.size) {
      for (const auto i : ports) {
        out[i] = true;
      }
    }
  }
  return out;
}

[[nodiscard]] inline bool has_fixed_address(const Memory_port& port) { return port.addr.is_const() && !const_of(port.addr).has_unknowns(); }

struct Memory_port_counts {
  size_t reads = 0, writes = 0;              // without the reset writes
  size_t fixed_reads = 0, fixed_writes = 0;  // of those, at one constant address
  size_t reset_writes = 0;                   // per-entry reset writes
  bool reset = false;                        // the contents have a reset value
};

template <typename Is_active_reset>
[[nodiscard]] Memory_port_counts memory_port_counts(const Memory_view& view, Is_active_reset&& is_active_reset) {
  Memory_port_counts counts;
  counts.reset = reset_terms(view.reset, is_active_reset).any || is_whole_reset(view, is_active_reset);
  const auto resets = reset_writes(view, is_active_reset);
  for (size_t i = 0; i < view.writes.size(); ++i) {
    const auto& port = view.writes[i];
    if (resets[i]) {
      ++counts.reset_writes;
      counts.reset = true;
    } else {
      ++counts.writes;
      counts.fixed_writes += has_fixed_address(port);
    }
  }
  counts.reads = view.reads.size();
  for (const auto& port : view.reads) {
    counts.fixed_reads += has_fixed_address(port);
  }
  return counts;
}

// The `memory_shape` attribute: what a Memory was before it became registers.
// Its port blocks are renumbered as in the lowered module: the writes in
// ordinal order, then the reads (memory_port_src of the instance as well).
struct Memory_shape {
  int64_t bits = 0, size = 0, wensize = 1, posclk = 1, sync_reads = 0;
  std::string fwd = "0", undef = "0";  // the matrices, as constants

  Memory_shape() = default;
  explicit Memory_shape(const Memory_view& view)
      : bits(view.bits), size(view.size), wensize(view.wensize), posclk(view.posclk), fwd(matrix_text(view.fwd)), undef(matrix_text(view.undef)) {
    for (const auto& port : view.reads) {
      sync_reads += port.sync;
    }
  }

  [[nodiscard]] std::string text() const {
    return std::format("bits={};size={};wensize={};posclk={};sync_reads={};fwd={};undef={};", bits, size, wensize, posclk, sync_reads, fwd, undef);
  }
  [[nodiscard]] static Memory_shape parse(std::string_view txt) {
    Memory_shape shape;
    while (!txt.empty()) {
      const auto end = txt.find(';');
      const auto item = txt.substr(0, end);
      const auto eq = item.find('=');
      const auto key = item.substr(0, eq);
      const auto value = eq == std::string_view::npos ? std::string_view{} : item.substr(eq + 1);
      if (key == "fwd" || key == "undef") {
        (key == "fwd" ? shape.fwd : shape.undef) = std::string(value);
      } else if (auto* slot = key == "bits"         ? &shape.bits
                              : key == "size"       ? &shape.size
                              : key == "wensize"    ? &shape.wensize
                              : key == "posclk"     ? &shape.posclk
                              : key == "sync_reads" ? &shape.sync_reads
                                                    : nullptr;
                 slot != nullptr) {
        std::from_chars(value.data(), value.data() + value.size(), *slot);
      }
      txt.remove_prefix(end == std::string_view::npos ? txt.size() : end + 1);
    }
    return shape;
  }

private:
  static std::string matrix_text(const hhds::Pin_class& matrix) { return matrix.is_invalid() ? "0" : matrix.is_const() ? const_of(matrix).to_pyrope() : "?"; }
};

}  // namespace livehd::graph_util
