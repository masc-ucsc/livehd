// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "memory_module.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "attr_carry.hpp"
#include "bit_facts.hpp"
#include "bus_name.hpp"
#include "debug_env.hpp"
#include "diag.hpp"
#include "file_utils.hpp"
#include "fnv1a.hpp"
#include "fold_body.hpp"
#include "graph_library_singleton.hpp"
#include "memory_view.hpp"
#include "node_util.hpp"
#include "pass.hpp"
#include "source_path.hpp"
#include "specialize.hpp"
#include "sram_macro.hpp"
#include "synth_policy.hpp"

namespace gu = livehd::graph_util;
namespace fs = std::filesystem;
namespace livehd::synth {
std::string memory_instance_key(const hhds::Node_class& mem) {
  // A region is named after its definition and what it holds (`top__a_0123456789abcdef`, pass.partition), so it gets another name when
  // other logic joins or leaves it. The memory is the same, and an edited design finds its views and its place by name.
  const std::string region{mem.get_graph()->get_name()};
  std::string_view parent{region};
  constexpr std::string_view mark = "__a_";
  if (const auto at = parent.rfind(mark); at != std::string_view::npos && at > 0) {
    const auto tail = parent.substr(at + mark.size());
    const auto digits = tail.substr(0, 16);
    // Only the partitioner's optional region disambiguator may follow the hash.
    const auto suffix = tail.substr(digits.size());
    const bool numbered
        = suffix.starts_with("_r") && suffix.size() > 2 && suffix[2] != '0' && suffix.find_first_not_of("0123456789", 2) == std::string_view::npos;
    if ((suffix.empty() || numbered) && digits.size() == 16 && digits.find_first_not_of("0123456789abcdef") == std::string_view::npos) {
      parent = parent.substr(0, at);
    }
  }
  return std::format("{:016x}", livehd::hash_util::fnv1a64(std::format("{}/{}", parent, gu::default_instance_name(mem))));
}

bool Memory_lowering_memo::restore(hhds::GraphLibrary& target, const std::string& name, const Key& key) const {
  const auto it = keys_.find(name);
  return it != keys_.end() && it->second == key && target.copy_from(definitions_, name);
}

void Memory_lowering_memo::remember(const hhds::GraphLibrary& source, const std::string& name, const Key& key) {
  if (definitions_.copy_from(source, name)) {
    keys_.insert_or_assign(name, key);
  }
}

namespace {

struct Scratch {
  fs::path path;
  // Local to one lowering invocation. Compare the complete generated RTL
  // (modulo its top name) and the transformations applied after import.
  using Key = std::pair<hhds::GraphLibrary*, Memory_lowering_memo::Key>;
  std::map<Key, std::shared_ptr<hhds::Graph>> lowered;
  Memory_lowering_memo* memo;

