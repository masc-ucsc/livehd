// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "satopt_memory.hpp"

#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <mutex>
#include <print>

#include "attr_carry.hpp"
#include "json_util.hpp"
#include "memory_view.hpp"
#include "node_util.hpp"
#include "prove.hpp"
#include "rapidjson/document.h"
#include "satopt.hpp"
#include "satopt_detail.hpp"

namespace livehd::satopt {
namespace {
namespace gu = livehd::graph_util;
using Pin = hhds::Pin_class;
using Node = hhds::Node_class;
using Verdict = livehd::formal::Verdict;
constexpr int stride = Ntype::Memory_port_stride;
struct Port {
  Pin a, d, en, clk;
  std::vector<int> original;
  int block = -1;  // the memory's pin block (shared profile: edits in place)
};
struct Build : detail::Arm_builder {
  Pin konst(int64_t v) { return gu::create_const(g, *Dlop::create_integer(v)); }
  Pin binary(Ntype_op op, Pin a, Pin b, int width) {
    auto n = node(op);
    a.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    b.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    return output(n, width);
  }
  Pin boolean(Pin a) {
    if (a.is_const()) {
      return konst(!gu::const_of(a).is_known_zero());
    }
    auto n = node(Ntype_op::Ror);
    a.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    return output(n, 1);
  }
  Pin mux(Pin s, Pin a, Pin b, int width) {
    if (a == b) {
      return a;
    }
    auto n = node(Ntype_op::Mux);
    s.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    a.connect_sink(livehd::graph_util::setup_sink_pid(n, 1));
    b.connect_sink(livehd::graph_util::setup_sink_pid(n, 2));
    return output(n, width);
  }
  static int pin_width(Pin p) { return p.is_const() ? std::max(1, gu::const_of(p).get_signed_bits()) : std::max(1, gu::real_width(p)); }
  Pin zero_extend(Pin p, int target) {
    const int source = pin_width(p);
    if (source >= target) {
      return p;
    }
    auto n = node(Ntype_op::Concat);
    konst(0).connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    konst(target - source).connect_sink(livehd::graph_util::setup_sink_pid(n, 1));
    p.connect_sink(livehd::graph_util::setup_sink_pid(n, 2));
    konst(source).connect_sink(livehd::graph_util::setup_sink_pid(n, 3));
    return output(n, target);
  }
  Pin address_mux(Pin s, Pin a, Pin b) {
    const int target = std::max(pin_width(a), pin_width(b));
    return mux(s, zero_extend(a, target), zero_extend(b, target), target);
  }
  Pin slice(Pin a, int lo, int width) { return Arm_builder::slice(a, lo, lo + width); }
  // Compress an address after deleting an invariant dimension. Selecting all
  // bits except `bit` is two windows, not a legal sparse Get_mask operand.
  Pin remove_address_bit(Pin address, int bit) {
    const int address_width = std::max(pin_width(address), bit + 1);
    if (address.is_const()) {
      const auto& value = gu::const_of(address);
      const auto low = value.get_mask_op_opt(0, bit);
      const auto high = value.get_mask_op_opt(bit + 1, address_width);
      return gu::create_const(g, *low->or_op(*high->shl_op(*Dlop::create_integer(bit))));
    }
    if (bit >= pin_width(address)) {
      return address;
    }
    if (address_width == 1) {
      return konst(0);
    }
    if (bit == 0) {
      return slice(address, 1, address_width - 1);
    }
    if (bit == address_width - 1) {
      return slice(address, 0, bit);
    }
    auto combined = node(Ntype_op::Concat);
    slice(address, bit + 1, address_width - bit - 1).connect_sink(livehd::graph_util::setup_sink_pid(combined, 0));
    konst(address_width - bit - 1).connect_sink(livehd::graph_util::setup_sink_pid(combined, 1));
    slice(address, 0, bit).connect_sink(livehd::graph_util::setup_sink_pid(combined, 2));
    konst(bit).connect_sink(livehd::graph_util::setup_sink_pid(combined, 3));
    return output(combined, address_width - 1);
  }
  Pin pack(const std::vector<Pin>& lanes, int width) {
    if (lanes.size() == 1) {
      return lanes.front();
    }
    auto n = node(Ntype_op::Concat);
    for (int i = static_cast<int>(lanes.size()) - 1; i >= 0; --i) {
      konst(width).connect_sink(livehd::graph_util::setup_sink_pid(n, 2 * i + 1));
      lanes[lanes.size() - 1 - i].connect_sink(livehd::graph_util::setup_sink_pid(n, 2 * i));
    }
    return output(n, static_cast<int>(lanes.size()) * width);
  }
};
int literal(Pin p, int fallback) {
  if (!p.is_const()) {
    return fallback;
  }
  const auto& c = gu::const_of(p);
  if (c.has_unknowns() || !c.is_just_i64()) {
    return fallback;
  }
  const auto value = c.to_just_i64();
  return value >= std::numeric_limits<int>::min() && value <= std::numeric_limits<int>::max() ? static_cast<int>(value) : fallback;
}
int width(Pin p) { return p.is_const() ? std::max(1, gu::const_of(p).get_signed_bits()) : std::max(1, gu::bits_of(p)); }
bool same(Pin a, Pin b) { return a == b || (a.is_const() && b.is_const() && gu::const_of(a).is_known_eq(gu::const_of(b))); }

// Each answer stands alone, so a run the budget cut short keeps (and caches)
// the answers it got; a query it could not afford is answered `not proven`
// and never cached. `options` is the proof-relevant budget (Budget::proof_key).
// A reused answer charges what it cost, in the cold run's order, so warm and
// cold runs leave the same budget to what follows.
constexpr int kMemoryCacheVersion = 3;
struct Memory_answer {
  bool value = false;
  uint64_t work = 0;
};
struct Memory_queries {
  std::string source, options;
  std::map<std::string, Memory_answer> answers;
  Meter* meter = nullptr;
  uint64_t asked = 0, proven = 0, reused = 0, budget_skips = 0;
  template <class Query>
  bool ask(const std::string& key, const formal::Prover& prover, const Query& query) {
    if (auto it = answers.find(key); it != answers.end()) {
      // The cold run's charges, in its order: the query gate, then the work
      // after the fact (which may exhaust the stage just as it did then).
      if (meter && !meter->query()) {
        ++budget_skips;
        return false;
      }
      if (meter) {
        meter->work(it->second.work);
      }
      ++reused;
      return it->second.value;
    }
    if (meter && !meter->query()) {
      ++budget_skips;
      return false;
    }
    ++asked;
    const auto before = prover.work();
    const bool result = query();
    const auto work = prover.work() - before;
    if (meter) {
      meter->work(work);
    }
    proven += result;
    answers.emplace(key, Memory_answer{result, work});
    return result;
  }
};
std::map<std::string, Memory_queries> query_cache;
std::mutex query_cache_mutex;
void read_queries(const std::string& path, Memory_queries& queries, const std::string& source, const std::string& options) {
  queries = {source, options, {}};
  std::ifstream input(path);
  std::string text((std::istreambuf_iterator<char>(input)), {});
  rapidjson::Document doc;
  doc.Parse(text.c_str());
  if (!doc.IsObject() || !doc.HasMember("version") || !doc["version"].IsInt() || doc["version"].GetInt() != kMemoryCacheVersion || !doc.HasMember("source")
      || !doc["source"].IsString() || doc["source"].GetString() != source || !doc.HasMember("options") || !doc["options"].IsString()
      || doc["options"].GetString() != options || !doc.HasMember("answers") || !doc["answers"].IsObject()) {
    return;
  }
  for (const auto& member : doc["answers"].GetObject()) {
    const auto& v = member.value;
    if (v.IsArray() && v.Size() == 2 && v[0].IsBool() && v[1].IsUint64()) {
      queries.answers[member.name.GetString()] = {v[0].GetBool(), v[1].GetUint64()};
    }
  }
}
void write_queries(const std::string& path, const Memory_queries& queries) {
  auto text = std::format("{{\"version\":{},\"source\":\"{}\",\"options\":\"{}\",\"answers\":{{", kMemoryCacheVersion, json_util::escape(queries.source),
                          json_util::escape(queries.options));
  const char* separator = "";
  for (const auto& [key, answer] : queries.answers) {
    text += std::format("{}\"{}\":[{},{}]", separator, json_util::escape(key), answer.value ? "true" : "false", answer.work);
    separator = ",";
  }
  detail::write_atomic(path, text + "}}\n");
}

// Prefilter only: an unavailable seed never rules a candidate in or proves it.
struct Proofs {
  Memory_queries& cache;
  absl::flat_hash_map<Pin, std::string> identities;
  std::string identity(Pin p) {
    if (p.is_const()) {
      return "const:" + satopt_constant_key(gu::const_of(p));
    }
    if (auto it = identities.find(p); it != identities.end()) {
      return it->second;
    }
    auto n = p.get_master_node();
    std::string key = std::format("{}:{}:{}:{}:{}", n.get_debug_nid(), p.get_port_id(), static_cast<int>(gu::type_op_of(n)), width(p), gu::is_unsign(p));
    // The whole source descriptor gates the original graph. Include the direct
    // inputs too so generated enable/address helpers cannot share a query key
    // merely because their allocation order gave them the same node id.
    for (const auto& in_pin : n.inp_sorted_pins()) {
      const auto in_drv = in_pin.get_driver_pin();
      key += std::format("|{}:{}:{}", in_pin.get_port_id(), in_drv.get_debug_pid(), in_drv.is_const() ? satopt_constant_key(gu::const_of(in_drv)) : "");
    }
    identities[p] = key;
    return key;
  }
  int address_bits;
  Satopt_seeds seeds;
  formal::Prover prover;
  std::string prefix;  // shared-profile answers (unstamped widths rejected) keep their own keys
  explicit Proofs(hhds::Graph* graph, int depth, Memory_queries& queries, bool shared = false)
      : cache(queries)
      , address_bits(std::max(1, static_cast<int>(std::bit_width(static_cast<unsigned>(depth - 1)))))
      , seeds(queries.meter ? queries.meter->budget().samples : Budget{}.samples)
      , prover(graph, detail::prove_options(queries.meter ? queries.meter->budget() : Budget{}, false, shared))
      , prefix(shared ? "shared:" : "") {}
  Proofs(const Proofs&) = delete;
  Proofs& operator=(const Proofs&) = delete;
  bool dead(Pin en) {
    if (en.is_known_false()) {
      return true;
    }
    auto values = seeds.sample(en);
    if (values) {
      for (const auto& v : *values) {
        if (!v.is_known_zero()) {
          return false;
        }
      }
    }
    return cache.ask(prefix + "dead:" + identity(en), prover, [&] { return prover.is_false(en).verdict == Verdict::Proven; });
  }
  bool exclusive(Pin a, Pin b) {
    auto va = seeds.sample(a), vb = seeds.sample(b);
    if (va && vb) {
      for (size_t i = 0; i < std::min(va->size(), vb->size()); ++i) {
        if (!(*va)[i].is_known_zero() && !(*vb)[i].is_known_zero()) {
          return false;
        }
      }
    }
    return cache.ask("exclusive:" + identity(a) + ":" + identity(b), prover, [&] { return prover.are_exclusive({a, b}).verdict == Verdict::Proven; });
  }
  bool relation(const Port& a, const Port& b, bool equal) {
    if (equal && same(a.a, b.a)) {
      return true;
    }
    auto aa = seeds.sample(a.a), ba = seeds.sample(b.a), ae = seeds.sample(a.en), be = seeds.sample(b.en);
    if (aa && ba && ae && be) {
      for (size_t i = 0; i < std::min({aa->size(), ba->size(), ae->size(), be->size()}); ++i) {
        if ((*ae)[i].is_known_zero() || (*be)[i].is_known_zero()) {
          continue;
        }
        if ((*aa)[i].is_known_eq((*ba)[i]) != equal) {
          return false;
        }
      }
    }
    auto key = std::format("relation:{}:{}:{}:{}:{}:{}", address_bits, equal, identity(a.a), identity(b.a), identity(a.en), identity(b.en));
    return cache.ask(key, prover, [&] {
      auto result
          = equal ? prover.equal_when(a.a, b.a, {a.en, b.en}, std::max(width(a.a), width(b.a))) : prover.never_collide(a.a, b.a, {a.en, b.en}, address_bits);
      return result.verdict == Verdict::Proven;
    });
  }
};

void optimize(hhds::Graph& g, Node mem, Memory_satopt& stats, Memory_queries& queries, Profile profile) {
  // A loader addresses the declared storage independently of functional RTL.
  // Compaction would require rewriting that external address/data contract.
  if (gu::memory_image_of(mem)) {
    return;
  }
  const auto memory_pid = [](std::string_view name) { return static_cast<int>(Ntype::get_sink_pid(Ntype_op::Memory, name)); };
  const int addr = memory_pid("addr"), bits = memory_pid("bits"), clock = memory_pid("clock_pin"), din = memory_pid("din"), enable = memory_pid("enable");
  const int fwd = memory_pid("fwd"), posclk = memory_pid("posclk"), type = memory_pid("type"), wensize = memory_pid("wensize"), size = memory_pid("size");
  const int rdport = memory_pid("rdport"), init = memory_pid("initial"), update = memory_pid("update"), reset = memory_pid("reset"),
            undef = memory_pid("undef");
  std::map<int, Pin> globals;
  std::map<int, std::map<int, Pin>> blocks;
  for (const auto& in_pin : mem.inp_sorted_pins()) {
    const auto in_drv = in_pin.get_driver_pin();
    int raw = in_pin.get_port_id(), off = raw % stride;
    if (off == addr || off == clock || off == din || off == enable || off == rdport) {
      blocks[raw / stride][off] = in_drv;
    } else {
      globals[off] = in_drv;
    }
  }
  const int word = literal(globals[bits], 0), depth = literal(globals[size], 0), lanes = literal(globals[wensize], 1);
  const int kind = literal(globals[type], 0);
  // A reset restores the constant `initial` contents and tops every write; every edit below keeps that (address
  // compaction rewrites `initial` with the array). A runtime reset-value bus is left alone.
  const bool runtime_reset = !globals[reset].is_invalid() && !globals[init].is_invalid()
                             && (!globals[init].is_const() || gu::const_of(globals[init]).has_unknowns());
  if (word <= 0 || word > 65536 || depth <= 0 || lanes <= 0 || word % lanes || kind == Ntype::Memory_type_array || !globals[update].is_invalid()
      || runtime_reset || literal(globals[posclk], 1) != 1) {
    return;
  }
  if (auto attr = mem.attr(livehd::attrs::memory_async_reset); attr.has() && attr.get() != 0) {
    return;
  }
  for (int matrix : {fwd, undef}) {
    if (!globals[matrix].is_invalid() && (!globals[matrix].is_const() || gu::const_of(globals[matrix]).has_unknowns())) {
      return;
    }
  }
  Build B{
      {g, mem}
  };
  Pin shared_clock;
  for (const auto& [block, fields] : blocks) {
    (void)block;
    if (auto it = fields.find(clock); it != fields.end()) {
      shared_clock = it->second;
      break;
    }
  }
  std::vector<Port> writes, reads;
  for (auto& [block, fields] : blocks) {
    if (fields[addr].is_invalid()) {
      continue;
    }
    bool read = literal(fields[rdport], fields[din].is_invalid() ? 1 : 0) == 1;
    Port p{fields[addr], fields[din], fields[enable], fields[clock], {static_cast<int>((read ? reads : writes).size())}, block};
    if (p.clk.is_invalid()) {
      p.clk = shared_clock;
    }
    if (p.en.is_invalid()) {
      p.en = read ? B.konst(1) : gu::create_const(g, *Dlop::get_mask_value(lanes));
    }
    if ((!p.a.is_const() && !gu::is_unsign(p.a)) || (p.a.is_const() && gu::const_of(p.a).is_negative())) {
      return;
    }
    if (!read && p.d.is_invalid()) {
      return;
    }
    (read ? reads : writes).push_back(p);
  }
  // Transform only the same-edge model that the Memory cell can represent.
  for (const auto& p : writes) {
    if (p.clk != shared_clock) {
      return;
    }
  }
  if (kind == 1) {
    for (const auto& p : reads) {
      if (p.clk != shared_clock) {
        return;
      }
    }
  }
  if (profile == Profile::shared) {
    // Only exact, in-place edits: a rebuilt Memory changes its identity and
    // LEC's occurrence pairing, dead-read and read-merge rewrites refine a
    // disabled read (sim still reads it), and collision clearing can leave a
    // non-prefix ordering row sim cannot model. A write enable proven never
    // active is tied to 0 on the port itself.
    Proofs proof(&g, depth, queries, true);
    for (const auto& p : writes) {
      if (p.en.is_const() || !proof.dead(p.en)) {
        continue;
      }
      const auto sink = mem.create_sink_pin(static_cast<hhds::Port_id>(p.block * stride + enable));
      gu::drop_drivers(sink);
      B.konst(0).connect_sink(sink);
      ++stats.dead_ports;
    }
    return;
  }
  const auto original_reads = reads, original_writes = writes;
  const size_t old_writes = writes.size();
  std::vector<std::vector<bool>> forward(reads.size(), std::vector<bool>(writes.size())), unknown = forward;
  for (size_t r = 0; r < reads.size(); ++r) {
    for (size_t w = 0; w < writes.size(); ++w) {
      forward[r][w] = globals[fwd].is_const() && gu::const_of(globals[fwd]).bit_test(r * writes.size() + w);
      unknown[r][w] = globals[undef].is_const() && gu::const_of(globals[undef]).bit_test(r * writes.size() + w);
    }
  }
  Proofs proof(&g, depth, queries);
  bool changed = false;
  // Remove a fixed address dimension only when every access has that same
  // bit, the depth is a power of two, and no whole-array view can observe the
  // discarded entries. Preserve the selected initialization words exactly.
  bool has_readall = false;
  for (const auto& out_pin : mem.out_sorted_pins()) {  // a port test: pins, not consumers
    has_readall |= out_pin.get_port_id() == Ntype::Memory_readall_pid;
  }
  if (!has_readall && depth > 1 && (depth & (depth - 1)) == 0 && depth <= 65536 && static_cast<uint64_t>(word) * depth <= 1048576
      && (globals[init].is_invalid() || (globals[init].is_const() && !gu::const_of(globals[init]).has_unknowns()))) {
    for (int bit = 0; (uint64_t{1} << bit) < static_cast<uint64_t>(depth); ++bit) {
      std::optional<bool> fixed;
      bool agrees = !writes.empty() || !reads.empty();
      for (const auto* ports : {&writes, &reads}) {
        for (const auto& port : *ports) {
          auto values = proof.seeds.sample(port.a);
          if (!values || (!port.a.is_const() && !gu::is_unsign(port.a))) {
            agrees = false;
            break;
          }
          bool value = (*values)[0].bit_test(bit);
          for (const auto& seed : *values) {
            agrees &= seed.bit_test(bit) == value;
          }
          if (fixed && *fixed != value) {
            agrees = false;
          }
          fixed = value;
          if (!agrees) {
            break;
          }
          if (port.a.is_const()) {
            agrees &= !gu::const_of(port.a).is_negative();
          } else if (bit >= width(port.a)) {
            agrees &= !value;
          } else {
            agrees &= queries.ask(std::format("bit:{}:{}:{}", proof.identity(port.a), bit, value), proof.prover,
                                  [&] { return proof.prover.constant_bit(port.a, bit, value).verdict == Verdict::Proven; });
          }
        }
      }
      if (!agrees || !fixed) {
        continue;
      }
      if (globals[init].is_const()) {
        const auto& old = gu::const_of(globals[init]);
        std::vector<Dlop> words;
        words.reserve(depth / 2);
        for (int entry = depth / 2 - 1; entry >= 0; --entry) {
          int original = ((entry >> bit) << (bit + 1)) | (static_cast<int>(*fixed) << bit) | (entry & ((1 << bit) - 1));
          words.push_back(*old.get_mask_op_opt(original * word, (original + 1) * word));
        }
        std::vector<Dlop::Concat_lane> init_lanes;
        for (const auto& value : words) {
          init_lanes.push_back({&value, word});
        }
        globals[init] = gu::create_const(g, *Dlop::concat_op(init_lanes));
      }
      globals[size] = B.konst(depth / 2);
      absl::flat_hash_map<Pin, Pin> narrowed;  // one address pin may serve a read and a write
      for (auto* ports : {&writes, &reads}) {
        for (auto& port : *ports) {
          auto [it, fresh] = narrowed.try_emplace(port.a);
          if (fresh) {
            it->second = B.remove_address_bit(port.a, bit);
          }
          port.a = it->second;
        }
      }
      proof.address_bits = std::max(1, static_cast<int>(std::bit_width(static_cast<unsigned>(depth / 2 - 1))));
      ++stats.address_bits;
      changed = true;
      break;
    }
  }
  // First remove unreachable collision windows; merging may then combine ports
  // whose original forwarding/undefined rows were different.
  for (size_t r = 0; r < reads.size(); ++r) {
    for (size_t w = 0; w < writes.size(); ++w) {
      auto observed = reads[r];
      // The RTL applies forwarding after read-enable gating. A forwarding
      // collision is observable even while the ordinary read is disabled.
      if (forward[r][w]) {
        observed.en = B.konst(1);
      }
      if ((forward[r][w] || unknown[r][w]) && proof.relation(observed, writes[w], false)) {
        stats.collision_bits += forward[r][w] + unknown[r][w];
        forward[r][w] = unknown[r][w] = false;
        changed = true;
      }
    }
  }
  std::erase_if(writes, [&](const Port& p) {
    if (!proof.dead(p.en)) {
      return false;
    }
    ++stats.dead_ports;
    changed = true;
    return true;
  });
  std::erase_if(reads, [&](const Port& p) {
    for (int rr : p.original) {
      if (std::any_of(forward[rr].begin(), forward[rr].end(), [](bool bit) { return bit; })) {
        return false;
      }
    }
    if (!proof.dead(p.en)) {
      return false;
    }
    ++stats.dead_ports;
    changed = true;
    return true;
  });
  // Whole-array clears are the reset. A group of write ports sharing one enable `e` whose constant addresses cover
  // every entry and whose data is always that entry's reset value (`initial`; e.g. a Verilog flush loop
  // `if (flush) for (i...) m[i] <= 0`, one port per entry) is dropped and `e` is OR-ed into the `reset` pin.
  // Exact when every later (higher-priority) write is exclusive with `e` -- the reset tops every write -- and no
  // read forwards from a dropped port (a reset is never forwarded; an `undef` collision is refined). A memory
  // with neither reset nor contents takes the cleared words as `initial`, refining its undefined power-on
  // contents. Single-lane memories only.
  {
    const int entries = literal(globals[size], depth);
    std::optional<Dlop> contents;
    if (globals[init].is_const() && !gu::const_of(globals[init]).has_unknowns()) {
      contents = gu::const_of(globals[init]);
    } else if (globals[init].is_invalid() && !globals[reset].is_invalid()) {
      contents = *Dlop::create_integer(0);  // an existing reset without `initial` clears to 0; keep it
    }
    const bool foldable = lanes == 1 && entries > 0 && entries <= 65536 && static_cast<uint64_t>(word) * entries <= 1048576
                          && (contents || globals[init].is_invalid()) && writes.size() >= static_cast<size_t>(entries);
    std::vector<std::pair<Pin, std::vector<size_t>>> groups;
    for (size_t w = 0; foldable && w < writes.size(); ++w) {
      const auto& p = writes[w];
      if (!p.a.is_const() || p.en.is_known_false()) {
        continue;
      }
      auto it = std::find_if(groups.begin(), groups.end(), [&](const auto& group) { return same(group.first, p.en); });
      if (it == groups.end()) {
        groups.push_back({p.en, {w}});
      } else {
        it->second.push_back(w);
      }
    }
    std::vector<bool> drop(writes.size(), false);
    for (const auto& [e, members] : groups) {
      if (members.size() < static_cast<size_t>(entries)) {
        continue;
      }
      std::map<int64_t, Dlop> cleared;  // entry -> its word on every clear
      bool ok = true;
      for (const auto w : members) {
        const auto& p = writes[w];
        const auto& at = gu::const_of(p.a);
        if (at.has_unknowns() || !at.is_just_i64() || at.to_just_i64() < 0 || at.to_just_i64() >= entries) {
          ok = false;
          break;
        }
        const auto entry = at.to_just_i64();
        for (const auto& row : forward) {
          ok &= !row[p.original.front()];
        }
        std::optional<Dlop> expected;
        if (contents) {
          expected = *contents->get_mask_op_opt(static_cast<int>(entry) * word, (static_cast<int>(entry) + 1) * word);
        } else if (auto it = cleared.find(entry); it != cleared.end()) {
          expected = it->second;
        }
        if (p.d.is_const() && !gu::const_of(p.d).has_unknowns()) {
          const auto value = *gu::const_of(p.d).get_mask_op_opt(0, word);
          ok &= !expected || value.is_known_eq(*expected);
          expected = value;
        } else if (expected) {
          const auto target = gu::create_const(g, *expected);
          ok &= queries.ask(std::format("clear:{}:{}:{}:{}", word, proof.identity(p.d), proof.identity(target), proof.identity(p.en)), proof.prover,
                            [&] { return proof.prover.equal_when(p.d, target, {p.en}, word).verdict == Verdict::Proven; });
        } else {
          ok = false;
        }
        if (!ok) {
          break;
        }
        cleared.insert_or_assign(entry, *expected);
      }
      ok &= cleared.size() == static_cast<size_t>(entries);
      // The reset tops every write: a later write of another enable must never fire with `e`.
      for (size_t x = members.front() + 1; ok && x < writes.size(); ++x) {
        if (std::find(members.begin(), members.end(), x) == members.end() && !drop[x]) {
          ok = proof.exclusive(e, writes[x].en);
        }
      }
      if (!ok) {
        continue;
      }
      if (!contents) {
        std::vector<Dlop> words;
        words.reserve(entries);
        for (int entry = entries - 1; entry >= 0; --entry) {
          words.push_back(cleared.at(entry));
        }
        std::vector<Dlop::Concat_lane> init_lanes;
        for (const auto& value : words) {
          init_lanes.push_back({&value, word});
        }
        contents = *Dlop::concat_op(init_lanes);
        globals[init] = gu::create_const(g, *contents);
      }
      globals[reset] = globals[reset].is_invalid() ? B.boolean(e) : B.binary(Ntype_op::Or, B.boolean(globals[reset]), B.boolean(e), 1);
      for (const auto w : members) {
        drop[w] = true;
      }
      stats.reset_ports += members.size();
      changed = true;
    }
    for (size_t w = writes.size(); w-- > 0;) {
      if (drop[w]) {
        writes.erase(writes.begin() + static_cast<std::ptrdiff_t>(w));
      }
    }
  }
  // pass.memport found the accesses that share the declared ports. Merging any
  // two of them would take the write of a read-write port away from its read.
  const auto spec_attr = mem.attr(livehd::attrs::memory_spec);
  const auto spec = spec_attr.has() ? gu::Memory_spec::parse(spec_attr.get()) : gu::Memory_spec{};
  const bool assigned = spec.checked && spec.ports;
  // A bounded pair worklist keeps a pathological multi-port memory from
  // monopolizing synthesis. Budget-outs preserve the original behavior.
  size_t pairs = 0;
  for (size_t a = 0; !assigned && a < writes.size(); ++a) {
    for (size_t b = a + 1; b < writes.size() && pairs < 4096;) {
      ++pairs;
      auto& x = writes[a];
      auto& y = writes[b];
      bool compatible = true;
      for (const auto& r : reads) {
        for (int rr : r.original) {
          for (int xx : x.original) {
            for (int yy : y.original) {
              compatible &= forward[rr][xx] == forward[rr][yy] && unknown[rr][xx] == unknown[rr][yy];
            }
          }
        }
      }
      // Only adjacent write groups may be merged: moving a lower-priority write
      // past an intervening conflicting write would change last-writer-wins.
      bool adjacent = b == a + 1;
      bool structural = same(x.a, y.a) && x.en.is_const() && y.en.is_const() && !gu::const_of(x.en).has_unknowns() && !gu::const_of(y.en).has_unknowns();
      if (!compatible || !adjacent || (!structural && !proof.exclusive(x.en, y.en))) {
        ++b;
        continue;
      }
      auto select = B.boolean(y.en);
      x.a = B.address_mux(select, x.a, y.a);
      if (structural && lanes > 1) {
        std::vector<Pin> values;
        for (int lane = 0; lane < lanes; ++lane) {
          values.push_back(B.slice(gu::const_of(y.en).bit_test(lane) ? y.d : x.d, lane * (word / lanes), word / lanes));
        }
        x.d = B.pack(values, word);
      } else {
        x.d = B.mux(select, x.d, y.d, word);
      }
      x.en = B.binary(Ntype_op::Or, x.en, y.en, lanes);
      x.original.insert(x.original.end(), y.original.begin(), y.original.end());
      writes.erase(writes.begin() + static_cast<std::ptrdiff_t>(b));
      ++stats.merged_writes;
      changed = true;
    }
  }
  pairs = 0;
  for (size_t a = 0; !assigned && a < reads.size(); ++a) {
    for (size_t b = a + 1; b < reads.size() && pairs < 4096;) {
      ++pairs;
      auto& x = reads[a];
      auto& y = reads[b];
      bool compatible = x.clk == y.clk;
      for (const auto& w : writes) {
        for (int ww : w.original) {
          for (int xx : x.original) {
            for (int yy : y.original) {
              compatible &= forward[xx][ww] == forward[yy][ww] && unknown[xx][ww] == unknown[yy][ww];
            }
          }
        }
      }
      // Disabled read values are don't-cares except for forwarded lanes.
      // Preserve those independently observable bypasses on separate ports.
      if (!x.en.is_known_true() || !y.en.is_known_true()) {
        for (int rr : x.original) {
          compatible &= std::none_of(forward[rr].begin(), forward[rr].end(), [](bool bit) { return bit; });
        }
        for (int rr : y.original) {
          compatible &= std::none_of(forward[rr].begin(), forward[rr].end(), [](bool bit) { return bit; });
        }
      }
      if (!compatible || (!proof.relation(x, y, true) && !proof.exclusive(x.en, y.en))) {
        ++b;
        continue;
      }
      x.a = B.address_mux(B.boolean(y.en), x.a, y.a);
      x.en = B.binary(Ntype_op::Or, B.boolean(x.en), B.boolean(y.en), 1);
      x.original.insert(x.original.end(), y.original.begin(), y.original.end());
      reads.erase(reads.begin() + static_cast<std::ptrdiff_t>(b));
      ++stats.merged_reads;
      changed = true;
    }
  }
  Node result = mem;
  if (changed) {
    result = B.node(Ntype_op::Memory);
    gu::carry_node_attrs(mem, result);
    gu::carry_srcid(mem, result);
    for (const auto& [off, p] : globals) {
      if (!p.is_invalid() && off != fwd && off != undef) {
        p.connect_sink(result.create_sink_pin(off));
      }
    }
    const auto connect = [&](const Port& p, int block, bool read) {
      p.a.connect_sink(result.create_sink_pin(block * stride + addr));
      if (!p.clk.is_invalid()) {
        p.clk.connect_sink(result.create_sink_pin(block * stride + clock));
      }
      p.en.connect_sink(result.create_sink_pin(block * stride + enable));
      if (!read) {
        p.d.connect_sink(result.create_sink_pin(block * stride + din));
      }
      B.konst(read).connect_sink(result.create_sink_pin(block * stride + rdport));
    };
    for (size_t w = 0; w < writes.size(); ++w) {
      connect(writes[w], static_cast<int>(w), false);
    }
    for (size_t r = 0; r < reads.size(); ++r) {
      connect(reads[r], static_cast<int>(writes.size() + r), true);
    }
    // The blocks are renumbered, so where each access was written moves along.
    if (const auto attr = mem.attr(livehd::attrs::memory_port_src); attr.has()) {
      const auto old = gu::Memory_port_sources::parse(attr.get());
      gu::Memory_port_sources sources;
      sources.merge_whole(old);
      for (size_t w = 0; w < writes.size(); ++w) {
        for (const int o : writes[w].original) {
          sources.merge(static_cast<int>(w), old, original_writes[o].block);
        }
      }
      for (size_t r = 0; r < reads.size(); ++r) {
        for (const int o : reads[r].original) {
          sources.merge(static_cast<int>(writes.size() + r), old, original_reads[o].block);
        }
      }
      result.attr(livehd::attrs::memory_port_src).set(sources.text());
    }
    for (int matrix : {fwd, undef}) {
      std::string value(std::max<size_t>(1, reads.size() * writes.size()), '0');
      for (size_t r = 0; r < reads.size(); ++r) {
        for (size_t w = 0; w < writes.size(); ++w) {
          bool set = (matrix == fwd ? forward : unknown)[reads[r].original.front()][writes[w].original.front()];
          value[value.size() - 1 - (r * writes.size() + w)] = set ? '1' : '0';
        }
      }
      gu::create_const(g, *Dlop::from_binary(value, true)).connect_sink(result.create_sink_pin(matrix));
    }
    absl::flat_hash_map<Pin, Pin> rewired;
    // SNAPSHOT of the dout driver pins: the body rewires the fan-out below.
    for (const auto& out_pin : mem.out_pins_snapshot()) {
      int pid = out_pin.get_port_id();
      Pin replacement;
      if (pid == Ntype::Memory_readall_pid) {
        replacement = result.create_driver_pin(pid);
      } else {
        if (pid < static_cast<int>(old_writes) || pid >= static_cast<int>(old_writes + original_reads.size())) {
          continue;
        }
        int ordinal = pid - static_cast<int>(old_writes);
        for (size_t r = 0; r < reads.size(); ++r) {
          if (std::find(reads[r].original.begin(), reads[r].original.end(), ordinal) != reads[r].original.end()) {
            replacement = result.create_driver_pin(static_cast<hhds::Port_id>(writes.size() + r));
            break;
          }
        }
        if (replacement.is_invalid()) {
          replacement = B.konst(0);
        }
      }
      if (!replacement.is_const()) {
        gu::carry_pin_attrs(out_pin, replacement);
      }
      rewired[out_pin] = replacement;
      // Snapshot the fan-out before rewiring it: connect_sink() mutates the
      // very edge storage the old lazy `mem.out_edges()` walk was standing in.
      std::vector<Pin> readers;
      for (const auto& e : out_pin.out_edges()) {
        readers.push_back(e.sink);
      }
      for (const auto& reader : readers) {
        replacement.connect_sink(reader);
      }
    }
    for (auto* ports : {&writes, &reads}) {
      for (auto& port : *ports) {
        for (auto* pin : {&port.a, &port.d, &port.en, &port.clk}) {
          if (auto found = rewired.find(*pin); found != rewired.end()) {
            *pin = found->second;
          }
        }
      }
    }
    mem.del_node();
  }
  // Rebuild the prover after port rewrites: its memo must never outlive a
  // mutation of a memory output it previously cut to a free symbol.
  Proofs priority(&g, literal(globals[size], depth), queries);
  auto& independent = stats.independent[{std::string(g.get_name()), static_cast<uint64_t>(result.get_debug_nid())}];
  pairs = 0;
  for (size_t a = 0; a < writes.size(); ++a) {
    for (size_t b = a + 1; b < writes.size() && pairs < 4096; ++b) {
      ++pairs;
      if (priority.relation(writes[a], writes[b], false)) {
        independent.emplace(static_cast<int>(a), static_cast<int>(b));
      }
    }
  }
}
}  // namespace
Memory_satopt optimize_memories(const std::vector<std::shared_ptr<hhds::Graph>>& graphs, std::string_view cache_dir, Profile profile, Meter* meter) {
  Meter unlimited;
  auto& m = meter ? *meter : unlimited;
  const auto options = m.budget().proof_key();
  Memory_satopt result;
  for (const auto& graph : graphs) {
    if (!graph) {
      continue;
    }
    std::vector<Node> memories;
    for (const auto node : graph->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Memory) {
        memories.push_back(node);
      }
    }
    if (memories.empty()) {
      continue;
    }
    const auto source = satopt_source_key(graph.get());
    const bool shared = profile == Profile::shared;
    const auto path = detail::cache_path(cache_dir, graph->get_name(), shared ? "-memory-shared" : "-memory");
    const auto key = std::string(graph->get_name()) + (shared ? "\x01shared" : "");
    Memory_queries queries;
    {
      std::lock_guard lock(query_cache_mutex);
      if (auto it = query_cache.find(key); it != query_cache.end() && it->second.source == source && it->second.options == options) {
        queries = it->second;
      }
    }
    if (queries.source != source || queries.options != options) {
      read_queries(path, queries, source, options);
    }
    queries.meter = &m;
    queries.asked = 0;
    queries.proven = 0;
    queries.reused = 0;
    queries.budget_skips = 0;
    for (const auto& node : memories) {
      optimize(*graph, node, result, queries, profile);
    }
    queries.meter = nullptr;
    result.queries += queries.asked;
    result.proven += queries.proven;
    result.reused += queries.reused;
    result.budget_skips += queries.budget_skips;
    {
      std::lock_guard lock(query_cache_mutex);
      auto& entry = query_cache[key];
      if (entry.source == source && entry.options == options) {
        queries.answers.merge(entry.answers);
      }
      write_queries(path, queries);
      entry = std::move(queries);
    }
  }
  std::print("[pass.satopt] memory: {} write merges, {} read merges, {} dead ports, {} unreachable collision bits, {} clear port(s) folded into the reset\n",
             result.merged_writes, result.merged_reads, result.dead_ports, result.collision_bits, result.reset_ports);
  return result;
}
}  // namespace livehd::satopt