  explicit Scratch(Memory_lowering_memo* shared) : memo(shared) {
    // The system temporary directory (TMPDIR first), not a hard-coded /tmp: big designs lower many memories and a
    // tmpfs /tmp fills up.
    std::error_code ec;
    auto root = fs::temp_directory_path(ec);
    auto pattern = ((ec || root.empty()) ? fs::path{"/tmp"} : root) / "lhd-memory-XXXXXX";
    auto text = pattern.string();
    auto* p = mkdtemp(text.data());
    if (!p) {
      diag::err("pass.abc", "memory-scratch", "io").msg("could not create memory RTL scratch directory").fatal();
    }
    path = p;
    // The directory name is random; the generated RTL's source locations must not be, or every run mints different
    // SourceIds and the emitted source maps differ run to run.
    srcloc::register_source_alias(path.string(), "lhd-memory");
  }
  ~Scratch() {
    srcloc::unregister_source_alias(path.string());
    if (livehd::debug::env<"LHD_MEMORY_KEEP_SCRATCH">() != nullptr) {
      return;  // debugging: keep the generated RTL and yosys script for inspection
    }
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

// The files are runtime data in both source checkouts and installed/runfiles
// layouts. Use the same roots as inou.yosys's bundled-script resolver.
fs::path memory_rtl_dir() {
  std::vector<fs::path> roots{fs::current_path()};
  const char* env_roots[]
      = {livehd::debug::env<"LHD_SOURCE_ROOT">(), std::getenv("BUILD_WORKSPACE_DIRECTORY"), std::getenv("RUNFILES_DIR"), std::getenv("TEST_SRCDIR")};
  for (const char* p : env_roots) {
    if (p && *p) {
      roots.emplace_back(p);
      // livehd's own repo directory inside the runfiles tree. `_main` is the
      // ROOT module, so it is only right when livehd IS the root; as a
      // DEPENDENCY (lhdsuite, lhdtrack) the data lands under the repo name
      // instead, and the exe walk below cannot find it either because the
      // runfiles `lhd` is a symlink into bazel-out/external/<repo>, which holds
      // build outputs and no `ware/`. Same probe list as inou.yosys's bundled
      // script resolver, for the same reason.
      for (auto workspace : {"livehd+", "livehd", "_main"}) {
        roots.emplace_back(fs::path(p) / workspace);
      }
    }
  }
  // A staged driver may have a different basename and its own adjacent runfiles.
  const auto executable = file_utils::get_exe_file();
  for (auto workspace : {"livehd+", "livehd", "_main"}) {
    roots.emplace_back(fs::path(executable + ".runfiles") / workspace);
  }
  auto exe = fs::path(executable).parent_path();
  for (int i = 0; i < 6 && !exe.empty(); ++i, exe = exe.parent_path()) {
    roots.push_back(exe);
    for (auto workspace : {"livehd+", "livehd", "_main"}) {
      roots.push_back(exe / "lhd.runfiles" / workspace);
    }
  }
  for (const auto& root : roots) {
    auto dir = root / "tech/rtl";
    if (fs::is_regular_file(dir / "cgen_memory_1rd_1wr.v")) {
      return fs::absolute(dir);
    }
  }
  // Name what was probed: the failure mode is a LAYOUT mismatch, and without
  // the list the next reader has to re-derive the whole root set by hand.
  std::string tried;
  for (const auto& root : roots) {
    if (!tried.empty()) {
      tried += ", ";
    }
    tried += (root / "tech/rtl").string();
  }
  diag::err("pass.abc", "memory-rtl", "io").msg("could not locate tech/rtl/cgen_memory_*.v for memory lowering").note(std::format("probed: {}", tried)).fatal();
  return {};
}

void shape(const hhds::Pin_class& from, const hhds::Pin_class& to) {
  gu::set_bits(to, std::max(gu::bits_of(from), 1));
  gu::is_unsign(from) ? gu::set_unsign(to) : gu::set_sign(to);
}

struct Connection {
  std::string name;
  hhds::Pin_class pin;
};

// cgen wraps a stateful Memory in a `cgen_memory_*` instance whose storage
// array is named `data`; the instance name encodes the source Memory name
// (inou/cgen/cgen_verilog.cpp, decoded back in pass/lec/query.cpp).
constexpr std::string_view kEntryPrefix = "__lhdmem_h64617461_e.data[";
// The same storage as one packed inline register `reg [size*bits-1:0] ..._data`.
constexpr std::string_view kPackedStorage = "__lhdmem_h64617461_e_data";
// The lowered storage array inside the memory instance: entry N is the flop
// `_mem[N]` (core/bus_name.hpp), so the whole-design name is `<memory>._mem[N]`.
constexpr std::string_view kStorageBus = "_mem";

bool all_digits(std::string_view v) {
  return !v.empty() && std::ranges::all_of(v, [](char c) { return c >= '0' && c <= '9'; });
}

// `__lhdmem_h64617461_e.data[<idx>][<hi>:<lo>]` -> (idx, [lo, hi+1)). A
// whole-word entry (`...data[<idx>]`) and every other name yield nullopt.
struct Lane_name {
  int64_t entry = 0;
  int lo = 0;
  int hi = 0;  // exclusive
};
std::optional<Lane_name> parse_entry_lane(std::string_view name) {
  if (!name.starts_with(kEntryPrefix) || !name.ends_with("]")) {
    return std::nullopt;
  }
  const auto rest = name.substr(kEntryPrefix.size(), name.size() - kEntryPrefix.size() - 1);  // "<idx>][<hi>:<lo>"
  const auto sep = rest.find("][");
  if (sep == std::string_view::npos) {
    return std::nullopt;
  }
  const auto idx = rest.substr(0, sep);
  const auto range = rest.substr(sep + 2);
  const auto colon = range.find(':');
  if (colon == std::string_view::npos || !all_digits(idx) || !all_digits(range.substr(0, colon)) || !all_digits(range.substr(colon + 1))) {
    return std::nullopt;
  }
  Lane_name out;
  out.entry = std::stoll(std::string(idx));
  out.hi = static_cast<int>(std::stoll(std::string(range.substr(0, colon)))) + 1;
  out.lo = static_cast<int>(std::stoll(std::string(range.substr(colon + 1))));
  if (out.lo < 0 || out.hi <= out.lo) {
    return std::nullopt;
  }
  return out;
}

// The bits [lo, lo + bits) of the packed `{data[size-1], ..., data[0]}` storage.
struct Storage_lane {
  int64_t lo = 0;
  int64_t bits = 0;
};
// cgen spells the storage of a memory in two ways: the `cgen_memory_*` wrapper
// instance's array (`__lhdmem_h64617461_e.data[N]`), or one packed inline
// register (`__lhdmem_h64617461_e_data`) for a memory that is read, updated or
// reset as a whole. The importer may land either one as whole words, ranges,
// or single bits.
bool names_storage(std::string_view name) {
  constexpr auto array = kEntryPrefix.substr(0, kEntryPrefix.size() - 1);
  for (const auto base : {array, kPackedStorage}) {
    if (name.starts_with(base) && (name.size() == base.size() || name[base.size()] == '[')) {
      return true;
    }
  }
  return false;
}
// The storage bits a flop named `name` holds; nullopt when the name does not
// spell a position inside the array.
std::optional<Storage_lane> storage_lane(std::string_view name, int64_t mem_bits, int64_t mem_size) {
  if (!names_storage(name) || mem_bits <= 0 || mem_size <= 0) {
    return std::nullopt;
  }
  const bool packed = name.starts_with(kPackedStorage);
  auto rest = name.substr(packed ? kPackedStorage.size() : kEntryPrefix.size() - 1);
  // The leading `[<hi>]` or `[<hi>:<lo>]` of `rest`, removed from it.
  const auto take = [&rest]() -> std::optional<std::pair<int64_t, int64_t>> {
    const auto close = rest.find(']');
    if (!rest.starts_with('[') || close == std::string_view::npos) {
      return std::nullopt;
    }
    const auto text = rest.substr(1, close - 1);
    rest.remove_prefix(close + 1);
    const auto colon = text.find(':');
    const auto hi = text.substr(0, colon);
    const auto lo = colon == std::string_view::npos ? hi : text.substr(colon + 1);
    constexpr size_t max_digits = 18;  // fits an int64_t
    if (!all_digits(hi) || !all_digits(lo) || hi.size() > max_digits || lo.size() > max_digits) {
      return std::nullopt;
    }
    return std::pair{std::stoll(std::string(hi)), std::stoll(std::string(lo))};
  };
  int64_t base = 0;
  int64_t limit = mem_bits * mem_size;
  if (!packed) {
    const auto word = take();
    if (!word || word->first != word->second || word->first >= mem_size) {
      return std::nullopt;
    }
    base = word->first * mem_bits;
    limit = mem_bits;
  }
  Storage_lane out{base, limit};
  if (!rest.empty()) {
    const auto range = take();
    if (!range || range->first < range->second || range->first >= limit) {
      return std::nullopt;
    }
    out = {base + range->second, range->first - range->second + 1};
  }
  return rest.empty() ? std::optional(out) : std::nullopt;
}
// The standard name of a storage lane (core/bus_name.hpp): a whole entry or one
// bit of it. Any other range has no name in the standard.
std::string storage_name(const Storage_lane& lane, int64_t mem_bits) {
  const auto index = lane.lo / mem_bits;
  const auto offset = lane.lo % mem_bits;
  if (lane.bits == mem_bits && offset == 0) {
    return livehd::bus_name::entry(kStorageBus, index);
  }
  return lane.bits == 1 ? livehd::bus_name::entry_bit(kStorageBus, index, offset) : std::string{};
}

// yosys `memory_map` writes a byte-enabled entry with one $dffe per write lane
// (`data[N][15:8] <= ...`), so inou.yosys lands one PARTIAL-RANGE flop per lane
// (`<inst>.data[N][hi:lo]`) where a single-enable memory lands the whole word
// (`<inst>.data[N]`). Merge an entry's lanes back into ONE `bits`-wide flop --
// D is the lane data with each lane's own enable folded into a hold mux, Q is
// sliced back out to the lane's readers -- so the `_mem<N>` naming contract
// below holds for every write shape.
//
// Without it a byte-enabled memory keeps the yosys spelling, pass/lec's
// Memory <-> storage-bank bridge (find_mem_entry_bank) finds no bank, and the
// netlist's storage bits face the reference's array as INDEPENDENT free
// symbols: a read of a never-written entry then refutes an equivalent netlist
// at the first checked step (lhd/tests/lhd_synth_test.sh ram128_repro).
void merge_entry_lanes(hhds::Graph& g, int64_t mem_bits) {
  if (mem_bits <= 0) {
    return;
  }
  struct Lane {
    hhds::Node_class flop;
    int lo = 0;
    int hi = 0;
  };
  std::map<int64_t, std::vector<Lane>> by_entry;
  for (const auto node : g.body().nodes()) {
    if (gu::type_op_of(node) != Ntype_op::Flop) {
      continue;
    }
    if (auto ln = parse_entry_lane(gu::node_name_of(node))) {
      by_entry[ln->entry].push_back({node, ln->lo, ln->hi});
    }
  }
  for (auto& [entry, lanes] : by_entry) {
    std::ranges::sort(lanes, [](const Lane& a, const Lane& b) { return a.lo < b.lo; });
    // Merge only a TOTAL, gap-free tiling of the word at the declared widths:
    // a partially written entry holds fewer state bits than the Memory it came
    // from and has no honest whole-word flop to become.
    hhds::Pin_class clk, posclk;
    int cursor = 0;
    bool ok = true;
    bool any_init = false;
    bool all_init = true;
    for (size_t i = 0; i < lanes.size() && ok; ++i) {
      const auto& l = lanes[i];
      auto q = l.flop.get_driver_pin(0);
      if (l.lo != cursor || q.is_invalid() || gu::bits_of(q) != l.hi - l.lo) {
        ok = false;
        break;
      }
      cursor = l.hi;
      // The whole-array reset is re-applied on the merged flop further down;
      // nothing may already carry one here.
      if (!gu::get_driver_of_sink_name(l.flop, "reset_pin").is_invalid() || !gu::get_driver_of_sink_name(l.flop, "async").is_invalid()) {
        ok = false;
        break;
      }
      auto lclk = gu::get_driver_of_sink_name(l.flop, "clock_pin");
      auto lpos = gu::get_driver_of_sink_name(l.flop, "posclk");
      if (lclk.is_invalid()) {
        ok = false;
        break;
      }
      if (i == 0) {
        clk = lclk;
        posclk = lpos;
      } else if (clk != lclk || posclk != lpos) {
        ok = false;
        break;
      }
      auto init = gu::get_driver_of_sink_name(l.flop, "initial");
      if (init.is_invalid()) {
        all_init = false;
      } else {
        any_init = true;
        ok = init.is_const();
      }
    }
    if (!ok || cursor != mem_bits || lanes.size() < 2 || (any_init && !all_init)) {
      continue;
    }
    auto merged = gu::create_typed_node(g, Ntype_op::Flop);
    auto q = merged.create_driver_pin(0);
    gu::set_bits(q, static_cast<int>(mem_bits));
    gu::set_unsign(q);
    gu::setup_sink_by_name(merged, "clock_pin").connect_driver(clk);
    if (!posclk.is_invalid()) {
      gu::setup_sink_by_name(merged, "posclk").connect_driver(posclk);
    }
    if (any_init) {  // MSB-first, each lane's power-on value at its own offset
      std::string text(static_cast<size_t>(mem_bits), '0');
      for (const auto& l : lanes) {
        const auto& lane_init = gu::const_of(gu::get_driver_of_sink_name(l.flop, "initial"));
        for (int b = l.lo; b < l.hi; ++b) {
          const auto o = static_cast<size_t>(b - l.lo);
          text[static_cast<size_t>(mem_bits - 1 - b)] = lane_init.unknown_bit_test(o) ? '?' : lane_init.bit_test(o) ? '1' : '0';
        }
      }
      gu::setup_sink_by_name(merged, "initial").connect_driver(gu::create_const(g, *Dlop::from_binary(text, /*unsigned_result=*/true)));
    }
    // Per lane: the merged Q sliced back out, and the lane's D with its own
    // enable folded in (the merged flop has ONE enable pin and the lanes do not
    // agree on it).
    std::vector<hhds::Pin_class> q_slice(lanes.size()), d_lane(lanes.size());
    for (size_t i = 0; i < lanes.size(); ++i) {
      const auto& l = lanes[i];
      const int w = l.hi - l.lo;
      auto gm = gu::create_typed_node(g, Ntype_op::Get_mask);
      livehd::graph_util::connect_mask_operands(gm, q, l.lo, l.hi);
      q_slice[i] = gm.create_driver_pin(0);
      gu::set_bits(q_slice[i], w);
      gu::set_unsign(q_slice[i]);
      auto din = gu::get_driver_of_sink_name(l.flop, "din");
      auto en = gu::get_driver_of_sink_name(l.flop, "enable");
      if (en.is_invalid()) {
        d_lane[i] = din;
        continue;
      }
      auto mx = gu::create_typed_node(g, Ntype_op::Mux);  // Y = s ? p2 : p1
      gu::setup_sink_by_name(mx, "s").connect_driver(en);
      gu::setup_sink_by_name(mx, "p1").connect_driver(q_slice[i]);
      gu::setup_sink_by_name(mx, "p2").connect_driver(din);
      d_lane[i] = mx.create_driver_pin(0);
      gu::set_bits(d_lane[i], w);
      gu::set_unsign(d_lane[i]);
    }
    // Concat sinks are interleaved (value, width) pairs MSB-FIRST
    // (graph/node_util.hpp), created in descending pid order so hhds does not
    // rescan the growing pin list per pin.
    auto cat = gu::create_typed_node(g, Ntype_op::Concat);
    const int n = static_cast<int>(lanes.size());
    for (int i = n - 1; i >= 0; --i) {
      const auto slot = static_cast<size_t>(n - 1 - i);
      const auto pid = static_cast<hhds::Port_id>(2 * i);
      gu::create_const(g, *Dlop::create_integer(lanes[slot].hi - lanes[slot].lo)).connect_sink(cat.create_sink_pin(pid + 1));
      d_lane[slot].connect_sink(cat.create_sink_pin(pid));
    }
    auto packed = cat.create_driver_pin(0);
    gu::set_bits(packed, static_cast<int>(mem_bits));
    gu::set_unsign(packed);
    gu::setup_sink_by_name(merged, "din").connect_driver(packed);
    // Hand every lane reader its slice of the merged Q, then drop the lane flop.
    for (size_t i = 0; i < lanes.size(); ++i) {
      auto lq = lanes[i].flop.get_driver_pin(0);
      std::vector<hhds::Pin_class> sinks;
      for (const auto& e : lq.out_edges()) {
        sinks.push_back(e.sink);
      }
      for (const auto& sink : sinks) {
        q_slice[i].connect_sink(sink);
      }
      lanes[i].flop.del_node();
    }
    merged.attr(hhds::attrs::name).set(std::format("{}{}]", kEntryPrefix, entry));  // the whole-word spelling
  }
}

// The bits of a Memory read port's `dout` the parent actually observes, or
// nullopt when any reader may see every bit. A reader that is a Get_mask of a
// constant window `[lo, hi)` of the port observes just that window; a port
// nobody reads observes no bit at all. Any other reader (a mux arm, a
// Sub/graph output, a compare, ...) is conservatively a whole-word use.
std::optional<std::vector<bool>> observed_bits(const hhds::Pin_class& dout, int width) {
  std::vector<bool> seen(static_cast<size_t>(std::max(width, 0)), false);
  for (const auto& edge : dout.out_edges()) {
    const auto sink = edge.sink;
    const auto node = sink.get_master_node();
    // A partial write `Set_mask(dout, lo, hi, v)` (the e-graph engine's spelling of a read-modify-write; the classic engine's
    // is a Concat of Get_mask lanes) observes every bit of dout OUTSIDE its window, and reads nothing of dout inside it.
    if (gu::type_op_of(node) == Ntype_op::Set_mask && Ntype::get_sink_name(Ntype_op::Set_mask, sink.get_port_id()) == "a") {
      const auto range = gu::bit_range(node);
      if (!range) {
        return std::nullopt;
      }
      for (int b = 0; b < width; ++b) {
        if (b < range->first || b >= range->second) {
          seen[static_cast<size_t>(b)] = true;
        }
      }
      continue;
    }
    if (gu::type_op_of(node) != Ntype_op::Get_mask || Ntype::get_sink_name(Ntype_op::Get_mask, sink.get_port_id()) != "a") {
      return std::nullopt;
    }
    const auto lo = gu::get_driver_of_sink_name(node, "lo");
    const auto hi = gu::get_driver_of_sink_name(node, "hi");
    if (lo.is_invalid() || hi.is_invalid() || !lo.is_const() || !hi.is_const() || !gu::const_of(lo).is_just_i64() || !gu::const_of(hi).is_just_i64()) {
      return std::nullopt;
    }
    const auto l = gu::const_of(lo).to_just_i64();
    const auto h = gu::const_of(hi).to_just_i64();
    if (l < 0 || h <= l) {
      return std::nullopt;
    }
    for (int64_t b = l; b < h && b < width; ++b) {
      seen[static_cast<size_t>(b)] = true;
    }
    if (h > width) {
      return std::nullopt;  // a window past the port reads the sign extension: keep every bit
    }
  }
  return seen;
}

// Replace the driver of graph output `out` by its masked form.
void mask_output(hhds::Graph& g, const hhds::Pin_class& out, const std::vector<bool>& keep) {
  const auto driver = out.get_driver_pin();
  if (driver.is_invalid()) {
    return;
  }
  const auto masked = bit_facts::mask_pin(g, driver, keep);
  out.del_sink();
  masked.connect_sink(out);
}

// A write-enable lane vector that is `cond` on the lanes of a constant pattern and 0
// elsewhere: the `cond * K` cprop spells `cond ? K : 0` as, or that Mux itself. The
// lowered memory is handed the one-bit `cond` and rebuilds the vector inside, so every
// lane shares ONE net; as an independent input bit per lane, the mapper builds the
// `lane_enable & word_decode` product once per (port, word, lane) instead of once per
// (port, word).
struct Lane_enable {
  hhds::Pin_class cond;
  Dlop lanes;
};

std::optional<Lane_enable> lane_enable_of(const hhds::Pin_class& pin) {
  if (pin.is_invalid() || pin.is_const() || gu::is_graph_input_pin(pin)) {
    return std::nullopt;
  }
  const auto node = pin.get_master_node();
  const auto op = gu::type_op_of(node);
  const auto good_const = [](const hhds::Pin_class& c) {
    return c.is_const() && !gu::const_of(c).has_unknowns() && gu::const_of(c).is_integer() && !gu::const_of(c).is_negative();
  };
  const auto one_bit = [](const hhds::Pin_class& v) { return !v.is_const() && gu::bits_of(v) == 1 && gu::is_unsign(v); };
  if (op == Ntype_op::Mult) {
    std::vector<hhds::Pin_class> in;
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& d : sink.get_driver_pins()) {
        in.push_back(d);
      }
    }
    if (in.size() == 2) {
      for (int k = 0; k < 2; ++k) {
        if (good_const(in[static_cast<size_t>(k)]) && one_bit(in[static_cast<size_t>(1 - k)])) {
          return Lane_enable{in[static_cast<size_t>(1 - k)], gu::const_of(in[static_cast<size_t>(k)])};
        }
      }
    }
  } else if (op == Ntype_op::Mux) {  // Y = sel ? p2 : p1
    const auto sel = node.get_sink_pin(0).get_driver_pin();
    const auto off = node.get_sink_pin(1).get_driver_pin();
    const auto on = node.get_sink_pin(2).get_driver_pin();
    if (!sel.is_invalid() && !off.is_invalid() && !on.is_invalid() && one_bit(sel) && off.is_const() && !gu::const_of(off).has_unknowns()
        && gu::const_of(off).is_known_zero() && good_const(on)) {
      return Lane_enable{sel, gu::const_of(on)};
    }
  }
  return std::nullopt;
}

// `{lanes[w-1] ? cond : 1'b0, ..., lanes[0] ? cond : 1'b0}`: one one-bit lane per bit, all
// reading the same `cond` net.
hhds::Pin_class replicate_enable(hhds::Graph& g, const hhds::Pin_class& cond, const Dlop& lanes, int width) {
  auto cat = gu::create_typed_node(g, Ntype_op::Concat);
  for (int bit = 0; bit < width; ++bit) {  // descending pid: lane `bit` is p(2*bit), MSB at p0
    const auto pid = static_cast<hhds::Port_id>(2 * (width - 1 - bit));
    gu::create_const(g, *Dlop::create_integer(1)).connect_sink(cat.create_sink_pin(pid + 1));
    (lanes.bit_test(bit) ? cond : gu::create_const(g, *Dlop::create_integer(0))).connect_sink(cat.create_sink_pin(pid));
  }
  auto out = cat.create_driver_pin(0);
  gu::set_bits(out, width);
  gu::set_unsign(out);
  return out;
}

// `instances`: every Sub node that instantiates `parent` . A port the parent drives from one of its
// own inputs is then read through what each instance drives that input with, so the zeros a parent of `parent`
// provably feeds still reach the lowering (a region boundary between the enable logic and the memory).
std::shared_ptr<hhds::Graph> enclose(hhds::Graph& parent, const hhds::Node_class& mem, bool lower, Scratch* scratch, const fs::path& rtl_dir,
                                     const std::vector<hhds::Node_class>& instances = {}, const Direct_memory& direct = {}) {
  std::map<int, bool> read;
  std::map<int, std::string> port_names;
  hhds::Pin_class clock;
  bool single_clock = true;
  // The vector this used to be stored into was never mutated through and the
  // walk below touches nothing in `parent`, so iterate the pins in place. Sink
  // pids stay ascending (the pin chain is sorted), which is what the Memory
  // port-stride arithmetic reads.
  for (const auto& in_pin : mem.inp_sorted_pins()) {
    const auto in_drv = in_pin.get_driver_pin();
    const int pid = in_pin.get_port_id(), off = pid % Ntype::Memory_port_stride;
    if (off == 10) {
      read[pid / Ntype::Memory_port_stride] = !gu::const_of(in_drv).is_known_zero();
    }
    if (off == 2) {
      if (clock.is_invalid()) {
        clock = in_drv;
      } else if (clock != in_drv) {
        single_clock = false;
      }
    }
  }
  int nr = 0, nw = 0;
  for (const auto& [port, rd] : read) {
    port_names[port] = std::format("{}_{{}}_{}", rd ? "rd" : "wr", rd ? nr++ : nw++);
  }
  auto* lib = parent.get_io()->get_library();
  const auto source_name = gu::default_instance_name(mem);
  // Name the BLASTED form as the macro-instance form plus a `_blasted` suffix, so
  // the two are relatable by stripping that suffix instead of differing in the
  // middle of the name (it used to be `..._lowered_<hash>` vs `..._instance_<hash>`,
  // which share no usable prefix/suffix relation). Two things get easier:
  //   - LEC/semdiff can pair a bit-blasted implementation with the native memory it
  //     stands for, instead of seeing two unrelated defs;
  //   - a diff/incremental run can tell "same memory, different realization" from
  //     "different memory" by name alone.
  // The hash keys the parent/instance identity and stays where it was, so
  // uniqueness semantics are unchanged.
  const auto base = std::format("cgen_memory_{}rd_{}wr_{}{}", nr, nw, memory_instance_key(mem), lower ? "_blasted" : "");
  auto name = base;
  for (unsigned i = 1; lib->find_io(name); ++i) {
    name = base + "_" + std::to_string(i);
  }

  hhds::GraphLibrary native;
  auto io = native.create_io(name);
  auto body = io->create_graph();
  auto inner = gu::create_typed_node(*body, Ntype_op::Memory);
  inner.attr(hhds::attrs::name).set("data");
  if (auto a = mem.attr(attrs::memory_async_reset); a.has()) {
    inner.attr(attrs::memory_async_reset).set(a.get());
  }
  // The blocks keep their numbers, so the declared port spec and where each
  // access was written still describe the memory inside.
  if (auto a = mem.attr(attrs::memory_spec); a.has()) {
    inner.attr(attrs::memory_spec).set(a.get());
  }
  if (auto a = mem.attr(attrs::memory_port_src); a.has()) {
    inner.attr(attrs::memory_port_src).set(a.get());
  }
  std::vector<Connection> inputs, outputs;
  std::vector<hhds::Node_class> maybe_dead;  // lane-enable cells the module now rebuilds itself
  std::map<std::string, hhds::Pin_class> input_pins;
  hhds::Port_id next_pid = 1;
  // Whole-array reset of a LOWERED memory: kept as a module input and
  // re-applied on the storage flops after yosys `memory_map` (see below).
  std::string reset_input_name;
  std::optional<Dlop> init_const;
  int64_t mem_bits = 0;
  int64_t mem_size = 0;
  int64_t mask_width = 0;
  std::vector<std::pair<hhds::Port_id, hhds::Pin_class>> word_enables;
  // Lazy over `mem`'s own pins: every mutation in this loop lands in the CHILD
  // graph (`body`, `inner`, `io`), never in the parent body being walked.
  for (const auto& in_pin : mem.inp_pins_snapshot()) {
    const auto in_drv = in_pin.get_driver_pin();
    const int pid = in_pin.get_port_id(), off = pid % Ntype::Memory_port_stride;
    // Configuration is specialized into the child. init may instead be a
    // runtime reset-value bus, so only a constant init is a parameter.
    const bool config = off == 1 || off == 5 || off == 6 || off == 7 || off == 8 || off == 9 || off == 10 || off == 15 || (off == 11 && in_drv.is_const());
    if (off == 1 && in_drv.is_const()) {
      mem_bits = gu::const_of(in_drv).to_just_i64();
    }
    if (off == 9 && in_drv.is_const()) {
      mem_size = gu::const_of(in_drv).to_just_i64();
    }
    if (pid == 8 && in_drv.is_const() && gu::const_of(in_drv).is_just_i64()) {
      mask_width = gu::const_of(in_drv).to_just_i64();
    }
    if (off == 11 && in_drv.is_const()) {
      init_const = gu::const_of(in_drv);
    }
    hhds::Pin_class driver;
    std::string pname;
    if (config) {
      driver = gu::create_const(*body, gu::const_of(in_drv));
    } else {
      const auto field = off == 0 ? "addr" : off == 2 ? "clock" : off == 3 ? "din" : off == 4 ? "enable" : "";
      if (off == 2 && single_clock) {
        pname = "clk";
      } else if (*field && port_names.contains(pid / Ntype::Memory_port_stride)) {
        pname = port_names.at(pid / Ntype::Memory_port_stride);
        pname.replace(pname.find("{}"), 2, field);
      } else {
        pname = std::format("memory_{}", pid);
      }
      // A write-enable lane vector that is one condition on a constant lane pattern
      // enters the module as that one bit (see lane_enable_of).
      std::optional<Lane_enable> lanes;
      if (lower && off == 4 && !in_drv.is_const()) {
        lanes = lane_enable_of(in_drv);
      }
      if (!input_pins.contains(pname)) {
        io->add_input(pname, next_pid++);
        if (lanes) {
          io->set_bits(pname, 1);
          io->set_unsign(pname, true);
        } else {
          io->set_bits(pname, std::max(gu::bits_of(in_drv), 1));
          io->set_unsign(pname, gu::is_unsign(in_drv));
        }
        auto pin = body->get_input_pin(pname);
        if (lanes) {
          shape(lanes->cond, pin);
        } else {
          shape(in_drv, pin);
        }
        input_pins[pname] = pin;
        inputs.push_back({pname, lanes ? lanes->cond : in_drv});
        if (lanes) {
          // two ports can share one enable cell (cprop merges equal `cond * K`): list it once
          const auto cell = in_drv.get_master_node();
          if (std::ranges::find(maybe_dead, cell) == maybe_dead.end()) {
            maybe_dead.push_back(cell);
          }
        }
      }
      // Specialize constant-address ports without deleting their interface.
      driver = in_drv.is_const() ? gu::create_const(*body, gu::const_of(in_drv)) : input_pins.at(pname);
      if (lanes) {
        const auto width = std::max(gu::bits_of(in_drv), 1);
        if (width > 1 && pname.starts_with("wr_enable_")) {
          int ones = 0;
          while (ones < width && lanes->lanes.bit_test(ones)) {
            ++ones;
          }
          if (ones == width) {
            word_enables.emplace_back(in_pin.get_port_id(), driver);
          }
        }
        driver = replicate_enable(*body, driver, lanes->lanes, width);
      } else if (lower && !in_drv.is_const() && (off == 0 || off == 3 || off == 4)) {
        // Bits the parent provably drives with 0 (a write-enable lane vector is
        // `cond ? lanes : 0` with a constant lane pattern, an address is
        // narrower than its port, ...) are fed to the memory as constants, so
        // the lowering drops the per-bit write logic they would have kept.
        const int width = std::max(gu::bits_of(in_drv), 1);
        const auto zero = bit_facts::known_zero_bits(in_drv, width, instances);
        if (std::ranges::any_of(zero, [](bool z) { return z; })) {
          std::vector<bool> keep(zero.size());
          for (size_t i = 0; i < zero.size(); ++i) {
            keep[i] = !zero[i];
          }
          driver = bit_facts::mask_pin(*body, driver, keep);
        }
      }
    }
    if (lower && off == 14 && !config) {
      // The whole-array `reset` (every `reg m:[N]T = <const>` with a reset)
      // is NOT handed to the inner memory: the shipped cgen_memory_* wrapper
      // -- which yosys `memory_map` turns into one storage flop per entry,
      // `data[N]`, the name the `_mem<N>` rename below keys on -- has no
      // reset port, and the inline reg-array form cgen emits for a reset
      // memory is sliced by yosys `proc` into anonymous `$auto$ff.cc` flops
      // that no longer name their entry (which breaks pass/lec's memory <->
      // storage-bank bridge). The `initial` pin still rides as the wrapper's
      // INIT (power-on contents); the reset is re-applied on the lowered
      // flops: an async one as reset_pin + initial + async (the flop a scalar
      // async-reset `reg` lowers to), a sync one as each entry's
      // highest-priority write in its next-state logic.
      reset_input_name = pname;
      continue;
    }
    driver.connect_sink(inner.create_sink_pin(in_pin.get_port_id()));
  }
  // The memory's dout DRIVER PINS. The out-edge walk re-emplaced the same
  // pin once per consumer; out_sorted_pins() yields each exactly once.
  std::map<hhds::Port_id, hhds::Pin_class> douts;
  for (const auto& out_pin : mem.out_sorted_pins()) {
    douts.emplace(out_pin.get_port_id(), out_pin);
  }
  // Read-port outputs whose parent readers observe only part of the word (see
  // observed_bits): the lowered module clears the rest.
  std::map<std::string, std::vector<bool>> observed;
  for (const auto& [pid, pin] : douts) {
    auto pname = pid == Ntype::Memory_readall_pid ? std::string("read_all") : std::format("rd_dout_{}", int(pid) - nw);
    if (lower && pid != Ntype::Memory_readall_pid) {
      if (auto bits = observed_bits(pin, std::max(gu::bits_of(pin), 1)); bits) {
        observed.emplace(pname, std::move(*bits));
      }
    }
    io->add_output(pname, next_pid++);
    io->set_bits(pname, std::max(gu::bits_of(pin), 1));
    io->set_unsign(pname, gu::is_unsign(pin));
    auto driver = inner.create_driver_pin(pid);
    shape(pin, driver);
    driver.connect_sink(body->get_output_pin(pname));
    outputs.push_back({pname, pin});
  }

  const bool generated = lower && direct && observed.empty() && direct(name, inner, mem);
  if (generated && !reset_input_name.empty()) {
    // Until the generated gates replace this body it says what the module reads, and that includes the reset.
    input_pins.at(reset_input_name).connect_sink(gu::setup_sink_by_name(inner, "reset"));
  }
  std::optional<Scratch::Key> key;
  bool reused = false;
  fs::path dir;
  if (lower && !generated) {
    // One write per word instead of one per lane. Only the private RTL
    // lowering copy changes, and only if EVERY write mask is a full
    // replication. A narrower mask zero-extends and must stay partial.
    // Keep small banks in their original lane topology for mapping quality.
    // Above 64 conditional writes the per-lane RTL expansion dominates.
    constexpr int64_t max_lane_writes = 64;
    if (nw > 0 && mask_width > max_lane_writes / nw && word_enables.size() == static_cast<size_t>(nw) && mem_bits > 0 && mem_bits % mask_width == 0
        && std::ranges::all_of(word_enables, [&](const auto& e) { return gu::bits_of(inner.get_sink_pin(e.first).get_driver_pin()) == mask_width; })) {
      for (const auto& [pid, cond] : word_enables) {
        auto sink = inner.get_sink_pin(pid);
        auto cat = sink.get_driver_pin().get_master_node();
        sink.del_sink();
        cond.connect_sink(sink);
        cat.del_node();
      }
      auto width = inner.get_sink_pin(8);
      width.del_sink();
      gu::create_const(*body, *Dlop::create_integer(1)).connect_sink(width);
      diag::stat("pass.synth", "memory-word-enable", "progress").msg("{}: {} whole-word write ports, {} lanes each", name, nw, mask_width).emit();
    }
    // Use the SAME emitter as native generation, including shipped wrappers,
    // INIT, byte enables and collision policies. Only this one memory's body
    // is flattened and mapped to flops; no parent logic enters the operation.
    dir = scratch->path / name;
    fs::create_directories(dir);
    Eprp_var emit;
    emit.add(body);
    Pass::eprp.run_method_now("inou.cgen.verilog", emit,
                              {
                                  {"odir", dir.string()}
    });
    // A repeated array still needs its own module name, storage and
    // instance wiring. Reuse only the pure RTL-to-graph lowering work.
    if (auto rtl = file_utils::read_file((dir / (name + ".v")).string())) {
      if (const auto pos = rtl->find(name); pos != std::string::npos) {
        rtl->erase(pos, name.size());
        const auto async = mem.attr(attrs::memory_async_reset);
        key.emplace(lib, Memory_lowering_memo::Key{std::move(*rtl), reset_input_name, async.has() && async.get() != 0,
                                                   init_const ? init_const->to_pyrope() : "", observed});
        if (auto it = scratch->lowered.find(*key); it != scratch->lowered.end()) {
          std::vector<std::shared_ptr<hhds::Graph>> copies;
          auto copy = specialize::clone_definition(copies, it->second, name);
          copy->get_input_node().attr(attrs::specialization_origin).del();
          reused = true;
        } else if (scratch->memo && scratch->memo->restore(*lib, name, key->second)) {
          scratch->lowered.emplace(std::move(*key), lib->find_io(name)->get_graph());
          reused = true;
          diag::stat("pass.synth", "memory-lowering-reuse", "progress").msg("reused the lowered definition of {}", name).emit();
        }
      }
    }
  }
  if (lower && !generated && !reused) {
    auto script = dir / "lower.ys";
    {
      // `-keepdc` on the post-memory_map opt keeps EVERY entry's storage flop:
      // without it opt_dff folds an uninitialized entry whose next state is a
      // constant (an entry hard-wired by a clockless constant write port, e.g.
      // minion's prim_rf_2r1w_preview `assign rf_q[0] = '0`) into that
      // constant -- an X-refinement at power-on that drops the entry from the
      // `<mem>._mem[i]` storage bank, so pass/lec can no longer pair the bank
      // with the source Memory (find_mem_entry_bank needs every entry) and the
      // mapped netlist REFUTES on a read of a never-written entry. A scalar
      // constant-D reg keeps its flop the same way.
      std::ofstream out(script);
      // The wrapper's INIT loop has one iteration per entry; read_slang stops
      // at 4000 by default. The rest leaves its small per-port loops that much.
      const auto unroll_limit = std::max<int64_t>(mem_size, 0) + 4000;
      out << "read_slang --top " << name << " --no-proc --ignore-timing --unroll-limit " << unroll_limit << " -I " << rtl_dir.string() << ' '
          << (dir / (name + ".v")).string() << '\n'
          << "hierarchy -top " << name << "\nflatten\nproc -ifx\nopt -nosdff\nmemory_map\nopt -nosdff -keepdc\npmuxtree\nbmuxmap\n"
          << "yosys2lg -path {{path}}\n";
    }
    Eprp_var parsed;
    Pass::eprp.run_method_now("inou.yosys.tolg", parsed,
                              {
                                  { "files", (dir / (name + ".v")).string()},
                                  {   "top",                           name},
                                  {  "path",          (dir / "lg").string()},
                                  {"script",                script.string()}
    });
    livehd::fold_graphs(parsed, "synth.memory_module", livehd::Fold_cost::synth);
    Pass::eprp.run_method_now("pass.bitwidth", parsed, {});
    Pass::eprp.run_method_now("pass.enableopt", parsed, {});
    livehd::fold_graphs(parsed, "synth.memory_module", livehd::Fold_cost::synth, true);
    Pass::eprp.run_method_now("pass.bitwidth", parsed, {});
    auto& imported = Hhds_graph_library::instance((dir / "lg").string());
    auto result = imported.find_io(name);
    if (!result || !result->get_graph()) {
      diag::err("pass.abc", "memory-lowering", "internal").msg("memory RTL lowering did not produce '{}'", name).fatal();
    }
    // Fold any remaining partial-range flops into whole entries. The
    // importer may already have split a write lane into scalar flops.
    merge_entry_lanes(*result->get_graph(), mem_bits);
    std::vector<std::pair<hhds::Node_class, Storage_lane>> storage;
    for (const auto node : result->get_graph()->body().nodes()) {
      // The parent instance carries the source memory name. An entry's local
      // name is entry N of the storage bus `_mem` (core/bus_name.hpp):
      // `_mem[N]`, so the hierarchical name is `<memory>._mem[N]` and a
      // bit-blasted entry's DFF cells are `<memory>._mem[N][b]`. LEC still
      // proves the transition relation; the names only propose its state
      // pairing (pass/lec find_mem_entry_bank).
      if (gu::type_op_of(node) == Ntype_op::Flop) {
        const std::string old_name(gu::node_name_of(node));
        if (const auto lane = storage_lane(old_name, mem_bits, mem_size)) {
          storage.emplace_back(node, *lane);
          if (const auto local_name = storage_name(*lane, mem_bits); !local_name.empty()) {
            node.attr(hhds::attrs::name).set(local_name);
            gu::set_pin_name(node.create_driver_pin(0), local_name);
          }
        } else if (!reset_input_name.empty() && names_storage(old_name)) {
          // The reset below could not reach this register.
          diag::err("pass.abc", "memory-lowering", "internal")
              .msg("memory RTL lowering of '{}' has no array position for register '{}'", name, old_name)
              .fatal();
        }
      }
      if (gu::type_op_of(node) == Ntype_op::Memory) {
        diag::err("pass.abc", "memory-lowering", "internal").msg("memory RTL lowering retained a Memory in '{}'", name).fatal();
      }
    }
    if (!reset_input_name.empty()) {
      // Yosys names a register after the wire it drives, so one that drives
      // several pieces of wires has only the cell's own name. While part of the
      // array is unaccounted for, such a register may hold it.
      int64_t covered = 0;
      for (const auto& lane : storage) {
        covered += lane.second.bits;
      }
      if (covered < mem_bits * mem_size) {
        for (const auto node : result->get_graph()->body().nodes()) {
          if (gu::type_op_of(node) == Ntype_op::Flop && std::string_view(gu::node_name_of(node)).starts_with('$')) {
            diag::err("pass.abc", "memory-lowering", "internal")
                .msg("memory RTL lowering of '{}' cannot tell which storage register '{}' holds", name, gu::node_name_of(node))
                .fatal();
          }
        }
      }
      // Re-apply the whole-array reset on the lowered storage flops (see the
      // edge loop above): entry N resets to lane N of the init contents (0
      // when the memory has none): a flop reset_pin when the memory's reset is
      // asynchronous, otherwise a Mux in front of D (below).
      auto lowered = result->get_graph();
      auto rst = lowered->get_input_pin(reset_input_name);
      if (rst.is_invalid()) {
        diag::err("pass.abc", "memory-lowering", "internal").msg("memory RTL lowering of '{}' lost its reset input '{}'", name, reset_input_name).fatal();
      }
      const bool async_reset = [&] {
        auto a = mem.attr(attrs::memory_async_reset);
        return a.has() && a.get() != 0;
      }();
      const auto initial_pid = Ntype::get_sink_pid(Ntype_op::Flop, "initial");
      hhds::Pin_class quiet;  // Not(rst), shared by every entry flop
      // enable -> {en & !rst, en | rst}, shared by the bits of one entry
      absl::flat_hash_map<hhds::Class_index, std::pair<hhds::Pin_class, hhds::Pin_class>> gated;
      for (const auto& [node, held] : storage) {
        // memory_map seeded the power-on value from INIT on the `initial`
        // sink; the same pin is the reset value on a reset flop, so redrive it
        // with the entry's lane (they agree by construction).
        // SNAPSHOT, not the lazy view: the body DELETES the driver it finds,
        // and del_sink() is a structural mutation that would invalidate a live
        // pin iterator. The snapshot is a plain vector of handles, and only the
        // EDGE is removed (never the pin or the node), so the remaining
        // elements stay valid -- which is why the old collect-then-delete
        // second pass is no longer needed. One driver per sink pin, so dropping
        // the pin's driver IS dropping the edge this used to delete.
        for (const auto& in_pin : node.inp_pins_snapshot()) {
          if (!in_pin.is_invalid() && in_pin.get_port_id() == initial_pid) {
            in_pin.del_sink();
          }
        }
        Dlop lane = *Dlop::create_integer(0);
        if (init_const) {
          lane = *init_const->get_mask_op_opt(static_cast<int>(held.lo), static_cast<int>(held.lo + held.bits));
        }
        if (async_reset) {
          gu::create_const(*lowered, lane).connect_sink(gu::setup_sink_by_name(node, "initial"));
          rst.connect_sink(gu::setup_sink_by_name(node, "reset_pin"));
          gu::create_const(*lowered, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(node, "async"));
          continue;
        }
        // A synchronous reset is the entry's highest-priority write: D = rst ? lane : D (and it overrides the enable), so the
        // mapper sees it inside the entry's next-state cone. The flop keeps no `initial`: on a reset flop it was the reset
        // value, never a power-on value (one would keep the flop off the DFF cells). As a flop reset_pin it was applied
        // outside that cone.
        auto q = node.get_driver_pin(0);
        auto din_sink = gu::setup_sink_by_name(node, "din");
        const auto din = din_sink.get_driver_pin();
        const auto en = gu::get_driver_of_sink_name(node, "enable");
        const auto lane_pin = gu::create_const(*lowered, lane);
        const auto typed = [&](hhds::Pin_class p, int bits) {
          gu::set_bits(p, bits);
          if (bits == 1 || gu::is_unsign(q)) {
            gu::set_unsign(p);
          }
          return p;
        };
        const auto mux = [&](hhds::Pin_class s, hhds::Pin_class p1, hhds::Pin_class p2) {  // Y = s ? p2 : p1
          auto mx = gu::create_typed_node(*lowered, Ntype_op::Mux);
          gu::setup_sink_by_name(mx, "s").connect_driver(s);
          gu::setup_sink_by_name(mx, "p1").connect_driver(p1);
          gu::setup_sink_by_name(mx, "p2").connect_driver(p2);
          return typed(mx.create_driver_pin(0), gu::bits_of(q));
        };
        hhds::Pin_class next;
        const auto data = din.is_invalid() ? q : din;  // an undriven din holds the entry
        if (en.is_invalid()) {
          next = mux(rst, data, lane_pin);
        } else {
          // enable = en | rst, D = (en & !rst) ? din : lane: per entry, the shape a clear loop written as the lowest-priority
          // write port lowers to (D = hit ? din : 0). A shared `rst ? lane : din` word instead fans out to every entry.
          // The flop keeps its enable (the mappers absorb an enable flop well), widened to fire on the reset too.
          auto [it, fresh] = gated.try_emplace(en.get_class_index());
          if (fresh) {
            if (quiet.is_invalid()) {
              auto inv = gu::create_typed_node(*lowered, Ntype_op::Not);
              gu::setup_sink_pid(inv, 0).connect_driver(rst);
              quiet = typed(inv.create_driver_pin(0), 1);
            }
            auto both = gu::create_typed_node(*lowered, Ntype_op::And);
            gu::setup_sink_pid(both, 0).connect_driver(en);
            gu::setup_sink_pid(both, 0).connect_driver(quiet);
            auto any = gu::create_typed_node(*lowered, Ntype_op::Or);
            gu::setup_sink_pid(any, 0).connect_driver(en);
            gu::setup_sink_pid(any, 0).connect_driver(rst);
            it->second = {typed(both.create_driver_pin(0), 1), typed(any.create_driver_pin(0), 1)};
          }
          const auto [write, fire] = it->second;
          next = mux(write, lane_pin, data);
          auto en_sink = gu::setup_sink_by_name(node, "enable");
          en_sink.del_sink();
          fire.connect_sink(en_sink);
        }
        din_sink.del_sink();
        next.connect_sink(din_sink);
      }
    }
    for (const auto& [pname, keep] : observed) {
      if (std::ranges::all_of(keep, [](bool b) { return b; })) {
        continue;
      }
      if (const auto out = result->get_graph()->get_output_pin(pname); !out.is_invalid()) {
        mask_output(*result->get_graph(), out, keep);
      }
    }
    if (!observed.empty()) {
      livehd::fold_graphs(parsed, "synth.memory_module", livehd::Fold_cost::synth, true);
      Pass::eprp.run_method_now("pass.bitwidth", parsed, {});
    }
    if (!lib->copy_from(imported, name)) {
      diag::err("pass.abc", "memory-copy", "internal").msg("could not copy lowered memory {}", name).fatal();
    }
    imported.delete_graphio(name);
    if (key) {
      if (scratch->memo) {
        scratch->memo->remember(*lib, name, key->second);
      }
      scratch->lowered.emplace(std::move(*key), lib->find_io(name)->get_graph());
    }
  } else if (!reused) {
    if (!lib->copy_from(native, name)) {
      diag::err("pass.abc", "memory-copy", "internal").msg("could not copy native memory {}", name).fatal();
    }
  }
  auto child_io = lib->find_io(name);
  auto child = child_io->get_graph();
  child->get_input_node().attr(attrs::memory_module).set(1);
  auto inst = gu::create_typed_node(parent, Ntype_op::Sub);
  inst.set_subnode(child_io);
  gu::carry_node_attrs(mem, inst);
  gu::carry_srcid(mem, inst);
  inst.attr(hhds::attrs::name).set(source_name);
  if (lower) {
    // The array the registers stand for, with its port blocks in the numbering of the module ports.
    const auto view = gu::memory_view(mem);
    inst.attr(attrs::memory_shape).set(gu::Memory_shape(view).text());
    gu::Memory_port_sources sources;
    for (const auto& port : view.writes) {
      sources.merge(port.ordinal, view.sources, port.block);
    }
    for (const auto& port : view.reads) {
      sources.merge(nw + port.ordinal, view.sources, port.block);
    }
    sources.merge_whole(view.sources);
    if (!sources.empty()) {
      inst.attr(attrs::memory_port_src).set(sources.text());
    }
  }
  for (const auto& c : inputs) {
    c.pin.connect_sink(inst.create_sink_pin(child_io->get_input_port_id(c.name)));
  }
  for (const auto& c : outputs) {
    auto driver = inst.create_driver_pin(child_io->get_output_port_id(c.name));
    shape(c.pin, driver);
    std::vector<hhds::Pin_class> sinks;
    for (const auto& e : c.pin.out_edges()) {
      sinks.push_back(e.sink);
    }
    for (const auto& sink : sinks) {
      driver.connect_sink(sink);
    }
  }
  mem.del_node();
  for (auto node : maybe_dead) {
    if (!node.is_invalid() && !node.has_out_edges()) {
      node.del_node();
    }
  }
  return child;
}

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

std::shared_ptr<hhds::Graph> enclose_native_memory(hhds::Graph& parent, const hhds::Node_class& mem) {
  if (!gu::has_name(mem)) {
    mem.attr(hhds::attrs::name).set(gu::default_instance_name(mem));
  }
  return enclose(parent, mem, false, nullptr, fs::path{});
}

std::vector<std::shared_ptr<hhds::Graph>> build_memory_modules(const std::vector<std::shared_ptr<hhds::Graph>>& graphs, Memory_fold pass_mode,
                                                               uint64_t max_bits, bool drop_init, std::vector<Memory_row>* report, const Direct_memory& direct,
                                                               Memory_lowering_memo* memo) {
  std::vector<std::shared_ptr<hhds::Graph>> modules;
  std::unique_ptr<Scratch> scratch;
  fs::path rtl;
  // Who instantiates each definition, for the facts a port reads across its parent's inputs.
  std::map<const hhds::Graph*, std::vector<hhds::Node_class>> instances_of;
  for (const auto& graph : graphs) {
    if (!graph) {
      continue;
    }
    for (const auto node : graph->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Sub && !node.is_loop_subnode()) {
        if (const auto callee = node.get_subnode_graph()) {
          instances_of[callee.get()].push_back(node);
        }
      }
    }
  }
  static const std::vector<hhds::Node_class> no_instances;
  for (const auto& graph : graphs) {
    if (!graph || graph->get_input_node().attr(attrs::memory_module).has()) {
      continue;
    }
    const auto inst_it = instances_of.find(graph.get());
    const auto& instances = inst_it == instances_of.end() ? no_instances : inst_it->second;
    std::vector<hhds::Node_class> memories;
    for (const auto node : graph->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Memory) {
        memories.push_back(node);
      }
    }
    for (const auto& mem : memories) {
      // An external loader can supply every bit, even with no functional writer.
      // Preserve the native macro boundary; never specialize it to the image.
      if (gu::memory_image_of(mem)) {
        if (report) {
          report->push_back({std::string(graph->get_name()), gu::has_name(mem) ? std::string(mem.get_name()) : gu::default_instance_name(mem), 0, 0, 0, 0,
                             "native", "loader-image"});
        }
        continue;
      }
      // Assign the fallback before either realization can clone/re-number it.
      if (!gu::has_name(mem)) {
        mem.attr(hhds::attrs::name).set(gu::default_instance_name(mem));
      }
      uint64_t bits = 0, size = 0;
      bool inline_array = false;
      // Every read/write port block carries exactly one address pin (offset 0
      // of its Memory_port_stride block), so counting those edges counts ports.
      uint64_t ports = 0;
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
      // Bit-blasting maps every entry to ONE storage flop, and a flop has one
      // clock: an entry two write clocks can update has no flop realization.
      // yosys `memory_map` refuses such a memory ("write clock N is
      // incompatible with other clocks") and leaves bare $memrd/$memwr cells,
      // which the lowered module used to drop SILENTLY -- an empty `_blasted`
      // body with every read output undriven, rc=0. Keep the native
      // (cgen_memory_multiclock_*) instance instead, in every fold mode; a
      // forced memory=true is warned that it was overridden.
      // A source `synth.memory` pin (flops|macro|auto) overrides the pass-wide
      // fold mode for this one memory.
      Memory_fold mode = pass_mode;
      std::string source = "pass memory=" + std::string(memory_fold_name(pass_mode));
      if (const auto a = mem.attr(attrs::synth_policy); a.has()) {
        const auto pin = livehd::synth_attr::get(livehd::synth_attr::read(a.get()), "memory", "auto");
        if (pin == "flops") {
          mode = Memory_fold::Always;
          source = "pin synth.memory=flops";
        } else if (pin == "macro") {
          mode = Memory_fold::Never;
          source = "pin synth.memory=macro";
        }
      }
      const size_t wr_clocks = write_clock_count(mem);
      const auto record = [&](std::string_view realization, std::string reason) {
        if (report) {
          report->push_back({std::string(graph->get_name()), std::string(gu::default_instance_name(mem)), bits, size, ports, wr_clocks,
                             std::string(realization), std::move(reason)});
        }
      };
      if (wr_clocks > 1) {
        if (mode != Memory_fold::Never) {
          auto note = mode == Memory_fold::Always ? diag::warn("pass.abc", "memory-multiclock", "unsupported")
                                                  : diag::info("pass.abc", "memory-multiclock", "unsupported");
          note.msg(
                  "memory '{}': its write ports use {} different clocks, so it has no single-clock flop realization; "
                  "keeping its native instance instead of bit-blasting it",
                  gu::default_instance_name(mem), wr_clocks)
              .emit();
        }
        record(inline_array ? "inline-array" : "native", "multiclock write ports (" + std::to_string(wr_clocks) + " clocks)");
        if (!inline_array) {
          continue;
        }
        modules.push_back(enclose(*graph, mem, false, nullptr, rtl));
        continue;
      }
      // The division form never overflows; an unknown `bits` is not oversized.
      const bool oversized = max_bits && bits && size > max_bits / bits;
      const bool many_ports = ports > kAutoFoldPortsAbove;
      bool map = mode == Memory_fold::Always;
      if (generates_sram(mode)) {
        // The synth.memory=sram flow: a generated macro has any number of ports, so neither `oversized` nor
        // `many_ports` applies. A memory folds when it is below the smallest macro (memory_max_bits)
        // or when no macro can realize it.
        const auto why_not = sram_macro_refusal(mem, drop_init);
        const bool tiny = max_bits && bits && size < (max_bits + bits - 1) / bits;
        // sram_fit (placed `auto`): only a shape an SRAM macro generator would produce becomes a macro; a shallow or
        // many-ported array (a register file) is cheaper and placeable as flops.
        const bool shallow = mode == Memory_fold::SramFit && size < kSramFitMinDepth;
        const bool ported = mode == Memory_fold::SramFit && ports > kSramFitMaxPorts;
        map = tiny || shallow || ported || !why_not.empty();
        const std::string tag = std::string(memory_fold_name(mode)) + ": ";
        record(map ? "flops" : (inline_array ? "inline-array" : "sram"),
               tiny               ? tag + std::to_string(size * bits) + " bits < macro minimum " + std::to_string(max_bits)
               : shallow          ? tag + std::to_string(size) + " entries < " + std::to_string(kSramFitMinDepth) + " (no SRAM macro shape)"
               : ported           ? tag + std::to_string(ports) + " ports > " + std::to_string(kSramFitMaxPorts) + " (no SRAM macro shape)"
               : !why_not.empty() ? tag + "no macro (" + why_not + ")"
                                  : tag + "becomes a macro");
      } else if (mode == Memory_fold::Auto) {
        // `many_ports` deliberately OVERRIDES memory_max_bits. It is a
        // MACRO-REALIZABILITY fact, not a budget: tech/rtl ships cgen_memory_*
        // only up to 4rd_2wr, so there is no macro for an over-3-port array and
        // keeping it native emits an instantiation of a module that does not
        // exist. Measured 2026-09-16: dropping this override made dino's
        // netlist reference `cgen_memory_4rd_32wr_nofwd`, which is not in
        // tech/rtl -- an unsynthesizable netlist.
        //
        // The cost is real and is NOT fixed here: folding dino's 32x64 36-port
        // regfile bit-blasts it into ~15409 nodes, and because
        // //bench:dino_synth_lec_synth compares the pre-synthesis design (native
        // Memory) against the mapped netlist (bit-blasted), LEC sees ~2048
        // unmatched state cuts and goes UNKNOWN in 3042s where memory=false
        // PROVES in 145s. That asymmetry belongs to pass/lec -- it should pair a
        // native memory with the `_blasted` realization that stands for it --
        // not to this predicate. Do not "fix" the LEC symptom by making the
        // netlist unimplementable.
        map = !oversized || many_ports;
        if (map && oversized) {
          // Folded on port count alone. Say so: the storage is above the
          // threshold the user set, and this is the reason it folded anyway.
          diag::info("pass.abc", "memory-ports", "unsupported")
              .msg(
                  "memory '{}': {} ports (over {}) has no macro realization; bit-blasting its {} x {} = {} bits despite "
                  "memory_max_bits={}",
                  gu::default_instance_name(mem), ports, kAutoFoldPortsAbove, size, bits, size * bits, max_bits)
              .emit();
        } else if (!map) {
          // The documented `auto` outcome, so a note and not a warning -- the
          // user just needs to see WHICH memory it was to raise the limit (or
          // pass memory=true) deliberately.
          diag::info("pass.abc", "memory-max-bits", "unsupported")
              .msg(
                  "memory '{}': {} x {} = {} bits exceeds memory_max_bits={}; keeping its native instance (memory=true folds "
                  "it anyway)",
                  gu::default_instance_name(mem), size, bits, size * bits, max_bits)
              .emit();
        }
      }
      if (!generates_sram(mode)) {
        std::string why = source;
        if (mode == Memory_fold::Auto) {
          why = map ? (oversized ? "auto: " + std::to_string(ports) + " ports > " + std::to_string(kAutoFoldPortsAbove) + " has no macro"
                                 : "auto: " + std::to_string(size * bits) + " bits <= memory_max_bits")
                    : "auto: " + std::to_string(size * bits) + " bits > memory_max_bits=" + std::to_string(max_bits);
        }
        record(map ? "flops" : (inline_array ? "inline-array" : "native"), std::move(why));
      }
      if (drop_init && !map && generates_sram(pass_mode) && drop_contents_for_macro(mem)) {
        diag::warn("pass.synth", "memory-init-dropped", "unsupported")
            .msg("memory '{}': synth.drop_init=true discarded its power-on contents ({} x {} bits): it becomes an SRAM macro", gu::default_instance_name(mem),
                 size, bits)
            .emit();
      }
      if (!map && !inline_array) {
        continue;
      }
      if (map && !scratch) {
        scratch = std::make_unique<Scratch>(memo);
        fs::create_directory_symlink(memory_rtl_dir(), scratch->path / "rtl");
        rtl = scratch->path / "rtl";
      }
      modules.push_back(enclose(*graph, mem, map, scratch.get(), rtl, instances, direct));
    }
  }
  return modules;
}
}  // namespace livehd::synth
