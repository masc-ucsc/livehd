// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "lnast_llvm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <tuple>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "cgen_llvm.hpp"
#include "debug_env.hpp"
#include "diag.hpp"
#include "hlop/memory_init.hpp"
#include "lnast.hpp"
#include "lnast_ranges.hpp"
#include "node_util.hpp"
#include "pyrope_literal.hpp"
#include "sim_compile_workers.hpp"
#include "str_tools.hpp"

namespace livehd::lnast_llvm {

namespace {

using V = Cgen_llvm::Value;
using Op = Cgen_llvm::Binary_op;
using Op_kind = Cgen_llvm::Binary_op;

// LHD_SIM_LNAST_TIME=1 prints where generation time goes (walk vs LLVM) to stderr.
struct Phase_timer {
  bool on = livehd::debug::env<"LHD_SIM_LNAST_TIME">() != nullptr;
  std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
  void lap(const char* what) {
    if (!on) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    std::fprintf(stderr, "lnast_llvm: %-28s %8.2f s\n", what, std::chrono::duration<double>(now - t0).count());
    t0 = now;
  }
};

using Loop_site = std::pair<const Lnast*, hhds::Tree_class_index>;

struct Expand_loop {
  Loop_site site;
};

// sim.tune.region=auto gated a design too large to gate for regions that did not survive qualify_regions:
// generate_sim plans it again ungated.
struct Ungate_retry {};

struct Unsupported {
  std::string why;
};

[[noreturn]] void bail(std::string why) { throw Unsupported{std::move(why)}; }

// An integer literal as written in LNAST: sign, magnitude as little-endian words.
struct Literal {
  bool negative = false;
  std::vector<uint64_t> mag;  // magnitude, little endian
  // A 0ub/0sb pattern with `?` bits (read as 0 in `mag`): `unk` marks them, `raw` is the known bits as
  // the n-bit pattern, `raw_bits` = n and `raw_signed` whether the pattern is a two's complement value.
  std::vector<uint64_t> unk, raw;
  uint32_t raw_bits = 0;
  bool raw_signed = false;
};

uint32_t bit_length(const std::vector<uint64_t>& m) {
  for (size_t i = m.size(); i-- > 0;) {
    if (m[i] != 0) {
      return static_cast<uint32_t>(i * 64 + (64 - static_cast<unsigned>(__builtin_clzll(m[i]))));
    }
  }
  return 0;
}

bool is_pow2(const std::vector<uint64_t>& m) {
  uint32_t ones = 0;
  for (auto w : m) {
    ones += static_cast<uint32_t>(__builtin_popcountll(w));
  }
  return ones == 1;
}

std::optional<Literal> parse_literal(std::string_view text) {
  const auto parsed = livehd::parse_pyrope_integer_spelling(text);
  if (!parsed) {
    return std::nullopt;
  }
  const auto& spelling = *parsed;
  Literal l;
  l.negative = spelling.negate;
  if (spelling.radix == 10) {
    // Decimal: multiply-add on little-endian words.
    l.mag.assign(1, 0);
    for (char digit : spelling.digits) {
      unsigned __int128 carry = static_cast<unsigned>(digit - '0');
      for (auto& word : l.mag) {
        const unsigned __int128 product = static_cast<unsigned __int128>(word) * 10 + carry;
        word = static_cast<uint64_t>(product);
        carry = product >> 64;
      }
      if (carry != 0) {
        l.mag.push_back(static_cast<uint64_t>(carry));
      }
    }
    if (spelling.scale_bits) {
      uint64_t carry = 0;
      for (auto& word : l.mag) {
        const auto high = word >> (64 - spelling.scale_bits);
        word = (word << spelling.scale_bits) | carry;
        carry = high;
      }
      if (carry) {
        l.mag.push_back(carry);
      }
    }
    return l;
  }

  const auto bpd = spelling.bits_per_digit();
  const auto bits = spelling.digits.size() * bpd;
  l.mag.assign((bits + 63) / 64, 0);
  if (spelling.unknown()) {
    l.unk.assign(l.mag.size(), 0);
  }
  for (size_t i = 0; i < spelling.digits.size(); ++i) {
    const char c = spelling.digits[spelling.digits.size() - 1 - i];
    const size_t bit = i * bpd;
    const bool unknown = c == '?';
    auto& words = unknown ? l.unk : l.mag;
    const auto digit = unknown ? (uint64_t{1} << bpd) - 1 : static_cast<uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    words[bit / 64] |= digit << (bit % 64);
    if (bit % 64 + bpd > 64) {
      words[bit / 64 + 1] |= digit >> (64 - bit % 64);
    }
  }
  if (!l.unk.empty()) {
    l.raw = l.mag;
    l.raw_bits = static_cast<uint32_t>(bits);
    l.raw_signed = spelling.signed_pattern;
  }
  if (spelling.negative_pattern()) {
    l.negative = !l.negative;
    uint64_t carry = 1;
    for (auto& word : l.mag) {
      word = ~word + carry;
      carry = carry && word == 0;
    }
    if (bits % 64 != 0) {
      l.mag.back() &= (uint64_t{1} << (bits % 64)) - 1;
    }
  }
  return l;
}

// Two's complement words of `l` over `width` bits.
std::vector<uint64_t> twos_words(const Literal& l, uint32_t width) {
  const size_t n = (width + 63) / 64;
  std::vector<uint64_t> w(n, 0);
  for (size_t i = 0; i < n && i < l.mag.size(); ++i) {
    w[i] = l.mag[i];
  }
  if (l.negative) {
    uint64_t carry = 1;
    for (auto& x : w) {
      x = ~x + carry;
      carry = (carry != 0 && x == 0) ? 1 : 0;
    }
  }
  if (width % 64 != 0 && !w.empty()) {
    w.back() &= (uint64_t{1} << (width % 64)) - 1;
  }
  return w;
}

struct Type {
  uint32_t bits = 1;
  bool sign = false;
};

// The recorded kernel: the Cgen_llvm calls the LNAST walk makes, kept as data instead of being built
// at once. One walk of the design then yields every kernel: the tape is pruned to what a kernel
// publishes (the next state, or the outputs settled after the edge), cut into consecutive intervals
// -- an interval of a topological order never closes a cycle -- and each interval is replayed into
// its own Cgen_llvm on a worker, so a large design compiles as many small functions in parallel.
// A value is its op's index; `V{id, width, unsign}` views it exactly as Cgen_llvm::Value does.
class Tape {
public:
  enum class K : uint8_t {
    input,            // imm: state location (Tape::locs)
    constant,         // imm: value
    constant_words,   // x, n: words_
    resize,           // a
    concat,           // x, n: refs_ (most significant lane first)
    unary_not,        // a
    reduce_or,        // a
    count_bits,       // a; imm: count; bop: parity
    bitfield_insert,  // a: base, b: inserted; imm: lo | hi << 32
    sign_extend,      // a; imm: sign bit
    binary,           // bop; a, b
    mux,              // a: select, b: when false, c: when true
    array_read,       // imm: array; a: address
    array_write,      // imm: array; a: enable, b: address, c: data            (side effect)
    array_clear,      // imm: array; a: condition; b (optional): the image reloaded instead of zero (side effect)
    loop_begin,       // imm: trip count; width: index bits; x, n: refs_ (carry seeds); c.id: words_ index of `first`
    loop_index,       // a: its loop_begin
    loop_phi,         // a: its loop_begin; imm: carry number
    loop_end,         // a: its loop_begin; x, n: refs_ (carry next values)
    loop_final,       // a: its loop_end; imm: carry number
    clock,            // the root clock's level in the view being replayed (0: low, 1: high)
    latch,            // a: enable (1 bit), b: data, c: the held value (an input); imm: register index
    wire,             // a: the value it carries, known later (set_wire): a net read at its settled value
    lane_get,         // a: a wide value, b: bit position (+ imm); the `width` bits from there (recognize_lanes)
    lane_set,         // a: a wide value, b: bit position, c: value; imm: lane bits; `a` with that lane replaced
  };
  static constexpr uint32_t none = std::numeric_limits<uint32_t>::max();
  struct Ref {
    uint32_t id = none;
    uint32_t width = 0;
    bool unsign = true;
  };
  struct Op {
    K kind = K::constant;
    uint8_t bop = 0;
    bool unsign = true;
    uint32_t width = 0;
    Ref a, b, c;
    uint64_t imm = 0;
    uint32_t x = 0, n = 0;
  };
  struct Array {
    uint32_t bits = 0;
    uint64_t size = 0;
    size_t loc = 0;
    bool negedge = false;  // written at the falling edge (the fall view), not the rising one
  };
  std::vector<Op> ops;
  std::vector<uint64_t> words;
  std::vector<Ref> refs;
  std::vector<Array> arrays;  // by register index (scalars: size 0)
  // State is addressed by LOCATION while the tape is recorded and analyzed; the word of each location
  // is only fixed afterwards (the layout depends on which registers can be written in place).
  std::vector<size_t> locs;        // location -> first state word
  std::vector<int8_t> spill_byte;  // -1 for whole words, otherwise byte offset in the private spill word
  std::vector<uint32_t> loc_bits;  // location -> footprint in bits
  size_t new_loc(uint64_t bits) {
    loc_bits.push_back(static_cast<uint32_t>(bits));
    locs.push_back(none);
    return loc_bits.size() - 1;
  }
  std::vector<std::pair<uint32_t, uint32_t>> loops;  // outermost loops: [loop_begin, last loop_final or loop_end]
  // Per loop_begin op: the carries (by index) that live in a lane buffer for the loop (recognize_lanes).
  absl::flat_hash_map<uint32_t, std::vector<uint8_t>> memory_carries;

  static Ref ref(const V& v) { return Ref{static_cast<uint32_t>(v.id), v.width, v.unsign}; }
  V value(uint32_t id) const { return V{id, ops[id].width, ops[id].unsign}; }
  static bool is_free(K k) { return k == K::input || k == K::constant || k == K::constant_words || k == K::clock; }

  // The root clock as a value: a constant in each view (a clock gate, a latch on a clock phase and
  // any logic that reads the clock fold accordingly).
  V clock() {
    if (clock_ == none) {
      Op o;
      o.kind = K::clock;
      clock_ = static_cast<uint32_t>(add(o, 1, true).id);
    }
    return value(clock_);
  }
  // A transparent latch, as its readers see it: `enable ? data : held`. Created when the walk first
  // needs the latch's value and completed (set_latch) once its data and enable are known, so the
  // tape is a dataflow graph, not a list in dependency order: each view orders it for itself.
  V latch(V held, size_t reg) {
    Op o;
    o.kind = K::latch;
    o.c = ref(held);
    o.imm = reg;
    return add(o, held.width, held.unsign);
  }
  // `root` with every read of op `from` replaced by `to`: the pure combinational nodes between them are cloned (shared
  // readers of `from` elsewhere keep reading it). A latch whose data cone reads its own output (the hold branch of an
  // `always_latch` if/else-if) has its fixed point at the held value, so its data reads `held` there instead of
  // forming a one-latch ring. Anything that cannot be cloned (another latch, a loop, an array op) stays as it is.
  V rebind(V root, uint32_t from, V to) {
    absl::flat_hash_map<uint32_t, uint32_t> memo;  // old id -> new id (== old id: unchanged)
    const std::function<uint32_t(uint32_t)> go = [&](uint32_t id) -> uint32_t {
      if (id == from) {
        return static_cast<uint32_t>(to.id);
      }
      if (auto it = memo.find(id); it != memo.end()) {
        return it->second;
      }
      memo[id] = id;  // a cycle through a node we do not clone leaves it as is
      const Op o = ops[id];
      switch (o.kind) {
        case K::latch         :
        case K::wire          :
        case K::loop_begin    :
        case K::loop_end      :
        case K::loop_final    :
        case K::loop_index    :
        case K::loop_phi      :
        case K::array_read    :
        case K::array_write   :
        case K::array_clear   :
        case K::input         :
        case K::clock:
        case K::constant      :
        case K::constant_words: return id;
        default               : break;
      }
      Op n = o;
      bool change = false;
      const auto sub = [&](Ref& r) {
        if (r.id == none) {
          return;
        }
        const auto m = go(r.id);
        if (m != r.id) {
          r.id = m;
          change = true;
        }
      };
      sub(n.a);
      sub(n.b);
      sub(n.c);
      if (o.kind == K::concat) {
        std::vector<Ref> list(refs.begin() + o.x, refs.begin() + o.x + o.n);
        for (auto& r : list) {
          sub(r);
        }
        if (change) {
          n.x = static_cast<uint32_t>(refs.size());
          refs.insert(refs.end(), list.begin(), list.end());
        }
      }
      if (!change) {
        return id;
      }
      ops.push_back(n);
      const auto nid = static_cast<uint32_t>(ops.size() - 1);
      memo[id] = nid;
      return nid;
    };
    const auto r = go(static_cast<uint32_t>(root.id));
    return V{r, root.width, root.unsign};
  }
  void set_latch(size_t id, V enable, V data) {
    ops[id].a = ref(enable);
    ops[id].b = ref(data);
  }
  // A net read before the statement that assigns it (`delay_assign tmp net 1`: the settled value).
  // Like a latch, created where it is first read and completed when the value is known.
  V wire(uint32_t width, bool unsign) {
    Op o;
    o.kind = K::wire;
    return add(o, width, unsign);
  }
  void set_wire(size_t id, V value) { ops[id].a = ref(value); }
  // What a (complete) wire carries: the op at the end of a chain of wires. `none`: the chain closes
  // on itself (nets assigned from each other and from nothing else).
  uint32_t carried(uint32_t id) const {
    for (size_t hops = 0; ops[id].kind == K::wire; ++hops) {
      if (ops[id].a.id == none || hops > ops.size()) {
        return none;
      }
      id = ops[id].a.id;
    }
    return id;
  }
  // A ring of nets that is acyclic BIT BY BIT (two instances exchanging packed buses: `resp[0]` reads `req[1]`,
  // `req[1]` reads a register) is a cycle of whole values, which no order can evaluate. It is evaluated by
  // relaxation instead: the cone of the ring is replayed with every net fed by the previous replay's result,
  // starting from zero. A bit that depends on a chain of k bits is right after k replays, and a chain never
  // passes one bit twice, so (the total width of the nets) + 1 replays reach the fixpoint of any ring that is
  // acyclic at the bit level. Only rings of pure operations qualify (no latch, array or loop on them), and the
  // replays must stay under `budget` cloned operations; a ring that does not qualify is left for the ordering
  // to refuse. Returns whether every ring it found was relaxed.
  bool relax_rings(size_t budget) {
    std::vector<uint32_t> wires;
    for (size_t i = 0; i < ops.size(); ++i) {
      if (ops[i].kind == K::wire && ops[i].a.id != none) {
        wires.push_back(static_cast<uint32_t>(i));
      }
    }
    if (wires.empty()) {
      return true;
    }
    const size_t n = ops.size();
    std::vector<int32_t> index(n, -1), low(n, 0), comp(n, -1);
    std::vector<uint8_t> on_stack(n, 0);
    std::vector<uint32_t> stack;
    int32_t counter = 0, ncomp = 0;
    struct Frame {
      uint32_t u;
      std::vector<uint32_t> kids;
      size_t next = 0;
    };
    const auto kids_of = [&](uint32_t u) {
      std::vector<uint32_t> kids;
      for_each_operand(ops[u], [&](const Ref& r) { kids.push_back(r.id); });
      return kids;
    };
    for (const auto root : wires) {
      if (index[root] != -1) {
        continue;
      }
      std::vector<Frame> work;
      work.push_back({root, kids_of(root), 0});
      index[root] = low[root] = counter++;
      stack.push_back(root);
      on_stack[root] = 1;
      while (!work.empty()) {
        auto& f = work.back();
        if (f.next < f.kids.size()) {
          const auto c = f.kids[f.next++];
          if (index[c] == -1) {
            index[c] = low[c] = counter++;
            stack.push_back(c);
            on_stack[c] = 1;
            work.push_back({c, kids_of(c), 0});
          } else if (on_stack[c] != 0) {
            low[f.u] = std::min(low[f.u], index[c]);
          }
          continue;
        }
        const auto u = f.u;
        if (low[u] == index[u]) {
          for (;;) {
            const auto m = stack.back();
            stack.pop_back();
            on_stack[m] = 0;
            comp[m] = ncomp;
            if (m == u) {
              break;
            }
          }
          ++ncomp;
        }
        work.pop_back();
        if (!work.empty()) {
          low[work.back().u] = std::min(low[work.back().u], low[u]);
        }
      }
    }
    std::vector<std::vector<uint32_t>> members(static_cast<size_t>(ncomp));
    for (size_t i = 0; i < n; ++i) {
      if (comp[i] >= 0) {
        members[static_cast<size_t>(comp[i])].push_back(static_cast<uint32_t>(i));
      }
    }
    bool all = true;
    for (const auto& scc : members) {
      bool has_wire = false, pure = true;
      for (const auto m : scc) {
        has_wire = has_wire || ops[m].kind == K::wire;
        switch (ops[m].kind) {
          case K::wire           :
          case K::resize         :
          case K::concat         :
          case K::unary_not      :
          case K::reduce_or      :
          case K::count_bits     :
          case K::bitfield_insert:
          case K::sign_extend    :
          case K::binary         :
          case K::mux            : break;
          default                : pure = false;
        }
      }
      const bool cyclic = scc.size() > 1 || (scc.size() == 1 && ops[scc[0]].kind == K::wire && ops[scc[0]].a.id == scc[0]);
      if (!cyclic || !has_wire) {
        continue;
      }
      uint64_t bits = 0;
      for (const auto m : scc) {
        bits += ops[m].kind == K::wire ? ops[m].width : 0;
      }
      const uint64_t replays = bits + 1;
      if (!pure || scc.size() * replays > budget) {
        all = false;
        continue;
      }
      absl::flat_hash_set<uint32_t> in_ring(scc.begin(), scc.end());
      // the ring's cells in dependency order with the nets cut (a net is a leaf: the previous replay's value)
      std::vector<uint32_t> order;
      absl::flat_hash_set<uint32_t> seen;
      for (const auto m : scc) {
        if (ops[m].kind != K::wire) {
          continue;
        }
        std::vector<std::pair<uint32_t, bool>> dfs;  // (op, children done)
        dfs.emplace_back(ops[m].a.id, false);
        while (!dfs.empty()) {
          auto [u, done] = dfs.back();
          dfs.pop_back();
          if (!in_ring.contains(u) || ops[u].kind == K::wire) {
            continue;
          }
          if (done) {
            order.push_back(u);
            continue;
          }
          if (!seen.insert(u).second) {
            continue;
          }
          dfs.emplace_back(u, true);
          for_each_operand(ops[u], [&](const Ref& r) { dfs.emplace_back(r.id, false); });
        }
      }
      std::vector<uint32_t> nets;
      for (const auto m : scc) {
        if (ops[m].kind == K::wire) {
          nets.push_back(m);
        }
      }
      absl::flat_hash_map<uint32_t, uint32_t> cur;  // net -> the op holding its value after the last replay
      for (const auto w : nets) {
        cur[w] = static_cast<uint32_t>(constant(ops[w].width, 0, ops[w].unsign).id);
      }
      for (uint64_t it = 0; it < replays; ++it) {
        absl::flat_hash_map<uint32_t, uint32_t> clone;
        const auto remap = [&](Ref& r) {
          if (r.id == none) {
            return;
          }
          if (const auto c = clone.find(r.id); c != clone.end()) {
            r.id = c->second;
          } else if (const auto w = cur.find(r.id); w != cur.end()) {
            r.id = w->second;
          }
        };
        for (const auto u : order) {
          Op o = ops[u];
          for (Ref* r : {&o.a, &o.b, &o.c}) {
            remap(*r);
          }
          if (o.kind == K::concat) {
            const auto first = static_cast<uint32_t>(refs.size());
            for (uint32_t j = 0; j < o.n; ++j) {
              Ref r = refs[ops[u].x + j];
              remap(r);
              refs.push_back(r);
            }
            o.x = first;
          }
          ops.push_back(o);
          clone[u] = static_cast<uint32_t>(ops.size() - 1);
        }
        absl::flat_hash_map<uint32_t, uint32_t> next;
        for (const auto w : nets) {
          Ref r = ops[w].a;
          remap(r);
          next[w] = r.id;
        }
        cur = std::move(next);
      }
      for (const auto w : nets) {  // the nets now carry the last replay: no cycle reaches them any more
        ops[w].a.id = cur[w];
      }
    }
    return all;
  }
  // Once every wire is complete its readers take the value itself, and the wires are dead. A wire is
  // not a value of its own: left in place, two registers reset by one signal through two nets would
  // look like two resets, and a register enabled through a net like no hold at all.
  bool resolve_wires() {
    bool ok = true;
    const auto fix = [&](Ref& r) {
      if (r.id != none && ops[r.id].kind == K::wire) {
        const auto to = carried(r.id);
        ok = ok && to != none;
        r.id = to != none ? to : r.id;
      }
    };
    for (auto& o : ops) {
      if (o.kind == K::wire) {
        continue;
      }
      for (Ref* r : {&o.a, &o.b, &o.c}) {
        if (!(o.kind == K::loop_begin && r == &o.c)) {
          fix(*r);
        }
      }
    }
    for (auto& r : refs) {
      fix(r);
    }
    return ok;
  }
  bool in_loop() const { return !open_.empty(); }

  V input(size_t loc, uint32_t width, bool unsign) {
    const auto key = std::make_tuple(loc, width, unsign);
    if (auto it = inputs_.find(key); it != inputs_.end()) {
      return value(it->second);
    }
    Op o;
    o.kind = K::input;
    o.imm = loc;
    const auto v = add(o, width, unsign);
    inputs_.emplace(key, static_cast<uint32_t>(v.id));
    return v;
  }
  V constant(uint32_t width, uint64_t val, bool unsign = true) {
    const auto key = std::make_tuple(val, width, unsign);
    if (auto it = constants_.find(key); it != constants_.end()) {
      return value(it->second);
    }
    Op o;
    o.kind = K::constant;
    o.imm = val;
    const auto v = add(o, width, unsign);
    constants_.emplace(key, static_cast<uint32_t>(v.id));
    return v;
  }
  V constant_words(uint32_t width, const std::vector<uint64_t>& w, bool unsign = true) {
    if (width <= 64) {
      return constant(width, w.empty() ? 0 : w[0], unsign);
    }
    Op o;
    o.kind = K::constant_words;
    o.x = static_cast<uint32_t>(words.size());
    o.n = static_cast<uint32_t>(w.size());
    words.insert(words.end(), w.begin(), w.end());
    return add(o, width, unsign);
  }
  V resize(V v, uint32_t rw, bool ru) {
    if (v.width == rw && v.unsign == ru) {
      return v;
    }
    Op o;
    o.kind = K::resize;
    o.a = ref(v);
    return add(o, rw, ru);
  }
  V concat(const std::vector<V>& lanes) {
    Op o;
    o.kind = K::concat;
    o.x = static_cast<uint32_t>(refs.size());
    o.n = static_cast<uint32_t>(lanes.size());
    uint64_t total = 0;
    for (const auto& l : lanes) {
      refs.push_back(ref(l));
      total += l.width;
    }
    return add(o, static_cast<uint32_t>(total), true);
  }
  V unary_not(V v, uint32_t rw, bool ru) { return unary(K::unary_not, v, rw, ru, 0); }
  V reduce_or(V v, uint32_t rw, bool ru) { return unary(K::reduce_or, v, rw, ru, 0); }
  V count_bits(V v, uint32_t count, uint32_t rw, bool parity) {
    Op o;
    o.kind = K::count_bits;
    o.a = ref(v);
    o.imm = count;
    o.bop = parity ? 1 : 0;
    return add(o, rw, true);
  }
  V bitfield_insert(V base, V inserted, uint32_t lo, uint32_t hi, uint32_t rw, bool ru) {
    Op o;
    o.kind = K::bitfield_insert;
    o.a = ref(base);
    o.b = ref(inserted);
    o.imm = uint64_t{lo} | (uint64_t{hi} << 32);
    return add(o, rw, ru);
  }
  V sign_extend_from(V v, uint32_t sign_bit, uint32_t rw, bool ru) { return unary(K::sign_extend, v, rw, ru, sign_bit); }
  V binary(Op_kind op, V l, V r, uint32_t rw, bool ru) {
    Op o;
    o.kind = K::binary;
    o.bop = static_cast<uint8_t>(op);
    o.a = ref(l);
    o.b = ref(r);
    return add(o, rw, ru);
  }
  V mux(V sel, V when_false, V when_true, uint32_t rw, bool ru) {
    Op o;
    o.kind = K::mux;
    o.a = ref(sel);
    o.b = ref(when_false);
    o.c = ref(when_true);
    return add(o, rw, ru);
  }
  V array_read(size_t array, V address, uint32_t rw, bool ru) {
    Op o;
    o.kind = K::array_read;
    o.imm = array;
    o.a = ref(address);
    return add(o, rw, ru);
  }
  bool array_write(size_t array, V enable, V address, V data) {
    Op o;
    o.kind = K::array_write;
    o.imm = array;
    o.a = ref(enable);
    o.b = ref(address);
    o.c = ref(data);
    add(o, 0, true);
    return true;
  }
  bool array_clear_if(size_t array, V condition, V image = V{}) {
    Op o;
    o.kind = K::array_clear;
    o.imm = array;
    o.a = ref(condition);
    if (image.width != 0) {
      o.b = ref(image);
    }
    add(o, 0, true);
    return true;
  }
  bool loop_begin(uint64_t count, int64_t first, uint32_t index_width, const std::vector<V>& carry_init, V& index, std::vector<V>& carries) {
    Op o;
    o.kind = K::loop_begin;
    o.imm = count;
    o.c.id = static_cast<uint32_t>(words.size());
    words.push_back(static_cast<uint64_t>(first));
    o.x = static_cast<uint32_t>(refs.size());
    o.n = static_cast<uint32_t>(carry_init.size());
    for (const auto& v : carry_init) {
      refs.push_back(ref(v));
    }
    const auto begin = static_cast<uint32_t>(add(o, index_width, true).id);
    open_.push_back(begin);
    Op ix;
    ix.kind = K::loop_index;
    ix.a.id = begin;
    index = add(ix, index_width, true);
    carries.clear();
    for (size_t i = 0; i < carry_init.size(); ++i) {
      Op ph;
      ph.kind = K::loop_phi;
      ph.a.id = begin;
      ph.imm = i;
      carries.push_back(add(ph, carry_init[i].width, carry_init[i].unsign));
    }
    return true;
  }
  bool loop_end(const std::vector<V>& carry_next, std::vector<V>& carry_final) {
    if (open_.empty()) {
      return false;
    }
    const auto begin = open_.back();
    open_.pop_back();
    Op o;
    o.kind = K::loop_end;
    o.a.id = begin;
    o.x = static_cast<uint32_t>(refs.size());
    o.n = static_cast<uint32_t>(carry_next.size());
    if (o.n != ops[begin].n) {
      return false;
    }
    for (const auto& v : carry_next) {
      refs.push_back(ref(v));
    }
    const auto end = static_cast<uint32_t>(add(o, 0, true).id);
    carry_final.clear();
    for (size_t i = 0; i < carry_next.size(); ++i) {
      const auto& seed = refs[ops[begin].x + i];
      Op fi;
      fi.kind = K::loop_final;
      fi.a.id = end;
      fi.imm = i;
      carry_final.push_back(add(fi, seed.width, seed.unsign));
    }
    if (open_.empty()) {
      loops.emplace_back(begin, static_cast<uint32_t>(ops.size() - 1));
    }
    return true;
  }
  // Every value `o` reads.
  template <class Fn>
  void for_each_operand(const Op& o, Fn&& fn) const {
    for (const Ref* r : {&o.a, &o.b, &o.c}) {
      if (r->id != none && !(o.kind == K::loop_begin && r == &o.c)) {
        fn(*r);
      }
    }
    if (o.kind == K::concat || o.kind == K::loop_begin || o.kind == K::loop_end) {
      for (uint32_t i = 0; i < o.n; ++i) {
        fn(refs[o.x + i]);
      }
    }
  }

  // A pure op that only restates an operand becomes that operand (`alias`: the id to use instead) or a resize / a NOT of
  // it, in place. The LNAST spells a compare used as data as `mux(c, 0, 1)` and a condition as `c != 0`: three quarters of
  // rocket's muxes. `at(ref)` is the operand's representative; operands must be defined before op `i`.
  // A mux that holds a register (one arm is its own Q) is never touched: the commit reads the enable from it.
  template <typename At>
  uint32_t simplify(uint32_t i, const At& at) {
    auto& o = ops[i];
    const auto view = [&](Ref r) {
      r.id = r.id == none ? none : at(r.id);
      return r;
    };
    const auto whole = [&](const Ref& r) { return r.id != none && r.width != 0 && r.width == ops[r.id].width; };
    // The value a constant operand has at `width` bits, extended by its own view.
    const auto literal = [&](const Ref& r, uint32_t width) -> std::optional<uint64_t> {
      if (!whole(r) || ops[r.id].kind != K::constant || r.width > 64 || width > 64) {
        return std::nullopt;
      }
      const auto mask = [](uint32_t w) { return w >= 64 ? ~uint64_t{0} : (uint64_t{1} << w) - 1; };
      uint64_t v = ops[r.id].imm & mask(r.width);
      if (!r.unsign && ((v >> (r.width - 1)) & 1) != 0) {
        v |= ~mask(r.width);
      }
      return v & mask(width);
    };
    const auto becomes = [&](K kind, Ref r) -> uint32_t {
      r.id = at(r.id);
      if (kind == K::resize && r.width == o.width && ops[r.id].unsign == o.unsign) {
        return r.id;
      }
      o.kind = kind;
      o.a = r;
      o.b = o.c = Ref{};
      o.bop = 0;
      o.imm = 0;
      return i;
    };
    const Ref a = view(o.a), b = view(o.b), c = view(o.c);
    const uint64_t ones = o.width >= 64 ? ~uint64_t{0} : (uint64_t{1} << o.width) - 1;
    switch (o.kind) {
      case K::resize: {
        if (!whole(a)) {
          return i;
        }
        const auto& in = ops[a.id];
        if (in.kind == K::resize && whole(in.a)) {
          if (in.width >= o.width || (in.width > in.a.width && (in.a.unsign || !a.unsign))) {
            return becomes(K::resize, in.a);
          }
          if (in.width == in.a.width) {
            return becomes(K::resize, Ref{in.a.id, in.a.width, a.unsign});
          }
        }
        return becomes(K::resize, a);
      }
      case K::unary_not:
        if (whole(a) && a.width == o.width && ops[a.id].kind == K::unary_not && whole(ops[a.id].a)) {
          return becomes(K::resize, ops[a.id].a);
        }
        return i;
      case K::reduce_or: return whole(a) && a.width == 1 ? becomes(K::resize, Ref{a.id, 1, true}) : i;
      case K::mux      : {
        if (!whole(a) || !whole(b) || !whole(c)) {
          return i;
        }
        if (const auto sel = literal(a, a.width)) {
          return becomes(K::resize, *sel != 0 ? c : b);
        }
        if (b.id == c.id && b.unsign == c.unsign) {
          return becomes(K::resize, b);
        }
        const auto off = literal(b, o.width);
        const auto on = literal(c, o.width);
        if (a.width != 1 || !off || !on) {
          return i;
        }
        if (*off == 0 && *on == 1) {
          return becomes(K::resize, Ref{a.id, 1, true});
        }
        return o.width == 1 && *off == 1 && *on == 0 ? becomes(K::unary_not, a) : i;
      }
      case K::binary: {
        if (!whole(a) || !whole(b)) {
          return i;
        }
        const auto op = static_cast<Op_kind>(o.bop);
        if (op == Op_kind::eq || op == Op_kind::ne) {
          for (const auto& [x, y] : {
                   std::pair{a, b},
                   std::pair{b, a}
          }) {
            const auto k = literal(y, 64);
            if (!k || x.width != 1 || (!x.unsign && y.unsign && y.width == 64)) {  // 2^64-1 is not -1
              continue;
            }
            const uint64_t set = x.unsign ? 1 : ~uint64_t{0};  // the value of a 1-bit view whose bit is on
            if (*k != 0 && *k != set) {
              continue;
            }
            if ((op == Op_kind::ne) == (*k == 0)) {
              return becomes(K::resize, Ref{x.id, 1, true});
            }
            return o.width == 1 ? becomes(K::unary_not, x) : i;
          }
          return i;
        }
        const bool logic = op == Op_kind::bit_and || op == Op_kind::bit_or || op == Op_kind::bit_xor;
        if (logic) {
          if (a.id == b.id && a.unsign == b.unsign && op != Op_kind::bit_xor) {
            return becomes(K::resize, a);
          }
          for (const auto& [x, y] : {
                   std::pair{a, b},
                   std::pair{b, a}
          }) {
            const auto k = literal(y, o.width);
            if (!k) {
              continue;
            }
            if (*k == (op == Op_kind::bit_and ? ones : 0)) {
              return becomes(K::resize, x);
            }
            if (op != Op_kind::bit_xor && *k == (op == Op_kind::bit_and ? 0 : ones)) {
              return becomes(K::resize, y);
            }
            if (op == Op_kind::bit_xor && *k == ones) {
              return becomes(K::unary_not, x);
            }
          }
          return i;
        }
        const bool shift = op == Op_kind::shl || op == Op_kind::lshr || op == Op_kind::ashr;
        if (shift || op == Op_kind::add || op == Op_kind::sub) {
          if (const auto k = literal(b, 64); k && *k == 0) {
            return becomes(K::resize, a);
          }
          if (const auto k = literal(a, 64); k && *k == 0 && op == Op_kind::add) {
            return becomes(K::resize, b);
          }
        }
        return i;
      }
      default: return i;
    }
  }

  // Global value numbering of the pure ops. Instances are inlined into this one tape, so what a module computes from its
  // own inputs (`~mask`, `valid & !kill`) is recomputed in every instance fed by the same signals: 22% of the 1.75M
  // ops of the 16-hart SoC repeat an earlier op, most of them in another kernel (LLVM only merges within one). Returns
  // id -> representative (the earliest equal op) and rewrites every operand to it. Ops inside loops are left alone, and
  // an op whose operands are not all defined before it (wires, latches) is not merged. With `simplified` (a count), ops
  // that restate an operand go away first (see simplify).
  std::vector<uint32_t> value_number(size_t* simplified) {
    const auto n = static_cast<uint32_t>(ops.size());
    std::vector<uint32_t> canon(n);
    for (uint32_t i = 0; i < n; ++i) {
      canon[i] = i;
    }
    std::vector<uint8_t> in_loop(n, 0);
    for (const auto& [lb, le] : loops) {
      for (uint32_t j = lb; j <= le && j < n; ++j) {
        in_loop[j] = 1;
      }
    }
    absl::flat_hash_map<std::string, uint32_t> seen;
    size_t merged = 0;
    for (uint32_t i = 0; i < n; ++i) {
      const auto& o = ops[i];
      if (in_loop[i] != 0) {
        continue;
      }
      switch (o.kind) {
        case K::resize         :
        case K::concat         :
        case K::unary_not      :
        case K::reduce_or      :
        case K::count_bits     :
        case K::bitfield_insert:
        case K::sign_extend    :
        case K::binary         :
        case K::mux            :
        case K::lane_get       : break;
        default                : continue;
      }
      if (simplified != nullptr
          && std::ranges::all_of(std::array{&o.a, &o.b, &o.c}, [&](const Ref* r) { return r->id == none || (r->id < i && in_loop[r->id] == 0); })) {
        const auto before = o.kind;
        canon[i] = simplify(i, [&](uint32_t id) { return canon[id]; });
        if (canon[i] != i) {
          ++merged;
          ++*simplified;
          continue;
        }
        *simplified += o.kind != before ? 1 : 0;
      }
      std::string key;
      key.reserve(64);
      const auto put = [&](uint64_t x) { key.append(reinterpret_cast<const char*>(&x), sizeof x); };
      put(static_cast<uint64_t>(o.kind));
      put(o.bop);
      put(o.unsign ? 1 : 0);
      put(o.width);
      put(o.imm);
      bool ok = true;
      for (const Ref* r : {&o.a, &o.b, &o.c}) {
        if (r->id == none) {
          put(~uint64_t{0});
          continue;
        }
        ok = ok && r->id < i;
        put(ok ? canon[r->id] : 0);
        put(r->width);
        put(r->unsign ? 1 : 0);
      }
      if (o.kind == K::concat) {
        for (uint32_t j = 0; j < o.n && ok; ++j) {
          const auto& r = refs[o.x + j];
          ok = r.id != none && r.id < i;
          put(ok ? canon[r.id] : 0);
          put(r.width);
          put(r.unsign ? 1 : 0);
        }
      }
      if (!ok) {
        continue;
      }
      const auto [it, added] = seen.try_emplace(std::move(key), i);
      if (!added) {
        canon[i] = it->second;
        ++merged;
      }
    }
    if (merged == 0) {
      return canon;
    }
    for (auto& o : ops) {
      for (Ref* r : {&o.a, &o.b, &o.c}) {
        if (r->id != none && !(o.kind == K::loop_begin && r == &o.c)) {
          r->id = canon[r->id];
        }
      }
      if (o.kind == K::concat || o.kind == K::loop_begin || o.kind == K::loop_end) {
        for (uint32_t j = 0; j < o.n; ++j) {
          auto& r = refs[o.x + j];
          if (r.id != none) {
            r.id = canon[r.id];
          }
        }
      }
    }
    return canon;
  }

private:
  V add(Op o, uint32_t width, bool unsign) {
    o.width = width;
    o.unsign = unsign;
    ops.push_back(o);
    return V{ops.size() - 1, width, unsign};
  }
  V unary(K kind, V v, uint32_t rw, bool ru, uint64_t imm) {
    Op o;
    o.kind = kind;
    o.a = ref(v);
    o.imm = imm;
    return add(o, rw, ru);
  }
  std::map<std::tuple<size_t, uint32_t, bool>, uint32_t> inputs_;
  std::map<std::tuple<uint64_t, uint32_t, bool>, uint32_t> constants_;
  std::vector<uint32_t> open_;
  uint32_t clock_ = none;

public:
  absl::flat_hash_map<uint32_t, Loop_site> expandable_loops;
  // The users of each op that is the base of a lane_set outside loops (a lane vector built one write at a time):
  // a write may be made in place once every other user of the version it replaces has been emitted.
  absl::flat_hash_map<uint32_t, std::vector<uint32_t>> lane_users;
  absl::flat_hash_map<uint32_t, std::string> names;  // diagnostics: latch op -> the latch's name
};

// Lane access at a position that depends on a loop index. `x#[i*8..+8] = y#[(31-i)*8..+8]` reaches
// the tape as arithmetic on the WHOLE values:
//   read    low W bits of (y >> p)
//   write   (x & ((1 << p) - 1)) | (((x >> p) with its low W bits replaced by v) << p), cut to x's width
// In a rolled loop that is several variable shifts of a wide value per trip (bitcoin's 32-trip byte
// swap of a 256-bit hash: about 300 instructions a trip, 8.5 times slower than the same loop
// unrolled). Inside loops the two shapes become one op each (lane_get, lane_set), and a carried
// value that is only ever read and written through them lives in a buffer while the loop runs
// (Tape::memory_carries): an aligned lane is then one load or one store.
void recognize_lanes(Tape& t) {
  using K = Tape::K;
  // through resizes that keep every bit (the same value, zero-extended or not at all)
  const auto same = [&](uint32_t id) {
    while (t.ops[id].kind == K::resize && t.ops[id].a.unsign && t.ops[id].width >= t.ops[id].a.width && t.ops[id].a.width == t.ops[t.ops[id].a.id].width) {
      id = t.ops[id].a.id;
    }
    return id;
  };
  const auto is_binary = [&](uint32_t id, Op op) { return t.ops[id].kind == K::binary && static_cast<Op>(t.ops[id].bop) == op; };
  const auto is_one = [&](uint32_t id) {
    id = same(id);
    return t.ops[id].kind == K::constant && t.ops[id].imm == 1;
  };
  // A constant operand as the op that reads it sees it, `w` bits (words, padding clear), or nothing for a value that is
  // not a constant. Each view extends by its own rule: the op's value to the reference's width by the op's sign, the
  // reference's to the reader's width by the reference's (an 8-bit 0xff read by a 2048-bit xor is 0xff, not ~0).
  const auto fit = [](std::vector<uint64_t> v, uint32_t from, uint32_t to, bool sign) {
    v.resize((std::max(from, to) + 63) / 64, 0);
    const auto bit = [&](uint32_t b) { return ((v[b / 64] >> (b % 64)) & 1) != 0; };
    const bool fill = sign && from != 0 && bit(from - 1);
    for (uint32_t b = from; b < std::max(from, to); ++b) {  // the bits above the source: its sign or zero
      const uint64_t m = uint64_t{1} << (b % 64);
      v[b / 64] = fill && b < to ? v[b / 64] | m : v[b / 64] & ~m;
    }
    v.resize((to + 63) / 64);
    if (to % 64 != 0 && !v.empty()) {
      v.back() &= (uint64_t{1} << (to % 64)) - 1;
    }
    return v;
  };
  std::function<std::optional<std::vector<uint64_t>>(const Tape::Ref&, uint32_t)> constant_at;
  constant_at = [&](const Tape::Ref& r, uint32_t w) -> std::optional<std::vector<uint64_t>> {
    const auto& c = t.ops[r.id];
    if (r.width == 0 || w == 0 || c.width == 0) {
      return std::nullopt;
    }
    std::vector<uint64_t> own;
    if (c.kind == K::constant) {
      own = fit({c.imm}, 64, c.width, false);
    } else if (c.kind == K::constant_words) {
      own = fit(std::vector<uint64_t>(t.words.begin() + c.x, t.words.begin() + c.x + c.n), 64 * c.n, c.width, false);
    } else if (c.kind == K::resize) {
      auto inner = constant_at(c.a, c.width);
      if (!inner) {
        return std::nullopt;
      }
      own = std::move(*inner);
    } else {
      return std::nullopt;
    }
    return fit(fit(std::move(own), c.width, r.width, !c.unsign), r.width, w, !r.unsign);
  };
  // A small constant operand read at `w` bits: its value, when it fits in a word and the reader sees exactly it.
  const auto small_constant = [&](const Tape::Ref& r, uint32_t w) -> std::optional<uint64_t> {
    const auto v = constant_at(r, w);
    if (!v || v->empty()) {
      return std::nullopt;
    }
    for (size_t k = 1; k < v->size(); ++k) {
      if ((*v)[k] != 0) {
        return std::nullopt;
      }
    }
    return (*v)[0];
  };
  // A reference that reads its op's value unchanged as an unsigned number (a shift count, a lane position).
  const auto exact = [&](const Tape::Ref& r) {
    const auto& d = t.ops[r.id];
    return r.width == d.width || (r.width > d.width && d.unsign);
  };
  // The same position written two ways: `i * 32` and `i << 5` (a product by a power of two is a shift). Only a
  // product that cannot lose a bit at its width (an unsigned operand read whole) is the plain multiple of its base.
  const auto scaled = [&](uint32_t id) -> std::pair<uint32_t, uint64_t> {
    id = same(id);
    const auto& s = t.ops[id];
    if (is_binary(id, Op::shl)) {
      const auto by = small_constant(s.b, 64);
      if (by && *by < 64 && exact(s.a) && s.a.unsign && s.a.width + *by <= s.width) {
        return {same(s.a.id), uint64_t{1} << *by};
      }
    } else if (is_binary(id, Op::mul)) {
      for (int side = 0; side < 2; ++side) {
        const auto& base = side == 0 ? s.a : s.b;
        const auto c = small_constant(side == 0 ? s.b : s.a, s.width);
        if (c && *c != 0 && exact(base) && base.unsign && base.width + static_cast<uint32_t>(std::bit_width(*c)) <= s.width) {
          return {same(base.id), *c};
        }
      }
    }
    return {id, 1};
  };
  const auto same_position = [&](uint32_t u, uint32_t v) {
    u = same(u);
    v = same(v);
    if (u == v) {
      return true;
    }
    const auto su = scaled(u);
    const auto sv = scaled(v);
    return su.first == sv.first && su.second == sv.second;
  };
  // `s` is a right shift: the wide value read, where (the position op), and a constant added to it.
  // `(x >> p) >> 8` is the lane at p + 8 of x -- how `(x >> p)#[8..<16]` arrives.
  struct Lane_read {
    uint32_t x = Tape::none;
    Tape::Ref at;
    uint64_t plus = 0;
  };
  const auto lane_read = [&](uint32_t s) -> Lane_read {
    if (!is_binary(s, Op::lshr) || !t.ops[s].a.unsign) {
      return {};
    }
    const auto inner = same(t.ops[s].a.id);
    const auto by = same(t.ops[s].b.id);
    if (t.ops[by].kind == K::constant && is_binary(inner, Op::lshr) && t.ops[inner].a.unsign && t.ops[inner].width >= t.ops[s].width) {
      const auto x = same(t.ops[inner].a.id);
      if (t.ops[x].width > 64 && t.ops[x].unsign && t.ops[by].imm < t.ops[x].width) {
        return {x, t.ops[inner].b, t.ops[by].imm};
      }
    }
    const auto x = same(t.ops[s].a.id);
    if (t.ops[x].width > 64 && t.ops[x].unsign) {
      return {x, t.ops[s].b, 0};
    }
    return {};
  };
  std::vector<uint8_t> in_loop(t.ops.size(), 0);
  for (const auto& [lb, le] : t.loops) {
    for (uint32_t i = lb; i <= le; ++i) {
      in_loop[i] = 1;
    }
  }
  const auto n = static_cast<uint32_t>(t.ops.size());
  // Outside a loop a lane access is worth recognizing when the value is wide and the position is not a
  // constant (a constant position folds to a cheap constant shift): the shift form costs a full-width
  // variable shift of the whole value (128 words for 8192 bits) per access.
  const auto outside_ok
      = [&](uint32_t i, uint32_t x, uint32_t at) { return in_loop[i] != 0 || (t.ops[x].width >= 512 && t.ops[same(at)].kind != K::constant); };
  for (uint32_t i = 0; i < n; ++i) {
    const Tape::Op o = t.ops[i];
    if (o.kind == K::resize && o.width <= 64 && o.a.width >= o.width) {
      // low W bits of (x >> p)
      const auto s = same(o.a.id);
      if (is_binary(s, Op::lshr) && t.ops[s].width >= o.width) {
        if (const auto read = lane_read(s); read.x != Tape::none && outside_ok(i, read.x, read.at.id)) {
          auto& g = t.ops[i];
          g.kind = K::lane_get;
          g.a = Tape::Ref{read.x, t.ops[read.x].width, true};
          g.b = read.at;
          g.c = Tape::Ref{};
          g.imm = read.plus;
        }
      }
      continue;
    }
    if (is_binary(i, Op::bit_and) && o.width <= 64) {
      // (x >> p) & (2^W - 1): how an indexed read of an array carried as a packed value arrives
      for (int swap = 0; swap < 2; ++swap) {
        const auto s = same(swap == 0 ? o.a.id : o.b.id);
        const auto mask = same(swap == 0 ? o.b.id : o.a.id);
        if (!is_binary(s, Op::lshr) || t.ops[mask].kind != K::constant || t.ops[s].width < o.width
            || t.ops[mask].imm != (o.width == 64 ? ~uint64_t{0} : (uint64_t{1} << o.width) - 1)) {
          continue;
        }
        if (const auto read = lane_read(s); read.x != Tape::none && outside_ok(i, read.x, read.at.id)) {
          auto& g = t.ops[i];
          g.kind = K::lane_get;
          g.bop = 0;
          g.a = Tape::Ref{read.x, t.ops[read.x].width, true};
          g.b = read.at;
          g.c = Tape::Ref{};
          g.imm = read.plus;
          break;
        }
      }
      continue;
    }
    if (!is_binary(i, Op::bit_or) || o.width <= 64 || !o.unsign) {
      continue;
    }
    // The direct form of a lane write on a wide value: (x & ~(MASK << p)) | (d << p), as a packed register's
    // `r#[(i*32)..+32] = d` reaches the tape (the three-shift form below is a variable's).
    {
      // Every operand is read whole at the width that matters (o.width: what the or keeps): a narrower view of x, of
      // the kept side or of the mask would drop or zero-fill bits the lane write keeps, a narrower shift would lose
      // mask bits, and the constant of `m ^ C` must be all ones across those bits (`^ 0xff` zero-extended is not ~).
      const auto whole = [&](const Tape::Ref& r) { return r.width >= o.width && t.ops[same(r.id)].width >= o.width; };
      const auto ones = [&](const Tape::Ref& r, uint32_t w) {
        const auto v = constant_at(r, w);
        if (!v || w < o.width) {
          return false;
        }
        for (uint32_t b = 0; b < o.width; b += 64) {
          const uint64_t want = o.width - b >= 64 ? ~uint64_t{0} : (uint64_t{1} << (o.width - b)) - 1;
          if (((*v)[b / 64] & want) != want) {
            return false;
          }
        }
        return true;
      };
      bool converted = false;
      for (int swap = 0; swap < 2 && !converted; ++swap) {
        const auto& lr = swap == 0 ? o.a : o.b;
        const auto& hr = swap == 0 ? o.b : o.a;
        const auto low = same(lr.id);
        const auto high = same(hr.id);
        if (!is_binary(low, Op::bit_and) || !is_binary(high, Op::shl) || !whole(lr) || !whole(hr)) {
          continue;
        }
        const auto& dr = t.ops[high].a;
        const auto d = same(dr.id);
        const auto at = t.ops[high].b.id;
        if (t.ops[d].width > 64 || t.ops[d].width == 0 || !t.ops[d].unsign || !dr.unsign || dr.width < t.ops[dr.id].width || !exact(t.ops[high].b)) {
          continue;
        }
        for (int side = 0; side < 2 && !converted; ++side) {
          const auto& xr = side == 0 ? t.ops[low].a : t.ops[low].b;
          const auto& nmr = side == 0 ? t.ops[low].b : t.ops[low].a;
          const auto x = same(xr.id);
          const auto nm = same(nmr.id);
          if (!whole(xr) || !whole(nmr)) {
            continue;
          }
          const Tape::Ref* mr = nullptr;
          if (is_binary(nm, Op::bit_xor)) {
            if (ones(t.ops[nm].b, t.ops[nm].width)) {
              mr = &t.ops[nm].a;
            } else if (ones(t.ops[nm].a, t.ops[nm].width)) {
              mr = &t.ops[nm].b;
            }
          } else if (t.ops[nm].kind == K::unary_not) {
            mr = &t.ops[nm].a;
          }
          if (mr == nullptr || !whole(*mr)) {
            continue;
          }
          const auto m = same(mr->id);
          if (!is_binary(m, Op::shl) || !exact(t.ops[m].b) || !same_position(t.ops[m].b.id, at)) {
            continue;
          }
          // the mask, as the shift sees it: 2^len - 1 at the shift's width, nothing above
          const auto mk = small_constant(t.ops[m].a, t.ops[m].width);
          if (!mk || *mk == 0 || (*mk & (*mk + 1)) != 0) {  // not 2^len - 1
            continue;
          }
          const uint32_t len = *mk == ~uint64_t{0} ? 64 : static_cast<uint32_t>(std::countr_one(*mk));
          if (len < t.ops[d].width || len > 64 || t.ops[x].width != o.width || !t.ops[x].unsign || t.ops[high].width < o.width || !outside_ok(i, x, at)) {
            continue;
          }
          auto& w = t.ops[i];
          w.kind = K::lane_set;
          w.bop = 0;
          w.a = Tape::Ref{x, o.width, true};
          w.b = t.ops[high].b;
          w.c = Tape::Ref{d, t.ops[d].width, true};
          w.imm = len;
          converted = true;
        }
      }
      if (converted) {
        continue;
      }
    }
    for (int swap = 0; swap < 2; ++swap) {
      const auto low = same(swap == 0 ? o.a.id : o.b.id);  // x & ((1 << p) - 1)
      auto high = swap == 0 ? o.b.id : o.a.id;             // ((x >> p) with the lane replaced) << p
      if (!is_binary(low, Op::bit_and)) {
        continue;
      }
      if (t.ops[high].kind == K::resize && t.ops[high].width == o.width) {
        high = t.ops[high].a.id;  // the cut to x's width
      }
      high = same(high);
      if (!is_binary(high, Op::shl) || t.ops[high].width < o.width) {
        continue;
      }
      const auto filled = same(t.ops[high].a.id);
      const auto at = same(t.ops[high].b.id);
      if (!exact(t.ops[high].b)) {
        continue;
      }
      if (t.ops[filled].kind != K::bitfield_insert || static_cast<uint32_t>(t.ops[filled].imm) != 0) {
        continue;
      }
      const auto lane = static_cast<uint32_t>(t.ops[filled].imm >> 32);
      const auto down = same(t.ops[filled].a.id);
      if (lane == 0 || lane > 64 || !is_binary(down, Op::lshr) || !exact(t.ops[down].b) || !same_position(t.ops[down].b.id, at)) {
        continue;
      }
      const auto x = same(t.ops[down].a.id);
      // the value as the shifts see it: a constant base (a vector that starts as zero) reaches the tape as a
      // 1-bit constant resized to the full width, which `same` sees through
      const auto xw = t.ops[down].a.id;
      const bool zero_base = t.ops[xw].kind == K::constant && t.ops[xw].imm == 0;  // widened where the lane op is emitted
      if ((t.ops[xw].width != o.width && !zero_base) || !t.ops[xw].unsign || t.ops[filled].width < o.width || t.ops[down].width < o.width) {
        continue;
      }
      bool masked = false;
      for (int side = 0; side < 2 && !masked; ++side) {
        const auto kept = same(side == 0 ? t.ops[low].a.id : t.ops[low].b.id);
        const auto mask = same(side == 0 ? t.ops[low].b.id : t.ops[low].a.id);
        if (kept != x || !is_binary(mask, Op::sub) || !is_one(t.ops[mask].b.id)) {
          continue;
        }
        const auto bit = same(t.ops[mask].a.id);
        masked = is_binary(bit, Op::shl) && is_one(t.ops[bit].a.id) && exact(t.ops[bit].b) && same_position(t.ops[bit].b.id, at);
      }
      if (!masked || !outside_ok(i, xw, at)) {
        continue;
      }
      auto& w = t.ops[i];
      w.kind = K::lane_set;
      w.bop = 0;
      w.a = Tape::Ref{xw, o.width, true};
      w.b = t.ops[high].b;
      w.c = t.ops[filled].b;
      w.imm = lane;
      break;
    }
  }
  // A carried value lives in a buffer when, of the ops of its loop that are still needed, exactly
  // the lane ops touch it: reads of the current content, then the one write that makes the next
  // content, and so on to the value the loop carries on.
  for (uint32_t lb = 0; lb < n; ++lb) {
    if (t.ops[lb].kind != K::loop_begin || t.ops[lb].n == 0) {
      continue;
    }
    uint32_t le = lb + 1;
    while (le < n && !(t.ops[le].kind == K::loop_end && t.ops[le].a.id == lb)) {
      ++le;
    }
    if (le == n) {
      continue;
    }
    // what the loop needs of its own ops: the carries' next values and its memory writes
    absl::flat_hash_map<uint32_t, std::vector<uint32_t>> users;
    {
      std::vector<uint8_t> live(le - lb + 1, 0);
      std::vector<uint32_t> work;
      const auto want = [&](uint32_t id) {
        if (id > lb && id < le && live[id - lb] == 0) {
          live[id - lb] = 1;
          work.push_back(id);
        }
      };
      for (uint32_t j = 0; j < t.ops[le].n; ++j) {
        want(t.refs[t.ops[le].x + j].id);
      }
      for (uint32_t i = lb + 1; i < le; ++i) {
        if (t.ops[i].kind == K::array_write || t.ops[i].kind == K::array_clear || t.ops[i].kind == K::loop_end) {
          want(i);
        }
      }
      while (!work.empty()) {
        const auto i = work.back();
        work.pop_back();
        t.for_each_operand(t.ops[i], [&](const Tape::Ref& r) {
          users[r.id].push_back(i);
          want(r.id);
        });
      }
    }
    std::vector<uint8_t> flags(t.ops[lb].n, 0);
    bool any = false;
    for (uint32_t j = 0; j < t.ops[lb].n; ++j) {
      const uint32_t phi = lb + 2 + j;
      if (t.ops[phi].width <= 64 || t.ops[phi].width % 64 != 0 || !t.ops[phi].unsign) {
        continue;
      }
      const auto last = same(t.refs[t.ops[le].x + j].id);
      uint32_t cur = phi;
      size_t writes = 0;
      bool ok = true;
      while (ok && cur != last) {
        uint32_t write = Tape::none;
        if (auto it = users.find(cur); it != users.end()) {
          for (const auto u : it->second) {
            const auto& uo = t.ops[u];
            if (uo.kind == K::lane_set && uo.a.id == cur && uo.b.id != cur && uo.c.id != cur && (write == Tape::none || write == u)) {
              write = u;
            } else if (!(uo.kind == K::lane_get && uo.a.id == cur && uo.b.id != cur)) {
              ok = false;
            }
          }
          for (const auto u : it->second) {  // every read of this content is recorded before the write
            ok = ok && (u == write || (write != Tape::none && u < write));
          }
        }
        ok = ok && write != Tape::none;
        cur = write;
        ++writes;
      }
      if (ok && writes != 0) {
        if (auto it = users.find(last); it != users.end()) {  // the final content: read only as lanes
          for (const auto u : it->second) {
            ok = ok && t.ops[u].kind == K::lane_get && t.ops[u].a.id == last;
          }
        }
        if (ok) {
          flags[j] = 1;
          any = true;
        }
      }
    }
    if (any) {
      t.memory_carries[lb] = std::move(flags);
    }
  }
}

class Gen {
public:
  Gen(const Lnast& ln, const std::vector<std::shared_ptr<Lnast>>& lib, std::string_view fn, const absl::flat_hash_set<Loop_site>& expanded)
      : expanded_(expanded), ln_(&ln), top_ln_(&ln), fn_name_(fn) {
    for (const auto& l : lib) {
      lib_[std::string(l->get_top_module_name())] = l.get();
    }
  }

  Result run(const Sim_objects& out);

private:
  struct Reg_info {
    Field field;
    std::string local;  // name inside its module
    std::optional<std::string> reset_pin;
    bool negreset = false;
    bool sync = true;
    std::optional<Literal> initial;
    std::optional<Literal> image;  // a memory's non-zero initial image: size*bits packed, entry 0 low
    std::string image_path;        // a memory preloaded from a file (`std.readmemh/b`): read by the runtime
    int image_radix = 0;
    bool has_clock = false;
    uint64_t mem_size = 0;  // > 0: a memory of mem_size entries (field.bits = entry bits)
    // What the element is clocked by (a clock port or a clock gate's output; empty: the root clock) and
    // on which edge; a latch has no clock: it follows its data while `enable` (active high unless
    // !enable_high) holds.
    std::string clock_name;
    std::string store_clock;
    std::vector<V> port_clocks;
    V clock_signal{};
    bool negedge = false;
    bool latch = false;
    bool has_enable = false;
    bool enable_high = true;
    std::string enable_name;
  };
  using Env = absl::flat_hash_map<std::string, V>;

  // One module occurrence: its LNAST, its ports and the registers it owns (global indices).
  struct Frame {
    const Lnast* ln = nullptr;
    std::string prefix;  // instance path, "" for the top
    std::vector<Field> in, out;
    std::vector<Lnast_nid> stmts;
    absl::flat_hash_map<std::string, size_t> reg_idx;  // local name -> index in regs_
    absl::flat_hash_set<std::string> clocks;
    std::vector<size_t> owned;  // regs_ indices of this occurrence
    // Nets that may be read at their settled value before they are assigned (`declare ... mut`), and
    // the tape op standing for each one that was (completed in finish_frame).
    absl::flat_hash_map<std::string, Type> wires;
    absl::flat_hash_map<std::string, V> wire_ops;
  };
  const absl::flat_hash_set<Loop_site>& expanded_;
  const Lnast* ln_;  // the LNAST of the frame being executed
  const Lnast* top_ln_;
  std::string fn_name_;
  Tape* k_ = nullptr;
  std::vector<Reg_info> regs_;
  absl::flat_hash_map<std::string, const Lnast*> lib_;
  absl::flat_hash_map<std::string, std::unique_ptr<Frame>> frames_;  // key: instance path
  Frame* fr_ = nullptr;
  Frame* top_ = nullptr;
  absl::flat_hash_map<std::string, Env> inst_env_;  // per walk: instance path -> final env
  std::vector<V> cur_, next_;                       // per walk register values / next state
  size_t words_ = 0;
  // Each call site binds the same formal ports in every occurrence of its
  // parent definition. Cache only source operands. Values and registers still
  // come from the current instance's environment.
  using Call_bindings = absl::flat_hash_map<hhds::Tree_class_index, std::vector<Lnast_nid>>;
  absl::flat_hash_map<const Lnast*, Call_bindings> call_bindings_;
  struct Undo {
    Env* env;
    std::string name;
    std::optional<V> old;
  };
  std::vector<Undo> log_;  // every env write, so an `if` arm can be rolled back without copying the env
  // A register's name always READS its current value; a store to it only sets the NEXT value, kept under
  // name + next_tag. (Reading `r` after `store(r, x)` in the same cycle still gives the old Q.)
  static constexpr char next_tag = '\x01';
  bool is_scalar_reg(const std::string& name) const {
    auto it = fr_->reg_idx.find(name);
    return it != fr_->reg_idx.end() && regs_[it->second].mem_size == 0;
  }
  void put(Env& env, const std::string& name_in, V v) {
    const std::string name = (!name_in.empty() && name_in.back() != next_tag && is_scalar_reg(name_in)) ? name_in + next_tag : name_in;
    auto it = env.find(name);
    log_.push_back({&env, name, it == env.end() ? std::nullopt : std::optional<V>(it->second)});
    env[name] = v;
  }
  static constexpr bool record_ = true;  // one walk: the settled outputs are a replay of the same tape
  // The enclosing `if` conditions, as (condition, taken when it is zero). Their AND is only built
  // when something asks for it (a memory write under a condition): an `if` whose arms only assign
  // merges by mux on the condition itself, and a 257-arm unique_if used to record three path ops per
  // arm that nothing read.
  std::vector<std::pair<V, bool>> path_terms_;
  std::vector<V> path_made_;  // path_made_[i]: AND of terms [0, i], or width 0: not built
  bool under_condition() const { return !path_terms_.empty(); }
  void push_path(V condition, bool when_zero) {
    path_terms_.emplace_back(condition, when_zero);
    path_made_.emplace_back();
  }
  void pop_path() {
    path_terms_.pop_back();
    path_made_.pop_back();
  }
  V path_enable() {
    if (path_terms_.empty()) {
      return k_->constant(1, 1, true);
    }
    size_t start = 0;
    V acc;
    for (size_t j = path_terms_.size(); j-- > 0;) {
      if (path_made_[j].width != 0) {
        acc = path_made_[j];
        start = j + 1;
        break;
      }
    }
    for (size_t j = start; j < path_terms_.size(); ++j) {
      const V term = k_->binary(path_terms_[j].second ? Op::eq : Op::ne, path_terms_[j].first, k_->constant(1, 0, true), 1, true);
      acc = acc.width != 0 ? k_->binary(Op::bit_and, acc, term, 1, true) : term;
      path_made_[j] = acc;
    }
    return acc;
  }
  // A memory write happens when its statement is reached AND its (possibly gated) clock takes the edge.
  V write_enable(Reg_info& r, const Env& env) {
    V enable = path_enable();
    const std::string& clock = r.store_clock.empty() ? r.clock_name : r.store_clock;
    if (!clock.empty()) {
      auto it = env.find(clock);
      if (it == env.end()) {
        bail("memory '" + r.field.name + "' is clocked by unknown signal '" + clock + "'");
      }
      if (clock != r.clock_name) {
        r.port_clocks.push_back(it->second);
      }
      if (const V gate = all_of(clock_enables(it->second, "memory '" + r.field.name + "'")); gate.width != 0) {
        enable = k_->binary(Op::bit_and, enable, gate, 1, true);
      }
    }
    return enable;
  }
  size_t mem_array(const std::string& name, const Env& env) {
    auto it = fr_->reg_idx.find(name);
    if (it == fr_->reg_idx.end() || regs_[it->second].mem_size == 0) {
      bail("'" + name + "' is not a memory");
    }
    return ensure_array(it->second, env);
  }
  // A memory is addressed by its register index: the array lives in the state allocation (Tape::arrays).
  size_t ensure_array(size_t idx, const Env&) { return idx; }

  // ---- tree helpers ----
  std::vector<Lnast_nid> kids(const Lnast_nid& n) const {
    std::vector<Lnast_nid> v;
    for (auto c : ln_->children(n)) {
      v.push_back(c);
    }
    return v;
  }
  Lnast_ntype::Lnast_ntype_int ty(const Lnast_nid& n) const { return ln_->get_type(n); }
  std::string nm(const Lnast_nid& n) const { return std::string(ln_->get_name(n)); }

  Type type_node(const Lnast_nid& n) const {
    if (ty(n) != Lnast_ntype::Lnast_ntype_prim_type_int) {
      bail("non-integer type");
    }
    const auto range = upass::integer_range(*ln_, n).bounded();
    if (!range) {
      bail("unbounded, symbolic, or invalid type range");
    }
    return {range->bits, range->is_signed};
  }

  void setup_io(const Lnast_nid& io, Frame& f);
  Frame* build_frame(const Lnast* ln, const std::string& prefix);
  void collect_attrs(Frame& f);
  void scan_calls(const std::vector<Lnast_nid>& stmts, Frame& f);
  void finish_frame(Frame& f, const Env& pre, const Env& end);
  // A register's reset is applied by the commit kernel, once per distinct reset signal and as one
  // unlikely branch, not as a select inside every register's next-state cone.
  struct Reset_item {
    size_t idx;
    V active;  // 1 bit: this register is being reset
    Literal init;
  };
  std::vector<Reset_item> reset_items_;
  absl::flat_hash_map<std::string, V> reset_active_;  // reset pin name (+ polarity) -> its active condition
  void run_frame(Frame& f, Env& env);
  void exec_block(const std::vector<Lnast_nid>& stmts, Env& env);
  void exec_if(const std::vector<Lnast_nid>& c, size_t at, Env& env);
  void exec_for(const std::vector<Lnast_nid>& c, Env& env);
  // ---- clocks, clock gates and latches ----
  // A clock gate `Clock(clock_pin=clk, enable=en)` is what an ICG is: `clk & h`, where the latch `h`
  // follows `en` while `clk` is low (`invert`: `clk | !h`, `h` open while `clk` is high). Its output
  // is an ordinary value, so anything may read it; a register clocked by it takes its edge only
  // while `h` is set, evaluated in the view the register is sampled in.
  struct Gate {
    V clk;    // the clock it gates (the root clock or another gate's output)
    V latch;  // h
    bool invert = false;
    // Recognized from a plain `latch & clk` AND (not a Clock() cell): glitch-free only when the latch
    // is closed while `clk` is high, which is checked once every latch is complete (check_and_gates).
    bool from_and = false;
  };
  void check_and_gates();
  // The recognized `clk & latch` ANDs something is CLOCKED by (clock_enables walked through them). An AND only
  // read as a value (a latch enable, data) is plain logic in every view and needs no glitch-free proof.
  absl::flat_hash_set<size_t> clocked_ands_;
  struct Hidden_latch {
    std::string name;
    size_t loc = 0;
    size_t op = 0;
  };
  absl::flat_hash_set<size_t> top_in_locs_;  // state locations of the top module's input ports
  size_t raw_gates_ = 0;
  // `clk & enable` where `enable` is a plain function of top inputs (no state): the gate hardware spells without an
  // enable latch. Inputs change between steps, never while the clock is high, so it behaves as the latch-based gate whose
  // latch closes at the rise: model exactly that, with a hidden latch transparent while the clock is low.
  bool input_cone(size_t id, absl::flat_hash_map<size_t, bool>& memo) const;
  void raw_and_gate(size_t out_id, size_t clk_id, size_t enable_id);
  absl::flat_hash_map<size_t, Gate> gates_;  // gate output op -> its parts
  std::vector<Hidden_latch> hidden_;         // one per clock gate: state the design does not name
  struct Unknown_site {                      // one `?` literal drawn at power-on
    std::string name;
    size_t loc = 0;
    uint32_t bits = 0;
  };
  bool draw_unknown_ = false;  // sim.unknown_zero is off
  std::vector<Unknown_site> unknown_sites_;
  absl::flat_hash_map<std::string, size_t> unknown_locs_;  // literal -> its draw's state location (one draw per literal)
  // sim.warn_undefined: one site per statement that can compute a value the source leaves undefined
  // (a division or remainder by zero, a memory access outside its array). Each site is a one-word
  // state array (Tape::arrays, past the registers') that the rise view writes 1 into when the access
  // happens: an effect, so it is never pruned, and one array per site, so the sites are not chained
  // in memory order. The locations are created together after the walk, so the words are
  // contiguous; the class around the kernels polls them after each clock (lnast_sim.cpp).
  struct Undefined_site {
    std::string what, where;
    size_t array = 0;
  };
  bool warn_undefined_ = false;
  std::vector<Undefined_site> undefined_sites_;
  // The checks that are not made during reset, which is known only after the walk: the assertions of the
  // design, and the memory collisions (made at the clock edge of the memory).
  struct Reset_gated_site {
    std::string what, where;
    V hit;
    size_t memory = Tape::none;
    size_t sample = Tape::none;  // the register that samples this assertion: see sampler_of
  };
  std::vector<Reset_gated_site> gated_sites_;
  absl::flat_hash_map<size_t, V> samples_;  // sampler -> true at a clock edge at which its assertion is false
  size_t sampler_of(V hit) const;
  std::vector<V> reset_conditions_;  // of every register, latch and memory: true while its reset is asserted
  std::vector<V> loaded_;            // what each register takes at its edge: a reset may hide there (in_reset)
  std::vector<V> cleared_;           // the enable of each memory write of a constant: likewise
  size_t checks_on_ = Tape::none;    // the array whose one word is set at an edge outside reset
  V in_reset();
  bool is_constant(uint32_t id) const {
    while (k_->ops[id].kind == Tape::K::resize) {
      id = k_->ops[id].a.id;
    }
    return k_->ops[id].kind == Tape::K::constant;
  }
  void finish_gated_sites();
  void check(const std::string& marker, V hit, const Env& env, const std::vector<Lnast_nid>& args);
  void collect_checks(const Lnast_nid& stmts, std::vector<std::string>& out) const;
  bool in_checked_loop_ = false;  // inside a `for` whose checks are carried out of it
  void undefined_if(V condition, std::string_view what, const Lnast_nid& stmt, bool path = true);
  void undefined_at(V condition, std::string_view what, std::string where, bool path);
  // Out-of-range condition of a memory address (none when the address cannot leave the array).
  V outside(V address, uint64_t size);
  std::vector<size_t> latch_ops_;  // every latch op (registers declared `latch`, and the hidden ones)
  // What a latch's held value follows: `if (guard) held = data`, in every view where the guard can be on.
  struct Latch_update {
    size_t loc = 0;
    V guard, data;
    uint32_t bits = 0;
    bool unsign = true;
  };
  std::vector<Latch_update> latch_updates_;
  std::vector<V> held_;  // per register: a latch's held value (the input op)
  void exec_clock_gate(const std::vector<Lnast_nid>& c, Env& env);
  std::vector<V> clock_enables(V clock, const std::string& what, bool* inverted = nullptr);
  struct Late_gate {
    size_t op;  // the 1-bit wire standing for "every gate from here to the root clock is on"
    V clock;    // where the search stopped
    std::string what;
  };
  std::vector<Late_gate> late_gates_;
  void finish_late_gates() {
    for (size_t i = 0; i < late_gates_.size(); ++i) {  // completing one may add another (a longer chain)
      const auto g = late_gates_[i];
      if (k_->ops[g.clock.id].a.id == Tape::none) {
        bail(g.what + " is clocked through a net that is never assigned");
      }
      const V rest = all_of(clock_enables(g.clock, g.what));
      k_->set_wire(g.op, rest.width != 0 ? rest : k_->constant(1, 1, true));
    }
    late_gates_.clear();
  }
  // AND of `enables` (empty: no value, i.e. always).
  V all_of(const std::vector<V>& enables) {
    V acc;
    for (const auto& e : enables) {
      acc = acc.width == 0 ? e : k_->binary(Op::bit_and, acc, e, 1, true);
    }
    return acc;
  }
  const V* signal(const std::string& name, const Env& pre, const Env& end) const {
    if (auto e = end.find(name); e != end.end()) {
      return &e->second;
    }
    if (auto q = pre.find(name); q != pre.end()) {
      return &q->second;
    }
    return nullptr;
  }
  void finish_latch(Frame& f, size_t idx, const Env& pre, const Env& end);
  void bypass_exclusive_latches();
  // Statements under `stmts`, nested blocks included (a loop's size for the unroll budget).
  uint64_t count_statements(const Lnast_nid& stmts) const {
    uint64_t n = 0;
    for (const auto& s : kids(stmts)) {
      ++n;
      for (const auto& k : kids(s)) {
        if (ty(k) == Lnast_ntype::Lnast_ntype_stmts) {
          n += count_statements(k);
        }
      }
    }
    return n;
  }
  // LHD_SIM_LNAST_UNROLL=N / LHD_SIM_LNAST_NO_UNROLL (the same as N = 0): see exec_for.
  static std::optional<uint64_t> unroll_limit() {
    if (livehd::debug::env<"LHD_SIM_LNAST_NO_UNROLL">() != nullptr) {
      return 0;
    }
    if (const char* text = livehd::debug::env<"LHD_SIM_LNAST_UNROLL">()) {
      return std::strtoull(text, nullptr, 10);
    }
    return std::nullopt;
  }
  // A `for` anywhere under `stmts`.
  bool has_loop(const Lnast_nid& stmts) const {
    for (const auto& st : kids(stmts)) {
      if (ty(st) == Lnast_ntype::Lnast_ntype_for) {
        return true;
      }
      for (const auto& k : kids(st)) {
        if (ty(k) == Lnast_ntype::Lnast_ntype_stmts && has_loop(k)) {
          return true;
        }
      }
    }
    return false;
  }
  void collect_assigned(const Lnast_nid& stmts, std::vector<std::string>& out, absl::flat_hash_set<std::string>& seen) const;
  absl::flat_hash_map<std::string, std::pair<int64_t, int64_t>> ranges_;  // range tmp -> [first, last] (literal bounds)
  void exec_stmt(const std::vector<Lnast_nid>& stmts, size_t& i, Env& env);

  V operand(const Lnast_nid& n, const Env& env);
  V literal(const Literal& l);
  static size_t bail_idx(std::string why) { bail(std::move(why)); }
  V fit(V v, Type t) { return k_->resize(v, t.bits, !t.sign); }
  V fit_to(V v, uint32_t bits, bool sign) { return k_->resize(v, bits, !sign); }
  std::optional<Type> typed_next(const std::vector<Lnast_nid>& stmts, size_t i, const std::string& dst) const;
  V combine(Env& env, const V& c, const V& t, const V& f);
};

void Gen::undefined_if(V condition, std::string_view what, const Lnast_nid& stmt, bool path) {
  // A rolled native loop body is not instrumented (as in inou.cgen.sim): an effect inside it would
  // change how the loop is lowered.
  if (!warn_undefined_ || k_ == nullptr || k_->in_loop() || condition.width == 0) {
    return;
  }
  std::string where;
  if (const auto sp = ln_->span_of_nearest(stmt); sp.start_line) {
    where = std::format("{}:{}", sp.file.empty() ? std::string{"?"} : sp.file, *sp.start_line);
  } else if (!sp.file.empty()) {
    where = sp.file;
  } else {  // no source line: the module and the value, as inou.cgen.sim names a cell
    const auto c = kids(stmt);
    where = std::string(ln_->get_top_module_name());
    if (!c.empty() && ty(c[0]) == Lnast_ntype::Lnast_ntype_ref) {
      where += "." + nm(c[0]);
    }
  }
  undefined_at(condition, what, std::move(where), path);
}

void Gen::undefined_at(V condition, std::string_view what, std::string where, bool path) {
  if (!warn_undefined_ || k_ == nullptr || k_->in_loop() || condition.width == 0) {
    return;
  }
  const V hit = path && under_condition() ? k_->binary(Op::bit_and, condition, path_enable(), 1, true) : condition;
  k_->arrays.push_back(Tape::Array{64, 1, Tape::none});  // its location is created after the walk
  const size_t array = k_->arrays.size() - 1;
  undefined_sites_.push_back({std::string(what), std::move(where), array});
  (void)k_->array_write(array, hit, k_->constant(1, 0, true), k_->constant(64, 1, true));
}

// True while a reset input of the design is asserted (width 0: it has none).
V Gen::in_reset() {
  absl::flat_hash_map<uint64_t, const Field*> inputs;
  for (const auto& f : top_->in) {
    if (!top_->clocks.contains(f.name)) {
      inputs.emplace(f.word, &f);
    }
  }
  using Support = absl::flat_hash_set<uint64_t>;
  // The inputs `id` depends on, when it depends on nothing else; else none.
  const auto from_inputs = [&](uint32_t id) {
    std::vector<uint32_t> work{id};
    absl::flat_hash_set<uint32_t> visited{id};
    Support found;
    while (!work.empty()) {
      const auto& o = k_->ops[work.back()];
      work.pop_back();
      switch (o.kind) {
        case Tape::K::constant: break;
        case Tape::K::input:
          if (!inputs.contains(o.imm)) {
            return Support{};
          }
          found.insert(o.imm);
          break;
        case Tape::K::resize:
        case Tape::K::unary_not:
        case Tape::K::reduce_or:
        case Tape::K::binary:
        case Tape::K::mux:
        case Tape::K::wire:
          if (o.a.id == Tape::none) {
            return Support{};
          }
          for (const auto operand : {o.a.id, o.b.id, o.c.id}) {
            if (operand != Tape::none && visited.insert(operand).second) {
              work.push_back(operand);
            }
          }
          break;
        default: return Support{};
      }
    }
    return found;
  };
  // A name with `rst` or `reset` in it, but for `first`, `burst` and `worst`: enough for an input that resets
  // state, whose polarity its use tells.
  const auto named_as_reset = [](std::string_view name) {
    const auto lc = str_tools::ascii_fold(name);
    for (auto at = lc.find("rst"); at != std::string::npos; at = lc.find("rst", at + 1)) {
      const std::string_view word{lc.data(), at + 3};
      if (std::ranges::none_of(std::array<std::string_view, 3>{"first", "burst", "worst"}, [&](auto w) { return word.ends_with(w); })) {
        return true;
      }
    }
    return lc.contains("reset") || str_tools::is_reset_like_name(name);
  };
  const auto named_resets
      = [&](const Support& support) { return std::ranges::count_if(support, [&](uint64_t word) { return named_as_reset(inputs.at(word)->name); }); };
  // Where the name is all there is, `reset_done` and the like are no resets.
  const auto only_named_as_reset = [](const Field& input) {
    if (input.bits != 1 || !str_tools::is_reset_like_name(input.name)) {
      return false;
    }
    constexpr std::array<std::string_view, 9> status{"done", "ready", "valid", "ack", "req", "busy", "pending", "en", "enable"};
    const auto lc = str_tools::ascii_fold(input.name);
    return std::ranges::none_of(std::string_view{lc} | std::views::split('_'),
                                [&](const auto& word) { return std::ranges::contains(status, std::string_view{word.begin(), word.end()}); });
  };
  struct Term {
    V on;
    Support inputs;
    std::pair<uint32_t, bool> level;  // the value, but for its width, and whether it is on at zero
    size_t uses;                      // the registers it resets
  };
  std::vector<std::vector<Term>> conditions;  // each one: its alternatives that depend on inputs alone
  struct Part {
    Tape::Ref value;
    bool holds_at_zero;
  };
  std::vector<Part> causes;
  std::vector<size_t> uses;
  absl::flat_hash_map<std::tuple<uint32_t, bool, bool>, size_t> seen;
  const auto cause = [&](const Tape::Ref& value, bool holds_at_zero, bool data) {
    const auto [it, fresh] = seen.try_emplace({value.id, holds_at_zero, data}, causes.size());
    if (fresh) {
      causes.push_back({value, holds_at_zero});
      uses.push_back(0);
    }
    ++uses[it->second];
  };
  for (const V& condition : reset_conditions_) {
    cause(Tape::ref(condition), false, false);
  }
  // A Verilog `if (rst | flush) q <= 0` lowers as plain data, a select of a constant. There only the name
  // tells the reset from the other inputs.
  const size_t data_causes = causes.size();
  if (std::ranges::any_of(inputs, [&](const auto& input) { return only_named_as_reset(*input.second); })) {
    absl::flat_hash_set<uint32_t> visited;
    std::vector<uint32_t> selected;  // the value of each register, and those that its selects choose from
    for (const V& loaded : loaded_) {
      selected.push_back(loaded.id);
      while (!selected.empty()) {
        const auto id = selected.back();
        selected.pop_back();
        const auto& o = k_->ops[id];
        if ((o.kind != Tape::K::resize && o.kind != Tape::K::mux) || !visited.insert(id).second) {
          continue;
        }
        if (o.kind == Tape::K::resize) {
          selected.push_back(o.a.id);
          continue;
        }
        for (const auto& [arm, at_zero] : {
                 std::pair{o.b,  true},
                 std::pair{o.c, false}
        }) {
          if (is_constant(arm.id)) {
            cause(o.a, at_zero, true);
          } else {
            selected.push_back(arm.id);
          }
        }
      }
    }
    for (const V& enable : cleared_) {
      cause(Tape::ref(enable), false, true);
    }
  }
  for (size_t i = 0; i < causes.size(); ++i) {
    // `!(a & b)` is `!a | !b`, and a mux with an arm that is always true joins its select and the other arm. Of a
    // reset joined with an enable (`en & !rst_n`, or a mux with an arm that is never true) the reset alone counts.
    auto& alternatives = conditions.emplace_back();
    std::vector<Part> parts{causes[i]};
    absl::flat_hash_set<std::pair<uint32_t, bool>> split;
    const auto reset_of = [&](const Part& a, const Part& b) -> std::optional<Part> {
      const auto in_a = named_resets(from_inputs(a.value.id));
      const auto in_b = named_resets(from_inputs(b.value.id));
      return in_a == 1 && in_b == 0 ? std::optional{a} : in_a == 0 && in_b == 1 ? std::optional{b} : std::nullopt;
    };
    while (!parts.empty()) {
      const auto [value, at_zero] = parts.back();
      parts.pop_back();
      if (!split.emplace(value.id, at_zero).second) {
        continue;
      }
      const auto o = k_->ops[value.id];
      const auto literal = [&](const Tape::Ref& ref) -> std::optional<bool> {
        if (ref.id == Tape::none || k_->ops[ref.id].kind != Tape::K::constant || ref.width > 64) {
          return std::nullopt;
        }
        return k_->ops[ref.id].imm != 0;
      };
      const auto op = o.kind == Tape::K::binary ? std::optional{static_cast<Op>(o.bop)} : std::nullopt;
      const bool one_bit = o.a.id != Tape::none && o.a.width == 1 && (o.b.id == Tape::none || o.b.width == 1);
      if (op == (at_zero ? Op::bit_and : Op::bit_or) && (!at_zero || one_bit)) {
        parts.push_back({o.a, at_zero});
        parts.push_back({o.b, at_zero});
      } else if (o.kind == Tape::K::reduce_or || (o.kind == Tape::K::resize && o.width >= o.a.width) || (op == Op::ne && literal(o.b) == false)) {
        parts.push_back({o.a, at_zero});
      } else if ((op == Op::eq && literal(o.b) == false) || (o.kind == Tape::K::unary_not && one_bit && o.width == 1)) {
        parts.push_back({o.a, !at_zero});
      } else if (const auto low = o.kind == Tape::K::mux ? literal(o.b) : std::nullopt; low && *low != at_zero) {
        parts.push_back({o.a, true});
        parts.push_back({o.c, at_zero});
      } else if (const auto high = o.kind == Tape::K::mux ? literal(o.c) : std::nullopt; high && *high != at_zero) {
        parts.push_back({o.a, false});
        parts.push_back({o.b, at_zero});
      } else if (const auto gated = op == (at_zero ? Op::bit_or : Op::bit_and) && (at_zero || one_bit) ? reset_of({o.a, at_zero}, {o.b, at_zero})
                                    : low                                                              ? reset_of({o.a, false}, {o.c, at_zero})
                                    : high                                                             ? reset_of({o.a, true}, {o.b, at_zero})
                                                                                                       : std::nullopt) {
        parts.push_back(*gated);
      } else if (auto support = from_inputs(value.id); !support.empty()) {
        const V term{value.id, value.width, value.unsign};
        uint32_t whole = value.id;
        while (k_->ops[whole].kind == Tape::K::resize && k_->ops[whole].width >= k_->ops[whole].a.width) {
          whole = k_->ops[whole].a.id;
        }
        alternatives.push_back({
            k_->binary(at_zero ? Op::eq : Op::ne, term, k_->constant(term.width, 0, true), 1, true), std::move(support), {whole, at_zero},
                        uses[i]
        });
      }
    }
  }
  // The inputs that reset state: the ones named so when there is any (a `not enable` that holds one block
  // in reset is not a reset of the design), else each one that is a whole condition, else all of them.
  Support resets, whole, joined;
  for (const auto& alternatives : conditions | std::views::take(data_causes)) {
    for (const auto& term : alternatives) {
      (alternatives.size() == 1 ? whole : joined).insert(term.inputs.begin(), term.inputs.end());
      for (const auto word : term.inputs) {
        if (named_as_reset(inputs.at(word)->name)) {
          resets.insert(word);
        }
      }
    }
  }
  if (resets.empty()) {
    resets = whole.empty() ? std::move(joined) : std::move(whole);
  }
  for (auto& alternatives : conditions | std::views::drop(data_causes)) {
    std::erase_if(alternatives, [&](const Term& term) {
      const auto* input = term.inputs.size() == 1 ? inputs.at(*term.inputs.begin()) : nullptr;
      return input == nullptr || !only_named_as_reset(*input);
    });
    for (const auto& term : alternatives) {
      resets.insert(*term.inputs.begin());
    }
  }
  // `if (!rst) started <= 1; else ...` looks like a reset too. With both levels in use the design would never
  // leave its reset: the level that resets more registers is the reset, and the name tells when they are equal.
  absl::flat_hash_map<std::pair<uint32_t, bool>, size_t> level_uses;
  for (const auto& alternatives : conditions) {
    for (const auto& term : alternatives) {
      level_uses[term.level] += term.uses;
    }
  }
  const auto is_reset_level = [&](const Term& term) {
    const auto opposite = level_uses.find({term.level.first, !term.level.second});
    return opposite == level_uses.end() || level_uses.at(term.level) > opposite->second;
  };
  if (resets.empty()) {  // it resets nothing in a way seen here: the name is all there is
    for (const auto& [word, field] : inputs) {
      if (only_named_as_reset(*field)) {
        resets.insert(word);
      }
    }
  }
  V reset;
  absl::flat_hash_set<uint32_t> used;
  const auto also = [&](const V& on) {
    if (used.insert(static_cast<uint32_t>(on.id)).second) {
      reset = reset.width == 0 ? on : k_->binary(Op::bit_or, reset, on, 1, true);
    }
  };
  for (const auto& f : top_->in) {
    if (!resets.contains(f.word) || !inputs.contains(f.word)) {
      continue;
    }
    std::vector<V> alone, with_others;
    for (const auto& alternatives : conditions) {
      for (const auto& term : alternatives) {
        if (term.inputs.contains(f.word) && is_reset_level(term)) {
          (term.inputs.size() == 1 ? alone : with_others).push_back(term.on);
        }
      }
    }
    if (bool negreset = false;  // its use does not tell the polarity: the name does
        alone.empty() && with_others.empty() && f.bits == 1 && str_tools::reset_name_polarity(f.name, negreset)) {
      alone.push_back(k_->binary(negreset ? Op::eq : Op::ne, k_->input(f.word, f.bits, !f.sign), k_->constant(f.bits, 0, true), 1, true));
    }
    std::ranges::for_each(alone.empty() ? with_others : alone, also);
  }
  return reset;
}

void Gen::finish_gated_sites() {
  if (gated_sites_.empty()) {
    return;
  }
  const V reset = in_reset();
  const V on = reset.width == 0 ? V{} : k_->binary(Op::eq, reset, k_->constant(1, 0, true), 1, true);
  for (auto& site : gated_sites_) {
    const size_t before = undefined_sites_.size();
    if (site.sample != Tape::none) {
      site.hit = samples_.at(site.sample);
    }
    undefined_at(on.width == 0 ? site.hit : k_->binary(Op::bit_and, site.hit, on, 1, true), site.what, std::move(site.where), false);
    if (undefined_sites_.size() != before) {
      k_->arrays.back().negedge = site.memory != Tape::none ? k_->arrays[site.memory].negedge : site.sample != Tape::none && regs_[site.sample].negedge;
    }
  }
  if (on.width != 0) {
    k_->arrays.push_back(Tape::Array{64, 1, Tape::none});
    checks_on_ = k_->arrays.size() - 1;
    (void)k_->array_write(checks_on_, on, k_->constant(1, 0, true), k_->constant(64, 1, true));
  }
  gated_sites_.clear();
}

V Gen::outside(V address, uint64_t size) {
  if (address.unsign && address.width < 64 && (uint64_t{1} << address.width) <= size) {
    return V{};  // every value of the address is an entry
  }
  const V past = k_->binary(Op::ge, address, k_->constant(64, size, true), 1, true);
  if (address.unsign) {
    return past;
  }
  const V negative = k_->binary(Op::lt, address, k_->constant(1, 0, true), 1, true);
  return k_->binary(Op::bit_or, past, negative, 1, true);
}

V Gen::literal(const Literal& l) {
  if (draw_unknown_ && !l.unk.empty()) {
    // Unknown bits drawn once per run: a state word nothing writes, filled at power-on from the seeded PRNG
    // (a field with fill 2), under the literal's mask; the known bits are fixed.
    const uint32_t n = l.raw_bits;
    // One literal is ONE draw wherever it is spelled (the graph has one constant node; lg2lnast prints
    // it at every use): the key is the whole literal, so equal spellings share one state word.
    std::string key = std::to_string(n) + (l.raw_signed ? "s" : "u");
    for (size_t w = 0; w < l.unk.size(); ++w) {
      key += ":" + std::to_string(l.raw[w]) + "/" + std::to_string(l.unk[w]);
    }
    // The cache holds the draw's state word, not a value: a value built inside one loop body must not be
    // reused after it (or in another), so the few ops that read the word are rebuilt at every use.
    auto site_loc = unknown_locs_.find(key);
    if (site_loc == unknown_locs_.end()) {
      Unknown_site site;
      site.name = "__unknown" + std::to_string(unknown_sites_.size());
      site.loc = k_->new_loc(n);
      site.bits = n;
      unknown_sites_.push_back(site);
      site_loc = unknown_locs_.emplace(key, site.loc).first;
    }
    const V drawn = k_->input(site_loc->second, n, true);
    const V mask = k_->constant_words(n, l.unk, true);
    const V known = k_->constant_words(n, l.raw, true);
    V v = k_->binary(Op::bit_or, k_->binary(Op::bit_and, drawn, mask, n, true), known, n, true);
    if (l.raw_signed) {
      v = k_->sign_extend_from(v, n - 1, n, false);
    }
    return v;
  }
  if (!l.negative) {
    const uint32_t w = std::max<uint32_t>(1, bit_length(l.mag));
    auto words = twos_words(l, w);
    return k_->constant_words(w, words, true);
  }
  const uint32_t bits = std::max(1U, bit_length(l.mag) + (is_pow2(l.mag) ? 0U : 1U));
  return k_->constant_words(bits, twos_words(l, bits), false);
}

V Gen::operand(const Lnast_nid& n, const Env& env) {
  const auto t = ty(n);
  if (t == Lnast_ntype::Lnast_ntype_const) {
    const auto text = nm(n);
    if (text == "true") {
      return k_->constant(1, 1, true);
    }
    if (text == "false") {
      return k_->constant(1, 0, true);
    }
    auto lit = parse_literal(text);
    if (!lit) {
      bail("non-numeric constant operand '" + text + "'");
    }
    return literal(*lit);
  }
  if (t != Lnast_ntype::Lnast_ntype_ref) {
    bail("operand is neither ref nor const");
  }
  const auto name = nm(n);
  if (name == "true") {
    return k_->constant(1, 1, true);
  }
  if (name == "false") {
    return k_->constant(1, 0, true);
  }
  auto it = env.find(name);
  if (it == env.end()) {
    bail("read of undefined '" + name + "'");
  }
  return it->second;
}

std::optional<Type> Gen::typed_next(const std::vector<Lnast_nid>& stmts, size_t i, const std::string& dst) const {
  if (i + 1 >= stmts.size() || ty(stmts[i + 1]) != Lnast_ntype::Lnast_ntype_type_spec) {
    return std::nullopt;
  }
  auto c = kids(stmts[i + 1]);
  if (c.size() != 2 || nm(c[0]) != dst) {
    return std::nullopt;
  }
  return type_node(c[1]);
}

void Gen::setup_io(const Lnast_nid& io, Frame& fr) {
  auto groups = kids(io);
  if (groups.size() != 2) {
    bail("io shape");
  }
  for (size_t g = 0; g < 2; ++g) {
    for (const auto& st : kids(groups[g])) {
      if (ty(st) != Lnast_ntype::Lnast_ntype_store) {
        bail("io entry is not a store");
      }
      auto c = kids(st);
      if (c.size() < 3) {
        bail("io store arity");
      }
      Field f;
      f.name = nm(c[0]);
      auto t = type_node(c[2]);
      f.bits = t.bits;
      f.sign = t.sign;
      (g == 0 ? fr.in : fr.out).push_back(f);
    }
  }
}

void Gen::collect_attrs(Frame& fr) {
  const auto& stmts = fr.stmts;
  // declarations first: an attr_set may precede the declare it configures (memory ordering)
  for (int pass = 0; pass < 2; ++pass) {
    for (const auto& s : stmts) {
      const auto t = ty(s);
      if (pass == 1 && t != Lnast_ntype::Lnast_ntype_attr_set) {
        continue;
      }
      if (pass == 0 && t != Lnast_ntype::Lnast_ntype_declare) {
        continue;
      }
      if (t == Lnast_ntype::Lnast_ntype_declare) {
        auto c = kids(s);
        if (c.size() == 3 && nm(c[2]) == "mut" && ty(c[1]) != Lnast_ntype::Lnast_ntype_comp_type_array) {
          fr.wires[nm(c[0])] = type_node(c[1]);
          continue;
        }
        if (c.size() < 4 || nm(c[2]) != "reg") {
          bail("declare of a non-register");
        }
        Reg_info r;
        r.local = nm(c[0]);
        r.field.name = fr.prefix + nm(c[0]);
        if (ty(c[1]) == Lnast_ntype::Lnast_ntype_comp_type_array) {
          auto ac = kids(c[1]);
          if (ac.size() != 2) {
            bail("array type shape");
          }
          auto tt = type_node(ac[0]);
          r.field.bits = tt.bits;
          r.field.sign = tt.sign;
          auto txt = nm(ac[1]);
          if (txt.size() < 3 || txt.front() != '[' || txt.back() != ']') {
            bail("array size '" + txt + "'");
          }
          auto n = parse_literal(std::string_view(txt).substr(1, txt.size() - 2));
          if (!n || n->negative || n->mag.size() != 1 || n->mag[0] == 0) {
            bail("array size '" + txt + "'");
          }
          r.mem_size = n->mag[0];
        } else {
          auto tt = type_node(c[1]);
          r.field.bits = tt.bits;
          r.field.sign = tt.sign;
        }
        fr.reg_idx[r.local] = regs_.size();
        fr.owned.push_back(regs_.size());
        regs_.push_back(std::move(r));
      } else if (t == Lnast_ntype::Lnast_ntype_attr_set) {
        auto c = kids(s);
        if (c.size() != 3) {
          bail("attr_set arity");
        }
        const auto target = nm(c[0]);
        const auto key = nm(c[1]);
        auto it = fr.reg_idx.find(target);
        if (it == fr.reg_idx.end()) {
          bail("attr_set on '" + target + "' which is not a register");
        }
        auto& r = regs_[it->second];
        if (r.mem_size != 0) {
          if (key == "ordering") {
            if (nm(c[2]) != "\"old\"") {
              bail("memory ordering other than old");
            }
          } else if (key == "__store_clock_pin") {
            fr.clocks.insert(nm(c[2]));
            if (r.clock_name.empty()) {
              r.clock_name = nm(c[2]);
            }
          } else if (key == "__store_posclk") {
            if (nm(c[2]) == "false") {
              r.negedge = true;  // its writes happen in the fall view, with the negedge registers
            }
          } else if (key == "initial") {
            // The packed contents, entry 0 in the low bits (pass.lg2lnast, 04b-attributes.md).
            auto lit = parse_literal(nm(c[2]));
            if (!lit || lit->negative) {
              bail("memory image '" + nm(c[2]) + "' is not an unsigned integer");
            }
            r.initial = Literal{false, {0}};  // initialized: not undefined at power-on
            if (bit_length(lit->mag) != 0) {
              r.image = *lit;
            }
          } else if (key == "initial_file") {
            const auto img = hlop::memory_image(nm(c[2]));
            if (!img) {
              bail("memory preload '" + nm(c[2]) + "' is not a readmem command");
            }
            r.image_path = img->path;
            r.image_radix = img->radix;
          } else if (key == "reset_pin") {
            if (nm(c[2]) != "false" && nm(c[2]) != "nil") {
              r.reset_pin = nm(c[2]);
            }
          } else if (key == "sync") {
            r.sync = nm(c[2]) != "false";
          } else if (key == "negreset") {
            r.negreset = nm(c[2]) == "true";
          } else {
            bail("unsupported memory attribute '" + key + "'");
          }
          continue;
        }
        if (key == "clock_pin") {
          fr.clocks.insert(nm(c[2]));
          r.has_clock = true;
          r.clock_name = nm(c[2]);
        } else if (key == "posclk") {
          r.negedge = nm(c[2]) == "false";
        } else if (key == "latch") {
          r.latch = nm(c[2]) != "false";
        } else if (key == "enable") {
          r.has_enable = true;
          r.enable_name = nm(c[2]);
        } else if (key == "enable_high") {
          r.enable_high = nm(c[2]) != "false";
        } else if (key == "initial") {
          const auto text = nm(c[2]);
          if (text == "nil") {
            continue;  // no initializer
          }
          auto lit = text == "true" ? parse_literal("1") : text == "false" ? parse_literal("0") : parse_literal(text);
          if (!lit) {
            bail("register '" + target + "' has a non-numeric initial value '" + text + "'");
          }
          r.initial = *lit;
        } else if (key == "reset_pin") {
          if (nm(c[2]) != "false" && nm(c[2]) != "nil") {
            r.reset_pin = nm(c[2]);
          }
        } else if (key == "sync") {
          r.sync = nm(c[2]) != "false";
        } else if (key == "negreset") {
          r.negreset = nm(c[2]) == "true";
        } else {
          bail("unsupported attribute '" + key + "'");
        }
      }
    }
  }
}

// Value of `c ? t : f`, widths unified to the common carrier.
V Gen::combine(Env&, const V& c, const V& t, const V& f) {
  if (t.id == f.id && t.width == f.width) {
    return t;
  }
  uint32_t w;
  bool sign;
  if (t.unsign == f.unsign) {
    w = std::max(t.width, f.width);
    sign = !t.unsign;
  } else {
    w = std::max(t.unsign ? t.width + 1 : t.width, f.unsign ? f.width + 1 : f.width);
    sign = true;
  }
  return k_->mux(c, f, t, w, !sign);
}

void Gen::exec_if(const std::vector<Lnast_nid>& c, size_t at, Env& env) {
  // c: cond, stmts, [cond, stmts]*, [else stmts]
  if (at >= c.size()) {
    return;
  }
  if (ty(c[at]) == Lnast_ntype::Lnast_ntype_stmts) {  // else arm
    exec_block(kids(c[at]), env);
    return;
  }
  if (at + 1 >= c.size()) {
    bail("if arm without a body");
  }
  V cond = operand(c[at], env);
  const size_t mark = log_.size();
  push_path(cond, false);
  exec_block(kids(c[at + 1]), env);
  pop_path();
  // final value of every name the then-arm wrote, then roll the env back to the state before the arm
  absl::flat_hash_map<std::string, V> then_vals;
  std::vector<std::string> order;
  for (size_t i = mark; i < log_.size(); ++i) {
    if (!env.contains(log_[i].name)) {
      continue;  // scoped away by a loop inside the arm (leave_body): nothing to merge
    }
    if (!then_vals.contains(log_[i].name)) {
      order.push_back(log_[i].name);
    }
    then_vals[log_[i].name] = env.at(log_[i].name);
  }
  absl::flat_hash_map<std::string, std::optional<V>> before;
  for (size_t i = log_.size(); i-- > mark;) {  // oldest entry per name wins
    before[log_[i].name] = log_[i].old;
  }
  for (size_t i = log_.size(); i-- > mark;) {
    if (log_[i].old) {
      env[log_[i].name] = *log_[i].old;
    } else {
      env.erase(log_[i].name);
    }
  }
  log_.resize(mark);
  const size_t else_mark = log_.size();
  push_path(cond, true);
  exec_if(c, at + 2, env);
  pop_path();
  absl::flat_hash_map<std::string, V> else_vals;
  for (size_t i = else_mark; i < log_.size(); ++i) {
    if (!env.contains(log_[i].name)) {
      continue;  // scoped away by a loop inside the arm (leave_body): nothing to merge
    }
    if (!then_vals.contains(log_[i].name) && !else_vals.contains(log_[i].name)) {
      order.push_back(log_[i].name);
    }
    else_vals[log_[i].name] = env.at(log_[i].name);
    if (!before.contains(log_[i].name)) {
      before[log_[i].name] = log_[i].old;
    }
  }
  // restore pre-if values, then write the merged ones (logged for any enclosing arm)
  for (size_t i = log_.size(); i-- > else_mark;) {
    if (log_[i].old) {
      env[log_[i].name] = *log_[i].old;
    } else {
      env.erase(log_[i].name);
    }
  }
  log_.resize(else_mark);
  for (const auto& n : order) {
    std::optional<V> prior = before.at(n);
    if (!prior && !n.empty() && n.back() == next_tag) {
      prior = env.at(n.substr(0, n.size() - 1));  // not written yet: it holds Q
    }
    auto ti = then_vals.find(n);
    auto ei = else_vals.find(n);
    if (!prior && (ti == then_vals.end() || ei == else_vals.end())) {
      // Written in one arm only and undefined before: a compiler temp there is (nearly always) that
      // arm's own value -- lg2lnast nests a Mux arm's cells inside the arm. The merge is the arm's
      // value either way (both sides are it), but logging it made every enclosing if merge it again,
      // O(depth) per nested cell (xs_mini16: walk 0.8 -> 17.9 s). It is stored in this frame's env
      // without a log entry: a later read still finds it, and no enclosing arm carries it up.
      if (Lnast::is_tmp(n)) {
        env[n] = ti != then_vals.end() ? ti->second : ei->second;
        continue;
      }
      // Anything else: the other arm leaves it undefined.
    }
    V tv = ti != then_vals.end() ? ti->second : (prior ? *prior : ei->second);
    V ev = ei != else_vals.end() ? ei->second : (prior ? *prior : ti->second);
    if (prior && tv.id == prior->id && ev.id == prior->id && tv.width == ev.width) {
      continue;
    }
    put(env, n, combine(env, cond, tv, ev));
  }
}

// Names a statement list assigns (first child of every non-structural statement), nested blocks included.
void Gen::collect_assigned(const Lnast_nid& stmts, std::vector<std::string>& out, absl::flat_hash_set<std::string>& seen) const {
  using NT = Lnast_ntype;
  for (const auto& s : kids(stmts)) {
    const auto t = ty(s);
    if (t == NT::Lnast_ntype_stmts) {
      collect_assigned(s, out, seen);
    } else if (t == NT::Lnast_ntype_if || t == NT::Lnast_ntype_unique_if || t == NT::Lnast_ntype_for || t == NT::Lnast_ntype_while) {
      for (const auto& k : kids(s)) {
        if (ty(k) == NT::Lnast_ntype_stmts) {
          collect_assigned(k, out, seen);
        }
      }
    } else if (t == NT::Lnast_ntype_type_spec || t == NT::Lnast_ntype_attr_set || t == NT::Lnast_ntype_declare || t == NT::Lnast_ntype_range) {
      continue;
    } else {
      const auto k = kids(s);
      if (!k.empty() && ty(k[0]) == NT::Lnast_ntype_ref) {
        const auto name = nm(k[0]);
        if (fr_->reg_idx.contains(name) && regs_[fr_->reg_idx.at(name)].mem_size != 0) {
          continue;  // a memory write is a store in place
        }
        if (seen.insert(name).second) {
          out.push_back(name);
        }
      }
    }
  }
}

// `for i in lo..hi { body }`: one native loop, the body lowered once. Variables the body assigns that
// exist before it are the carries (header phis); memories are read and written in place. The index is
// an unsigned value of just the bits the range needs.
void Gen::exec_for(const std::vector<Lnast_nid>& c, Env& env) {
  if (c.size() < 3 || ty(c[2]) != Lnast_ntype::Lnast_ntype_stmts) {
    bail("for shape");
  }
  const auto ivar = nm(c[0]);
  const auto rit = ranges_.find(nm(c[1]));
  if (rit == ranges_.end()) {
    bail("for over a range that is not a pair of literals");
  }
  const auto [lo, hi] = rit->second;
  if (hi < lo) {
    return;  // empty
  }
  if (!in_checked_loop_) {
    // A rolled loop has no effects, so a check that fails the test is one more carry of the outermost
    // loop, named as its marker: "some trip so far failed".
    std::vector<std::string> checks;
    if (warn_undefined_) {
      collect_checks(c[2], checks);
    }
    if (!checks.empty()) {
      for (const auto& marker : checks) {
        env[marker] = k_->constant(1, 0, true);
      }
      in_checked_loop_ = true;
      exec_for(c, env);
      in_checked_loop_ = false;
      for (const auto& marker : checks) {
        const V failed = env.at(marker);
        env.erase(marker);
        check(marker, failed, env, {});
      }
      return;
    }
  }
  if (lo < 0) {
    bail("for with a negative index");
  }
  std::vector<std::string> assigned;
  absl::flat_hash_set<std::string> seen;
  collect_assigned(c[2], assigned, seen);
  std::vector<std::string> carried, body_locals;
  std::vector<V> init;
  for (const auto& n : assigned) {
    if (n == ivar) {
      continue;
    }
    if (is_scalar_reg(n)) {
      bail("register written inside a for body");
    }
    if (auto it = env.find(n); it != env.end()) {
      carried.push_back(n);
      init.push_back(it->second);
    } else {
      body_locals.push_back(n);
    }
  }
  // A value defined only in the body cannot seed a phi on the next visit.
  // This also scopes an inner rolled loop inside a statically expanded loop.
  const auto leave_body = [&] {
    for (const auto& name : body_locals) {
      env.erase(name);
    }
  };
  // Loops stay loops: unrolled code is that many times the footprint. Only an INNERMOST loop of
  // fewer than five trips is unrolled, in the native code only (the LNAST and the graph keep it
  // rolled). LHD_SIM_LNAST_UNROLL=N (debug, to see what unrolling would buy): unroll any loop of up
  // to N trips and 16,384 body statements in all; 0 never.
  const Loop_site site{ln_, c[2].get_class_index()};
  const uint64_t trips = static_cast<uint64_t>(hi - lo + 1);
  const bool expandable = trips <= 16384 && count_statements(c[2]) <= 16384 / trips;
  {
    const auto forced = unroll_limit();
    const bool unroll = (expanded_.contains(site) && expandable) || (forced ? trips <= *forced && expandable : trips < 5 && !has_loop(c[2]));
    if (unroll) {
      uint32_t width = 1;
      while (width < 63 && (uint64_t{1} << width) <= static_cast<uint64_t>(hi)) {
        ++width;
      }
      for (int64_t trip = lo; trip <= hi; ++trip) {
        put(env, ivar, k_->constant(width, static_cast<uint64_t>(trip), true));
        exec_block(kids(c[2]), env);
        leave_body();
      }
      return;
    }
  }
  uint32_t iw = 1;
  while (iw < 63 && (uint64_t{1} << iw) <= static_cast<uint64_t>(hi)) {
    ++iw;
  }
  V index;
  std::vector<V> phis;
  if (!k_->loop_begin(static_cast<uint64_t>(hi - lo + 1), lo, iw, init, index, phis)) {
    bail("native loop");
  }
  if (expandable && !expanded_.contains(site)) {
    k_->expandable_loops.emplace(k_->ops.at(index.id).a.id, site);
  }
  for (size_t i = 0; i < carried.size(); ++i) {
    put(env, carried[i], phis[i]);
  }
  put(env, ivar, index);
  exec_block(kids(c[2]), env);
  std::vector<V> next;
  for (const auto& n : carried) {
    next.push_back(env.at(n));
  }
  std::vector<V> fin;
  if (!k_->loop_end(next, fin)) {
    bail("native loop end");
  }
  for (size_t i = 0; i < carried.size(); ++i) {
    put(env, carried[i], fin[i]);
  }
  leave_body();
}

// Registers a marker (see the fcall it comes from in exec_stmt: `args` are its operands) as a site that
// `hit` flags.
// The Verilog reader samples an assertion of a clocked process into a register of the clock of that
// process, and asserts that the register is zero. Reporting what the register is about to take gives the
// cycle of the edge itself, and the reset, the clock gate and the edge polarity of that cycle.
size_t Gen::sampler_of(V hit) const {
  auto id = static_cast<uint32_t>(hit.id);
  bool zero = false;  // the assertion is false while the value is zero
  while (true) {
    const auto& o = k_->ops[id];
    const auto literal
        = [&](const Tape::Ref& ref, uint64_t n) { return ref.id != Tape::none && k_->ops[ref.id].kind == Tape::K::constant && k_->ops[ref.id].imm == n; };
    if (o.kind == Tape::K::input) {
      break;
    } else if (o.kind == Tape::K::resize || o.kind == Tape::K::reduce_or) {
    } else if (o.kind == Tape::K::unary_not && o.width == 1 && o.a.width == 1) {
      zero = !zero;
    } else if (o.kind == Tape::K::binary && literal(o.b, 0) && (static_cast<Op>(o.bop) == Op::eq || static_cast<Op>(o.bop) == Op::ne)) {
      zero ^= static_cast<Op>(o.bop) == Op::eq;
    } else if (o.kind == Tape::K::mux && ((literal(o.b, 0) && literal(o.c, 1)) || (literal(o.b, 1) && literal(o.c, 0)))) {
      zero ^= literal(o.b, 1);
    } else {
      return Tape::none;
    }
    id = o.a.id;
    if (id == Tape::none) {
      return Tape::none;
    }
  }
  for (const auto idx : fr_->owned) {
    const auto& r = regs_[idx];
    if (!zero && cur_[idx].id == id && r.mem_size == 0 && !r.latch && !r.reset_pin && r.local.contains(livehd::graph_util::assert_sample_stem)) {
      return idx;
    }
  }
  return Tape::none;
}

void Gen::check(const std::string& marker, V hit, const Env& env, const std::vector<Lnast_nid>& args) {
  constexpr std::string_view prefix = livehd::graph_util::lgundef_name_prefix;
  std::string text = marker;
  if (text.starts_with(prefix)) {
    text.erase(0, prefix.size());
  }
  const auto sep = text.find('\x1f');
  std::string what = sep == std::string::npos ? std::string{"undefined value"} : text.substr(0, sep);
  std::string where = sep == std::string::npos ? text : text.substr(sep + 1);
  if (what.starts_with(livehd::graph_util::lgundef_top_only)) {
    // An output commit point checks only at the top; inside an
    // instance the consumer checks the valid that crossed the port. The
    // marker names its module ("@top <module> invalid read (…)"): an
    // instance body spliced into its parent keeps its own name (a
    // specialization of the top is `<top>__…`).
    what.erase(0, livehd::graph_util::lgundef_top_only.size());
    const auto sp = what.find(' ');
    const auto module = what.substr(0, sp);
    const auto top = top_ln_->get_top_module_name();
    if (ln_ != top_ln_ || sp == std::string::npos
        || !(top == module || (top.size() > module.size() + 2 && top.starts_with(module) && top.substr(module.size(), 2) == "__"))) {
      return;
    }
    what.erase(0, sp + 1);
  }
  const bool collision = args.size() >= 4;
  if (!collision && (!livehd::graph_util::is_lgundef_assert(what) || what.starts_with("assert_always"))) {
    undefined_at(hit, what, std::move(where), true);
    return;
  }
  if (!warn_undefined_) {
    return;
  }
  if (!collision) {
    if (const auto sample = under_condition() ? Tape::none : sampler_of(hit); sample != Tape::none) {
      samples_.try_emplace(sample);
      gated_sites_.push_back({std::move(what), std::move(where), hit, Tape::none, sample});
      return;
    }
    if (under_condition()) {
      hit = k_->binary(Op::bit_and, hit, path_enable(), 1, true);
    }
    gated_sites_.push_back({std::move(what), std::move(where), hit});
    return;
  }
  const auto name = nm(kids(args[3])[1]);
  const size_t memory = mem_array(name, env);
  if (args.size() == 5) {
    if (const V gate = all_of(clock_enables(operand(kids(args[4])[1], env), "a read of memory '" + name + "'")); gate.width != 0) {
      hit = k_->binary(Op::bit_and, hit, gate, 1, true);
    }
  }
  gated_sites_.push_back({std::move(what), std::move(where), k_->binary(Op::bit_and, hit, write_enable(regs_[memory], env), 1, true), memory});
}

// The markers of a loop body, inner loops included, that fail the test.
void Gen::collect_checks(const Lnast_nid& stmts, std::vector<std::string>& out) const {
  constexpr std::string_view prefix = livehd::graph_util::lgundef_name_prefix;
  for (const auto& s : kids(stmts)) {
    const auto c = kids(s);
    if (ty(s) != Lnast_ntype::Lnast_ntype_func_call) {
      if (ty(s) == Lnast_ntype::Lnast_ntype_stmts) {
        collect_checks(s, out);
      }
      for (const auto& k : c) {
        if (ty(k) == Lnast_ntype::Lnast_ntype_stmts) {
          collect_checks(k, out);
        }
      }
      continue;
    }
    if (c.size() < 2 || nm(c[1]) != livehd::graph_util::lgundef_module_name) {
      continue;
    }
    const auto marker = nm(c[0]);
    const auto what = std::string_view{marker}.substr(marker.starts_with(prefix) ? prefix.size() : 0);
    if ((what.starts_with(livehd::graph_util::lgundef_top_only) || livehd::graph_util::is_lgundef_error(what)) && std::ranges::find(out, marker) == out.end()) {
      out.push_back(marker);
    }
  }
}

void Gen::exec_block(const std::vector<Lnast_nid>& stmts, Env& env) {
  for (size_t i = 0; i < stmts.size();) {
    exec_stmt(stmts, i, env);
  }
}

void Gen::exec_stmt(const std::vector<Lnast_nid>& stmts, size_t& i, Env& env) {
  const auto s = stmts[i];
  const auto t = ty(s);
  const auto c = kids(s);
  using NT = Lnast_ntype;
  size_t consumed = 1;

  auto dst_name = [&]() -> std::string {
    if (c.empty() || ty(c[0]) != NT::Lnast_ntype_ref) {
      bail("statement without a destination");
    }
    return nm(c[0]);
  };
  // result type: the type_spec that follows, else the natural one computed by `natural`
  auto finish = [&](const std::string& dst, V v) {
    if (auto tn = typed_next(stmts, i, dst)) {
      v = fit(v, *tn);
      consumed = 2;
    }
    put(env, dst, v);
  };
  auto result_type = [&](const std::string& dst) { return typed_next(stmts, i, dst); };
  auto sw = [](const V& v) { return v.unsign ? v.width + 1 : v.width; };  // signed-equivalent width

  switch (t) {
    case NT::Lnast_ntype_declare : break;
    case NT::Lnast_ntype_attr_set: {
      if (c.size() == 3 && nm(c[1]) == "__store_clock_pin") {
        if (auto it = fr_->reg_idx.find(nm(c[0])); it != fr_->reg_idx.end() && regs_[it->second].mem_size != 0) {
          regs_[it->second].store_clock = nm(c[2]);
        }
      }
      break;
    }
    case NT::Lnast_ntype_delay_assign: {
      // The settled value of a net assigned further down (an instance on a ring of instances).
      if (c.size() != 3 || ty(c[1]) != NT::Lnast_ntype_ref || nm(c[2]) != "1") {
        bail("delay_assign shape (only a settled read, offset 1)");
      }
      const auto net = fr_->wires.find(nm(c[1]));
      if (net == fr_->wires.end()) {
        bail("settled read of '" + nm(c[1]) + "', which is not a declared net");
      }
      if (under_condition() || k_->in_loop()) {
        bail("settled read under a condition or in a loop");
      }
      auto [op, created] = fr_->wire_ops.try_emplace(net->first);
      if (created) {
        op->second = k_->wire(net->second.bits, !net->second.sign);
      }
      finish(dst_name(), op->second);
      break;
    }
    case NT::Lnast_ntype_range: {
      if (c.size() != 3 || ty(c[0]) != NT::Lnast_ntype_ref) {
        bail("range shape");
      }
      auto as_int = [&](const Lnast_nid& n) {
        const auto l = parse_literal(nm(n));
        if (!l || l->mag.size() > 1 || l->mag.empty() || (l->mag[0] >> 62) != 0) {
          bail("range bound is not a small literal");
        }
        return l->negative ? -static_cast<int64_t>(l->mag[0]) : static_cast<int64_t>(l->mag[0]);
      };
      ranges_[nm(c[0])] = {as_int(c[1]), as_int(c[2])};
      break;
    }
    case NT::Lnast_ntype_for  : exec_for(c, env); break;
    case NT::Lnast_ntype_store: {
      if (c.size() == 3 && ty(c[0]) == NT::Lnast_ntype_ref && fr_->reg_idx.contains(nm(c[0])) && regs_[fr_->reg_idx.at(nm(c[0]))].mem_size != 0) {
        auto& r = regs_[fr_->reg_idx.at(nm(c[0]))];
        if (!record_) {
          break;  // the settle walk reads the post-edge memory; the writes were applied in walk A
        }
        V address = operand(c[1], env);
        V data = k_->resize(operand(c[2], env), r.field.bits, !r.field.sign);
        const V enable = write_enable(r, env);
        if (const V out = warn_undefined_ ? outside(address, r.mem_size) : V{}; out.width != 0) {
          undefined_if(k_->binary(Op::bit_and, enable, out, 1, true), "memory write outside the array", s, false);
        }
        if (!k_->array_write(mem_array(nm(c[0]), env), enable, address, data)) {
          bail("memory write");
        }
        if (warn_undefined_ && !k_->in_loop() && is_constant(data.id)) {
          cleared_.push_back(enable);
        }
        break;
      }
      if (c.size() != 2) {
        bail("store with a path");
      }
      const auto dst = nm(c[0]);
      if (ty(c[0]) != NT::Lnast_ntype_ref) {
        bail("store destination");
      }
      V v = operand(c[1], env);
      put(env, dst, v);
      break;
    }
    case NT::Lnast_ntype_func_call: {
      if (c.size() < 2 || ty(c[0]) != NT::Lnast_ntype_ref || ty(c[1]) != NT::Lnast_ntype_ref) {
        bail("fcall shape");
      }
      if (nm(c[1]) == livehd::graph_util::lgundef_module_name && !lib_.contains(livehd::graph_util::lgundef_module_name)) {
        // A sim.warn_undefined marker (pass.lg2lnast, `lhd sim` only): `cond` is true while the access it
        // guards stays defined, the path condition already folded in; the name is "<prefix><what>\x1f<loc>".
        // A memory-collision marker names its memory in a second argument, and in a third one the clock of
        // the read when it is not the clock of the write.
        if (c.size() < 3 || c.size() > 5
            || !std::all_of(c.begin() + 2, c.end(), [&](const Lnast_nid& a) { return ty(a) == NT::Lnast_ntype_store && kids(a).size() == 2; })) {
          bail("lgundef marker shape");
        }
        const V cond = operand(kids(c[2])[1], env);
        const V hit = k_->binary(Op::eq, cond, k_->constant(cond.width, 0, true), 1, true);
        if (const auto carried = in_checked_loop_ ? env.find(nm(c[0])) : env.end(); carried != env.end()) {
          put(env, nm(c[0]), k_->binary(Op::bit_or, carried->second, hit, 1, true));
          break;
        }
        check(nm(c[0]), hit, env, c);
        break;
      }
      if (under_condition()) {
        bail("module instance under a condition");
      }
      if (nm(c[1]) == "Clock" && !lib_.contains("Clock")) {
        exec_clock_gate(c, env);
        break;
      }
      auto fit_frame = frames_.find(fr_->prefix + nm(c[0]) + ".");
      if (fit_frame == frames_.end()) {
        bail("call to unknown module '" + nm(c[1]) + "'");
      }
      Frame& cf = *fit_frame->second;
      auto [binding, first] = call_bindings_[ln_].try_emplace(s.get_class_index());
      if (first) {
        absl::flat_hash_map<std::string, Lnast_nid> args;
        for (size_t j = 2; j < c.size(); ++j) {
          const auto sc = kids(c[j]);
          if (ty(c[j]) == NT::Lnast_ntype_store && sc.size() == 2) {
            args.try_emplace(nm(sc[0]), sc[1]);
          }
        }
        for (const auto& port : cf.in) {
          const auto it = args.find(port.name);
          binding->second.push_back(it == args.end() ? Lnast_nid{} : it->second);
        }
      }
      Env cenv;
      for (size_t j = 0; j < cf.in.size(); ++j) {
        const auto& port = cf.in[j];
        const auto& node = binding->second[j];
        if (node.is_valid()) {
          cenv[port.name] = fit_to(operand(node, env), port.bits, port.sign);
        } else if (cf.clocks.contains(port.name)) {
          cenv[port.name] = k_->clock();
        } else {
          bail("instance '" + nm(c[0]) + "' leaves input '" + port.name + "' unconnected");
        }
      }
      for (size_t idx : cf.owned) {
        if (regs_[idx].mem_size == 0) {
          cenv[regs_[idx].local] = cur_[idx];
        }
      }
      Env pre = cenv;
      run_frame(cf, cenv);
      if (record_) {
        finish_frame(cf, pre, cenv);
      }
      inst_env_[cf.prefix] = std::move(cenv);
      break;
    }
    case NT::Lnast_ntype_tuple_get: {
      const auto dst = dst_name();
      if (c.size() == 3 && ty(c[1]) == NT::Lnast_ntype_ref && frames_.contains(fr_->prefix + nm(c[1]) + ".")) {
        Frame& cf = *frames_.at(fr_->prefix + nm(c[1]) + ".");
        const auto port = nm(c[2]);
        auto ie = inst_env_.find(cf.prefix);
        auto oi = std::find_if(cf.out.begin(), cf.out.end(), [&](const Field& f) { return f.name == port; });
        if (ie == inst_env_.end() || oi == cf.out.end() || !ie->second.contains(port)) {
          bail("instance output '" + port + "' is not driven");
        }
        finish(dst, fit_to(ie->second.at(port), oi->bits, oi->sign));
        break;
      }
      if (c.size() != 3 || ty(c[1]) != NT::Lnast_ntype_ref) {
        bail("tuple_get shape");
      }
      const auto& r = regs_[fr_->reg_idx.count(nm(c[1])) ? fr_->reg_idx.at(nm(c[1])) : bail_idx("tuple_get of a non-memory '" + nm(c[1]) + "'")];
      if (r.mem_size == 0) {
        bail("tuple_get of a register");
      }
      V address = operand(c[2], env);
      if (const V out = warn_undefined_ ? outside(address, r.mem_size) : V{}; out.width != 0) {
        undefined_if(out, "memory read outside the array", s);
      }
      V v = k_->array_read(mem_array(nm(c[1]), env), address, r.field.bits, !r.field.sign);
      if (v.width == 0) {
        bail("memory read");
      }
      finish(dst, v);
      break;
    }
    case NT::Lnast_ntype_type_spec: {
      // a standalone type_spec (not folded into its producer): re-type the value
      if (c.size() != 2) {
        bail("type_spec arity");
      }
      const auto name = nm(c[0]);
      auto it = env.find(name);
      if (it == env.end()) {
        bail("type_spec of undefined '" + name + "'");
      }
      put(env, name, fit(it->second, type_node(c[1])));
      break;
    }
    case NT::Lnast_ntype_if       :
    case NT::Lnast_ntype_unique_if: exec_if(c, 0, env); break;
    case NT::Lnast_ntype_stmts    : exec_block(c, env); break;
    case NT::Lnast_ntype_plus     :
    case NT::Lnast_ntype_minus    : {
      const auto dst = dst_name();
      if (c.size() < 3) {
        bail("arithmetic arity");
      }
      const bool add = t == NT::Lnast_ntype_plus;
      V acc = operand(c[1], env);
      auto tn = result_type(dst);
      for (size_t j = 2; j < c.size(); ++j) {
        V rhs = operand(c[j], env);
        uint32_t w;
        bool sign;
        if (tn && j + 1 == c.size()) {
          w = tn->bits;
          sign = tn->sign;
        } else {
          w = std::max(sw(acc), sw(rhs)) + 1;
          sign = !(add && acc.unsign && rhs.unsign);
          if (!sign) {
            w = std::max(acc.width, rhs.width) + 1;
          }
        }
        acc = k_->binary(add ? Op::add : Op::sub, acc, rhs, w, !sign);
      }
      finish(dst, acc);
      break;
    }
    case NT::Lnast_ntype_mult: {
      if (c.size() < 2) {
        bail("multiply needs at least one factor");
      }
      const auto dst = dst_name();
      const auto tn = result_type(dst);
      V product = operand(c[1], env);
      for (size_t factor = 2; factor < c.size(); ++factor) {
        V rhs = operand(c[factor], env);
        const bool unsign = product.unsign && rhs.unsign;
        const bool last_typed = tn && factor + 1 == c.size();
        const auto width = last_typed ? tn->bits : (unsign ? product.width + rhs.width : sw(product) + sw(rhs));
        product = k_->binary(Op::mul, product, rhs, width, last_typed ? !tn->sign : unsign);
      }
      finish(dst, product);
      break;
    }
    case NT::Lnast_ntype_div:
    case NT::Lnast_ntype_mod: {
      const auto dst = dst_name();
      if (c.size() != 3) {
        bail("div/mod arity");
      }
      V a = operand(c[1], env);
      V b = operand(c[2], env);
      auto tn = result_type(dst);
      uint32_t w;
      bool sign;
      if (tn) {
        w = tn->bits;
        sign = tn->sign;
      } else {
        sign = !(a.unsign && b.unsign);
        w = std::max(sw(a), sw(b));
      }
      const Op op = t == NT::Lnast_ntype_div ? Op::div : Op::rem;
      // A zero divisor is X (Pyrope leaves it to the Verilog meaning): the native divide would trap on it,
      // so divide by 1 instead and give 0, a value in range.
      const V zero_b = k_->binary(Op::eq, b, k_->constant(std::max<uint32_t>(b.width, 1), 0, b.unsign), 1, true);
      undefined_if(zero_b, op == Op::div ? "division by zero" : "remainder by zero", s);
      const V safe_b = k_->mux(zero_b, b, k_->constant(std::max<uint32_t>(b.width, 1), 1, b.unsign), std::max<uint32_t>(b.width, 1), b.unsign);
      const V quot = k_->binary(op, a, safe_b, w, !sign);
      finish(dst, k_->mux(zero_b, quot, k_->constant(std::max<uint32_t>(w, 1), 0, !sign), w, !sign));
      break;
    }
    case NT::Lnast_ntype_bit_and:
    case NT::Lnast_ntype_bit_or :
    case NT::Lnast_ntype_bit_xor: {
      const auto dst = dst_name();
      if (c.size() < 2) {
        bail("bitwise arity");
      }
      std::vector<V> ops;  // one operand: the value itself (a reduced n-ary cell)
      for (size_t j = 1; j < c.size(); ++j) {
        ops.push_back(operand(c[j], env));
      }
      auto tn = result_type(dst);
      uint32_t w = 0;
      bool sign = false;
      if (tn) {
        w = tn->bits;
        sign = tn->sign;
      } else {
        for (const auto& o : ops) {
          sign = sign || !o.unsign;
        }
        for (const auto& o : ops) {
          w = std::max(w, sign ? sw(o) : o.width);
        }
      }
      const Op op = t == NT::Lnast_ntype_bit_and ? Op::bit_and : (t == NT::Lnast_ntype_bit_or ? Op::bit_or : Op::bit_xor);
      const std::vector<V> pair_ops = ops;  // an ICG is `latch & clock`: recognized below once both are known
      // Balanced reduction tree: a linear fold makes an N-deep dependence chain that LLVM's
      // optimizer handles badly on long OR/AND/XOR lists.
      while (ops.size() > 1) {
        std::vector<V> next;
        for (size_t j = 0; j + 1 < ops.size(); j += 2) {
          next.push_back(k_->binary(op, ops[j], ops[j + 1], w, !sign));
        }
        if (ops.size() & 1) {
          next.push_back(ops.back());
        }
        ops.swap(next);
      }
      if (op == Op::bit_and && pair_ops.size() == 2) {
        // The standard integrated clock gate as hardware writes it: `gated = enable_latch & clk`, the latch
        // transparent while `clk` is low (always_latch if (!clk) en = ...). Its edges are the clock's, taken only
        // while the latch holds 1: the same gate `Clock(clock_pin=, enable=)` builds, so a register or memory on
        // `gated` is handled by clock_enables like any other gated clock.
        const auto base = [&](V v) {
          size_t id = v.id;
          while (k_->ops[id].kind == Tape::K::resize && k_->ops[id].a.id != Tape::none) {
            id = k_->ops[id].a.id;
          }
          return id;
        };
        for (int swap = 0; swap < 2; ++swap) {
          const size_t clk_id = base(pair_ops[swap]);
          const size_t lat_id = base(pair_ops[1 - swap]);
          if ((k_->ops[clk_id].kind == Tape::K::clock || gates_.contains(clk_id)) && k_->ops[lat_id].kind == Tape::K::latch) {
            size_t out_id = ops[0].id;
            while (k_->ops[out_id].kind == Tape::K::resize && k_->ops[out_id].a.id != Tape::none) {
              out_id = k_->ops[out_id].a.id;
            }
            gates_[out_id] = Gate{
                V{clk_id, 1, true},
                V{lat_id, 1, true},
                false, true
            };
            break;
          }
        }
        if (!gates_.contains(ops[0].id)) {
          size_t out_id = ops[0].id;
          while (k_->ops[out_id].kind == Tape::K::resize && k_->ops[out_id].a.id != Tape::none) {
            out_id = k_->ops[out_id].a.id;
          }
          if (!gates_.contains(out_id)) {
            for (int swap = 0; swap < 2; ++swap) {
              const size_t clk_id = base(pair_ops[swap]);
              const size_t en_id = base(pair_ops[1 - swap]);
              absl::flat_hash_map<size_t, bool> memo;
              if (k_->ops[clk_id].kind == Tape::K::clock && k_->ops[en_id].kind != Tape::K::latch && input_cone(en_id, memo)) {
                raw_and_gate(out_id, clk_id, en_id);
                break;
              }
            }
          }
        }
      }
      finish(dst, ops[0]);
      break;
    }
    case NT::Lnast_ntype_bit_not: {
      const auto dst = dst_name();
      if (c.size() == 3) {  // bit_not(dst, a, bits): unsigned complement over `bits`
        V a = operand(c[1], env);
        auto bits = parse_literal(nm(c[2]));
        if (!bits || bits->negative || bits->mag.size() != 1 || bits->mag[0] == 0) {
          bail("bit_not width");
        }
        finish(dst, k_->unary_not(a, static_cast<uint32_t>(bits->mag[0]), true));
      } else if (c.size() == 2) {
        V a = operand(c[1], env);
        auto tn = result_type(dst);
        const uint32_t w = tn ? tn->bits : sw(a);
        finish(dst, k_->unary_not(a, w, false));
      } else {
        bail("bit_not arity");
      }
      break;
    }
    case NT::Lnast_ntype_get_mask: {
      const auto dst = dst_name();
      if (c.size() != 4) {
        bail("get_mask arity");
      }
      V a = operand(c[1], env);
      const auto window = upass::selection_window(*ln_, c[2], c[3]);
      if (!window) {
        bail(window.error() == upass::Selection_error::symbolic ? "get_mask with a dynamic window" : "get_mask with an invalid constant window");
      }
      const auto [l, h] = *window;
      V w = k_->resize(a, std::max(a.width, h), a.unsign);
      if (l != 0) {
        w = k_->binary(Op::lshr, w, k_->constant(32, l, true), w.width, true);
      }
      finish(dst, k_->resize(V{w.id, w.width, true}, h - l, true));
      break;
    }
    case NT::Lnast_ntype_set_mask: {
      const auto dst = dst_name();
      if (c.size() != 5) {
        bail("set_mask arity");
      }
      const auto window = upass::selection_window(*ln_, c[3], c[4]);
      if (!window) {
        bail(window.error() == upass::Selection_error::symbolic ? "set_mask with a dynamic window" : "set_mask with an invalid constant window");
      }
      if (ty(c[1]) == NT::Lnast_ntype_ref && fr_->reg_idx.contains(nm(c[1])) && regs_[fr_->reg_idx.at(nm(c[1]))].mem_size != 0) {
        // whole-array update bus: entry i <- bus[i*bits +: bits], under the path enable
        auto& r = regs_[fr_->reg_idx.at(nm(c[1]))];
        const auto total = static_cast<uint32_t>(r.mem_size * r.field.bits);
        if (nm(c[0]) != nm(c[1]) || window->lo != 0 || window->hi != total) {
          bail("partial or renamed whole-array write");
        }
        if (!record_) {
          break;
        }
        V bus = k_->resize(operand(c[2], env), total, true);
        size_t arr = mem_array(nm(c[1]), env);
        const uint32_t abits = std::max<uint32_t>(1, 64 - static_cast<uint32_t>(__builtin_clzll(r.mem_size)));
        for (uint64_t e = 0; e < r.mem_size; ++e) {
          V piece = k_->resize(k_->binary(Op::lshr, bus, k_->constant(32, e * r.field.bits, true), total, true), r.field.bits, true);
          if (!k_->array_write(arr, write_enable(r, env), k_->constant(abits, e, true), V{piece.id, piece.width, !r.field.sign})) {
            bail("whole-array write");
          }
        }
        break;
      }
      V base = operand(c[1], env);
      V ins = operand(c[2], env);
      auto tn = result_type(dst);
      uint32_t w = tn ? tn->bits : std::max<uint32_t>(base.width, window->hi);
      bool sg = tn ? tn->sign : !base.unsign;
      finish(dst, k_->bitfield_insert(base, ins, window->lo, window->hi, w, !sg));
      break;
    }
    case NT::Lnast_ntype_sext: {
      const auto dst = dst_name();
      if (c.size() != 3) {
        bail("sext arity");
      }
      V a = operand(c[1], env);
      auto sb = parse_literal(nm(c[2]));
      auto tn = result_type(dst);
      if (!sb || sb->negative || sb->mag.size() != 1 || !tn) {
        bail("sext needs a constant sign bit and a typed result");
      }
      finish(dst, k_->sign_extend_from(a, static_cast<uint32_t>(sb->mag[0]), tn->bits, !tn->sign));
      break;
    }
    case NT::Lnast_ntype_concat: {
      const auto dst = dst_name();
      if (c.size() < 3 || (c.size() - 1) % 2 != 0) {
        bail("concat arity");
      }
      std::vector<V> lanes;
      for (size_t j = 1; j + 1 < c.size(); j += 2) {
        V v = operand(c[j], env);
        auto wl = parse_literal(nm(c[j + 1]));
        if (!wl || wl->negative || wl->mag.size() != 1 || wl->mag[0] == 0) {
          bail(std::format("invalid concat lane width '{}' for lane {} of '{}' in '{}'", nm(c[j + 1]), j / 2, dst, ln_->get_top_module_name()));
        }
        const auto w = static_cast<uint32_t>(wl->mag[0]);
        // the lane is the low `w` bits of the value, as an unsigned window
        V x = v.width == w ? v : k_->resize(v, w, v.unsign);
        lanes.push_back(V{x.id, w, true});
      }
      finish(dst, k_->concat(lanes));
      break;
    }
    case NT::Lnast_ntype_shl:
    case NT::Lnast_ntype_sra: {
      const auto dst = dst_name();
      if (c.size() != 3) {
        bail("shift arity");
      }
      V a = operand(c[1], env);
      V b = operand(c[2], env);
      auto tn = result_type(dst);
      if (!tn) {
        bail("shift needs a typed result");
      }
      // cgen_sim's rule: a right shift of an unsigned value is logical (its top carrier bit is data, not a sign)
      finish(dst, k_->binary(t == NT::Lnast_ntype_shl ? Op::shl : (a.unsign ? Op::lshr : Op::ashr), a, b, tn->bits, !tn->sign));
      break;
    }
    case NT::Lnast_ntype_eq:
    case NT::Lnast_ntype_ne:
    case NT::Lnast_ntype_lt:
    case NT::Lnast_ntype_le:
    case NT::Lnast_ntype_gt:
    case NT::Lnast_ntype_ge: {
      const auto dst = dst_name();
      if (c.size() != 3) {
        bail("compare arity");
      }
      V a = operand(c[1], env);
      V b = operand(c[2], env);
      Op op = t == NT::Lnast_ntype_eq   ? Op::eq
              : t == NT::Lnast_ntype_ne ? Op::ne
              : t == NT::Lnast_ntype_lt ? Op::lt
              : t == NT::Lnast_ntype_le ? Op::le
              : t == NT::Lnast_ntype_gt ? Op::gt
                                        : Op::ge;
      put(env, dst, k_->binary(op, a, b, 1, true));
      break;
    }
    case NT::Lnast_ntype_red_or  :
    case NT::Lnast_ntype_red_xor :
    case NT::Lnast_ntype_popcount: {
      const auto dst = dst_name();
      if (c.size() < 2) {
        bail("reduction arity");
      }
      if (t == NT::Lnast_ntype_red_or) {
        V acc = k_->reduce_or(operand(c[1], env), 1, true);
        for (size_t j = 2; j < c.size(); ++j) {
          acc = k_->binary(Op::bit_or, acc, k_->reduce_or(operand(c[j], env), 1, true), 1, true);
        }
        put(env, dst, acc);
      } else {
        if (c.size() != 2) {
          bail("reduction arity");
        }
        V a = operand(c[1], env);
        // the lowering masks to the live low bits first, so the operand is non-negative
        const uint32_t w = a.width;
        auto tn = result_type(dst);
        const uint32_t rw = tn ? tn->bits : 32;
        V r = k_->count_bits(a, w, rw, t == NT::Lnast_ntype_red_xor);
        if (tn) {
          consumed = 2;
        }
        put(env, dst, r);
      }
      break;
    }
    default: bail(std::format("unsupported statement '{}'", Lnast_ntype::debug_name(t)));
  }
  i += consumed;
}

Gen::Frame* Gen::build_frame(const Lnast* ln, const std::string& prefix) {
  auto fr = std::make_unique<Frame>();
  fr->ln = ln;
  fr->prefix = prefix;
  const Lnast* saved = ln_;
  ln_ = ln;
  Lnast_nid top = ln->get_root();
  if (ty(top) != Lnast_ntype::Lnast_ntype_top) {
    auto rc = kids(top);
    if (rc.empty() || ty(rc[0]) != Lnast_ntype::Lnast_ntype_top) {
      bail("no top node");
    }
    top = rc[0];
  }
  auto tc = kids(top);
  if (tc.size() != 2 || ty(tc[0]) != Lnast_ntype::Lnast_ntype_io || ty(tc[1]) != Lnast_ntype::Lnast_ntype_stmts) {
    bail("top is not {io, stmts}");
  }
  setup_io(tc[0], *fr);
  fr->stmts = kids(tc[1]);
  collect_attrs(*fr);
  Frame* raw = fr.get();
  frames_[prefix] = std::move(fr);
  scan_calls(raw->stmts, *raw);
  ln_ = saved;
  return raw;
}

void Gen::scan_calls(const std::vector<Lnast_nid>& stmts, Frame& f) {
  for (const auto& st : stmts) {
    const auto t = ty(st);
    if (t == Lnast_ntype::Lnast_ntype_func_call) {
      auto c = kids(st);
      if (c.size() < 2) {
        bail("fcall shape");
      }
      const auto argument = [&](std::string_view port) -> std::optional<std::string> {  // the ref bound to `port`
        for (size_t j = 2; j < c.size(); ++j) {
          auto sc = kids(c[j]);
          if (ty(c[j]) == Lnast_ntype::Lnast_ntype_store && sc.size() == 2 && nm(sc[0]) == port && ty(sc[1]) == Lnast_ntype::Lnast_ntype_ref) {
            return nm(sc[1]);
          }
        }
        return std::nullopt;
      };
      auto it = lib_.find(nm(c[1]));
      if (it == lib_.end()) {
        if (nm(c[1]) == "Clock") {  // a clock gate: its clock_pin is a clock of this module
          if (auto clk = argument("clock_pin")) {
            f.clocks.insert(*clk);
          }
          continue;
        }
        if (nm(c[1]) == "lgundef") {  // a sim.warn_undefined marker: no instance, nothing clocked
          continue;
        }
        bail("call to unknown module '" + nm(c[1]) + "'");
      }
      // What the instance uses as a clock is a clock here too (through as many levels as it takes).
      const Frame* child = build_frame(it->second, f.prefix + nm(c[0]) + ".");
      for (const auto& port : child->in) {
        if (child->clocks.contains(port.name)) {
          if (auto clk = argument(port.name)) {
            f.clocks.insert(*clk);
          }
        }
      }
    } else if (Lnast_ntype::is_if_like(t) || t == Lnast_ntype::Lnast_ntype_stmts) {
      for (const auto& ch : kids(st)) {
        if (ty(ch) == Lnast_ntype::Lnast_ntype_stmts) {
          scan_calls(kids(ch), f);
        }
      }
    }
  }
}

bool Gen::input_cone(size_t id, absl::flat_hash_map<size_t, bool>& memo) const {
  using K = Tape::K;
  if (const auto it = memo.find(id); it != memo.end()) {
    return it->second;
  }
  memo[id] = true;  // a ring through pure ops cannot reach state
  const auto& o = k_->ops[id];
  bool ok = true;
  switch (o.kind) {
    case K::input          : ok = top_in_locs_.contains(o.imm); break;
    case K::constant       :
    case K::constant_words : break;
    case K::resize         :
    case K::unary_not      :
    case K::reduce_or      :
    case K::count_bits     :
    case K::sign_extend    :
    case K::binary         :
    case K::mux            :
    case K::bitfield_insert:
    case K::concat         : k_->for_each_operand(o, [&](const Tape::Ref& r) { ok = ok && input_cone(r.id, memo); }); break;
    default                : ok = false; break;
  }
  memo[id] = ok;
  return ok;
}

void Gen::raw_and_gate(size_t out_id, size_t clk_id, size_t enable_id) {
  const V clk{clk_id, 1, true};
  const V en = k_->binary(Op::ne, V{enable_id, k_->ops[enable_id].width, k_->ops[enable_id].unsign}, k_->constant(1, 0, true), 1, true);
  Hidden_latch h;
  h.name = fr_->prefix + "rawgate" + std::to_string(raw_gates_++) + "__en";
  h.loc = k_->new_loc(1);
  const V held = k_->input(h.loc, 1, true);
  const V lat = k_->latch(held, Tape::none);
  h.op = lat.id;
  k_->names[static_cast<uint32_t>(lat.id)] = h.name;
  k_->set_latch(lat.id, k_->unary_not(clk, 1, true), en);
  gates_[out_id] = Gate{clk, lat, false, true};
  hidden_.push_back(h);
  latch_ops_.push_back(lat.id);
  latch_updates_.push_back({h.loc, k_->unary_not(clk, 1, true), en, 1, true});
}

void Gen::exec_clock_gate(const std::vector<Lnast_nid>& c, Env& env) {
  using NT = Lnast_ntype;
  if (ty(c[0]) != NT::Lnast_ntype_ref) {
    bail("clock gate shape");
  }
  V clk, en = k_->constant(1, 1, true);
  bool invert = false;
  for (size_t j = 2; j < c.size(); ++j) {
    auto sc = kids(c[j]);
    if (ty(c[j]) != NT::Lnast_ntype_store || sc.size() != 2) {
      bail("clock gate argument");
    }
    const auto key = nm(sc[0]);
    if (key == "clock_pin") {
      clk = k_->resize(operand(sc[1], env), 1, true);
    } else if (key == "enable") {
      en = k_->binary(Op::ne, operand(sc[1], env), k_->constant(1, 0, true), 1, true);
    } else if (key == "invert") {
      invert = nm(sc[1]) == "true";
    } else {
      bail("clock gate argument '" + key + "'");
    }
  }
  if (clk.width == 0) {
    bail("clock gate without a clock");
  }
  Hidden_latch h;
  h.name = fr_->prefix + nm(c[0]) + "__en";
  h.loc = k_->new_loc(1);
  const V held = k_->input(h.loc, 1, true);
  const V lat = k_->latch(held, Tape::none);
  h.op = lat.id;
  k_->names[static_cast<uint32_t>(lat.id)] = h.name;
  k_->set_latch(lat.id, invert ? clk : k_->unary_not(clk, 1, true), en);
  const V out = invert ? k_->binary(Op::bit_or, clk, k_->unary_not(lat, 1, true), 1, true) : k_->binary(Op::bit_and, clk, lat, 1, true);
  gates_[out.id] = Gate{clk, lat, invert};
  hidden_.push_back(h);
  latch_ops_.push_back(lat.id);
  latch_updates_.push_back({h.loc, invert ? clk : k_->unary_not(clk, 1, true), en, 1, true});
  put(env, nm(c[0]), out);
}

// The gate latches between `clock` and the root clock: a state element on it takes its edge only
// while all of them are set. Empty: every edge.
std::vector<V> Gen::clock_enables(V clock, const std::string& what, bool* inverted) {
  std::vector<V> enables;
  for (int hops = 0; hops < 64; ++hops) {
    size_t id = clock.id;
    while (k_->ops[id].kind == Tape::K::resize || (k_->ops[id].kind == Tape::K::wire && k_->ops[id].a.id != Tape::none)) {
      id = k_->ops[id].a.id;
    }
    if (k_->ops[id].kind == Tape::K::clock) {
      return enables;
    }
    if (k_->ops[id].kind == Tape::K::constant || k_->ops[id].kind == Tape::K::constant_words) {
      // A clock tied to a constant never takes an edge (user ruling 2026-12-04: a warning at compile, and the fold
      // normally removes the state before it gets here): one enable that is never set holds the element forever.
      enables.push_back(k_->constant(1, 0, true));
      return enables;
    }
    if (k_->ops[id].kind == Tape::K::wire) {
      // The clock arrives through a net that is assigned further down (the instance was called early,
      // on a ring of instances): what gates it is known once the walk is over. Until then one
      // enable stands for the gates still to be found (finish_late_gates).
      const V rest = k_->wire(1, true);
      late_gates_.push_back({
          static_cast<size_t>(rest.id), V{id, 1, true},
           what
      });
      enables.push_back(rest);
      return enables;
    }
    // The graph lowering spells a one-bit inversion as a NOT or as
    // (clock == 0) ? 1 : 0. Follow only unary boolean projections. Data
    // muxes and arbitrary clock-generation logic keep their diagnostic.
    using K = Tape::K;
    const auto& op = k_->ops[id];
    const auto literal = [&](Tape::Ref ref, uint64_t n) { return ref.id != Tape::none && k_->ops[ref.id].kind == K::constant && k_->ops[ref.id].imm == n; };
    bool flip = false;
    Tape::Ref next;
    if (op.kind == K::unary_not && op.width == 1 && op.a.width == 1) {
      flip = true;
      next = op.a;
    } else if (op.kind == K::mux && ((literal(op.b, 0) && literal(op.c, 1)) || (literal(op.b, 1) && literal(op.c, 0)))) {
      flip = literal(op.b, 1);
      next = op.a;
    } else if (op.kind == K::binary && (op.bop == static_cast<uint8_t>(Op::eq) || op.bop == static_cast<uint8_t>(Op::ne))
               && (literal(op.a, 0) || literal(op.b, 0))) {
      flip = op.bop == static_cast<uint8_t>(Op::eq);
      next = literal(op.a, 0) ? op.b : op.a;
    }
    if (next.id != Tape::none) {
      if (inverted && flip) {
        *inverted = !*inverted;
      }
      clock = V{next.id, next.width, next.unsign};
      continue;
    }
    // A clock used only through an inverter or latch gate arrived as a data
    // input. Promote that tape node in place so all uses see its clock level.
    const auto promote_clock_input = [&](size_t input) {
      auto& source = k_->ops[input];
      if (source.kind != K::input || source.width != 1 || !top_in_locs_.contains(source.imm)) {
        return false;
      }
      for (const auto& port : top_->in) {
        if (!top_->clocks.contains(port.name) && port.word == source.imm) {
          top_->clocks.insert(port.name);
          source.kind = K::clock;
          source.imm = 0;
          return true;
        }
      }
      return false;
    };
    if (promote_clock_input(id)) {
      return enables;
    }
    auto gate = gates_.find(id);
    if (gate == gates_.end()) {
      // A hand-built gate over a clock port nothing else names: `clk & enable_latch`, with `clk` a plain 1-bit top input
      // (no flop is clocked by it directly, so it was never declared a clock). A register clocked by this AND makes it the
      // root clock: promote the input in place -- every other reader of it (the latch's own `!clk` enable) then reads the
      // clock level too -- and register the AND as a gate (its latch phase is checked once the latches are complete).
      const auto& o = k_->ops[id];
      if (o.kind == Tape::K::binary && o.bop == static_cast<uint8_t>(Op::bit_and) && o.a.id != Tape::none && o.b.id != Tape::none) {
        for (int swap = 0; swap < 2; ++swap) {
          size_t lat_id = swap == 0 ? o.a.id : o.b.id;
          size_t in_id = swap == 0 ? o.b.id : o.a.id;
          while (k_->ops[lat_id].kind == Tape::K::resize && k_->ops[lat_id].a.id != Tape::none) {
            lat_id = k_->ops[lat_id].a.id;
          }
          while ((k_->ops[in_id].kind == K::resize || k_->ops[in_id].kind == K::wire) && k_->ops[in_id].a.id != Tape::none) {
            in_id = k_->ops[in_id].a.id;
          }
          // A child may forward the parent clock back to a sibling ICG. Its
          // input wire closes after this register is visited. Follow the wire
          // below so finish_late_gates validates its source once it is bound.
          const auto kind = k_->ops[in_id].kind;
          if (k_->ops[lat_id].kind != K::latch || (kind != K::clock && kind != K::wire && !gates_.contains(in_id) && !promote_clock_input(in_id))) {
            continue;
          }
          gates_[id] = Gate{
              V{ in_id, 1, true},
              V{lat_id, 1, true},
              false, true
          };
          gate = gates_.find(id);
          break;
        }
      }
    }
    if (gate == gates_.end()) {
      bail(what + " is clocked by a signal that is neither the clock nor a clock gate of it");
    }
    // An inverted (active-low) gate `clk | !latch` idles high and has an edge at a root edge exactly when its latch is
    // open there, like the AND flavour: only WHICH latch value the edge sees differs (transparent while its input
    // clock is high), and that is the latch op's own per-view fold.
    if (gate->second.from_and) {
      clocked_ands_.insert(id);
    }
    enables.push_back(gate->second.latch);
    clock = gate->second.clk;
  }
  bail(what + ": clock gates nest too deep");
}

// A latch: its readers see `enable ? data : held` (they got the latch op when the frame started), and
// `held` follows while the latch is open. A level reset forces it open onto the reset value.
void Gen::finish_latch(Frame& f, size_t idx, const Env& pre, const Env& end) {
  (void)f;
  const auto& r = regs_[idx];
  const V held = held_[idx];
  auto nx = end.find(r.local + next_tag);
  V enable, data;
  if (nx == end.end()) {  // never written: it holds
    enable = k_->constant(1, 0, true);
    data = held;
  } else {
    data = k_->resize(nx->second, r.field.bits, !r.field.sign);
    data = k_->rebind(data, static_cast<uint32_t>(cur_[idx].id), held);  // the hold branch reads the held word
    if (!r.has_enable || r.enable_name == "true") {
      enable = k_->constant(1, 1, true);
    } else if (r.enable_name == "false") {
      enable = k_->constant(1, 0, true);
    } else {
      const V* e = signal(r.enable_name, pre, end);
      if (e == nullptr) {
        bail("latch '" + r.field.name + "' is enabled by unknown signal '" + r.enable_name + "'");
      }
      enable = k_->binary(Op::ne, *e, k_->constant(1, 0, true), 1, true);
    }
    if (!r.enable_high) {
      enable = k_->unary_not(enable, 1, true);
    }
  }
  const size_t loc = static_cast<size_t>(k_->ops[held.id].imm);
  if (r.reset_pin) {
    // A level reset: `reset ? initial : (enable ? data : held)`. The latch itself stays a plain
    // latch under a mux, and the held value follows two exclusive conditions, so in the phase where
    // the latch is closed nothing reaches its data (a hi/lo latch pair is a ring otherwise).
    const V* rv = signal(*r.reset_pin, pre, end);
    if (rv == nullptr) {
      bail("reset signal '" + *r.reset_pin + "' is not a known signal");
    }
    const V active = r.negreset ? k_->binary(Op::eq, *rv, k_->constant(1, 0, true), 1, true) : k_->binary(Op::ne, *rv, k_->constant(1, 0, true), 1, true);
    reset_conditions_.push_back(active);
    const V init = k_->resize(literal(r.initial ? *r.initial : Literal{false, {0}}), r.field.bits, !r.field.sign);
    const V inner = k_->latch(held, idx);
    k_->set_latch(inner.id, enable, data);
    k_->names[static_cast<uint32_t>(inner.id)] = r.field.name;
    latch_ops_.push_back(inner.id);
    auto& shown = k_->ops[cur_[idx].id];  // what the readers hold: now the mux over the latch
    shown.kind = Tape::K::mux;
    shown.a = Tape::ref(active);
    shown.b = Tape::ref(inner);
    shown.c = Tape::ref(init);
    k_->names.erase(static_cast<uint32_t>(cur_[idx].id));
    latch_updates_.push_back({loc, k_->binary(Op::bit_and, enable, k_->unary_not(active, 1, true), 1, true), data, r.field.bits, !r.field.sign});
    latch_updates_.push_back({loc, active, init, r.field.bits, !r.field.sign});
  } else {
    k_->set_latch(cur_[idx].id, enable, data);
    latch_ops_.push_back(cur_[idx].id);
    latch_updates_.push_back({loc, enable, data, r.field.bits, !r.field.sign});
  }
  next_[idx] = V{};
}

// Two-phase latch logic on a GATED clock: `a` is open while `gclk` is high, `b` while it is low,
// and each feeds the other through logic. With the gate off `gclk` stays low through the clock's
// high phase, so in neither view is either enable a constant: structurally the two are a ring, and
// only their exclusiveness says they are never transparent at once.
//
// So a latch's data is evaluated with every latch that is provably closed WHILE THIS ONE IS OPEN read
// as its held value: while this latch is open that is what the other one shows, and while it is
// closed its data is not used. Only the ops between the two are cloned, once per excluding condition
// (every latch on one phase of a gated clock shares them); what nothing else reads of the originals
// is then dead.
//
// Exclusive is proven syntactically and conservatively: the two enables, as conjunctions, hold one
// condition with opposite polarities (`gclk` and `gclk == 0`).
void Gen::bypass_exclusive_latches() {
  auto& t = *k_;
  using K = Tape::K;
  const auto constant_is = [&](uint32_t id, uint64_t value) { return t.ops[id].kind == K::constant && t.ops[id].imm == value; };
  // `id` as (condition, polarity): through `!= 0`, `== 0`, `!`, and `if c {1} else {0}`
  std::function<std::pair<uint32_t, bool>(uint32_t, int)> literal = [&](uint32_t id, int depth) -> std::pair<uint32_t, bool> {
    const auto& o = t.ops[id];
    if (depth > 16 || o.width != 1) {
      return {id, true};
    }
    const auto flip = [](std::pair<uint32_t, bool> l) { return std::pair{l.first, !l.second}; };
    if ((o.kind == K::resize || o.kind == K::wire) && o.a.width == 1) {
      return literal(o.a.id, depth + 1);
    }
    if (o.kind == K::unary_not && o.a.width == 1) {
      return flip(literal(o.a.id, depth + 1));
    }
    if (o.kind == K::binary && o.a.width == 1 && constant_is(o.b.id, 0)) {
      if (static_cast<Op>(o.bop) == Op::ne) {
        return literal(o.a.id, depth + 1);
      }
      if (static_cast<Op>(o.bop) == Op::eq) {
        return flip(literal(o.a.id, depth + 1));
      }
    }
    if (o.kind == K::mux && o.a.width == 1) {
      if (constant_is(o.b.id, 0) && constant_is(o.c.id, 1)) {
        return literal(o.a.id, depth + 1);
      }
      if (constant_is(o.b.id, 1) && constant_is(o.c.id, 0)) {
        return flip(literal(o.a.id, depth + 1));
      }
    }
    return {id, true};
  };
  using Literal_set = std::vector<std::pair<uint32_t, bool>>;  // sorted, unique
  std::function<void(uint32_t, Literal_set&, int)> conjuncts = [&](uint32_t id, Literal_set& out, int depth) {
    const auto l = literal(id, 0);
    if (std::ranges::find(out, l) != out.end()) {
      return;
    }
    out.push_back(l);
    if (!l.second || depth > 32) {
      return;
    }
    const auto& o = t.ops[l.first];
    if (o.kind == K::binary && static_cast<Op>(o.bop) == Op::bit_and && o.width == 1 && o.a.width == 1 && o.b.width == 1) {
      conjuncts(o.a.id, out, depth + 1);
      conjuncts(o.b.id, out, depth + 1);
    }
  };
  // per latch: what its enable requires; per condition: which latches require it, by polarity
  const std::vector<size_t> latches = latch_ops_;  // the loop below records ops, never latches
  absl::flat_hash_map<size_t, Literal_set> requires_;
  absl::flat_hash_map<std::pair<uint32_t, bool>, size_t> required_by;  // literal -> how many latches
  for (const auto id : latches) {
    auto& set = requires_[id];
    conjuncts(static_cast<uint32_t>(t.ops[id].a.id), set, 0);
    std::ranges::sort(set);
    for (const auto& l : set) {
      ++required_by[l];
    }
  }
  // A latch op, or the latch under a reset mux (what a reader of a latch with a level reset holds).
  const auto latch_under = [&](uint32_t id) -> size_t {
    const auto& o = t.ops[id];
    if (o.kind == K::latch) {
      return id;
    }
    if (o.kind == K::mux && o.b.id != Tape::none && t.ops[o.b.id].kind == K::latch && requires_.contains(o.b.id)) {
      return o.b.id;
    }
    return Tape::none;
  };
  // clones, per excluding set of literals (the literals of the latch being fed that some other latch
  // requires the opposite of)
  std::map<Literal_set, absl::flat_hash_map<uint32_t, uint32_t>> clones;
  size_t cloned = 0, bypassed = 0;
  for (const auto id : latches) {
    const Tape::Ref data = t.ops[id].b;
    if (data.id == Tape::none) {
      continue;
    }
    Literal_set excluding;
    for (const auto& l : requires_[id]) {
      if (required_by.contains({l.first, !l.second})) {
        excluding.push_back(l);
      }
    }
    if (excluding.empty()) {
      continue;
    }
    auto& memo = clones[excluding];
    const auto closed = [&](size_t latch) {  // provably closed while `id` is open
      return latch != id
             && std::ranges::any_of(excluding, [&](const auto& l) { return std::ranges::binary_search(requires_[latch], std::pair{l.first, !l.second}); });
    };
    // post-order over the data cone; `memo[x] == x`: nothing under x changes
    bool ok = true;
    std::vector<std::pair<uint32_t, bool>> stack{
        {data.id, false}
    };
    while (!stack.empty() && ok) {
      const auto [x, expanded] = stack.back();
      if (memo.contains(x)) {
        stack.pop_back();
        continue;
      }
      const Tape::Op o = t.ops[x];  // by value: cloning grows the tape
      if (const auto latch = latch_under(x); latch != Tape::none) {
        if (closed(latch)) {
          const Tape::Ref held = t.ops[latch].c;
          if (o.kind == K::latch) {
            memo[x] = held.id;
          } else {  // the reset mux, over the held value
            memo[x] = static_cast<uint32_t>(
                t.mux(V{o.a.id, o.a.width, o.a.unsign}, V{held.id, o.b.width, o.b.unsign}, V{o.c.id, o.c.width, o.c.unsign}, o.width, o.unsign).id);
            ++cloned;
          }
          ++bypassed;
        } else {
          memo[x] = x;  // another latch, open or not: as it is
        }
        stack.pop_back();
        continue;
      }
      if (Tape::is_free(o.kind)) {
        memo[x] = x;
        stack.pop_back();
        continue;
      }
      const bool pure = o.kind == K::resize || o.kind == K::concat || o.kind == K::unary_not || o.kind == K::reduce_or || o.kind == K::count_bits
                        || o.kind == K::bitfield_insert || o.kind == K::sign_extend || o.kind == K::binary || o.kind == K::mux || o.kind == K::wire;
      if (!pure) {
        memo[x] = x;  // a memory read or a loop: not re-evaluated (if a closed latch is under it the ring stays, and is reported)
        stack.pop_back();
        continue;
      }
      if (!expanded) {
        stack.back().second = true;
        t.for_each_operand(o, [&](const Tape::Ref& r) {
          if (!memo.contains(r.id)) {
            stack.emplace_back(r.id, false);
          }
        });
        continue;
      }
      bool changed = false;
      t.for_each_operand(o, [&](const Tape::Ref& r) { changed = changed || memo.at(r.id) != r.id; });
      if (!changed) {
        memo[x] = x;
      } else {
        Tape::Op copy = o;
        for (Tape::Ref* r : {&copy.a, &copy.b, &copy.c}) {
          if (r->id != Tape::none) {
            r->id = memo.at(r->id);
          }
        }
        if (o.kind == K::concat) {
          copy.x = static_cast<uint32_t>(t.refs.size());
          for (uint32_t j = 0; j < o.n; ++j) {
            Tape::Ref lane = t.refs[o.x + j];
            lane.id = memo.at(lane.id);
            t.refs.push_back(lane);
          }
        }
        t.ops.push_back(copy);
        memo[x] = static_cast<uint32_t>(t.ops.size() - 1);
        ++cloned;
      }
      stack.pop_back();
    }
    const auto replaced = memo.at(data.id);
    if (replaced == data.id) {
      continue;
    }
    const V bypass{replaced, data.width, data.unsign};
    t.ops[id].b = Tape::ref(bypass);
    for (auto& u : latch_updates_) {
      if (u.data.id == data.id && u.loc == static_cast<size_t>(t.ops[t.ops[id].c.id].imm)) {
        u.data = bypass;
      }
    }
  }
  if (livehd::debug::env<"LHD_SIM_LNAST_TIME">() != nullptr && bypassed != 0) {
    std::fprintf(stderr, "lnast_llvm: %zu latch reads taken as held under an exclusive enable (%zu ops cloned)\n", bypassed, cloned);
  }
}

void Gen::run_frame(Frame& f, Env& env) {
  Frame* saved_fr = fr_;
  const Lnast* saved_ln = ln_;
  fr_ = &f;
  ln_ = f.ln;
  exec_block(f.stmts, env);
  fr_ = saved_fr;
  ln_ = saved_ln;
}

// Next-state of every register this occurrence owns, from its final `end` values (`pre`: ports at entry).
void Gen::finish_frame(Frame& f, const Env& pre, const Env& end) {
  for (const auto& [name, op] : f.wire_ops) {
    const auto value = end.find(name);
    if (value == end.end()) {
      bail("net '" + f.prefix + name + "' is read at its settled value and never assigned");
    }
    k_->set_wire(op.id, k_->resize(value->second, op.width, op.unsign));
  }
  f.wire_ops.clear();
  for (size_t idx : f.owned) {
    auto& r = regs_[idx];
    if (!r.latch && !r.clock_name.empty()) {
      if (const V* clk = signal(r.clock_name, pre, end)) {
        r.clock_signal = *clk;
      }
    }
    if (r.mem_size != 0) {
      if (r.reset_pin) {        // reset reloads the whole image (zero unless `image`) at the edge, over any write
        const V* rv = nullptr;  // an input or any signal settled this cycle
        if (auto e = end.find(*r.reset_pin); e != end.end()) {
          rv = &e->second;
        } else if (auto q = pre.find(*r.reset_pin); q != pre.end()) {
          rv = &q->second;
        } else {
          bail("memory reset signal '" + *r.reset_pin + "' is not a known signal");
        }
        V active = r.negreset ? k_->binary(Op::eq, *rv, k_->constant(1, 0, true), 1, true) : k_->binary(Op::ne, *rv, k_->constant(1, 0, true), 1, true);
        reset_conditions_.push_back(active);
        // A SYNC reset behind a closed clock gate waits for an edge the gate lets through, exactly as a
        // register's (and as the memory's writes, see write_enable). An async reset lands regardless.
        if (r.sync && !r.clock_name.empty()) {
          const V* clock = signal(r.clock_name, pre, end);
          if (clock == nullptr) {
            bail("memory '" + r.field.name + "' is clocked by unknown signal '" + r.clock_name + "'");
          }
          if (const V gate = all_of(clock_enables(*clock, "memory '" + r.field.name + "'")); gate.width != 0) {
            active = k_->binary(Op::bit_and, active, k_->resize(gate, 1, true), 1, true);
          }
        }
        V image{};
        if (r.image) {
          const uint32_t whole = static_cast<uint32_t>(r.mem_size * r.field.bits);
          image = k_->constant_words(whole, twos_words(*r.image, whole), true);
        }
        if (!k_->array_clear_if(ensure_array(idx, pre), active, image)) {
          bail("memory reset");
        }
      }
      next_[idx] = V{};  // the memory is updated in place: nothing to publish
      continue;
    }
    if (r.latch) {
      finish_latch(f, idx, pre, end);
      continue;
    }
    auto nx = end.find(r.local + next_tag);
    V n = nx != end.end() ? nx->second : end.at(r.local);
    // A gated clock: the register takes the edge only while every gate on the way to the root clock
    // is on. Spelled as the hold mux, so it is published under that condition like any enable.
    const V loaded = n;
    if (warn_undefined_) {
      loaded_.push_back(loaded);
    }
    V gate_all{};  // the gates on this register's clock, all of them on (none: width 0)
    if (!r.clock_name.empty()) {
      const V* clock = signal(r.clock_name, pre, end);
      if (clock == nullptr) {
        bail("register '" + r.field.name + "' is clocked by unknown signal '" + r.clock_name + "'");
      }
      if (const V gate = all_of(clock_enables(*clock, "register '" + r.field.name + "'")); gate.width != 0) {
        n = k_->mux(gate, cur_[idx], k_->resize(n, r.field.bits, !r.field.sign), r.field.bits, !r.field.sign);
        gate_all = gate;
      }
    }
    if (const auto sample = samples_.find(idx); sample != samples_.end()) {
      const V failed = k_->binary(Op::ne, loaded, k_->constant(loaded.width, 0, true), 1, true);
      sample->second = gate_all.width == 0 ? failed : k_->binary(Op::bit_and, failed, k_->resize(gate_all, 1, true), 1, true);
    }
    if (r.reset_pin) {
      const V* rv = signal(*r.reset_pin, pre, end);  // an input or any signal settled this cycle
      if (rv == nullptr) {
        bail("reset signal '" + *r.reset_pin + "' is not a known signal");
      }
      const auto key = f.prefix + "/" + *r.reset_pin + (r.negreset ? "!" : "");
      auto ai = reset_active_.find(key);
      if (ai == reset_active_.end()) {
        ai = reset_active_
                 .emplace(key,
                          r.negreset ? k_->binary(Op::eq, *rv, k_->constant(1, 0, true), 1, true) : k_->binary(Op::ne, *rv, k_->constant(1, 0, true), 1, true))
                 .first;
      }
      // A SYNC reset is a clocked event: behind a closed clock gate it waits for an edge the gate lets
      // through. An async reset lands whatever the gate does.
      V act = ai->second;
      if (r.sync && gate_all.width != 0) {
        act = k_->binary(Op::bit_and, act, k_->resize(gate_all, 1, true), 1, true);
      }
      reset_items_.push_back({
          idx, act, r.initial ? *r.initial : Literal{false, {0}}
      });
      reset_conditions_.push_back(ai->second);
    }
    next_[idx] = k_->resize(n, r.field.bits, !r.field.sign);
  }
}

// ---- emission: the tape, pruned and cut, replayed into kernels ----

// What one kernel family computes: the ops it needs, in the order they are emitted, and where its
// results go.
// One published result: `value` stored at state location `loc`. A register that keeps its value
// while a condition holds (`r' = c ? x : r`) is `guarded`: when its next value lands in the register
// itself (`loc == home`) it is published as `if (guard) r = data`, so a disabled register is not
// rewritten and one branch serves every register sharing the enable; otherwise as the mux it is.
// A latch is always guarded and in place: `if (enable) held = data`.
struct Root {
  Tape::Ref value;
  size_t loc = 0;
  bool guarded = false;
  bool when_zero = false;       // update while the guard is zero
  Tape::Ref guard, data, hold;  // `hold`: the register's current value
  size_t home = Tape::none;
  size_t kernel = 0;        // the kernel that publishes it
  uint32_t q = Tape::none;  // a register's root: the op that reads the register (its current value)
};

// A token region of a view (see assign_regions): the ops only the guarded register roots
// of one predicate need, as one block of the order, and the kernels it was cut into.
struct Region_key {
  Tape::Ref pred;
  bool neg = false;  // the roots update while the predicate is zero
};
struct Region {
  Tape::Ref pred;
  bool neg = false;
  uint32_t begin = 0, end = 0;     // positions in View::order
  size_t k_first = 0, k_last = 0;  // its kernels (qualify_regions)
  bool ok = false;                 // its kernels run only while the predicate holds
  // Its predicate key (assign_regions), its words of code, the words it reads that other ops of the
  // view compute (each becomes a spill), and what the cost model (region_gain) expects it to save per cycle.
  uint32_t key = 0;
  uint64_t words = 0;
  uint64_t in_spill = 0;
  double gain = 0;
};

// What one kernel family computes: the ops it needs, in the order they are emitted, and where its
// results go. A view replays the tape at ONE level of the root clock, so whatever reads the clock is
// a constant in it: `fold_*` holds what that makes of each op (a clock gate is off, a latch on the
// other phase is closed and reads as its held value, ...).
struct View {
  std::string tag;       // file/symbol suffix: "e" rise, "f" fall, "s" settle
  int level = 0;         // the root clock while this view runs
  bool effects = false;  // memory writes happen in this view
  bool neg_mem = false;  // ... of the negedge memories (the fall view), else of the posedge ones
  std::vector<Root> roots;
  std::vector<std::vector<const Root*>> published;  // final live results in publication order, by kernel
  // Emission starts from the results one at a time (order_view): `rank`, when set, is the order of
  // those starts (per op: lower first; default: recorded order), and `groups` what came out -- the
  // start op and the first position of each run of ops emitted for one start.
  std::vector<uint32_t> rank;
  std::vector<std::pair<uint32_t, uint32_t>> groups;
  bool deep = false;            // deepest operand cone first (order_view)
  uint32_t chunk_words = 0;     // kernel size chosen once from the original live operations of this phase
  std::vector<uint32_t> order;  // the live computed ops, in emission order
  std::vector<uint32_t> pos;    // per op: its index in `order` (none: not emitted)
  std::vector<uint32_t> cut;    // kernel k replays order[cut[k], cut[k + 1])
  std::vector<uint8_t> spill;   // per op: read by another kernel of this view
  // Per op: the state location a spilled value crosses kernels through. The view's own: the same op
  // is a different value in another clock phase, and two views taking turns on one word would never
  // let the kernels that read it rest (activity gating).
  std::vector<size_t> slot;
  uint32_t first_bit = 0;           // activity gating: kernel k of this view owns dirty bit first_bit + k
  uint64_t size = 0;                // words of code (cut_kernels)
  std::vector<uint8_t> fold_state;  // per op: 0 not evaluated, 1 not a constant, 2 the constant fold_value
  std::vector<uint64_t> fold_value;
  // The token regions (assign_regions), the kernel breaks at their bounds (cut_kernels) and
  // per kernel the region whose predicate alone decides whether it runs (qualify_regions; -1: none).
  std::vector<Region> regions;
  std::vector<uint32_t> region_breaks;
  std::vector<int32_t> kguard;
  // per op of the view: needed under exactly one guard, several guards only, always, other (region_tags,
  // counted by assign_regions for the LHD_SIM_LNAST_TIME statistics)
  std::array<size_t, 4> tag_counts{};
  // The kernel that computes (or, for an input or a constant, may as well publish) `id`.
  size_t kernel_of(uint32_t id) const {
    if (pos[id] == Tape::none || cut.size() < 2) {
      return 0;
    }
    return static_cast<size_t>(std::upper_bound(cut.begin(), cut.end(), pos[id]) - cut.begin()) - 1;
  }
  size_t count_live() const { return order.size(); }
  // The constant op `id` is in this view, if fold() found one (lookup only: safe from the workers).
  std::optional<uint64_t> folded(uint32_t id) const {
    return id < fold_state.size() && fold_state[id] == 2 ? std::optional<uint64_t>(fold_value[id]) : std::nullopt;
  }
};

// Evaluate op `id` at the view's clock level when that makes it a constant. Deliberately small: the
// values that matter are one-bit gate/enable cones (`clk & en`, `!clk`), and a wrong fold would be a
// wrong simulation, so anything not obviously exact is "not a constant".
std::optional<uint64_t> fold(const Tape& t, View& v, uint32_t id, int depth = 0) {
  using K = Tape::K;
  if (v.fold_state.size() != t.ops.size()) {
    v.fold_state.assign(t.ops.size(), 0);
    v.fold_value.assign(t.ops.size(), 0);
  }
  if (v.fold_state[id] != 0) {
    return v.folded(id);
  }
  const auto& o = t.ops[id];
  const auto mask = [](uint32_t w) { return w >= 64 ? ~uint64_t{0} : (uint64_t{1} << w) - 1; };
  std::optional<uint64_t> r;
  // A clock leaf has no operands and must fold in every view.
  // A deep fan-in can first encounter one at the recursion limit. Do not
  // cache that leaf as nonconstant: the scheduler never emits it as an op.
  if (o.width >= 1 && o.width <= 64 && (depth < 128 || Tape::is_free(o.kind))) {
    const auto get = [&](const Tape::Ref& x) -> std::optional<uint64_t> {
      // an operand is usable when its view is the op it names, unsigned, at that op's own width
      if (x.id == Tape::none || x.width != t.ops[x.id].width || x.width > 64) {
        return std::nullopt;
      }
      return fold(t, v, x.id, depth + 1);
    };
    switch (o.kind) {
      case K::clock   : r = static_cast<uint64_t>(v.level); break;
      case K::constant: r = o.imm & mask(o.width); break;
      case K::resize:
        if (auto a = get(o.a); a && (o.a.unsign || ((*a >> (o.a.width - 1)) & 1) == 0)) {
          r = *a & mask(o.width);
        }
        break;
      case K::unary_not:
        if (auto a = get(o.a); a && o.a.width == o.width) {
          r = ~*a & mask(o.width);
        }
        break;
      case K::reduce_or:
        if (auto a = get(o.a)) {
          r = *a != 0 ? 1 : 0;
        }
        break;
      case K::binary: {
        const auto op = static_cast<Op>(o.bop);
        const bool same = o.a.width == o.b.width && o.a.unsign && o.b.unsign;
        const auto a = get(o.a);
        const auto b = get(o.b);
        if (!same) {
          break;
        }
        if (op == Op::bit_and && o.a.width == o.width) {
          if ((a && *a == 0) || (b && *b == 0)) {
            r = 0;
          } else if (a && b) {
            r = *a & *b;
          }
        } else if (op == Op::bit_or && o.a.width == o.width) {
          if ((a && *a == mask(o.width)) || (b && *b == mask(o.width))) {
            r = mask(o.width);
          } else if (a && b) {
            r = *a | *b;
          }
        } else if (op == Op::bit_xor && o.a.width == o.width && a && b) {
          r = *a ^ *b;
        } else if ((op == Op::eq || op == Op::ne) && a && b) {
          r = ((*a == *b) == (op == Op::eq)) ? 1 : 0;
        }
        break;
      }
      case K::mux:
        if (auto sel = get(o.a)) {
          const auto& arm = *sel != 0 ? o.c : o.b;
          if (arm.width == o.width && arm.unsign == o.unsign) {
            r = get(arm);
          }
        }
        break;
      case K::latch:
        if (auto en = get(o.a); en && *en != 0 && o.b.width == o.width && o.b.unsign == o.unsign) {
          r = get(o.b);
        }
        break;
      case K::wire:
        if (o.a.id != Tape::none && o.a.width == o.width && o.a.unsign == o.unsign) {
          r = get(o.a);
        }
        break;
      default: break;
    }
  }
  v.fold_state[id] = r ? 2 : 1;
  v.fold_value[id] = r ? *r : 0;
  return r;
}

// The values op `id` reads IN THIS VIEW: none when it folded to a constant; a closed latch reads only
// its held value and an open one only its data; a mux with a constant select reads one arm.
template <class Fn>
void view_operands(const Tape& t, const View& v, uint32_t id, Fn&& fn) {
  using K = Tape::K;
  const auto& o = t.ops[id];
  if (o.kind != K::array_write && o.kind != K::array_clear && v.folded(id)) {
    return;
  }
  if (o.kind == K::latch) {
    if (auto en = v.folded(o.a.id)) {
      fn(*en != 0 ? o.b : o.c);
      return;
    }
  } else if (o.kind == K::mux) {
    if (auto sel = v.folded(o.a.id)) {
      fn(*sel != 0 ? o.c : o.b);
      return;
    }
  }
  t.for_each_operand(o, fn);
}

// 0: the root publishes nothing in this view (its guard is a constant that is off); 1: a plain store
// of `data` (the guard is a constant that is on); 2: as recorded.
int root_mode(const View& v, const Root& root) {
  if (root.guarded) {
    if (auto g = v.folded(root.guard.id)) {
      return ((*g != 0) != root.when_zero) ? 1 : 0;
    }
  }
  return 2;
}
template <class Fn>
void root_operands(const View& v, const Root& root, Fn&& fn) {
  const auto mode = root_mode(v, root);
  if (mode == 0) {
    return;
  }
  if (!root.guarded) {
    fn(root.value);
    return;
  }
  if (mode == 2) {
    fn(root.guard);
  }
  fn(root.data);
}

// Activity gating: a kernel is a function of the state words it reads, so it need not run again until
// one of them changes. Every kernel owns one bit of the `dirty` words; the caller runs a kernel only
// when its bit is set, clearing it first. Whoever changes a state location sets the bits of the
// kernels that READ it and of the OTHER kernels that write it (a location with several writers -- a
// latch's held value is written in every phase it is open, a memory by each of its ports -- holds
// what the last one wrote, so the others have to assert their value again).
// A store compares before it marks: most of a large design holds its value most cycles.
// A register that is not written in place changes at the commit, not when its next value is stored:
// its marks go to the `next` words, which the commit kernel merges into `dirty`. (Set right away, a
// later kernel of the same view would run now, on the old value, and be clean when the value changes.)
struct Activity {
  bool on = false;
  size_t bits = 0;                // kernels
  size_t dirty_loc = Tape::none;  // tape locations, then (after the layout) words
  size_t next_loc = Tape::none;
  size_t dirty_word = 0;
  size_t next_word = 0;
  int64_t undefined_any_word = -1;
  std::vector<uint8_t> is_undefined_array;
  std::vector<std::vector<uint32_t>> readers, writers;  // per state location: kernel bits
  std::vector<std::vector<uint32_t>> array_readers, array_writers;
  static constexpr uint32_t nobody = ~uint32_t{0};

  size_t words() const { return (bits + 63) / 64; }
  static void add(std::vector<Cgen_llvm::Dirty_mask>& out, size_t base, const std::vector<uint32_t>& list, uint32_t skip) {
    for (const auto bit : list) {
      if (bit == skip) {
        continue;
      }
      const auto word = base + bit / 64;
      auto it = std::ranges::find(out, word, &Cgen_llvm::Dirty_mask::word);
      if (it == out.end()) {
        out.push_back({word, 0});
        it = out.end() - 1;
      }
      it->mask |= uint64_t{1} << (bit % 64);
    }
  }
  // What kernel `self` marks when it changes location `loc`.
  std::vector<Cgen_llvm::Dirty_mask> marks(size_t loc, uint32_t self, bool next = false) const {
    std::vector<Cgen_llvm::Dirty_mask> out;
    if (on) {
      add(out, next ? next_word : dirty_word, readers[loc], nobody);
      add(out, next ? next_word : dirty_word, writers[loc], self);
    }
    return out;
  }
  std::vector<Cgen_llvm::Dirty_mask> array_marks(size_t array, uint32_t self) const {
    std::vector<Cgen_llvm::Dirty_mask> out;
    if (on) {
      add(out, dirty_word, array_readers[array], nobody);
      add(out, dirty_word, array_writers[array], self);
    }
    if (undefined_any_word >= 0 && array < is_undefined_array.size() && is_undefined_array[array] != 0) {
      out.push_back({static_cast<size_t>(undefined_any_word), uint64_t{1}});
    }
    return out;
  }
  std::vector<Cgen_llvm::Dirty_mask> all() const {
    std::vector<Cgen_llvm::Dirty_mask> out;
    for (size_t w = 0; on && w < words(); ++w) {
      out.push_back({dirty_word + w, w + 1 == words() && bits % 64 != 0 ? (uint64_t{1} << (bits % 64)) - 1 : ~uint64_t{0}});
    }
    return out;
  }
  // The kernel bits reading `loc`, for a writer that is not a kernel (the testbench driving an input).
  std::vector<uint32_t> readers_of(size_t loc) const { return on ? readers[loc] : std::vector<uint32_t>{}; }
};

struct Kernel_job {
  std::string name, object;
  const View* view = nullptr;
  size_t index = 0;
  uint32_t begin = 0, end = 0;                          // positions in view->order
  absl::flat_hash_map<uint32_t, uint32_t> bind_consts;  // constant tape op -> canonical width
};

// A register root that publishes into a pending word: the register itself changes at the commit.
bool is_pending(const Root& root) { return root.home != Tape::none && root.loc != root.home; }

// Every value kernel `index` of `v` (order[begin, end)) reads: `fn(op id)` per operand of its ops and
// of the results it publishes. What that means for the kernel's inputs is the caller's (an input op is
// a state location; an op of another kernel arrives through its slot; a constant is made in place).
template <class Fn>
void kernel_operands(const Tape& t, const View& v, size_t index, uint32_t begin, uint32_t end, Fn&& fn) {
  for (uint32_t p = begin; p < end; ++p) {
    view_operands(t, v, v.order[p], [&](const Tape::Ref& r) { fn(r.id); });
  }
  for (const auto* root : v.published[index]) {
    root_operands(v, *root, [&](const Tape::Ref& r) { fn(r.id); });
    if (root->guarded && root->loc != root->home && root_mode(v, *root) == 2) {
      fn(root->hold.id);
    }
  }
}

// The size of a kernel, in machine words of code (cut_kernels: kernels are one to two times this).
// LLVM's instruction selection and scheduling are superlinear in the size of a basic block, and a
// kernel is mostly one block: boom as ONE kernel spent 364 s there; in pieces the same code is a few
// CPU seconds per worker. Small kernels also run faster on a large design (less is live at once).
//
// With activity gating (see Activity) a kernel is also the unit that can be skipped, and smaller is
// better again: one changed value wakes a whole kernel. Measured with gating on (cycles/s):
//   words per kernel   1250    600    300    150     75     40
//   minion            84.3k   102k   114k   134k   118k    87k    (ungated: 29.1k)
//   boom              23.2k  30.6k  30.9k  36.3k  34.8k  27.1k    (ungated: 34.3k)
// Below ~150 the values crossing kernels (a store, a load and a compare each) cost more than the
// skipped work saves.
uint32_t chunk_target(bool gated, size_t operations, uint64_t words) {
  static const uint32_t forced = [] {
    const char* text = livehd::debug::env<"LHD_SIM_LNAST_CHUNK">();  // debug: words of code per kernel
    return text == nullptr ? 0u : static_cast<uint32_t>(std::strtoul(text, nullptr, 10));
  }();
  // Ungated, a kernel is only cut to bound the LLVM compile of a huge function (a 93k-instruction kernel took 338 s
  // to select): every cut costs the values crossing it a store, a load and a compare at run time. matched_filter's
  // loop-built tap chain is 15k ops of 450-bit values (108k words): in 1250-word kernels it ran 3.45 s per 10M
  // cycles, as one kernel 0.38 s. 10,000 words: gemmini8 Pyrope2 builds in 4 s (20,000: 18 s; LLVM compile is superlinear).
  // Count both dimensions so a short, wide pipeline can fold across its stages.
  if (forced != 0) {
    return forced;
  }
  if (gated) {
    // Small/medium designs peak around 120 words/kernel (150 before Tape::simplify removed a fifth of the words:
    // minion 0.91 s at 110, 0.96 s at 150).
    // Huge SoCs (16-core MixedSoC, over a million words) produce 6,900+ tiny kernels at
    // 150 words, thrashing L1I and dirty-bit boundaries; 600 words cuts kernel count ~3.4x and speeds up
    // execution by ~20-30% while still skipping idle tiles cleanly.
    return words >= 320000 ? 600u : 120u;
  }
  // A large, mostly narrow view already needs cuts. Bound the cost of
  // recompiling a changed kernel: on a 65k-op view the slowest changed
  // object took 9.7 s at 10k words. At 2k words setup saved 8 s and
  // execution fell from 1.17 to 1.02 s per 100k cycles. Leave smaller
  // views intact, where the extra crossings cost more than they save.
  // 1,600 words since Tape::simplify (they hold the logic 2,000 did): boom compiles in 1.5 s, not 1.8 s, and runs as fast.
  if (operations >= 40000 && operations <= 240000 && words <= 2 * operations) {
    return 1600u;
  }
  // A design of 240,000 operations or more (the 16-hart mixed SoC: well over a million) is cut anyway; 3,000-word kernels run as fast
  // as 10,000-word ones there (13.4 s against 14.3 s for 36,000 cycles) and compile in parallel more evenly (28 s
  // against 31 s of LLVM).
  return (operations > 24000 && words > 2 * operations) || operations > 240000 ? 3000u : 10000u;
}

// Words of code: an op on a 512-bit value is eight words.
uint64_t op_size(const Tape& t, uint32_t id) {
  const auto& o = t.ops[id];
  // A lane write into a wide value is one store (the value is copied in once per chain), not width/64 words.
  if (o.kind == Tape::K::lane_set && o.width >= 512) {
    return 4;
  }
  return std::max<uint64_t>(1, (o.width + 63) / 64);
}
uint64_t view_size(const Tape& t, const View& v) {
  uint64_t size = 0;
  for (const auto id : v.order) {
    size += op_size(t, id);
  }
  return size;
}

// Emission order: depth first from each result, in the order the results were recorded. The walk
// records statements in dependency (Kahn) order, which is breadth first: every value of one logic
// level is computed before any of the next, so nearly everything is live at once and a kernel is
// mostly spills (dino: 878 of 2,990 instructions touched the stack). Depth first, a value is computed
// right before the cone that consumes it. Only what a root needs is emitted, so this is also the
// dead-code pass, and the order is the view's own: the tape is a dataflow graph (a latch's data may
// be recorded after its readers), so nothing here relies on op numbers. A loop is one unit, emitted
// whole. Throws when the view has a combinational cycle (two latches transparent in the same phase).
void order_view(const Tape& t, View& v) {
  using K = Tape::K;
  const auto n = static_cast<uint32_t>(t.ops.size());
  v.order.clear();
  v.pos.assign(n, Tape::none);
  // unit: an op outside any loop, or a whole outermost loop (named by its loop_begin)
  std::vector<uint32_t> unit(n);
  for (uint32_t i = 0; i < n; ++i) {
    unit[i] = i;
  }
  absl::flat_hash_map<uint32_t, uint32_t> loop_last;  // loop_begin -> last op of the loop
  for (const auto& [lb, le] : t.loops) {
    loop_last[lb] = le;
    for (uint32_t j = lb; j <= le; ++j) {
      unit[j] = lb;
    }
  }
  const auto is_effect = [](K k) { return k == K::array_write || k == K::array_clear; };
  // Memory order (the view that writes memories): a memory is written in place, so its reads and
  // writes keep the order they were recorded in. Per array, each write follows the write before it
  // and every live read recorded since; each read follows the last write recorded before it (a
  // byte-enable write is a chain of read-modify-writes of one entry: each lane must see the lane
  // before it).
  std::vector<uint32_t> roots;
  absl::flat_hash_map<uint32_t, std::vector<uint32_t>> after;        // unit -> units it must follow
  absl::flat_hash_map<uint32_t, std::vector<uint32_t>> after_reads;  // write unit -> earlier reads (if live)
  if (v.effects) {
    struct Last {
      uint32_t effect = Tape::none;
      std::vector<uint32_t> reads;
    };
    absl::flat_hash_map<uint64_t, Last> last;
    for (uint32_t i = 0; i < n; ++i) {
      const auto kind = t.ops[i].kind;
      if (!is_effect(kind) && kind != K::array_read) {
        continue;
      }
      if (t.arrays[t.ops[i].imm].negedge != v.neg_mem) {
        continue;  // the other edge's memories are ordered in their own view
      }
      auto& l = last[t.ops[i].imm];
      const auto u = unit[i];
      if (is_effect(kind)) {
        roots.push_back(u);
        if (l.effect != Tape::none && l.effect != u) {
          after[u].push_back(l.effect);
        }
        for (const auto r : l.reads) {
          if (r != u) {
            after_reads[u].push_back(r);
          }
        }
        l.reads.clear();
        l.effect = u;
      } else {
        if (l.effect != Tape::none && l.effect != u) {
          after[u].push_back(l.effect);
        }
        l.reads.push_back(u);
      }
    }
  }
  // the units a unit reads from, or must follow, outside itself (`live`: also the reads a write follows)
  const auto operands = [&](uint32_t u, std::vector<uint32_t>& out, const std::vector<uint8_t>* live) {
    out.clear();
    const auto last = loop_last.contains(u) ? loop_last.at(u) : u;
    for (uint32_t j = u; j <= last; ++j) {
      (void)fold(t, v, j);
      if (t.ops[j].kind == K::latch || t.ops[j].kind == K::mux) {
        (void)fold(t, v, t.ops[j].a.id);
      }
      view_operands(t, v, j, [&](const Tape::Ref& r) {
        if (unit[r.id] != u && !Tape::is_free(t.ops[r.id].kind)) {
          out.push_back(unit[r.id]);
        }
      });
    }
    if (auto it = after.find(u); it != after.end()) {
      out.insert(out.end(), it->second.begin(), it->second.end());
    }
    if (live != nullptr) {
      if (auto it = after_reads.find(u); it != after_reads.end()) {
        for (const auto r : it->second) {
          if ((*live)[r] != 0) {
            out.push_back(r);
          }
        }
      }
    }
  };
  // A register under a clock gate that is constant in this view (`r' = gate ? (en ? x : r) : r`, the gate on) is
  // published under the enable that is left: the hold mux inside is the condition, not logic to compute and store
  // every cycle. 95,000 of the 123,000 registers of the 16-hart SoC were stored unconditionally this way.
  if (livehd::debug::env<"LHD_SIM_LNAST_NO_GUARD">() == nullptr && livehd::debug::env<"LHD_SIM_LNAST_NO_PEEL">() == nullptr) {
    for (auto& root : v.roots) {
      for (int depth = 0; depth < 8 && root.guarded && root.q != Tape::none; ++depth) {
        (void)fold(t, v, root.guard.id);
        if (root_mode(v, root) != 1) {
          break;
        }
        const auto& d = t.ops[root.data.id];
        if (d.kind != K::mux || d.width != root.value.width || d.unsign != root.value.unsign || (d.b.id == root.q) == (d.c.id == root.q)) {
          break;
        }
        root.when_zero = d.c.id == root.q;
        root.guard = d.a;
        root.data = root.when_zero ? d.b : d.c;
      }
    }
  }
  for (const auto& root : v.roots) {
    if (root.guarded) {
      (void)fold(t, v, root.guard.id);
    }
    root_operands(v, root, [&](const Tape::Ref& r) { roots.push_back(unit[r.id]); });
  }
  std::ranges::sort(roots);
  roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
  if (!v.rank.empty()) {
    std::ranges::stable_sort(roots, [&](uint32_t a, uint32_t b) { return v.rank[a] < v.rank[b]; });
  }
  v.groups.clear();
  // What is live, before any ordering: a read nothing consumes is not emitted for its memory's sake.
  std::vector<uint8_t> live(n, 0);
  {
    std::vector<uint32_t> work = roots, ops;
    while (!work.empty()) {
      const auto u = work.back();
      work.pop_back();
      if (live[u] != 0) {
        continue;
      }
      live[u] = 1;
      operands(u, ops, nullptr);
      work.insert(work.end(), ops.begin(), ops.end());
    }
  }
  std::vector<uint8_t> done(n, 0);  // per unit: 1 on the stack, 2 emitted
  struct Frame {
    uint32_t u;
    std::vector<uint32_t> ops;
    size_t next = 0;
  };
  std::vector<Frame> stack;
  // Of a unit's operands the deepest cone is emitted first (Sethi-Ullman): while the long cone is
  // computed, nothing else of this unit is being held, so values live for a shorter stretch of the
  // order and fewer of them cross a cut (boundary values: minion 26,678 -> 23,026 and 193k -> 201k
  // cycles/s, boom 8,476 -> 8,122). Used where the view is cut (`deep`); inside ONE kernel LLVM
  // schedules the block itself and the effect is noise either way (dino +6%, picorv32 -4%).
  std::vector<uint32_t> height;
  if (v.deep) {
    height.assign(n, 0);
    std::vector<uint8_t> seen(n, 0);
    for (auto root : roots) {
      if (seen[root] != 0 || Tape::is_free(t.ops[root].kind)) {
        continue;
      }
      seen[root] = 1;
      stack.push_back({root, {}, 0});
      operands(root, stack.back().ops, &live);
      while (!stack.empty()) {
        auto& f = stack.back();
        if (f.next < f.ops.size()) {
          const auto child = f.ops[f.next++];
          if (seen[child] == 0) {
            seen[child] = 1;
            stack.push_back({child, {}, 0});
            operands(child, stack.back().ops, &live);
          }
          continue;
        }
        uint32_t h = 0;
        for (const auto o : f.ops) {
          h = std::max(h, height[o]);
        }
        height[f.u] = h + 1;
        stack.pop_back();
      }
    }
  }
  const auto deepest_first = [&](std::vector<uint32_t>& ops) {
    if (!height.empty()) {
      std::ranges::stable_sort(ops, [&](uint32_t a, uint32_t b) { return height[a] > height[b]; });
    }
  };
  for (auto root : roots) {
    if (done[root] != 0 || Tape::is_free(t.ops[root].kind)) {
      continue;
    }
    v.groups.emplace_back(root, static_cast<uint32_t>(v.order.size()));
    stack.push_back({root, {}, 0});
    operands(root, stack.back().ops, &live);
    deepest_first(stack.back().ops);
    done[root] = 1;
    while (!stack.empty()) {
      auto& f = stack.back();
      if (f.next < f.ops.size()) {
        const auto child = f.ops[f.next++];
        if (done[child] == 0) {
          done[child] = 1;
          stack.push_back({child, {}, 0});
          operands(child, stack.back().ops, &live);
          deepest_first(stack.back().ops);
        } else if (done[child] == 1) {
          // name the latches on the ring: the units on the stack from `child` up
          std::string ring;
          size_t from = stack.size();
          while (from > 0 && stack[from - 1].u != child) {
            --from;
          }
          size_t shown = 0, ops_on_ring = 0;
          for (size_t k = from > 0 ? from - 1 : 0; k < stack.size(); ++k) {
            ++ops_on_ring;
            const auto u = stack[k].u;
            // A rolled loop schedules all its outputs together. Split it before
            // diagnosing a cycle between otherwise independent output cones.
            if (auto it = t.expandable_loops.find(u); it != t.expandable_loops.end()) {
              throw Expand_loop{it->second};
            }
            if (t.ops[u].kind == K::latch && shown < 8) {
              const auto name = t.names.find(u);
              const auto en = v.folded(t.ops[u].a.id);
              ring += std::format("{}{}({})", shown++ ? " -> " : "", name == t.names.end() ? std::format("latch#{}", u) : name->second,
                                  en ? (*en != 0 ? "open" : "closed") : "enable not constant");
            }
          }
          if (livehd::debug::env<"LHD_SIM_LNAST_DEBUG">() != nullptr) {  // the enable cone of each latch on the ring
            static const char* const kinds[]
                = {"input",  "const",  "constw", "resize", "concat", "not",  "ror",    "count", "insert", "sext",  "binary", "mux",  "aread",
                   "awrite", "aclear", "lbegin", "lindex", "lphi",   "lend", "lfinal", "clock", "edge",   "latch", "wire",   "lget", "lset"};
            std::function<void(uint32_t, int)> dump = [&](uint32_t id, int depth) {
              const auto& o = t.ops[id];
              const auto fc = v.folded(id);
              std::fprintf(stderr, "%*s#%u %s/%u w%u %s%s\n", depth * 2, "", id, kinds[static_cast<int>(o.kind)], o.bop, o.width,
                           fc ? std::format("= {}", *fc).c_str() : "?", t.names.contains(id) ? (" " + t.names.at(id)).c_str() : "");
              if (depth < 5 && o.kind != K::latch) {
                t.for_each_operand(o, [&](const Tape::Ref& r) { dump(r.id, depth + 1); });
              }
            };
            for (size_t k = from > 0 ? from - 1 : 0; k < stack.size(); ++k) {
              const auto id = stack[k].u;
              std::fprintf(stderr, "ring value #%u %s %s\n", id, kinds[static_cast<int>(t.ops[id].kind)], t.names.contains(id) ? t.names.at(id).c_str() : "");
              if (t.ops[id].kind == K::latch) {
                std::fprintf(stderr, "ring latch #%u enable:\n", stack[k].u);
                dump(t.ops[stack[k].u].a.id, 1);
              }
            }
          }
          bail(std::format("combinational cycle of {} values while the clock is {}, through transparent latches: {}", ops_on_ring,
                           v.level != 0 ? "high" : "low", ring.empty() ? std::string("(none: a memory read/write order ring)") : ring));
        }
        continue;
      }
      const auto last = loop_last.contains(f.u) ? loop_last.at(f.u) : f.u;
      for (uint32_t j = f.u; j <= last; ++j) {
        v.pos[j] = static_cast<uint32_t>(v.order.size());
        v.order.push_back(j);
      }
      done[f.u] = 2;
      stack.pop_back();
    }
  }
}

// A register is written in place -- no pending word, no copy at the commit, and under an enable no
// store at all while it is off -- only when nothing reads its old value after the kernel that
// writes it. So the cone that READS a register should be emitted before the cone that computes its
// next value: a pipeline is emitted last stage first. Emission goes start by start (order_view);
// this derives, from the order just made, which starts must precede which (every start whose run
// reads register A before the start that publishes A), and returns how many registers have a
// reader behind their writer as things stand. `rank` gets the order to try next: a depth-first
// topological order of those constraints, otherwise as now (a ring of registers cannot be satisfied
// and keeps its order).
size_t rank_readers_first(const Tape& t, const View& v, std::vector<uint32_t>& rank) {
  const auto n_groups = v.groups.size();
  const auto group_of = [&](uint32_t pos) {
    const auto it = std::upper_bound(v.groups.begin(), v.groups.end(), pos, [](uint32_t p, const auto& g) { return p < g.second; });
    return static_cast<uint32_t>(it - v.groups.begin()) - 1;
  };
  absl::flat_hash_map<uint32_t, std::vector<uint32_t>> readers;  // register read op -> groups reading it
  absl::flat_hash_map<uint32_t, uint32_t> last_read;             // register read op -> last position reading it
  absl::flat_hash_set<uint32_t> wanted;
  for (const auto& root : v.roots) {
    if (root.q != Tape::none) {
      wanted.insert(root.q);
    }
  }
  for (uint32_t p = 0; p < v.order.size(); ++p) {
    view_operands(t, v, v.order[p], [&](const Tape::Ref& r) {
      if (wanted.contains(r.id)) {
        auto& list = readers[r.id];
        const auto g = group_of(p);
        if (list.empty() || list.back() != g) {
          list.push_back(g);
        }
        last_read[r.id] = p;
      }
    });
  }
  std::vector<std::vector<uint32_t>> before(n_groups);  // group -> groups that should come first
  size_t behind = 0;
  for (const auto& root : v.roots) {
    if (root.q == Tape::none || root_mode(v, root) == 0) {
      continue;
    }
    uint32_t written = Tape::none;  // where the register's next value is complete
    root_operands(v, root, [&](const Tape::Ref& r) {
      if (v.pos[r.id] != Tape::none && (written == Tape::none || v.pos[r.id] > written)) {
        written = v.pos[r.id];
      }
    });
    if (written == Tape::none) {
      continue;  // computes nothing: published by a kernel ahead of all the others
    }
    if (auto it = last_read.find(root.q); it != last_read.end() && it->second > written) {
      ++behind;
    }
    if (auto it = readers.find(root.q); it != readers.end()) {
      const auto writer = group_of(written);
      for (const auto g : it->second) {
        if (g != writer) {
          before[writer].push_back(g);
        }
      }
    }
  }
  rank.assign(t.ops.size(), Tape::none);
  std::vector<uint8_t> state(n_groups, 0);
  std::vector<std::pair<uint32_t, size_t>> stack;
  uint32_t next = 0;
  for (uint32_t first = 0; first < n_groups; ++first) {
    if (state[first] != 0) {
      continue;
    }
    state[first] = 1;
    stack.emplace_back(first, 0);
    while (!stack.empty()) {
      const auto g = stack.back().first;
      if (stack.back().second < before[g].size()) {
        const auto b = before[g][stack.back().second++];
        if (state[b] == 0) {
          state[b] = 1;
          stack.emplace_back(b, 0);
        }
        continue;
      }
      rank[v.groups[g].first] = next++;
      stack.pop_back();
    }
  }
  return behind;
}

// ---- token regions ----
// A guarded register root 'if (P) r = data' with a runtime guard publishes nothing while P is off
// (fluid is gating: a stage without a token holds). The ops that only the guarded roots of ONE
// predicate need -- their exclusive cone -- form a region. Emitted as a contiguous block and cut into
// kernels of their own, a region computes nothing anybody else reads, so the caller may skip its
// kernels on P alone: no dirty bit, no compare of the data it reads, gated or not. The option
// sim.tune.region=off|on|auto (Sim_objects::region, default auto; LHD_SIM_LNAST_REGION overrides it;
// LHD_SIM_LNAST_REGION_MIN: words a region needs), auto through the cost model (Region_costs).
constexpr uint32_t kTagNone = ~uint32_t{0}, kTagMany = ~uint32_t{0} - 1, kTagSeveral = ~uint32_t{0} - 2;

// A root that may join a region: a register (not a latch) under a runtime guard.
bool region_root(const View& v, const Root& root) { return root.guarded && root.q != Tape::none && root_mode(v, root) == 2; }

// The distinct predicates (guard view and polarity) of the region roots.
struct Region_keys {
  std::vector<Region_key> keys;
  absl::flat_hash_map<std::tuple<uint32_t, uint32_t, bool, bool>, uint32_t> index;
  uint32_t of(const Root& r) {
    auto [it, added] = index.try_emplace(std::tuple{r.guard.id, r.guard.width, r.guard.unsign, r.when_zero}, static_cast<uint32_t>(keys.size()));
    if (added) {
      keys.push_back({r.guard, r.when_zero});
    }
    return it->second;
  }
};

// per op of view 'v' the one predicate whose region roots alone need it (an index into
// 'keys'), else kTagSeveral (only region roots, of several predicates), kTagMany (something that runs
// regardless needs it: another root, a guard, a memory read or write, a latch, a loop that is not all
// one region) or kTagNone (not live). Iterated to a fixed point, so an op inside a loop that is read
// through a back edge is tagged like its readers. The ops of a loop are one unit: a loop is in a
// region only when every op of it is. (The "ops needed under exactly one guard" statistics read it.)
std::vector<uint32_t> region_tags(const Tape& t, const View& v, Region_keys& keys) {
  using K = Tape::K;
  const auto n = t.ops.size();
  std::vector<uint32_t> tag(n, kTagNone), seed(n, kTagNone);
  const auto merge = [&](uint32_t id, uint32_t g) {
    if (Tape::is_free(t.ops[id].kind)) {
      return false;
    }
    auto& x = tag[id];
    uint32_t y = x;
    if (x == kTagMany || g == kTagMany) {
      y = kTagMany;
    } else if (x == kTagNone) {
      y = g;
    } else if (x != g) {
      y = kTagSeveral;
    }
    if (y == x) {
      return false;
    }
    x = y;
    return true;
  };
  for (int round = 0; round < 32; ++round) {
    std::ranges::fill(tag, kTagNone);
    for (const auto& root : v.roots) {
      if (root_mode(v, root) == 0) {
        continue;
      }
      if (region_root(v, root)) {
        merge(root.guard.id, kTagMany);
        merge(root.data.id, keys.of(root));
      } else {
        root_operands(v, root, [&](const Tape::Ref& r) { merge(r.id, kTagMany); });
      }
    }
    for (const auto id : v.order) {
      const auto k = t.ops[id].kind;
      if (k == K::array_write || k == K::array_clear || k == K::array_read || k == K::latch) {
        merge(id, kTagMany);
      } else if (seed[id] != kTagNone) {
        merge(id, seed[id]);
      }
    }
    bool changed = true;
    for (int pass = 0; changed && pass < 64; ++pass) {
      changed = false;
      for (size_t p = v.order.size(); p-- > 0;) {
        const auto i = v.order[p];
        if (tag[i] == kTagNone) {
          continue;
        }
        view_operands(t, v, i, [&](const Tape::Ref& r) { changed = merge(r.id, tag[i]) || changed; });
      }
    }
    if (changed) {  // no fixed point (not expected): no regions
      break;
    }
    bool more = false;
    for (const auto& [lb, le] : t.loops) {
      if (v.pos[lb] == Tape::none) {
        continue;
      }
      uint32_t region = kTagNone;
      bool mixed = false;
      for (uint32_t j = lb; j <= le; ++j) {
        const auto g = tag[j];
        if (Tape::is_free(t.ops[j].kind) || g == kTagNone) {
          continue;
        }
        if (g >= keys.keys.size() || (region != kTagNone && region != g)) {
          mixed = true;
        } else {
          region = g;
        }
      }
      if (region == kTagNone) {
        continue;
      }
      const uint32_t want = mixed ? kTagMany : region;  // the whole loop: always, or the region
      for (uint32_t j = lb; j <= le; ++j) {
        if (!Tape::is_free(t.ops[j].kind) && tag[j] != want && seed[j] != kTagMany) {
          seed[j] = want;
          more = true;
        }
      }
    }
    if (!more) {
      return tag;
    }
  }
  for (const auto id : v.order) {
    tag[id] = kTagMany;
  }
  return tag;
}

// sim.tune.region=auto forms a region only where a static cost model expects it to pay (no profiling
// run: setup does not simulate). Per region and cycle, in words of code (an op on a 64-bit value is one):
//  - saved: its words while the predicate is off. The idle share is a guess from the predicate alone: a token valid or
//    a clock-gate activation (a latch) is idle most cycles, any other enable less. Ungated, LLVM already sinks much of
//    a guard-only cone under the guard's branch inside one kernel, so only a share of that is saved (`sink`).
//  - paid: per region kernel the predicate test every cycle and the call while it runs; per word it reads that another
//    op computes, and per word live across the region's block (region_seam_words, known once it is placed), a store
//    and a load (and a compare when gated): the block cuts the kernel it sits in, so those words cross kernels.
// An ungated view that would be ONE kernel gets no region: every region cuts it, and everything live at a cut then
// crosses kernels (an 8-lane token fixture ran 1.90 ms as one kernel, 4.65 ms with its regions in 33 kernels).
struct Region_costs {
  double test = 3, call = 8;                   // per region kernel: the predicate test, the call (while it runs)
  double idle_token = 0.75, idle_other = 0.4;  // the share of cycles the predicate is off (a guess)
  double sink = 0.5;                           // ungated: the share of the region's words one kernel would not skip
  double spill_ungated = 2, spill_gated = 3;   // a word the block makes cross kernels: store, load (and compare, gated)
  // a word the region reads that another op computes: a store and a load ungated (one 10,000-word kernel held both);
  // gated, the kernels are 150 to 300 words and most such words crossed kernels already
  double in_ungated = 2, in_gated = 1;
  uint64_t min_gated = 16, min_ungated = 32;  // auto: the smallest region the model looks at
  double gate_share = 0.2;                    // auto gates a design too large to gate when regions cover this share
  // LHD_SIM_LNAST_REGION_COST (debug, calibration): the numbers above, comma separated, in that order.
  static const Region_costs& get() {
    static const Region_costs costs = [] {
      Region_costs c;
      if (const char* text = livehd::debug::env<"LHD_SIM_LNAST_REGION_COST">(); text != nullptr) {
        std::array<double*, 9> reals{&c.test, &c.call, &c.idle_token, &c.idle_other, &c.sink, &c.spill_ungated, &c.spill_gated, &c.in_ungated, &c.in_gated};
        std::vector<double> v;
        for (const char* p = text; *p != '\0';) {
          char* next = nullptr;
          v.push_back(std::strtod(p, &next));
          p = next == p ? p + 1 : next;
          while (*p == ',' || *p == ' ') {
            ++p;
          }
        }
        for (size_t i = 0; i < v.size() && i < reals.size(); ++i) {
          *reals[i] = v[i];
        }
        if (v.size() > 9) {
          c.min_gated = static_cast<uint64_t>(v[9]);
        }
        if (v.size() > 10) {
          c.min_ungated = static_cast<uint64_t>(v[10]);
        }
        if (v.size() > 11) {
          c.gate_share = v[11];
        }
      }
      return c;
    }();
    return costs;
  }
};
struct Region_policy {
  bool cost_model = false;  // auto: region_gain decides
  bool gated = false;
  uint64_t chunk = 0;         // the view's kernel size (cut_kernels target)
  std::vector<uint8_t> drop;  // per predicate key: left out after placement (its seams cost more)
  size_t declined = 0;        // regions over the minimum size the model left out (statistics)
};
// The smallest region (words of code) on forms, gated and not; LHD_SIM_LNAST_REGION_MIN (debug) overrides it.
constexpr uint64_t kRegionGatedMinWords = 32, kRegionUngatedMinWords = 64;

// sim.tune.region (Sim_objects::region): off, on (every region of the minimum size) or auto (the cost
// model). LHD_SIM_LNAST_REGION (debug) overrides it: 0 or off, 1 or on, auto.
enum class Region_mode : uint8_t { off, on, automatic };
Region_mode region_mode_of(std::string_view option) {
  const char* text = livehd::debug::env<"LHD_SIM_LNAST_REGION">();
  std::string_view s = text != nullptr && text[0] != '\0' ? std::string_view{text} : option;
  if (s == "auto") {
    return Region_mode::automatic;
  }
  return s.empty() || s == "0" || s == "off" || s == "false" ? Region_mode::off : Region_mode::on;
}

double region_spill_words(const Region_policy& p) {
  const auto& c = Region_costs::get();
  return p.gated ? c.spill_gated : c.spill_ungated;
}

// words saved minus words paid per cycle (see Region_costs), before the seams.
double region_gain(const Region_policy& p, uint64_t words, uint64_t in_spill, double idle) {
  const auto& c = Region_costs::get();
  const double kernels = std::max<double>(1.0, std::ceil(static_cast<double>(words) / static_cast<double>(2 * std::max<uint64_t>(1, p.chunk))));
  const double saved = idle * static_cast<double>(words) * (p.gated ? 1.0 : c.sink);
  return saved - kernels * (c.test + (1.0 - idle) * c.call) - (p.gated ? c.in_gated : c.in_ungated) * static_cast<double>(in_spill);
}

// The share of the words of view 'v' its regions take: all of them, or only those qualify_regions kept.
double region_words_share(const Tape& t, const View& v, bool kept_only) {
  uint64_t total = 0, covered = 0;
  for (const auto id : v.order) {
    total += op_size(t, id);
  }
  for (const auto& r : v.regions) {
    covered += !kept_only || r.ok ? r.words : 0;
  }
  return total == 0 ? 0.0 : static_cast<double>(covered) / static_cast<double>(total);
}

// form the regions of the rise view 'v' (its final order): a predicate whose exclusive
// ops come to 'min_words' words of code or more gets them as ONE contiguous block, placed where its
// last op was (or right after the predicate, when that is computed later), so every op the block
// reads is computed before it -- nothing outside a region reads an op of it, so moving its ops later
// keeps the order a dataflow order. 'form' false: only the statistics ('print').
void assign_regions(const Tape& t, View& v, uint64_t min_words, bool form, bool print, const std::function<std::string(uint32_t)>& name_of,
                    Region_policy* policy = nullptr) {  // policy
  using K = Tape::K;
  v.regions.clear();
  v.region_breaks.clear();
  Region_keys keys;
  const auto tag = region_tags(t, v, keys);
  const auto nkeys = static_cast<uint32_t>(keys.keys.size());
  const auto n = static_cast<uint32_t>(v.order.size());
  v.tag_counts = {};
  for (const auto id : v.order) {
    ++v.tag_counts[tag[id] < nkeys ? 0 : tag[id] == kTagSeveral ? 1 : tag[id] == kTagMany ? 2 : 3];
  }
  std::vector<uint64_t> words(nkeys, 0);
  std::vector<uint32_t> last(nkeys, 0), roots(nkeys, 0);
  std::vector<uint32_t> count(nkeys, 0);
  std::vector<absl::flat_hash_set<uint32_t>> reads(nkeys);
  absl::flat_hash_map<uint32_t, uint32_t> loop_end;  // op of a loop -> the loop's last op
  for (const auto& [lb, le] : t.loops) {
    for (uint32_t j = lb; j < le; ++j) {
      loop_end[j] = le;
    }
  }
  uint64_t total = 0, exclusive = 0;
  for (uint32_t p = 0; p < n; ++p) {
    const auto id = v.order[p];
    total += op_size(t, id);
    const auto g = tag[id];
    if (g >= nkeys) {
      continue;
    }
    exclusive += op_size(t, id);
    words[g] += op_size(t, id);
    last[g] = p;
    ++count[g];
    view_operands(t, v, id, [&](const Tape::Ref& r) {
      if (tag[r.id] != g && !v.folded(r.id)) {
        reads[g].insert(r.id);
      }
    });
  }
  for (const auto& root : v.roots) {
    if (region_root(v, root)) {
      ++roots[keys.of(root)];
    }
  }
  std::vector<uint8_t> taken(nkeys, 0);
  std::vector<uint32_t> anchor(nkeys, 0), topo;
  absl::flat_hash_map<uint32_t, std::vector<uint32_t>> at;  // position -> regions placed right after it
  size_t named = 0, named_and = 0;
  const auto is_token_name = [](const std::string& s) {
    // a valid flop: '*valid*', or a token valid of the stage chain ('<cond>_v<k>', token_v<k>, start_v<k>)
    const auto v_at = s.rfind("_v");
    return s.find("valid") != std::string::npos
           || (v_at != std::string::npos && v_at + 2 < s.size()
               && std::all_of(s.begin() + static_cast<std::ptrdiff_t>(v_at) + 2, s.end(), [](char c) { return c >= '0' && c <= '9'; }));
  };
  // the name of a predicate: the input it tests (through a resize, a not or a compare)
  std::function<std::string(const Tape::Ref&, int)> pred_name = [&](const Tape::Ref& r, int depth) -> std::string {
    const auto& o = t.ops[r.id];
    if (o.kind == K::input) {
      return name_of(r.id);
    }
    if (depth < 4
        && (o.kind == K::resize || o.kind == K::unary_not || o.kind == K::reduce_or
            || (o.kind == K::binary && (static_cast<Op>(o.bop) == Op::ne || static_cast<Op>(o.bop) == Op::eq)))) {
      return pred_name(o.a, depth + 1);
    }
    return {};
  };
  std::function<bool(const Tape::Ref&, int)> and_has_token = [&](const Tape::Ref& r, int depth) -> bool {
    const auto& o = t.ops[r.id];
    if (depth < 8 && o.kind == K::binary && static_cast<Op>(o.bop) == Op::bit_and) {
      return and_has_token(o.a, depth + 1) || and_has_token(o.b, depth + 1);
    }
    return is_token_name(pred_name(r, 0));
  };
  std::array<size_t, 6> size_hist{}, in_hist{};
  const auto bucket = [](uint64_t w) -> size_t { return w < 8 ? 0 : w < 32 ? 1 : w < 128 ? 2 : w < 512 ? 3 : w < 2048 ? 4 : 5; };
  uint64_t taken_words = 0;
  std::vector<uint64_t> spill_of(nkeys, 0);
  std::vector<double> gain_of(nkeys, 0);
  if (policy != nullptr) {
    policy->declined = 0;
  }
  for (uint32_t g = 0; g < nkeys; ++g) {
    const auto& pred = keys.keys[g].pred;
    if (count[g] == 0) {
      continue;
    }
    ++size_hist[bucket(words[g])];
    uint64_t in = 0;
    for (const auto id : reads[g]) {
      in += op_size(t, id);
    }
    ++in_hist[bucket(in)];
    const auto& p = t.ops[pred.id];
    if (is_token_name(pred_name(pred, 0))) {
      ++named;
    } else if (p.kind == K::binary && static_cast<Op>(p.bop) == Op::bit_and && and_has_token(pred, 0)) {
      ++named_and;
    }
    if (!form || words[g] < min_words || roots[g] == 0 || pred.width > 64 || p.width > 64 || p.width == 0) {
      continue;
    }
    {  // What it reads that other ops compute, and (auto) whether it pays
      uint64_t in_spill = 0;
      for (const auto id : reads[g]) {
        if (t.ops[id].kind != K::input && !Tape::is_free(t.ops[id].kind)) {
          in_spill += op_size(t, id);
        }
      }
      spill_of[g] = in_spill;
      if (policy != nullptr && policy->cost_model) {
        const auto& c = Region_costs::get();
        const double idle = is_token_name(pred_name(pred, 0)) || p.kind == K::latch ? c.idle_token : c.idle_other;
        gain_of[g] = region_gain(*policy, words[g], in_spill, idle);
        if ((g < policy->drop.size() && policy->drop[g] != 0) || gain_of[g] <= 0) {
          ++policy->declined;
          continue;
        }
      }
    }
    uint32_t target = last[g];
    if (!Tape::is_free(p.kind)) {
      if (v.pos[pred.id] == Tape::none) {
        continue;
      }
      target = std::max(target, v.pos[pred.id]);
    }
    taken[g] = 1;
    taken_words += words[g];
    anchor[g] = target;
  }
  // A block may go anywhere after its anchor (nothing outside reads its ops): it goes after every
  // reader of the registers it writes, so they stay in place (a pending root keeps a region from
  // being skipped, see qualify_regions) -- a pipeline's stages come last stage first, as
  // rank_readers_first orders them. A ring of regions keeps whatever order it gets.
  {
    absl::flat_hash_map<uint32_t, uint32_t> writer_of;  // register read op -> the taken region writing it
    for (const auto& root : v.roots) {
      if (region_root(v, root)) {
        if (const auto g = keys.of(root); taken[g] != 0) {
          writer_of[root.q] = g;
        }
      }
    }
    std::vector<std::vector<uint32_t>> readers(nkeys);  // region -> regions reading what it writes
    for (uint32_t p = 0; p < n && !writer_of.empty(); ++p) {
      const auto id = v.order[p];
      view_operands(t, v, id, [&](const Tape::Ref& r) {
        const auto it = writer_of.find(r.id);
        if (it == writer_of.end()) {
          return;
        }
        const auto g = tag[id];
        if (g < nkeys && taken[g] != 0) {
          if (g != it->second) {
            readers[it->second].push_back(g);
          }
        } else {
          anchor[it->second] = std::max(anchor[it->second], p);
        }
      });
    }
    // a root reading such a register is published by the kernel of its last computed operand
    for (const auto& root : v.roots) {
      if (root_mode(v, root) == 0) {
        continue;
      }
      std::vector<uint32_t> written;
      uint32_t late = 0, region = Tape::none;
      const auto look = [&](const Tape::Ref& r) {
        if (const auto it = writer_of.find(r.id); it != writer_of.end()) {
          written.push_back(it->second);
        }
        if (!Tape::is_free(t.ops[r.id].kind) && v.pos[r.id] != Tape::none) {
          const auto g = tag[r.id];
          if (g < nkeys && taken[g] != 0) {
            region = g;
          } else {
            late = std::max(late, v.pos[r.id]);
          }
        }
      };
      root_operands(v, root, look);
      if (root.guarded && root_mode(v, root) == 2 && root.hold.id != Tape::none) {
        look(root.hold);
      }
      for (const auto w : written) {
        if (region != Tape::none) {
          if (region != w) {
            readers[w].push_back(region);
          }
        }
        anchor[w] = std::max(anchor[w], late);
      }
    }
    for (uint32_t round = 0; round < nkeys; ++round) {
      bool moved = false;
      for (uint32_t g = 0; g < nkeys; ++g) {
        for (const auto b : readers[g]) {
          if (taken[g] != 0 && anchor[b] > anchor[g]) {
            anchor[g] = anchor[b];
            moved = true;
          }
        }
      }
      if (!moved) {
        break;
      }
    }
    // at one anchor, readers before writers (a depth-first topological order; a ring keeps its order)
    std::vector<uint8_t> state(nkeys, 0);
    std::vector<std::pair<uint32_t, size_t>> stack;
    for (uint32_t first = 0; first < nkeys; ++first) {
      if (taken[first] == 0 || state[first] != 0) {
        continue;
      }
      state[first] = 1;
      stack.emplace_back(first, 0);
      while (!stack.empty()) {
        auto& [g, next] = stack.back();
        if (next < readers[g].size()) {
          const auto b = readers[g][next++];
          if (state[b] == 0) {
            state[b] = 1;
            stack.emplace_back(b, 0);
          }
          continue;
        }
        topo.push_back(g);  // after all its readers
        stack.pop_back();
      }
    }
  }
  for (const auto g : topo) {
    uint32_t target = anchor[g];
    if (auto it = loop_end.find(v.order[target]); it != loop_end.end()) {  // never inside a loop
      target = v.pos[it->second];
    }
    at[target].push_back(g);
  }
  size_t live_loops = 0, region_loops = 0;
  for (const auto& [lb, le] : t.loops) {
    if (v.pos[lb] != Tape::none) {
      ++live_loops;
      for (uint32_t j = lb; j <= le; ++j) {
        if (!Tape::is_free(t.ops[j].kind)) {
          region_loops += tag[j] < nkeys && taken[tag[j]] != 0 ? 1 : 0;
          break;
        }
      }
    }
  }
  if (print) {
    std::fprintf(stderr,
                 "lnast_llvm: regions (%s view): %u predicates, exclusive ops %llu of %llu words; sizes in words "
                 "(<8/<32/<128/<512/<2k/more) "
                 "%zu/%zu/%zu/%zu/%zu/%zu, words read from outside %zu/%zu/%zu/%zu/%zu/%zu; token-named predicates %zu, a token only "
                 "inside an And %zu; taken %zu (min %llu words) covering %llu words; loops %zu, in a region %zu\n",
                 v.tag.c_str(), nkeys, static_cast<unsigned long long>(exclusive), static_cast<unsigned long long>(total), size_hist[0], size_hist[1],
                 size_hist[2], size_hist[3], size_hist[4], size_hist[5], in_hist[0], in_hist[1], in_hist[2], in_hist[3], in_hist[4], in_hist[5], named,
                 named_and, static_cast<size_t>(std::ranges::count(taken, 1)), static_cast<unsigned long long>(min_words),
                 static_cast<unsigned long long>(taken_words), live_loops, region_loops);
  }
  if (print && livehd::debug::env<"LHD_SIM_LNAST_REGION_NAMES">() != nullptr) {  // debug: the predicates
    for (uint32_t g = 0; g < nkeys; ++g) {
      const auto& pr = keys.keys[g].pred;
      std::fprintf(stderr,
                   "lnast_llvm: region predicate %u: op %u kind %d w%u '%s'%s, %llu words, %u roots, %llu words read computed, "
                   "gain %.1f%s\n",
                   g, pr.id, static_cast<int>(t.ops[pr.id].kind), pr.width, pred_name(pr, 0).c_str(), keys.keys[g].neg ? " (when zero)" : "",
                   static_cast<unsigned long long>(words[g]), roots[g],
                   static_cast<unsigned long long>(spill_of[g]),
                   gain_of[g], taken[g] != 0 ? " taken" : "");
    }
  }
  if (at.empty()) {
    return;
  }
  // What moves: the ops of a taken region, and a whole loop of one (its free ops too: a loop is
  // emitted as one run of op numbers).
  std::vector<uint32_t> block_of(t.ops.size(), Tape::none);
  for (uint32_t p = 0; p < n; ++p) {
    const auto id = v.order[p];
    if (tag[id] < nkeys && taken[tag[id]] != 0) {
      block_of[id] = tag[id];
    }
  }
  for (const auto& [lb, le] : t.loops) {
    if (v.pos[lb] == Tape::none) {
      continue;
    }
    uint32_t g = Tape::none;
    for (uint32_t j = lb; j <= le && g == Tape::none; ++j) {
      g = Tape::is_free(t.ops[j].kind) ? Tape::none : block_of[j];
    }
    for (uint32_t j = lb; j <= le && g != Tape::none; ++j) {
      block_of[j] = g;
    }
  }
  std::vector<std::vector<uint32_t>> block(nkeys);
  for (uint32_t p = 0; p < n; ++p) {
    if (const auto id = v.order[p]; block_of[id] != Tape::none) {
      block[block_of[id]].push_back(id);
    }
  }
  // The new order: everything else where it was, each taken region as one block at its place. The
  // emission groups (order_view; cut_kernels reads them) follow, a region block being one of them.
  const auto group_of = [&](uint32_t pos) {
    const auto it = std::upper_bound(v.groups.begin(), v.groups.end(), pos, [](uint32_t q, const auto& gr) { return q < gr.second; });
    return it == v.groups.begin() ? 0u : static_cast<uint32_t>(it - v.groups.begin()) - 1;
  };
  std::vector<uint32_t> order;
  std::vector<std::pair<uint32_t, uint32_t>> groups;
  uint32_t last_group = Tape::none;
  order.reserve(n);
  for (uint32_t p = 0; p < n; ++p) {
    const auto id = v.order[p];
    if (block_of[id] == Tape::none) {
      const auto gr = v.groups.empty() ? 0u : group_of(p);
      if (gr != last_group) {
        groups.emplace_back(id, static_cast<uint32_t>(order.size()));
        last_group = gr;
      }
      order.push_back(id);
    }
    if (auto it = at.find(p); it != at.end()) {
      for (const auto g : it->second) {
        Region r;
        r.pred = keys.keys[g].pred;
        r.neg = keys.keys[g].neg;
        r.key = g;
        r.words = words[g];
        r.in_spill = spill_of[g];
        r.gain = gain_of[g];
        r.begin = static_cast<uint32_t>(order.size());
        groups.emplace_back(block[g].front(), r.begin);
        last_group = Tape::none;
        order.insert(order.end(), block[g].begin(), block[g].end());
        r.end = static_cast<uint32_t>(order.size());
        v.region_breaks.push_back(r.begin);
        v.region_breaks.push_back(r.end);
        v.regions.push_back(r);
      }
    }
  }
  if (order.size() != n) {
    bail("internal: token regions lost ops");
  }
  v.order = std::move(order);
  for (uint32_t p = 0; p < n; ++p) {
    v.pos[v.order[p]] = p;
  }
  v.groups = std::move(groups);
}

// per region of 'v' (placed by assign_regions) the words its block makes cross kernels: a value computed
// before the block and read after it crosses kernels now, where it did so before only if a cut fell between its
// definition and its last read anyway. The kernels are 'chunk' to 2 x 'chunk' words, so a value whose definition and
// read are 'span' words of code apart (the block not counted) already crossed with probability span / (1.5 x chunk).
std::vector<double> region_seam_words(const Tape& t, const View& v, uint64_t chunk) {
  const auto n = static_cast<uint32_t>(v.order.size());
  std::vector<double> seam(v.regions.size(), 0.0);
  if (v.regions.empty()) {
    return seam;
  }
  std::vector<uint32_t> last_use(t.ops.size(), 0);
  for (uint32_t p = 0; p < n; ++p) {
    view_operands(t, v, v.order[p], [&](const Tape::Ref& r) { last_use[r.id] = std::max(last_use[r.id], p); });
  }
  std::vector<uint64_t> size_to(n + 1, 0);  // words of code in order[0, p)
  for (uint32_t p = 0; p < n; ++p) {
    size_to[p + 1] = size_to[p] + op_size(t, v.order[p]);
  }
  // the regions in order of position (assign_regions appends them in order), and the region words before each
  std::vector<uint64_t> region_to(v.regions.size() + 1, 0);
  for (size_t ri = 0; ri < v.regions.size(); ++ri) {
    region_to[ri + 1] = region_to[ri] + (size_to[v.regions[ri].end] - size_to[v.regions[ri].begin]);
  }
  const double period = 1.5 * static_cast<double>(std::max<uint64_t>(1, chunk));
  for (uint32_t p = 0; p < n; ++p) {
    const auto id = v.order[p];
    const auto q = last_use[id];
    if (q <= p || v.folded(id)) {
      continue;
    }
    // the regions wholly between p and q: begin > p and end <= q
    const auto first = std::upper_bound(v.regions.begin(), v.regions.end(), p, [](uint32_t x, const Region& r) { return x < r.begin; });
    size_t a = static_cast<size_t>(first - v.regions.begin()), z = a;
    while (z < v.regions.size() && v.regions[z].end <= q) {
      ++z;
    }
    if (a == z) {
      continue;
    }
    const double span = static_cast<double>(size_to[q] - size_to[p + 1] - (region_to[z] - region_to[a]));
    const double same = span >= period ? 0.0 : 1.0 - span / period;  // the chance it stayed in one kernel
    for (size_t ri = a; ri < z && same > 0; ++ri) {
      seam[ri] += same * static_cast<double>(op_size(t, id));
    }
  }
  return seam;
}

// sim.tune.region=auto on view 'v': the regions the cost model takes ('policy'), placed, measured at
// their seams, then placed again without the ones whose seams cost more than they save. Returns how many regions the
// model declined and how many were dropped at their seams.
std::pair<size_t, size_t> place_auto_regions(const Tape& t, View& v, uint64_t min_words, Region_policy& policy, bool print,
                                             const std::function<std::string(uint32_t)>& name_of) {
  const auto order = v.order;
  const auto pos = v.pos;
  const auto grps = v.groups;
  assign_regions(t, v, min_words, true, false, name_of, &policy);
  const auto seams = region_seam_words(t, v, policy.chunk);
  size_t dropped = 0;
  for (size_t ri = 0; ri < v.regions.size(); ++ri) {
    const auto& r = v.regions[ri];
    if (livehd::debug::env<"LHD_SIM_LNAST_REGION_NAMES">() != nullptr) {  // debug: the auto decisions
      std::fprintf(stderr, "lnast_llvm: auto region key %u: %llu words, %llu read computed, gain %.1f, seam %.1f words\n", r.key,
                   static_cast<unsigned long long>(r.words), static_cast<unsigned long long>(r.in_spill), r.gain, seams[ri]);
    }
    if (r.gain - region_spill_words(policy) * seams[ri] <= 0) {
      policy.drop.resize(std::max<size_t>(policy.drop.size(), r.key + 1), 0);
      policy.drop[r.key] = 1;
      ++dropped;
    }
  }
  const size_t declined = policy.declined;
  if (dropped != 0 || print) {  // (again for the statistics too: the same order when nothing was dropped)
    v.order = order;
    v.pos = pos;
    v.groups = grps;
    assign_regions(t, v, min_words, true, print, name_of, &policy);
  }
  return {declined, dropped};
}

// The share of the words of view 'v' that sim.tune.region=auto would give regions were the view gated: on
// a copy, ordered and sized as a gated view, the regions place_auto_regions takes (the same minimum, gain test and
// seams as the gated run).
double auto_region_trial(const Tape& t, const View& v, uint64_t min_words, const std::function<std::string(uint32_t)>& name_of) {
  View trial = v;
  const auto words = view_size(t, trial);
  trial.chunk_words = chunk_target(true, trial.order.size(), words);
  trial.deep = words > 4 * trial.chunk_words;
  if (trial.deep) {
    order_view(t, trial);
  }
  Region_policy policy;
  policy.cost_model = true;
  policy.gated = true;
  policy.chunk = trial.chunk_words;
  place_auto_regions(t, trial, min_words, policy, false, name_of);
  return region_words_share(t, trial, false);
}

// Once the view is cut and its registers placed (in place or pending), keep the regions
// whose kernels may be skipped on their predicate alone: its kernels hold its ops and nothing else,
// publish only its roots, all in place (the commit copies a pending word blindly, and reset writes
// only the home word), and nothing outside reads what they compute; the predicate is readable when
// the caller dispatches them (an input no kernel before the region's last one writes, or a value an
// earlier kernel spilled), at most 64 bits. Marks 'kguard'; returns why the others failed.
std::map<std::string, size_t> qualify_regions(const Tape& t, View& v) {
  std::map<std::string, size_t> why;
  const size_t kernels = v.cut.empty() ? 0 : v.cut.size() - 1;
  v.kguard.assign(kernels, -1);
  // One pass over the view and one over the roots, not one per region: per position the region
  // holding it, per kernel the region that owns it, and per region the first root that disqualifies
  // it (a root keeps the reason the per-region root walk would have met first).
  constexpr uint32_t kOut = ~uint32_t{0};
  constexpr size_t kNever = ~size_t{0};
  const auto n = static_cast<uint32_t>(v.order.size());
  const auto nr = static_cast<uint32_t>(v.regions.size());
  std::vector<uint32_t> region_at(n, kOut);            // position -> the region holding it
  std::vector<uint32_t> kernel_region(kernels, kOut);  // kernel -> the region that is all of it
  std::vector<uint8_t> own(nr, 0);                     // its kernels hold its ops and nothing else
  for (uint32_t ri = 0; ri < nr; ++ri) {
    auto& r = v.regions[ri];
    r.ok = false;
    if (r.begin >= r.end) {
      continue;
    }
    r.k_first = v.kernel_of(v.order[r.begin]);
    r.k_last = v.kernel_of(v.order[r.end - 1]);
    for (uint32_t p = r.begin; p < r.end; ++p) {
      region_at[p] = ri;
    }
    if (v.cut[r.k_first] == r.begin && v.cut[r.k_last + 1] == r.end) {
      own[ri] = 1;
      for (size_t k = r.k_first; k <= r.k_last; ++k) {
        kernel_region[k] = ri;
      }
    }
  }
  const auto region_of = [&](uint32_t id) {
    const auto p = v.pos[id];
    return p == Tape::none || p >= n ? kOut : region_at[p];
  };
  std::vector<size_t> root_fail(nr, kNever);
  std::vector<const char*> root_why(nr, nullptr);
  const auto note = [&](uint32_t ri, size_t i, const char* reason) {
    if (i < root_fail[ri]) {
      root_fail[ri] = i;
      root_why[ri] = reason;
    }
  };
  absl::flat_hash_map<size_t, std::vector<size_t>> kernels_of_loc;  // published location -> the kernels publishing it
  for (size_t i = 0; i < v.roots.size(); ++i) {
    const auto& root = v.roots[i];
    if (root_mode(v, root) == 0) {
      continue;
    }
    kernels_of_loc[root.loc].push_back(root.kernel);
    const uint32_t home = root.kernel < kernels ? kernel_region[root.kernel] : kOut;
    if (home != kOut) {  // published by a region's kernels: one of its roots, in place
      const auto& r = v.regions[home];
      if (!region_root(v, root) || root.guard.id != r.pred.id || root.guard.width != r.pred.width || root.guard.unsign != r.pred.unsign
          || root.when_zero != r.neg) {
        note(home, i, "publishes another root");
      } else if (is_pending(root)) {
        note(home, i, "a root is pending");
      }
    }
    const auto look = [&](const Tape::Ref& x) {  // a root another region's kernels publish reads it
      if (const auto ra = region_of(x.id); ra != kOut && ra != home) {
        note(ra, i, "read outside");
      }
    };
    root_operands(v, root, look);
    if (root.guarded && is_pending(root)) {
      look(root.hold);
    }
  }
  std::vector<uint8_t> read_outside(nr, 0);  // an op of the view outside the region reads one of its ops
  for (uint32_t p = 0; p < n; ++p) {
    const auto mine = region_at[p];
    view_operands(t, v, v.order[p], [&](const Tape::Ref& x) {
      if (const auto ra = region_of(x.id); ra != kOut && ra != mine) {
        read_outside[ra] = 1;
      }
    });
  }
  for (uint32_t ri = 0; ri < nr; ++ri) {
    auto& r = v.regions[ri];
    if (r.begin >= r.end) {
      continue;
    }
    const auto fail = [&](const char* reason) {
      ++why[reason];
      return false;
    };
    const auto check = [&]() {
      if (own[ri] == 0) {
        return fail("not its own kernels");
      }
      if (root_why[ri] != nullptr) {
        return fail(root_why[ri]);
      }
      if (read_outside[ri] != 0) {
        return fail("read outside");
      }
      const auto& d = t.ops[r.pred.id];
      if (r.pred.width > 64 || d.width > 64 || d.width == 0) {
        return fail("wide predicate");
      }
      if (d.kind == Tape::K::input) {
        if (const auto it = kernels_of_loc.find(static_cast<size_t>(d.imm)); it != kernels_of_loc.end()) {
          for (const auto k : it->second) {
            if (k >= r.k_first && k < r.k_last) {
              return fail("predicate written inside");
            }
          }
        }
      } else if (Tape::is_free(d.kind) || v.pos[r.pred.id] == Tape::none || v.kernel_of(r.pred.id) >= r.k_first || v.spill[r.pred.id] == 0
                 || v.slot[r.pred.id] == Tape::none) {
        return fail("predicate not spilled before");
      }
      return true;
    };
    if (check()) {
      r.ok = true;
      for (size_t k = r.k_first; k <= r.k_last; ++k) {
        v.kguard[k] = static_cast<int32_t>(ri);
      }
    }
  }
  return why;
}

uint64_t mix_sig(uint64_t x) {
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

uint64_t combine_sig(uint64_t h, uint64_t v) { return mix_sig(h ^ mix_sig(v + 0x9e3779b97f4a7c15ULL)); }

void cut_kernels(const Tape& t, View& v, uint64_t target, bool gated) {
  const auto n = static_cast<uint32_t>(v.order.size());
  v.cut.clear();
  v.spill.assign(t.ops.size(), 0);
  const bool any_root = std::ranges::any_of(v.roots, [&](const Root& r) { return root_mode(v, r) != 0; });
  if (n == 0 && !any_root) {
    return;
  }
  absl::flat_hash_set<uint32_t> loop_tail;  // an op of a loop other than its last one: no cut after it
  for (const auto& [lb, le] : t.loops) {
    for (uint32_t j = lb; j < le; ++j) {
      loop_tail.insert(j);
    }
  }
  // Size is counted in machine words, not ops: an op on a 512-bit value is eight words of code.
  const auto size_of = [&](uint32_t id) { return op_size(t, id); };
  std::vector<uint64_t> size_to(n + 1, 0);  // words of code in order[0, p)
  for (uint32_t p = 0; p < n; ++p) {
    size_to[p + 1] = size_to[p] + size_of(v.order[p]);
  }
  // What a cut before order[p] costs: every value computed before p and read at or after it becomes
  // a store in one kernel and a load in another, per word. A depth-first order has natural seams
  // (between the cones of two results) where almost nothing is live; a cut in the middle of a cone
  // crosses everything that cone still holds (picorv32 cut blindly in two ran at half speed).
  std::vector<int64_t> crossing(n + 2, 0);
  {
    std::vector<uint32_t> last_use(t.ops.size(), 0);
    for (uint32_t p = 0; p < n; ++p) {
      view_operands(t, v, v.order[p], [&](const Tape::Ref& r) { last_use[r.id] = std::max(last_use[r.id], p); });
    }
    for (uint32_t p = 0; p < n; ++p) {
      const auto id = v.order[p];
      if (last_use[id] > p) {  // live across every cut in (p, last_use]
        crossing[p + 1] += static_cast<int64_t>(size_of(id));
        crossing[last_use[id] + 1] -= static_cast<int64_t>(size_of(id));
      }
    }
    for (uint32_t p = 1; p <= n; ++p) {
      crossing[p] += crossing[p - 1];
    }
  }
  // A view that fits in 4 x `target` is ONE kernel: a cut makes everything that crosses it
  // unconditional (what a kernel only needs under a condition it computes under that condition), and
  // on a small design that costs more than it saves -- picorv32 in two kernels executed 4,234
  // instructions a clock against 2,807 in one, at half the speed. A larger view is cut into kernels of
  // `target` to 2 x `target` words, each at the cheapest seam in that window; there small kernels win
  // twice (boom: 13 kernels 26.4k cycles/s and 7.8 s of LLVM, 55 kernels 35.0k and 1.7 s).
  v.size = size_to[n];
  v.cut.push_back(0);
  // A token region is always kernels of its own, whatever the size of the view.
  if (size_to[n] > 4 * target || !v.region_breaks.empty()) {
    std::vector<uint32_t> seg_breaks{0, n};
    for (const auto b : v.region_breaks) {
      if (b > 0 && b < n) {
        seg_breaks.push_back(b);
      }
    }
    std::ranges::sort(seg_breaks);
    seg_breaks.erase(std::unique(seg_breaks.begin(), seg_breaks.end()), seg_breaks.end());
    const size_t G = v.groups.size();
    if (G >= 2 && livehd::debug::env<"LHD_SIM_LNAST_NO_DEDUP_CUT">() == nullptr) {
      using K = Tape::K;
      const auto gbeg = [&](size_t g) { return v.groups[g].second; };
      const auto gend = [&](size_t g) { return g + 1 < G ? v.groups[g + 1].second : n; };

      std::vector<uint64_t> op_sig(t.ops.size(), 0);
      std::vector<uint64_t> group_sig(G, 0);
      absl::flat_hash_map<uint64_t, uint32_t> sig_freq;
      for (size_t g = 0; g < G; ++g) {
        const uint32_t gb = gbeg(g);
        const uint32_t ge = gend(g);
        uint64_t gsig = mix_sig((static_cast<uint64_t>(ge - gb) << 32) ^ (size_to[ge] - size_to[gb]));
        for (uint32_t p = gb; p < ge; ++p) {
          const uint32_t i = v.order[p];
          const auto& o = t.ops[i];
          uint64_t h
              = mix_sig((static_cast<uint64_t>(o.kind) << 40) ^ (static_cast<uint64_t>(o.bop) << 32) ^ (static_cast<uint64_t>(o.unsign) << 31) ^ o.width);
          switch (o.kind) {
            case K::count_bits     :
            case K::bitfield_insert:
            case K::sign_extend    :
            case K::loop_begin     :
            case K::loop_phi       :
            case K::loop_final     :
            case K::lane_get       :
            case K::lane_set       : h = combine_sig(h, o.imm); break;
            case K::array_read     :
            case K::array_write    :
            case K::array_clear    : h = combine_sig(h, (static_cast<uint64_t>(t.arrays[o.imm].bits) << 32) ^ t.arrays[o.imm].size); break;
            default                : break;
          }
          view_operands(t, v, i, [&](const Tape::Ref& r) {
            if (const auto fc = v.folded(r.id)) {
              h = combine_sig(h, (static_cast<uint64_t>(r.unsign) << 32) ^ r.width);
              h = combine_sig(h, *fc ^ 0x517cc1b727220a95ULL);
            } else {
              const auto& d = t.ops[r.id];
              if ((d.kind == K::constant || d.kind == K::constant_words) && o.kind != K::concat) {
                // Constants carry minimal bitwidths in LGraph (`1` is U1, `2` is U2):
                // normalize by sign and 64-bit limb count so constant-differing cones group together.
                h = combine_sig(h, 0x2222ULL ^ (static_cast<uint64_t>(d.unsign) << 32) ^ ((d.width + 63) / 64));
              } else {
                h = combine_sig(h, (static_cast<uint64_t>(r.unsign) << 32) ^ r.width);
                if (d.kind == K::input) {
                  h = combine_sig(h, 0x1111ULL ^ (static_cast<uint64_t>(d.unsign) << 32) ^ d.width);
                } else if (d.kind == K::constant || d.kind == K::constant_words) {
                  h = combine_sig(h, 0x2223ULL ^ (static_cast<uint64_t>(d.unsign) << 32) ^ d.width);
                } else if (v.pos[r.id] >= gb && v.pos[r.id] < ge) {
                  h = combine_sig(h, 0x3333ULL ^ (v.pos[r.id] - gb));
                } else {
                  h = combine_sig(h, 0x4444ULL ^ op_sig[r.id]);
                }
              }
            }
          });
          op_sig[i] = h;
          gsig = combine_sig(gsig, h);
        }
        group_sig[g] = gsig;
        ++sig_freq[gsig];
      }

      std::vector<uint8_t> is_shared(G, 0);
      uint64_t shared_words = 0;
      for (size_t g = 0; g < G; ++g) {
        if (sig_freq[group_sig[g]] >= 2) {
          is_shared[g] = 1;
          shared_words += size_to[gend(g)] - size_to[gbeg(g)];
        }
      }

      // Segment at divergent cones and instance-repetition boundaries when the
      // view carries repeated multi-cone blocks worth sharing across kernels.
      if (shared_words >= 2 * target) {
        const uint64_t min_run = std::max<uint64_t>(1, target / 4);
        const int64_t max_cross = static_cast<int64_t>(std::max<uint64_t>(4, target / 4));
        const auto can_cut = [&](uint32_t p) { return p > 0 && p < n && !loop_tail.contains(v.order[p - 1]) && crossing[p] <= max_cross; };

        struct Run {
          size_t begin, end;
          bool shared;
          bool substantive;
        };
        std::vector<Run> runs;
        for (size_t g = 0; g < G;) {
          size_t e = g + 1;
          while (e < G && is_shared[e] == is_shared[g]) {
            ++e;
          }
          const bool sh = is_shared[g] != 0;
          const bool sub = sh && (size_to[gend(e - 1)] - size_to[gbeg(g)] >= min_run);
          runs.push_back({g, e, sh, sub});
          g = e;
        }

        absl::flat_hash_set<uint64_t> sync_before, sync_after;
        for (size_t r = 0; r < runs.size(); ++r) {
          const auto& cur = runs[r];
          if (cur.substantive) {
            if (r > 0 && can_cut(gbeg(cur.begin))) {
              seg_breaks.push_back(gbeg(cur.begin));
              sync_before.insert(group_sig[cur.begin]);
            }
            if (r + 1 < runs.size() && can_cut(gend(cur.end - 1))) {
              seg_breaks.push_back(gend(cur.end - 1));
              sync_after.insert(group_sig[cur.end - 1]);
            }
            absl::flat_hash_set<uint64_t> epoch_sigs;
            uint32_t epoch_pos = gbeg(cur.begin);
            for (size_t g = cur.begin; g < cur.end; ++g) {
              const uint32_t gp = gbeg(g);
              if (epoch_sigs.contains(group_sig[g]) && size_to[gp] - size_to[epoch_pos] >= min_run && can_cut(gp)) {
                seg_breaks.push_back(gp);
                epoch_sigs.clear();
                epoch_pos = gp;
              }
              epoch_sigs.insert(group_sig[g]);
            }
          }
        }

        std::ranges::sort(seg_breaks);
        seg_breaks.erase(std::unique(seg_breaks.begin(), seg_breaks.end()), seg_breaks.end());

        if (!sync_before.empty() || !sync_after.empty()) {
          std::vector<uint32_t> synced;
          size_t seg_idx = 0;
          uint32_t last_b = 0;
          for (size_t g = 1; g < G; ++g) {
            const uint32_t gp = gbeg(g);
            while (seg_idx + 1 < seg_breaks.size() && seg_breaks[seg_idx + 1] <= gp) {
              ++seg_idx;
              last_b = seg_breaks[seg_idx];
            }
            const uint32_t seg_end = seg_breaks[std::min(seg_idx + 1, seg_breaks.size() - 1)];
            if (gp == last_b || gp == seg_end || !is_shared[g]) {
              continue;
            }
            const bool want = sync_before.contains(group_sig[g]) || (is_shared[g - 1] != 0 && sync_after.contains(group_sig[g - 1]));
            if (want && can_cut(gp) && size_to[gp] - size_to[last_b] >= min_run && size_to[seg_end] - size_to[gp] >= min_run) {
              synced.push_back(gp);
              last_b = gp;
            }
          }
          seg_breaks.insert(seg_breaks.end(), synced.begin(), synced.end());
          std::ranges::sort(seg_breaks);
          seg_breaks.erase(std::unique(seg_breaks.begin(), seg_breaks.end()), seg_breaks.end());
        }
      }
    }

    for (size_t s = 0; s + 1 < seg_breaks.size(); ++s) {
      const uint32_t seg_end = seg_breaks[s + 1];
      for (uint32_t start = seg_breaks[s]; size_to[seg_end] - size_to[start] > 2 * target;) {
        uint32_t best = seg_end;
        for (uint32_t p = start + 1; p < seg_end && size_to[p] - size_to[start] <= 2 * target; ++p) {
          if (size_to[p] - size_to[start] < target || loop_tail.contains(v.order[p - 1])) {
            continue;
          }
          if (best == seg_end || crossing[p] < crossing[best]) {
            best = p;
          }
        }
        if (best == seg_end) {  // one loop larger than the window: cut right after it
          for (uint32_t p = start + 1; p < seg_end; ++p) {
            if (size_to[p] - size_to[start] >= target && !loop_tail.contains(v.order[p - 1])) {
              best = p;
              break;
            }
          }
          if (best == seg_end) {
            break;
          }
        }
        v.cut.push_back(best);
        start = best;
      }
      if (seg_end < n) {
        v.cut.push_back(seg_end);
      }
    }
  }
  v.cut.push_back(n);
  // A result that computes nothing -- a register taking another register's value (a pipeline stage),
  // an input or a constant -- belongs to no kernel's logic. Left to kernel 0 (below) they all pile up
  // there: boom has 1,500, one block of stores and compares that took as long to compile as forty
  // other kernels and that ran every clock. Gated, they get kernels of their own, in recorded order
  // (a module's registers together), ahead of the others so the registers they read can still be
  // written in place by the kernels behind them.
  const auto copies = [&](const Root& root) {
    bool any = false, computed = false;
    root_operands(v, root, [&](const Tape::Ref& r) {
      any = true;
      computed = computed || (!Tape::is_free(t.ops[r.id].kind) && !v.folded(r.id));
    });
    return any && !computed;
  };
  size_t copy_kernels = 0;
  if (gated) {
    uint64_t words = 0;
    for (const auto& root : v.roots) {
      words += copies(root) ? std::max<uint64_t>(1, (root.value.width + 63) / 64) : 0;
    }
    if (words > target) {
      copy_kernels = static_cast<size_t>((words + target - 1) / target);
      v.cut.insert(v.cut.begin(), copy_kernels, 0);  // empty op ranges: an op at position 0 is the first real kernel's
    }
  }
  // A value crosses kernels through a state word: mark what another kernel of this view reads.
  for (uint32_t p = 0; p < n; ++p) {
    const auto i = v.order[p];
    const auto mine = v.kernel_of(i);
    view_operands(t, v, i, [&](const Tape::Ref& r) {
      if (!Tape::is_free(t.ops[r.id].kind) && v.kernel_of(r.id) != mine) {
        v.spill[r.id] = 1;
      }
    });
  }
  // A result is published by the last kernel that computes one of its operands; the others cross.
  std::vector<uint8_t> is_copy(v.roots.size(), 0);
  if (copy_kernels != 0) {
    // A register is written in place only when nothing reads it in a later kernel, so along a chain
    // of copies (a shift register: c' = b, b' = a) the reader goes first: c, then b.
    absl::flat_hash_map<size_t, std::vector<uint32_t>> read_by;  // state location -> the copies reading it
    for (uint32_t i = 0; i < v.roots.size(); ++i) {
      if (copies(v.roots[i])) {
        is_copy[i] = 1;
        root_operands(v, v.roots[i], [&](const Tape::Ref& r) {
          if (t.ops[r.id].kind == Tape::K::input) {
            read_by[static_cast<size_t>(t.ops[r.id].imm)].push_back(i);
          }
        });
      }
    }
    std::vector<uint8_t> seen(v.roots.size(), 0);
    std::vector<std::pair<uint32_t, size_t>> stack;  // (root, next reader to visit)
    uint64_t copied = 0;
    const auto place = [&](uint32_t i) {
      v.roots[i].kernel = std::min<size_t>(copy_kernels - 1, static_cast<size_t>(copied / target));
      copied += std::max<uint64_t>(1, (v.roots[i].value.width + 63) / 64);
    };
    for (uint32_t first = 0; first < v.roots.size(); ++first) {
      if (is_copy[first] == 0 || seen[first] != 0) {
        continue;
      }
      seen[first] = 1;
      stack.emplace_back(first, 0);
      while (!stack.empty()) {
        auto& [i, next] = stack.back();
        const auto home = v.roots[i].home != Tape::none ? v.roots[i].home : v.roots[i].loc;
        const auto it = read_by.find(home);
        if (it != read_by.end() && next < it->second.size()) {
          const auto reader = it->second[next++];
          if (seen[reader] == 0) {
            seen[reader] = 1;
            stack.emplace_back(reader, 0);
          }
          continue;
        }
        place(i);
        stack.pop_back();
      }
    }
  }
  for (uint32_t index = 0; index < v.roots.size(); ++index) {
    auto& root = v.roots[index];
    if (is_copy[index] != 0) {
      continue;
    }
    root.kernel = 0;
    root_operands(v, root, [&](const Tape::Ref& r) { root.kernel = std::max(root.kernel, v.kernel_of(r.id)); });
    root_operands(v, root, [&](const Tape::Ref& r) {
      if (!Tape::is_free(t.ops[r.id].kind) && v.kernel_of(r.id) != root.kernel) {
        v.spill[r.id] = 1;
      }
    });
  }
}

// Identify structurally matching kernels whose literal constants differ across
// occurrences (e.g. tile/hart IDs, router coordinates, MMIO masks) so ONLY the
// varying constant slots are emitted through `bind_constant`, leaving identical
// constants untouched as LLVM ConstantInts.
void plan_constant_bindings(const Tape& t, std::vector<Kernel_job>& jobs) {
  if (jobs.size() < 2 || livehd::debug::env<"LHD_SIM_LNAST_NO_CONST_BIND">() != nullptr) {
    return;
  }
  using K = Tape::K;
  struct Const_slot {
    uint32_t op_id = 0;
    size_t offset = 0;
    size_t count = 0;
    uint32_t width = 0;
  };
  struct Job_consts {
    std::vector<Const_slot> slots;
    std::vector<uint64_t> words;
  };
  using Shape_key = std::tuple<uint64_t, uint64_t, size_t, size_t>;
  std::vector<Job_consts> per_job(jobs.size());
  absl::flat_hash_map<Shape_key, std::vector<size_t>> buckets;

  const auto mask_word = [](uint64_t v, uint32_t bits) { return bits == 0 ? 0ULL : (bits >= 64 ? v : (v & ((uint64_t{1} << bits) - 1))); };
  const auto extend_word = [&](uint64_t v, uint32_t bits, bool unsign) {
    uint64_t m = mask_word(v, bits);
    if (!unsign && bits > 0 && bits < 64 && ((m >> (bits - 1)) & 1) != 0) {
      m |= ~((uint64_t{1} << bits) - 1);
    }
    return m;
  };

  for (size_t j = 0; j < jobs.size(); ++j) {
    const auto& job = jobs[j];
    const View& v = *job.view;
    const auto here = [&](uint32_t id) { return v.pos[id] != Tape::none && v.pos[id] >= job.begin && v.pos[id] < job.end; };

    absl::flat_hash_set<uint32_t> fixed_consts;
    absl::flat_hash_set<uint32_t> exact_width_consts;
    for (uint32_t p = job.begin; p < job.end; ++p) {
      const auto& o = t.ops[v.order[p]];
      if (o.kind == K::array_clear && o.b.id != Tape::none) {
        fixed_consts.insert(o.b.id);
      } else if (o.kind == K::binary && (static_cast<Op>(o.bop) == Op::shl || static_cast<Op>(o.bop) == Op::lshr || static_cast<Op>(o.bop) == Op::ashr)
                 && std::max(o.a.width, o.width) > 4096) {
        fixed_consts.insert(o.b.id);
      } else if (o.kind == K::binary && static_cast<Op>(o.bop) == Op::lshr && !t.ops[o.a.id].unsign) {
        fixed_consts.insert(o.a.id);
      } else if (o.kind == K::concat || o.kind == K::loop_begin || o.kind == K::loop_end || o.kind == K::array_write || o.kind == K::lane_set
                 || o.kind == K::count_bits || o.kind == K::sign_extend) {
        view_operands(t, v, v.order[p], [&](const Tape::Ref& r) { exact_width_consts.insert(r.id); });
      }
      view_operands(t, v, v.order[p], [&](const Tape::Ref& r) {
        if (r.width != t.ops[r.id].width || r.unsign != t.ops[r.id].unsign) {
          exact_width_consts.insert(r.id);
        }
      });
    }
    for (const auto* root : v.published[job.index]) {
      root_operands(v, *root, [&](const Tape::Ref& r) { exact_width_consts.insert(r.id); });
      if (root->guarded && root->loc != root->home && root_mode(v, *root) == 2) {
        exact_width_consts.insert(root->hold.id);
      }
    }

    uint64_t h0 = mix_sig(static_cast<uint64_t>(v.level + 2));
    uint64_t h1 = mix_sig(0x7f4a7c159e3779b9ULL ^ static_cast<uint64_t>(v.level + 2));
    const auto mix = [&](uint64_t x) {
      h0 = combine_sig(h0, x);
      h1 = combine_sig(h1, x ^ 0xa0761d6478bd642fULL);
    };

    absl::flat_hash_map<uint32_t, uint32_t> op_num;
    absl::flat_hash_map<uint32_t, uint32_t> const_num;
    auto& jc = per_job[j];

    const auto push_const_limbs = [&](uint32_t id, const Tape::Op& d) {
      const size_t start = jc.words.size();
      const size_t limb_count = std::max<size_t>(1, (d.width + 63) / 64);
      uint64_t sign_fill = 0;
      for (size_t w = 0; w < limb_count; ++w) {
        uint64_t raw = 0;
        if (d.kind == K::constant) {
          raw = w == 0 ? d.imm : sign_fill;
        } else if (w < d.n) {
          raw = t.words[d.x + w];
        } else {
          raw = sign_fill;
        }
        const uint32_t rem = w + 1 == limb_count && d.width % 64 != 0 ? d.width % 64 : 64;
        const uint64_t word = w + 1 == limb_count ? extend_word(raw, rem, d.unsign) : raw;
        if (w + 1 == limb_count && !d.unsign && ((word >> 63) & 1) != 0) {
          sign_fill = ~uint64_t{0};
        }
        jc.words.push_back(word);
      }
      jc.slots.push_back({id, start, limb_count, d.width});
    };

    const auto hash_ref = [&](const Tape::Ref& r) {
      const auto& d = t.ops[r.id];
      if ((d.kind == K::constant || d.kind == K::constant_words) && d.width != 0 && !fixed_consts.contains(r.id)) {
        auto [it, added] = const_num.try_emplace(r.id, static_cast<uint32_t>(const_num.size() + 1));
        if (added) {
          push_const_limbs(r.id, d);
        }
        const uint64_t w_key = exact_width_consts.contains(r.id) ? d.width : static_cast<uint64_t>((d.width + 63) / 64);
        mix((static_cast<uint64_t>(r.unsign) << 32) ^ (exact_width_consts.contains(r.id) ? r.width : 0u));
        mix((uint64_t{2} << 48) ^ (static_cast<uint64_t>(exact_width_consts.contains(r.id)) << 47) ^ (static_cast<uint64_t>(d.unsign) << 33) ^ (w_key << 16)
            ^ it->second);
        return;
      }
      if (const auto fc = v.folded(r.id)) {
        mix((static_cast<uint64_t>(r.unsign) << 32) ^ r.width);
        mix(1);
        mix(*fc);
        return;
      }
      mix((static_cast<uint64_t>(r.unsign) << 32) ^ r.width);
      if (d.kind == K::constant) {
        mix(3);
        mix((static_cast<uint64_t>(d.unsign) << 32) ^ d.width);
        mix(mask_word(d.imm, d.width));
        return;
      }
      if (d.kind == K::constant_words) {
        mix(4);
        mix((static_cast<uint64_t>(d.unsign) << 32) ^ d.width);
        for (uint32_t w = 0; w < d.n; ++w) {
          mix(t.words[d.x + w]);
        }
        return;
      }
      auto [it, added] = op_num.try_emplace(r.id, static_cast<uint32_t>(op_num.size() + 1));
      (void)added;
      mix((uint64_t{5} << 48) ^ (static_cast<uint64_t>(here(r.id)) << 40) ^ (static_cast<uint64_t>(d.kind == K::input) << 39)
          ^ (static_cast<uint64_t>(d.unsign) << 38) ^ (static_cast<uint64_t>(d.width) << 16) ^ it->second);
    };

    for (uint32_t p = job.begin; p < job.end; ++p) {
      const uint32_t i = v.order[p];
      const auto& o = t.ops[i];
      if (o.kind != K::array_write && o.kind != K::array_clear && v.folded(i)) {
        continue;
      }
      auto [it, added] = op_num.try_emplace(i, static_cast<uint32_t>(op_num.size() + 1));
      (void)added;
      mix((static_cast<uint64_t>(o.kind) << 40) ^ (static_cast<uint64_t>(o.bop) << 32) ^ (static_cast<uint64_t>(o.unsign) << 31) ^ o.width);
      mix(it->second);
      switch (o.kind) {
        case K::count_bits     :
        case K::bitfield_insert:
        case K::sign_extend    :
        case K::loop_phi       :
        case K::loop_final     :
        case K::lane_get       :
        case K::lane_set       : mix(o.imm); break;
        case K::loop_begin:
          mix(o.imm);
          mix(t.words[o.c.id]);
          mix(o.n);
          break;
        case K::array_read :
        case K::array_write:
        case K::array_clear:
          mix(t.arrays[o.imm].bits);
          mix(t.arrays[o.imm].size);
          break;
        default: break;
      }
      view_operands(t, v, i, hash_ref);
    }
    for (const auto* root : v.published[job.index]) {
      const int mode = root_mode(v, *root);
      mix((static_cast<uint64_t>(mode) << 40) ^ (static_cast<uint64_t>(root->guarded) << 39) ^ (static_cast<uint64_t>(root->when_zero) << 38)
          ^ (static_cast<uint64_t>(root->loc == root->home) << 37) ^ (static_cast<uint64_t>(is_pending(*root)) << 36)
          ^ (static_cast<uint64_t>(root->value.unsign) << 35) ^ root->value.width);
      root_operands(v, *root, hash_ref);
      if (root->guarded && root->loc != root->home && mode == 2) {
        hash_ref(root->hold);
      }
    }
    if (!jc.slots.empty()) {
      buckets[{h0, h1, jc.slots.size(), jc.words.size()}].push_back(j);
    }
  }

  for (const auto& [key, members] : buckets) {
    (void)key;
    if (members.size() < 2) {
      continue;
    }
    const auto& first = per_job[members.front()];
    for (size_t s = 0; s < first.slots.size(); ++s) {
      const size_t off = first.slots[s].offset;
      const size_t cnt = first.slots[s].count;
      uint32_t max_w = first.slots[s].width;
      uint32_t min_w = first.slots[s].width;
      bool varies = false;
      for (size_t m = 1; m < members.size(); ++m) {
        const auto& other = per_job[members[m]];
        max_w = std::max(max_w, other.slots[s].width);
        min_w = std::min(min_w, other.slots[s].width);
        if (other.slots[s].offset != off || other.slots[s].count != cnt) {
          varies = true;
          continue;
        }
        for (size_t w = 0; w < cnt; ++w) {
          if (other.words[off + w] != first.words[off + w]) {
            varies = true;
            break;
          }
        }
      }
      if (varies || min_w != max_w) {
        for (const size_t idx : members) {
          jobs[idx].bind_consts.emplace(per_job[idx].slots[s].op_id, max_w);
        }
      }
    }
  }
}

// Replay one scheduled slice and separate its executable shape from its state bindings.
void build_kernel(const Tape& t, const Kernel_job& job, const Activity& gate, size_t words, std::string& bitcode, Cgen_llvm::Kernel_binding& binding) {
  const View& v = *job.view;
  const auto& slot = v.slot;
  const auto self = static_cast<uint32_t>(v.first_bit + job.index);
  using K = Tape::K;
  const auto here = [&](uint32_t id) { return v.pos[id] != Tape::none && v.pos[id] >= job.begin && v.pos[id] < job.end; };

  // A token-region kernel runs only while its predicate holds (qualify_regions, edge_guards): its roots
  // under that predicate are plain stores (no branch), and the predicate reads as the constant it is implied to be.
  const Region* region = job.index < v.kguard.size() && v.kguard[job.index] >= 0 ? &v.regions[static_cast<size_t>(v.kguard[job.index])] : nullptr;
  const auto assumed = [&](const Root& root) {
    return region != nullptr && root.guarded && root_mode(v, root) == 2 && root.guard.id == region->pred.id && root.guard.width == region->pred.width
           && root.guard.unsign == region->pred.unsign && root.when_zero == region->neg;
  };
  std::vector<Cgen_llvm::State_input> layout;
  absl::flat_hash_map<uint32_t, size_t> in_index;
  const auto need = [&](uint32_t id) {
    const auto& d = t.ops[id];
    if (d.kind == K::input) {
      if (in_index.try_emplace(id, layout.size()).second) {
        layout.push_back({t.locs[d.imm], d.width, d.unsign, 0});
      }
    } else if (!Tape::is_free(d.kind) && !here(id) && !v.folded(id)) {
      if (in_index.try_emplace(id, layout.size()).second) {
        if (slot[id] == Tape::none) {
          bail("internal: a value crosses kernels without a state word");
        }
        const int byte = t.spill_byte[slot[id]];
        layout.push_back({t.locs[slot[id]], d.width, d.unsign, byte < 0 ? 0u : static_cast<unsigned>(byte * 8)});
      }
    }
  };
  kernel_operands(t, v, job.index, job.begin, job.end, need);

  Cgen_llvm k(job.name, Cgen_llvm::State_layout{words, layout, !gate.on});
  absl::flat_hash_map<uint32_t, V> map;
  absl::flat_hash_map<uint64_t, size_t> arrays;
  absl::flat_hash_map<uint32_t, size_t> lane_buffer;  // op -> the buffer holding its value (a buffered loop carry)
  absl::flat_hash_map<uint32_t, size_t> read_buffer;  // op -> a copy of it made ahead of a loop that reads its lanes
  // op -> the buffer holding its value: a lane vector built one write at a time outside loops (see K::lane_set). Kept
  // apart from lane_buffer, whose entries are loop carries that the lane writes of their loop update in place.
  absl::flat_hash_map<uint32_t, size_t> chain_buffer;
  for (const auto& [id, index] : in_index) {
    map[id] = k.input(index);
  }
  if (region != nullptr) {  // The predicate, read whole: zero (when zero) or a one-bit one
    const auto& d = t.ops[region->pred.id];
    if (in_index.contains(region->pred.id) && region->pred.width == d.width && (region->neg || d.width == 1)) {
      map[region->pred.id] = k.constant(d.width, region->neg ? 0 : 1, d.unsign);
    }
  }
  const auto val = [&](const Tape::Ref& r) {
    auto it = map.find(r.id);
    if (it == map.end()) {
      const auto& d = t.ops[r.id];
      V made;
      if (auto lb = chain_buffer.find(r.id); lb != chain_buffer.end()) {
        // a lane vector kept in its buffer: the whole value only when something needs it as a value
        made = k.lane_buffer_load(lb->second, d.width, d.unsign);
      } else if (d.kind == K::constant) {
        if (const auto bc = job.bind_consts.find(r.id); bc != job.bind_consts.end()) {
          uint64_t val64 = d.width >= 64 ? d.imm : (d.imm & ((uint64_t{1} << d.width) - 1));
          if (!d.unsign && d.width > 0 && d.width < 64 && ((val64 >> (d.width - 1)) & 1) != 0) {
            val64 |= ~((uint64_t{1} << d.width) - 1);
          }
          made = k.bind_constant(bc->second, val64, d.unsign);
        } else {
          made = k.constant(d.width, d.imm, d.unsign);
        }
      } else if (d.kind == K::constant_words) {
        std::vector<uint64_t> cw(t.words.begin() + d.x, t.words.begin() + d.x + d.n);
        if (const auto bc = job.bind_consts.find(r.id); bc != job.bind_consts.end()) {
          const size_t limbs = std::max<size_t>(1, (bc->second + 63) / 64);
          cw.resize(limbs, 0);
          if (!d.unsign && d.width > 0 && d.width < bc->second) {
            const size_t sign_w = (d.width - 1) / 64;
            const uint32_t sign_b = (d.width - 1) % 64;
            if (((cw[sign_w] >> sign_b) & 1) != 0) {
              if (sign_b < 63) {
                cw[sign_w] |= ~((uint64_t{1} << (sign_b + 1)) - 1);
              }
              for (size_t w = sign_w + 1; w < limbs; ++w) {
                cw[w] = ~uint64_t{0};
              }
            }
          }
          made = k.bind_constant_words(bc->second, cw, d.unsign);
        } else {
          made = k.constant_words(d.width, cw, d.unsign);
        }
      } else if (auto c = v.folded(r.id)) {  // a constant in this view (the clock, and what it decides)
        made = k.constant(d.width, *c, d.unsign);
      } else {
        bail(std::format("internal: a value is read before its definition (op {}, kind {}, width {})", r.id, static_cast<int>(d.kind), d.width));
      }
      it = map.emplace(r.id, made).first;
    }
    // An aliased reference can view fewer bits than the mapped kernel input.
    // Materialize that width before it becomes an operand or a loop carry.
    if (r.width == 0) {
      return V{it->second.id, 0, r.unsign};  // a zero-width view, as before
    }
    if (const auto bc = job.bind_consts.find(r.id); bc != job.bind_consts.end() && r.width == t.ops[r.id].width && r.unsign == t.ops[r.id].unsign) {
      return it->second;
    }
    const auto value = k.resize(it->second, r.width, r.unsign);
    if (value.width == 0) {
      bail(std::format("internal: invalid reference to tape op {} ({}, mapped width {}, requested width {})", r.id, static_cast<unsigned>(t.ops[r.id].kind),
                       it->second.width, r.width));
    }
    return value;
  };
  const auto array_of = [&](uint64_t index) {
    auto it = arrays.find(index);
    if (it == arrays.end()) {
      const auto& a = t.arrays[index];
      it = arrays.emplace(index, k.array_create_in_state(a.bits, a.size, t.locs[a.loc])).first;
    }
    return it->second;
  };
  const auto made = [&](uint32_t id, V value) {
    if (value.width == 0) {
      bail(std::format("internal: LLVM lowering of op {} failed", id));
    }
    map[id] = value;
  };
  std::string error;
  const bool late_publish = livehd::debug::env<"LHD_SIM_LNAST_LATE_PUBLISH">() != nullptr;  // named
  const bool immediate = !gate.on && !late_publish;
  const auto store_spill = [&](uint32_t i) {
    if (v.spill[i] != 0 && !v.folded(i)) {
      const auto& d = t.ops[i];
      auto marks = gate.marks(slot[i], self);
      // A region kernel's spill is read only by the region's later kernels, which are nobody's
      // readers: no marks, so it is stored right away even when gated (not kept live to the end of the kernel).
      const bool now = immediate || (region != nullptr && marks.empty() && !late_publish);
      if (!k.add_state_output(t.locs[slot[i]], t.locs[slot[i]], val(Tape::Ref{i, d.width, d.unsign}), marks, error, t.spill_byte[slot[i]], now)) {
        bail("kernel boundary value: " + error);
      }
    }
  };
  const auto publish = [&](const Root* root, bool now) {
    const auto word = t.locs[root->loc];
    const auto mode = assumed(*root) ? 1 : root_mode(v, *root);  // 1 under the region's predicate
    bool ok = false;
    // What changes is the register (at the commit, when the value goes to a pending word first).
    const auto changes = is_pending(*root) ? root->home : root->loc;
    const auto was = t.locs[changes];
    const auto marks = gate.marks(changes, self, is_pending(*root));
    // A register that becomes itself with one lane replaced (`r#[p..+len] = x`, a packed vector used as an array)
    // stores that lane in place; the whole-value copy is the cost of a packed register against an array.
    const Tape::Op* lane = nullptr;
    {
      const auto id = root->guarded ? root->data.id : root->value.id;
      const auto& d = t.ops[id];
      // (its operands exist only in the kernel that computes the write)
      if (here(id) && marks.empty() && root->loc == root->home && root->q != Tape::none && d.kind == K::lane_set && d.a.id == root->q
          && d.width == root->value.width && livehd::debug::env<"LHD_SIM_LNAST_NO_LANE_STORE">() == nullptr) {
        lane = &d;
      }
    }
    if (lane != nullptr && (!root->guarded || mode == 1 || root->loc == root->home)) {
      ok = k.add_state_lane_if(!root->guarded || mode == 1 ? V{} : val(root->guard), root->when_zero, word, lane->width, val(lane->b),
                               static_cast<uint32_t>(lane->imm), val(lane->c), error);
    } else if (!root->guarded) {
      ok = k.add_state_output(word, was, val(root->value), marks, error, -1, now);
    } else if (mode == 1) {  // the guard is a constant that is on
      ok = k.add_state_output(word, was, k.resize(val(root->data), root->value.width, root->value.unsign), marks, error, -1, now);
    } else if (root->loc == root->home) {
      ok = k.add_state_output_if(val(root->guard), root->when_zero, word, k.resize(val(root->data), root->value.width, root->value.unsign), error, marks, now);
    } else {
      const V keep = val(root->hold), data = val(root->data);
      ok = k.add_state_output(word, was,
                              k.mux(val(root->guard), root->when_zero ? data : keep, root->when_zero ? keep : data, root->value.width, root->value.unsign),
                              marks, error, -1, now);
    }
    if (!ok) {
      bail("state output: " + error);
    }
  };
  // Early publication. A result stored where it is computed keeps no live range across the rest of the kernel
  // (a 10,000-word kernel otherwise holds thousands of next-state values until its last line: more than half of
  // the machine code was spill traffic). A register is written in place, so a store may only precede no read of
  // the same words in this kernel: no later op reads them (the loads are made where they are first used) and no
  // other result of the kernel reads or writes them (a chain of copies keeps its order, at the end).
  absl::flat_hash_set<const Root*> early_done;
  std::vector<std::vector<const Root*>> early_at(job.end - job.begin);
  if (immediate) {
    const auto words_of = [&](size_t word, uint32_t bits) { return std::pair<size_t, size_t>{word, std::max<size_t>(1, (bits + 63) / 64)}; };
    absl::flat_hash_map<size_t, uint32_t> last_read;    // state word -> last position of an op reading it
    absl::flat_hash_map<size_t, uint32_t> root_reads;   // state word -> reads by the results of this kernel
    absl::flat_hash_map<size_t, uint32_t> root_writes;  // state word -> results of this kernel storing there
    const auto input_range = [&](const Tape::Ref& r, auto&& fn) {
      const auto& d = t.ops[r.id];
      if (d.kind == K::input) {
        const auto [w0, n] = words_of(t.locs[d.imm], d.width);
        for (size_t w = w0; w < w0 + n; ++w) {
          fn(w);
        }
      }
    };
    for (uint32_t p = job.begin; p < job.end; ++p) {
      view_operands(t, v, v.order[p], [&](const Tape::Ref& r) { input_range(r, [&](size_t w) { last_read[w] = p; }); });
    }
    for (const auto* root : v.published[job.index]) {
      root_operands(v, *root, [&](const Tape::Ref& r) { input_range(r, [&](size_t w) { ++root_reads[w]; }); });
      if (root->guarded && root->loc != root->home && root_mode(v, *root) == 2) {
        input_range(root->hold, [&](size_t w) { ++root_reads[w]; });
      }
      const auto [w0, n] = words_of(t.locs[root->loc], root->value.width);
      for (size_t w = w0; w < w0 + n; ++w) {
        ++root_writes[w];
      }
    }
    for (const auto* root : v.published[job.index]) {
      std::optional<uint32_t> ready;
      bool usable = true;
      root_operands(v, *root, [&](const Tape::Ref& r) {
        if (here(r.id) && !v.folded(r.id) && !Tape::is_free(t.ops[r.id].kind)) {
          ready = std::max(ready.value_or(0), v.pos[r.id]);
        }
      });
      if (root->guarded && root->loc != root->home && root_mode(v, *root) == 2 && t.ops[root->hold.id].kind != K::input) {
        usable = false;  // keep the order of what is read at publication
      }
      if (!ready || !usable) {
        continue;
      }
      const auto [w0, n] = words_of(t.locs[root->loc], root->value.width);
      for (size_t w = w0; w < w0 + n && usable; ++w) {
        const auto lr = last_read.find(w);
        const auto rr = root_reads.find(w);
        const auto rw = root_writes.find(w);
        usable = (lr == last_read.end() || lr->second <= *ready) && rr == root_reads.end() && rw != root_writes.end() && rw->second == 1;
      }
      if (usable) {
        early_at[*ready - job.begin].push_back(root);
        early_done.insert(root);
      }
    }
  }
  absl::flat_hash_set<uint32_t> pinned;  // ops this kernel's results read when they are published
  for (const auto* root : v.published[job.index]) {
    for (const auto id : {root->value.id, root->data.id, root->guard.id, root->hold.id}) {
      if (id != Tape::none) {
        pinned.insert(id);
      }
    }
  }
  std::vector<uint32_t> held_spills;  // values defined inside a native loop: stored once it is closed
  int loop_depth = 0;
  uint32_t flushed = job.begin;
  const auto after_op = [&](uint32_t p, uint32_t i) {
    if (loop_depth != 0) {
      held_spills.push_back(i);
      return;
    }
    for (const auto held : held_spills) {
      store_spill(held);
    }
    held_spills.clear();
    store_spill(i);
    for (; flushed <= p; ++flushed) {  // results whose value became available inside a loop too
      for (const auto* root : early_at[flushed - job.begin]) {
        publish(root, true);
      }
    }
  };
  for (uint32_t p = job.begin; p < job.end; ++p) {
    const auto i = v.order[p];
    const auto& o = t.ops[i];
    if (o.kind != K::array_write && o.kind != K::array_clear && v.folded(i)) {
      continue;  // a constant in this view: made on demand
    }
    switch (o.kind) {
      case K::input         :
      case K::constant      :
      case K::constant_words:
      case K::clock         : break;  // on demand
      case K::resize        : made(i, k.resize(val(o.a), o.width, o.unsign)); break;
      case K::concat        : {
        std::vector<V> lanes;
        for (uint32_t j = 0; j < o.n; ++j) {
          lanes.push_back(val(t.refs[o.x + j]));
        }
        made(i, k.concat(lanes));
        break;
      }
      case K::unary_not : made(i, k.unary_not(val(o.a), o.width, o.unsign)); break;
      case K::reduce_or : made(i, k.reduce_or(val(o.a), o.width, o.unsign)); break;
      case K::count_bits: made(i, k.count_bits(val(o.a), static_cast<uint32_t>(o.imm), o.width, o.bop != 0)); break;
      case K::bitfield_insert:
        made(i, k.bitfield_insert(val(o.a), val(o.b), static_cast<uint32_t>(o.imm), static_cast<uint32_t>(o.imm >> 32), o.width, o.unsign));
        break;
      case K::sign_extend: made(i, k.sign_extend_from(val(o.a), static_cast<uint32_t>(o.imm), o.width, o.unsign)); break;
      case K::binary     : made(i, k.binary(static_cast<Op>(o.bop), val(o.a), val(o.b), o.width, o.unsign)); break;
      case K::mux:
        if (auto sel = v.folded(o.a.id)) {
          made(i, k.resize(val(*sel != 0 ? o.c : o.b), o.width, o.unsign));
        } else {
          made(i, k.mux(val(o.a), val(o.b), val(o.c), o.width, o.unsign));
        }
        break;
      case K::latch:
        // closed in this view: the held value; open: the data; else whichever the enable says
        if (auto en = v.folded(o.a.id)) {
          made(i, k.resize(val(*en != 0 ? o.b : o.c), o.width, o.unsign));
        } else {
          made(i, k.mux(val(o.a), val(o.c), val(o.b), o.width, o.unsign));
        }
        break;
      case K::wire      : made(i, k.resize(val(o.a), o.width, o.unsign)); break;
      case K::array_read: made(i, k.array_read(array_of(o.imm), val(o.a), o.width, o.unsign)); break;
      case K::array_write:
        if (!k.array_write(array_of(o.imm), val(o.a), val(o.b), val(o.c), gate.array_marks(o.imm, self))) {
          bail("memory write");
        }
        break;
      case K::array_clear:
        if (o.b.id != Tape::none) {
          // A constant image (the usual case: a declared initializer) is one table copied on reset, linear
          // in the memory; shifting one size*bits constant per entry was quadratic.
          const auto& img = t.ops[o.b.id];
          if (img.kind == K::constant_words || img.kind == K::constant) {
            const auto& a = t.arrays[o.imm];
            const std::vector<uint64_t> packed
                = img.kind == K::constant ? std::vector<uint64_t>{img.imm} : std::vector<uint64_t>(t.words.begin() + img.x, t.words.begin() + img.x + img.n);
            if (!k.array_load_words_if(array_of(o.imm), val(o.a), Cgen_llvm::array_state_image(a.bits, a.size, packed), gate.array_marks(o.imm, self))) {
              bail("memory reset");
            }
          } else if (!k.array_load_if(array_of(o.imm), val(o.a), val(o.b), gate.array_marks(o.imm, self))) {
            bail("memory reset");
          }
        } else if (!k.array_clear_if(array_of(o.imm), val(o.a), gate.array_marks(o.imm, self))) {
          bail("memory reset");
        }
        break;
      case K::loop_begin: {
        // Array base pointers must dominate the body and what follows it (a loop is emitted whole,
        // in recorded order, so its ops follow here until its loop_end).
        std::vector<uint32_t> lane_sources;  // wide values the body reads lanes of and that exist before the loop
        for (uint32_t q = p; q < job.end && !(t.ops[v.order[q]].kind == K::loop_end && t.ops[v.order[q]].a.id == i); ++q) {
          const auto& body = t.ops[v.order[q]];
          if (body.kind == K::array_read || body.kind == K::array_write || body.kind == K::array_clear) {
            (void)array_of(body.imm);
          }
          if (body.kind == K::lane_get && map.contains(body.a.id) && t.ops[body.a.id].kind != K::input && !lane_buffer.contains(body.a.id)
              && !read_buffer.contains(body.a.id) && !chain_buffer.contains(body.a.id)) {
            lane_sources.push_back(body.a.id);
            read_buffer[body.a.id] = 0;
          }
          // A lane vector kept in its buffer (chain_buffer) that the body reads as a value: loaded here, ahead of the
          // loop, so the value is made once and dominates the body and what follows the loop. (Its lane reads read
          // the buffer itself: no lane write outside loops runs while the loop does.)
          t.for_each_operand(body, [&](const Tape::Ref& r) {
            if (chain_buffer.contains(r.id) && !map.contains(r.id) && !(body.kind == K::lane_get && r.id == body.a.id)) {
              const auto& d = t.ops[r.id];
              map[r.id] = k.lane_buffer_load(chain_buffer.at(r.id), d.width, d.unsign);
            }
          });
        }
        // Stored once, ahead of the loop: a lane read is then a load, not a copy of the value a trip.
        // (A value read straight from the state needs no copy: dynamic_extract reads it in place.)
        for (const auto src : lane_sources) {
          const auto& d = t.ops[src];
          read_buffer[src] = k.lane_buffer_create(val(Tape::Ref{src, d.width, d.unsign}));
        }
        std::vector<V> seeds, phis;
        for (uint32_t j = 0; j < o.n; ++j) {
          seeds.push_back(val(t.refs[o.x + j]));
        }
        // A carry that lives in a buffer for this loop (recognize_lanes): seeded here, ahead of the loop.
        if (auto plan = t.memory_carries.find(i); plan != t.memory_carries.end()) {
          for (uint32_t j = 0; j < o.n; ++j) {
            if (plan->second[j] != 0) {
              lane_buffer[i + 2 + j] = k.lane_buffer_create(seeds[j]);
            }
          }
        }
        V index;
        if (!k.loop_begin(o.imm, static_cast<int64_t>(t.words[o.c.id]), o.width, seeds, index, phis)) {
          bail("native loop");
        }
        map[i + 1] = index;
        for (uint32_t j = 0; j < o.n; ++j) {
          map[i + 2 + j] = phis[j];  // for a buffered carry: a value nothing that is needed reads
        }
        break;
      }
      case K::loop_index:
      case K::loop_phi  :
      case K::loop_final: break;  // mapped by their loop_begin / loop_end
      case K::loop_end  : {
        std::vector<V> next, fin;
        for (uint32_t j = 0; j < o.n; ++j) {
          next.push_back(val(t.refs[o.x + j]));
        }
        if (!k.loop_end(next, fin)) {
          bail("native loop end");
        }
        for (uint32_t j = 0; j < o.n; ++j) {
          const auto buffered = lane_buffer.find(static_cast<uint32_t>(o.a.id) + 2 + j);
          const auto& d = t.ops[i + 1 + j];
          map[i + 1 + j] = buffered == lane_buffer.end() ? fin[j] : k.lane_buffer_load(buffered->second, d.width, d.unsign);
        }
        break;
      }
      case K::lane_get: {
        V at = val(o.b);
        if (o.imm != 0) {  // a constant further up the value
          const uint32_t w = std::max<uint32_t>(at.width, 64 - static_cast<uint32_t>(__builtin_clzll(o.imm))) + 1;
          at = k.binary(Op::add, V{at.id, at.width, true}, k.constant(w, o.imm, true), w, true);
        }
        if (auto buffered = lane_buffer.find(o.a.id); buffered != lane_buffer.end()) {
          made(i, k.lane_buffer_extract(buffered->second, at, o.width, o.width, o.unsign));
        } else if (auto chained = chain_buffer.find(o.a.id); chained != chain_buffer.end()) {
          made(i, k.lane_buffer_extract(chained->second, at, o.width, o.width, o.unsign));
        } else if (auto stored = read_buffer.find(o.a.id); stored != read_buffer.end()) {
          made(i, k.lane_buffer_extract(stored->second, at, o.width, o.width, o.unsign));
        } else {
          made(i, k.dynamic_extract(val(o.a), at, o.width, o.width, o.unsign));
        }
        break;
      }
      case K::lane_set:
        if (loop_depth == 0 && o.width >= 512 && livehd::debug::env<"LHD_SIM_LNAST_NO_CHAIN">() == nullptr) {
          // A lane vector built one write at a time: keep it in a buffer and write the lane in place. The version
          // this write replaces dies with it, unless something still to be emitted in this kernel reads that
          // version, which then takes a copy of the value first (a version read from another kernel was stored
          // as a whole value when it was made: store_spill runs right after each op).
          bool pending = false;
          if (const auto users = t.lane_users.find(o.a.id); users != t.lane_users.end()) {
            for (const auto u : users->second) {
              if (u != i && here(u) && !map.contains(u)) {
                pending = true;
                break;
              }
            }
          }
          size_t buffer = 0;
          const auto mine = chain_buffer.find(o.a.id);
          if (mine != chain_buffer.end() && !pending) {
            buffer = mine->second;
            chain_buffer.erase(o.a.id);
          } else {
            V base = val(o.a);  // a version still needed as a value is materialized here
            if (base.width < o.width) {
              base = k.resize(base, o.width, true);
            }
            buffer = k.lane_buffer_create(base);
          }
          if (!k.lane_buffer_insert(buffer, val(o.b), static_cast<uint32_t>(o.imm), val(o.c))) {
            bail("lane write");
          }
          chain_buffer[i] = buffer;
          if (pinned.contains(i)) {  // a result this kernel publishes is read at its end, after later writes
            map[i] = k.lane_buffer_load(buffer, o.width, o.unsign);
          }
        } else if (auto buffered = lane_buffer.find(o.a.id); buffered != lane_buffer.end()) {
          const auto buffer = buffered->second;
          if (!k.lane_buffer_insert(buffer, val(o.b), static_cast<uint32_t>(o.imm), val(o.c))) {
            bail("lane write");
          }
          // Inserting i can rehash map and invalidate references to its elements.
          const V carry = map.at(o.a.id);
          lane_buffer[i] = buffer;
          map[i] = carry;
        } else {
          V base = val(o.a);
          if (base.width < o.width) {
            base = k.resize(base, o.width, true);
          }
          made(i, k.dynamic_insert(base, val(o.b), static_cast<uint32_t>(o.imm), val(o.c), o.width, o.unsign));
        }
        break;
    }
    if (o.kind == K::loop_begin) {
      ++loop_depth;
    } else if (o.kind == K::loop_end) {
      --loop_depth;
    }
    after_op(p, i);
  }
  // What is left: the results that were not stored as soon as their value existed (see below).
  for (const auto* root : v.published[job.index]) {
    if (!early_done.contains(root)) {
      publish(root, false);
    }
  }
  if (!k.encode_kernel(bitcode, binding, error)) {
    bail("llvm: " + error);
  }
}

// A `latch & clk` AND models a clean clock gate (edges of `clk`, taken while the latch holds 1) only
// when the latch cannot change while `clk` is high: its enable must be 0 whenever `clk` is 1. Any other
// latch (transparent while the clock is high, or on an unrelated enable) makes the AND a glitchy clock
// that inou.cgen.sim evaluates as logic: decline instead of simulating clean edges the hardware lacks.
void Gen::check_and_gates() {
  for (const auto& [out, gate] : gates_) {
    if (!gate.from_and || !clocked_ands_.contains(out)) {
      continue;
    }
    const auto& latch = k_->ops[gate.latch.id];
    bool clean = false;
    if (latch.a.id != Tape::none) {
      View high;
      high.level = 1;  // the root clock high; a gated clock `clk` is forced high below
      high.fold_state.assign(k_->ops.size(), 0);
      high.fold_value.assign(k_->ops.size(), 0);
      high.fold_state[gate.clk.id] = 2;
      high.fold_value[gate.clk.id] = 1;
      const auto open = fold(*k_, high, latch.a.id);
      clean = open && *open == 0;
    }
    if (!clean) {
      bail(std::format("a clock ANDed with latch '{}' that is not closed while that clock is high (not a clean clock gate)",
                       latch.imm < regs_.size() ? regs_[latch.imm].field.name : std::string{"(a clock gate's)"}));
    }
  }
}

Result Gen::run(const Sim_objects& out) {
  Result res;
  draw_unknown_ = !out.unknown_zero;
  warn_undefined_ = out.warn_undefined;
  try {
    Phase_timer timer;
    ln_ = top_ln_;
    top_ = build_frame(top_ln_, "");
    timer.lap("collect (decls/attrs/frames)");
    fr_ = top_;
    if (std::ranges::none_of(top_->in, [&](const auto& f) { return top_->clocks.contains(f.name); })
        && std::ranges::any_of(regs_, [](const Reg_info& r) { return r.latch; })) {
      // The state is latches and no flop or memory names a clock: the design's clock reaches the latch enable as
      // DATA (`always @(*) if (clock && en) ..`). As in Cgen_sim::clock_input_of, with no flop clocking an input the
      // simulator's clock is the input literally named `clock` (a `clk:Bool` is data the test toggles by hand): the
      // step toggles it, so the latch's windows (open while it is high / low) exist.
      for (const auto& f : top_->in) {
        if (f.bits == 1 && f.name == "clock") {
          top_->clocks.insert(f.name);
        }
      }
    }

    // Every piece of state gets a LOCATION now and a word once the kernels are cut (see the layout
    // below). A Field's `word` holds its location until then.
    Tape tape;
    for (auto& f : top_->in) {
      if (!top_->clocks.contains(f.name)) {
        f.word = tape.new_loc(f.bits);
        top_in_locs_.insert(f.word);
      }
    }
    tape.arrays.resize(regs_.size());
    for (size_t i = 0; i < regs_.size(); ++i) {
      auto& r = regs_[i];
      if (r.mem_size != 0) {
        r.field.word = tape.new_loc(Cgen_llvm::array_state_words(r.field.bits, r.mem_size) * 64);
        tape.arrays[i] = {r.field.bits, r.mem_size, r.field.word, r.negedge};
      } else {
        r.field.word = tape.new_loc(r.field.bits);
      }
    }
    for (auto& f : top_->out) {
      f.word = tape.new_loc(f.bits);
    }

    // ---- one walk: next state, memory writes and the output expressions, all on the tape ----
    k_ = &tape;
    Env top_in;
    const absl::flat_hash_set<std::string> valid_tie(out.valid_tie_inputs.begin(), out.valid_tie_inputs.end());
    for (const auto& f : top_->in) {
      top_in[f.name] = top_->clocks.contains(f.name) ? tape.clock() : tape.input(f.word, f.bits, !f.sign);
      // A hidden `<entry>__valid` input (the valid that crosses a
      // call port when the unit is instantiated; tolg names them, never the
      // spelling) reads 1 at the top: the testbench drives valid values.
      if (valid_tie.contains(f.name)) {
        top_in[f.name] = tape.constant(1, f.bits, true);
      }
    }
    cur_.assign(regs_.size(), V{});
    held_.assign(regs_.size(), V{});
    for (size_t i = 0; i < regs_.size(); ++i) {
      if (regs_[i].mem_size != 0) {
        continue;
      }
      const V stored = tape.input(regs_[i].field.word, regs_[i].field.bits, !regs_[i].field.sign);
      held_[i] = stored;
      cur_[i] = regs_[i].latch ? tape.latch(stored, i) : stored;  // a latch reads as its transparent value
      if (regs_[i].latch) {
        tape.names[static_cast<uint32_t>(cur_[i].id)] = regs_[i].field.name;
      }
    }
    next_.assign(regs_.size(), V{});
    inst_env_.clear();
    path_terms_.clear();
    path_made_.clear();
    Env env = top_in;
    for (size_t idx : top_->owned) {
      if (regs_[idx].mem_size == 0) {
        env[regs_[idx].local] = cur_[idx];
      }
    }
    Env pre = env;
    exec_block(top_->stmts, env);
    finish_frame(*top_, pre, env);
    finish_late_gates();
    for (size_t i = 0; i < regs_.size(); ++i) {
      auto& reg = regs_[i];
      if (reg.clock_signal.width != 0 && tape.ops[reg.clock_signal.id].kind != Tape::K::clock) {
        bool inverted = false;
        clock_enables(reg.clock_signal, reg.field.name, &inverted);
        reg.negedge ^= inverted;
        if (reg.mem_size) {
          tape.arrays[i].negedge = reg.negedge;
        }
      }
      for (const V& port : reg.port_clocks) {
        bool own = false, other = false;
        if (reg.clock_signal.width != 0) {
          clock_enables(reg.clock_signal, reg.field.name, &own);
        }
        clock_enables(port, reg.field.name, &other);
        if (own != other) {
          bail("memory '" + reg.field.name + "' has write ports on opposite clock edges");
        }
      }
    }
    finish_gated_sites();
    {
      std::string clocks;
      size_t count = 0;
      for (const auto& f : top_->in) {
        if (top_->clocks.contains(f.name)) {
          clocks += (count++ ? ", " : "") + f.name;
        }
      }
      // Several `Clock` inputs are ONE root clock: `lhd sim` steps every clock together (a tick auto-wires its single
      // minted clock to every unbound Clock input of the DUT), so each of them is the same net here.
      if (count > 1) {
        livehd::diag::warn("pass.lnast_sim", "shared-tick-clock", "time").msg("tick drives these root clock ports together: {}", clocks).emit();
      }
    }
    size_t undefined_any_loc = Tape::none;
    if (!undefined_sites_.empty()) {
      undefined_any_loc = tape.new_loc(64);
    }
    for (const auto& site : undefined_sites_) {  // consecutive locations: the class polls one run of words
      tape.arrays[site.array].loc = tape.new_loc(64);
    }
    if (checks_on_ != Tape::none) {
      tape.arrays[checks_on_].loc = tape.new_loc(64);
    }
    for (const auto id : latch_ops_) {
      if (tape.ops[id].a.id == Tape::none) {
        bail("internal: a latch was never completed");
      }
    }
    for (const auto& o : tape.ops) {
      if (o.kind == Tape::K::wire && o.a.id == Tape::none) {
        bail("internal: a settled read was never completed");
      }
    }
    tape.relax_rings(size_t{1} << 20);  // a ring that cannot be relaxed is refused by the ordering, by name
    {
      bool ok = tape.resolve_wires();
      const auto fix = [&](V& v) {
        if (v.width != 0 && tape.ops[v.id].kind == Tape::K::wire) {
          const auto to = tape.carried(static_cast<uint32_t>(v.id));
          ok = ok && to != Tape::none;
          v.id = to != Tape::none ? to : v.id;
        }
      };
      for (auto& v : next_) {
        fix(v);
      }
      for (auto& [name, v] : env) {
        fix(v);
      }
      for (auto& u : latch_updates_) {
        fix(u.guard);
        fix(u.data);
      }
      for (auto& item : reset_items_) {
        fix(item.active);
      }
      if (!ok) {
        bail("nets that are assigned only from each other (a combinational cycle of wires)");
      }
    }
    check_and_gates();                                                // every latch is complete and every settled read resolved
    if (livehd::debug::env<"LHD_SIM_LNAST_NO_LANES">() == nullptr) {  // debug A/B: lane access as plain arithmetic
      recognize_lanes(tape);
    }
    bypass_exclusive_latches();
    timer.lap("walk");
    if (livehd::debug::env<"LHD_SIM_LNAST_NO_VN">() == nullptr) {
      size_t simplified = 0;
      const auto canon = tape.value_number(livehd::debug::env<"LHD_SIM_LNAST_NO_SIMPLIFY">() == nullptr ? &simplified : nullptr);
      if (timer.on) {
        std::fprintf(stderr, "lnast_llvm: %zu of %zu ops only restated an operand\n", simplified, tape.ops.size());
      }
      const auto fix = [&](V& v) {
        if (v.width != 0 && v.id < canon.size()) {
          v.id = canon[v.id];
        }
      };
      for (auto& v : next_) {
        fix(v);
      }
      for (auto& u : latch_updates_) {
        fix(u.guard);
        fix(u.data);
      }
      for (auto& item : reset_items_) {
        fix(item.active);
      }
      for (auto& [name, v] : env) {
        fix(v);
      }
      for (auto& [name, v] : reset_active_) {
        fix(v);
      }
      timer.lap("value numbering");
    }
    // Sequential dead logic: a register no output (and no memory) can see through other registers is not simulated.
    // Verilator removes the same variables; here 49% of the 160,000 registers of the 16-hart SoC are unobservable.
    std::vector<uint8_t> dead_reg(regs_.size(), 0);
    if (out.prune_dead && livehd::debug::env<"LHD_SIM_LNAST_KEEP_DEAD">() == nullptr) {
      const size_t n = tape.ops.size();
      std::vector<uint8_t> seen(n, 0), reg_live(regs_.size(), 0);
      std::vector<uint32_t> work;
      absl::flat_hash_map<size_t, size_t> reg_of_loc;
      absl::flat_hash_map<size_t, std::vector<size_t>> latch_of_loc;
      absl::flat_hash_map<size_t, std::vector<size_t>> resets_of_reg;
      for (size_t i = 0; i < regs_.size(); ++i) {
        reg_of_loc.emplace(regs_[i].field.word, i);
      }
      for (size_t u = 0; u < latch_updates_.size(); ++u) {
        latch_of_loc[latch_updates_[u].loc].push_back(u);
      }
      for (size_t r = 0; r < reset_items_.size(); ++r) {
        resets_of_reg[reset_items_[r].idx].push_back(r);
      }
      const auto push = [&](size_t id) {
        if (id < n && seen[id] == 0) {
          seen[id] = 1;
          work.push_back(static_cast<uint32_t>(id));
        }
      };
      const absl::flat_hash_set<std::string_view> observed(out.observed_cells.begin(), out.observed_cells.end());
      for (size_t i = 0; i < regs_.size(); ++i) {
        if (held_[i].width != 0 && observed.contains(regs_[i].field.name)) {
          push(held_[i].id);
        }
      }
      for (const auto& f : top_->out) {
        if (auto it = env.find(f.name); it != env.end() && it->second.width != 0) {
          push(it->second.id);
        }
      }
      // A memory nobody reads is as unobservable as a register nobody reads: its writes are effects only while a live
      // read (or an observed name, or an undefined-access site) can see them.
      std::vector<std::vector<uint32_t>> array_effects(tape.arrays.size());
      std::vector<uint8_t> array_live(tape.arrays.size(), 0);
      for (size_t i = 0; i < n; ++i) {
        if (tape.ops[i].kind == Tape::K::array_write || tape.ops[i].kind == Tape::K::array_clear) {
          array_effects[tape.ops[i].imm].push_back(static_cast<uint32_t>(i));
        }
      }
      const auto live_array = [&](size_t a) {
        if (a < array_live.size() && array_live[a] == 0) {
          array_live[a] = 1;
          for (const auto e : array_effects[a]) {
            push(e);
          }
        }
      };
      for (const auto& site : undefined_sites_) {
        live_array(site.array);
      }
      if (checks_on_ != Tape::none) {
        live_array(checks_on_);
      }
      for (size_t i = 0; i < regs_.size() && i < array_live.size(); ++i) {
        if (regs_[i].mem_size != 0 && observed.contains(regs_[i].field.name)) {
          live_array(i);
        }
      }
      while (!work.empty()) {
        const auto id = work.back();
        work.pop_back();
        const auto& o = tape.ops[id];
        if (o.kind == Tape::K::input) {
          if (auto it = reg_of_loc.find(static_cast<size_t>(o.imm)); it != reg_of_loc.end() && reg_live[it->second] == 0) {
            const auto i = it->second;
            reg_live[i] = 1;
            if (regs_[i].mem_size == 0 && !regs_[i].latch && next_[i].width != 0) {
              push(next_[i].id);
            }
            if (auto lu = latch_of_loc.find(static_cast<size_t>(o.imm)); lu != latch_of_loc.end()) {
              for (const auto u : lu->second) {
                push(latch_updates_[u].guard.id);
                push(latch_updates_[u].data.id);
              }
            }
            if (auto rs = resets_of_reg.find(i); rs != resets_of_reg.end()) {
              for (const auto r : rs->second) {
                push(reset_items_[r].active.id);
              }
            }
          }
          continue;
        }
        if (o.kind == Tape::K::array_read) {
          live_array(o.imm);
        }
        tape.for_each_operand(o, [&](const Tape::Ref& r) { push(r.id); });
      }
      size_t dead_memories = 0, dead_writes = 0;
      for (size_t a = 0; a < array_live.size(); ++a) {
        if (array_live[a] == 0 && !array_effects[a].empty()) {
          ++dead_memories;
          for (const auto e : array_effects[a]) {  // no longer an effect: its operands are nobody's operands either
            auto& w = tape.ops[e];
            w.kind = Tape::K::constant;
            w.imm = 0;
            w.a = w.b = w.c = Tape::Ref{};
            w.width = 1;
            w.unsign = true;
            ++dead_writes;
          }
        }
      }
      if (timer.on) {
        std::fprintf(stderr, "lnast_llvm: dead memories dropped: %zu of %zu (%zu write sites)\n", dead_memories, tape.arrays.size(), dead_writes);
      }
      size_t dead = 0;
      for (size_t i = 0; i < regs_.size(); ++i) {
        dead_reg[i] = regs_[i].mem_size == 0 && !regs_[i].latch && reg_live[i] == 0 ? 1 : 0;
        dead += dead_reg[i];
        regs_[i].field.pruned = regs_[i].mem_size == 0 ? dead_reg[i] != 0 : i < array_live.size() && array_live[i] == 0;
      }
      std::erase_if(reset_items_, [&](const Reset_item& item) { return dead_reg[item.idx] != 0; });
      if (timer.on) {
        std::fprintf(stderr, "lnast_llvm: dead registers dropped: %zu of %zu\n", dead, regs_.size());
      }
      timer.lap("dead registers");
    }

    {  // lane vectors built one write at a time (see Tape::lane_users)
      std::vector<uint8_t> in_loop(tape.ops.size(), 0);
      for (const auto& [lb, le] : tape.loops) {
        for (uint32_t i = lb; i <= le && i < in_loop.size(); ++i) {
          in_loop[i] = 1;
        }
      }
      absl::flat_hash_set<uint32_t> bases;
      for (uint32_t i = 0; i < tape.ops.size(); ++i) {
        if (tape.ops[i].kind == Tape::K::lane_set && in_loop[i] == 0 && tape.ops[i].width >= 512) {
          bases.insert(tape.ops[i].a.id);
        }
      }
      if (!bases.empty()) {
        for (uint32_t i = 0; i < tape.ops.size(); ++i) {
          tape.for_each_operand(tape.ops[i], [&](const Tape::Ref& r) {
            if (bases.contains(r.id)) {
              tape.lane_users[r.id].push_back(i);
            }
          });
        }
      }
    }
    // The views of one clock period: `rise` runs with the clock low and ends in the rising edge
    // (posedge registers, memory writes); `fall` runs with it high and ends in the falling edge
    // (negedge registers), and exists only when something happens there; `settle` runs with it low
    // again and publishes the outputs. A latch follows its data in whichever views it is open.
    View rise, fall, settle;
    rise.tag = "e";
    rise.level = 0;
    rise.effects = true;
    fall.tag = "f";
    fall.level = 1;
    fall.neg_mem = true;
    fall.effects = std::ranges::any_of(regs_, [](const Reg_info& r) { return r.mem_size != 0 && r.negedge; })
                   || std::ranges::any_of(tape.arrays | std::views::drop(regs_.size()), &Tape::Array::negedge);
    settle.tag = "s";
    settle.level = 0;
    const bool no_guards = livehd::debug::env<"LHD_SIM_LNAST_NO_GUARD">() != nullptr;  // debug A/B: plain stores only
    // A register's next value is stored straight into the register when no later kernel of its edge
    // view still reads the old value; otherwise into a pending location the commit kernel copies.
    // Decided once the kernels are cut: until then every register publishes into a pending location.
    std::vector<size_t> pending(regs_.size(), Tape::none);
    for (size_t i = 0; i < regs_.size(); ++i) {
      if (regs_[i].mem_size != 0 || regs_[i].latch) {
        continue;
      }
      if (next_[i].width == 0) {
        bail("register '" + regs_[i].field.name + "' has no next state");
      }
      if (dead_reg[i] != 0) {
        continue;
      }
      pending[i] = tape.new_loc(regs_[i].field.bits);
      Root root;
      root.value = Tape::ref(next_[i]);
      root.loc = pending[i];
      root.home = regs_[i].field.word;
      root.q = static_cast<uint32_t>(cur_[i].id);
      // `r' = c ? x : r` (either arm): a hold, published under its condition when it lands in place.
      if (const auto& m = tape.ops[next_[i].id]; m.kind == Tape::K::mux && m.width == next_[i].width && m.unsign == next_[i].unsign
                                                 && (m.b.id == cur_[i].id) != (m.c.id == cur_[i].id) && !no_guards) {
        root.guarded = true;
        root.when_zero = m.c.id == cur_[i].id;
        root.guard = m.a;
        root.data = root.when_zero ? m.b : m.c;
        root.hold = Tape::ref(cur_[i]);
      }
      (regs_[i].negedge ? fall : rise).roots.push_back(root);
    }
    for (auto& f : top_->out) {
      auto it = env.find(f.name);
      if (it == env.end()) {
        bail("output '" + f.name + "' is never assigned");
      }
      Root root;
      root.value = Tape::ref(tape.resize(it->second, f.bits, !f.sign));
      root.loc = f.word;
      settle.roots.push_back(root);
    }
    k_ = nullptr;
    // A latch's held value follows in every view where the latch can be open: `if (enable) held =
    // data`, in place. After the fall that only matters when the enable is not just the clock phase:
    // a latch that is simply open while the clock is low is written again, before anything can read
    // what it held, by the next rise view.
    for (const auto& u : latch_updates_) {
      for (View* v : {&rise, &fall, &settle}) {
        const auto open = fold(tape, *v, static_cast<uint32_t>(u.guard.id));
        if ((open && *open == 0) || (v == &settle && open)) {
          continue;
        }
        Root root;
        root.value = Tape::Ref{static_cast<uint32_t>(u.data.id), u.bits, u.unsign};
        root.loc = u.loc;
        root.home = u.loc;
        root.guarded = true;
        root.guard = Tape::ref(u.guard);
        root.data = Tape::ref(u.data);
        v->roots.push_back(root);
      }
    }

    // Each commit kernel reads the distinct reset conditions of its registers: keep those values
    // alive through its view.
    for (View* v : {&rise, &fall, &settle}) {
      v->slot.assign(tape.ops.size(), Tape::none);
    }
    auto give_slot = [&](View& v, uint32_t id) {
      if (v.slot[id] == Tape::none && !Tape::is_free(tape.ops[id].kind)) {
        v.slot[id] = tape.new_loc(tape.ops[id].width);
      }
    };
    std::vector<uint32_t> reset_conditions[2];  // [0]: rise, [1]: fall
    // One reset signal reaches the registers of many instances, and each instance derives its own
    // "is active" from it (`reset != 0`): the same condition, built once per instance. The commit
    // kernel tests each DISTINCT condition once, so equal ones are folded here (a small structural
    // compare: these cones are a compare or two over an input).
    {
      std::function<bool(uint32_t, uint32_t, int)> same = [&](uint32_t a, uint32_t b, int depth) -> bool {
        if (a == b) {
          return true;
        }
        const auto& x = tape.ops[a];
        const auto& y = tape.ops[b];
        using K = Tape::K;
        if (depth > 6 || x.kind != y.kind || x.bop != y.bop || x.unsign != y.unsign || x.width != y.width || x.imm != y.imm
            || (x.kind != K::resize && x.kind != K::unary_not && x.kind != K::reduce_or && x.kind != K::binary && x.kind != K::mux && x.kind != K::constant)) {
          return false;
        }
        if (x.kind == K::constant) {
          return true;
        }
        for (const auto& [p, q] : {
                 std::pair{&x.a, &y.a},
                 std::pair{&x.b, &y.b},
                 std::pair{&x.c, &y.c}
        }) {
          if ((p->id == Tape::none) != (q->id == Tape::none)) {
            return false;
          }
          if (p->id != Tape::none && (p->width != q->width || p->unsign != q->unsign || !same(p->id, q->id, depth + 1))) {
            return false;
          }
        }
        return true;
      };
      std::vector<uint32_t> distinct[2];
      for (auto& item : reset_items_) {
        auto& list = distinct[regs_[item.idx].negedge ? 1 : 0];
        auto equal = std::ranges::find_if(list, [&](uint32_t id) { return same(id, static_cast<uint32_t>(item.active.id), 0); });
        if (equal == list.end()) {
          list.push_back(static_cast<uint32_t>(item.active.id));
        } else {
          item.active.id = *equal;
        }
      }
    }
    for (const auto& item : reset_items_) {
      auto& list = reset_conditions[regs_[item.idx].negedge ? 1 : 0];
      auto& view = regs_[item.idx].negedge ? fall : rise;
      const auto id = static_cast<uint32_t>(item.active.id);
      if (std::ranges::find(list, id) == list.end()) {
        list.push_back(id);
        give_slot(view, id);
        if (view.slot[id] != Tape::none) {
          Root root;
          root.value = Tape::Ref{id, tape.ops[id].width, tape.ops[id].unsign};
          root.loc = view.slot[id];
          view.roots.push_back(root);
        }
      }
    }
    // Activity gating (see Activity) pays for a compare at every store with the kernels it skips. A
    // small design is a kernel or two that run every clock anyway, and cut small enough to skip
    // anything it loses more at the cuts (picorv32 6.5M -> 2.3M cycles/s, dino 5.8M -> 4.4M): only a
    // large design is gated. LHD_SIM_LNAST_GATE (debug): 0 never, 1 always.
    bool gated = false;
    // token regions (sim.tune.region; LHD_SIM_LNAST_REGION, debug, overrides it). auto_gated: the design
    // is gated only because auto expects its regions to pay for it (checked again once they are qualified, below).
    const auto region_mode = region_mode_of(out.region);
    bool auto_gated = false;
    // the smallest region looked at, gated or not (LHD_SIM_LNAST_REGION_MIN, debug, overrides it); auto looks at smaller
    // regions (the cost model decides)
    const auto region_min = [&](bool g) -> uint64_t {
      const char* min_text = livehd::debug::env<"LHD_SIM_LNAST_REGION_MIN">();
      const auto& costs = Region_costs::get();
      if (min_text != nullptr) {
        return std::strtoull(min_text, nullptr, 10);
      }
      if (region_mode == Region_mode::automatic) {
        return g ? costs.min_gated : costs.min_ungated;
      }
      return g ? kRegionGatedMinWords : kRegionUngatedMinWords;
    };
    absl::flat_hash_map<size_t, std::string> region_names;  // a register's or input's location -> its name (regions)
    for (const auto& reg : regs_) {
      region_names.emplace(reg.field.word, reg.field.name);
    }
    for (const auto& f : top_->in) {
      region_names.emplace(f.word, f.name);
    }
    const std::function<std::string(uint32_t)> name_of = [&](uint32_t id) {
      const auto it = region_names.find(static_cast<size_t>(tape.ops[id].imm));
      return it == region_names.end() ? std::string{} : it->second;
    };
    {
      uint64_t size = 0;
      for (View* v : {&rise, &fall, &settle}) {
        order_view(tape, *v);
        size += view_size(tape, *v);
      }
      const char* text = livehd::debug::env<"LHD_SIM_LNAST_GATE">();
      // Gating pays only where most kernels sleep most cycles: minion (219k words) gains 4.6x, boom (95k) a few percent,
      // while a dense design of 100-170k words (matched_filter and gemmini Pyrope2, every kernel active each cycle)
      // lost 6x to 30x in 150-word kernels. Those counts are from before Tape::simplify, which removes a fifth of the
      // words (minion 226k to 182k over its views, boom 82k to 72k): 160k words and above is the 200k of then.
      //
      // The upper bound is measured too: the 16-hart Rocket/BOOM/Gemmini mixed SoC (lhdsuite mixed_soc, 2.1M words of
      // code, 11,205 kernels) boots in 3,000 cycles and then keeps every core fetching a loop, so 93% of the kernels
      // are woken every cycle (no kernel sleeps more than 8% of the run): gated it runs 36,000 cycles in 46 s, with
      // the same code in 150 big ungated kernels in 14 s (Verilator 5 s). A design that large is ungated by default;
      // sim.tune.dirty=on gates it anyway.
      constexpr uint64_t kGateMinWords = 160000, kGateMaxWords = 800000;
      // LHD_SIM_LNAST_GATE_WORDS (debug, calibration): "min,max" in place of the two bounds.
      uint64_t gate_min = kGateMinWords, gate_max = kGateMaxWords;
      if (const char* bounds = livehd::debug::env<"LHD_SIM_LNAST_GATE_WORDS">(); bounds != nullptr) {
        char* next = nullptr;
        gate_min = std::strtoull(bounds, &next, 10);
        gate_max = next != nullptr && *next == ',' ? std::strtoull(next + 1, nullptr, 10) : gate_max;
      }
      if (text != nullptr) {
        gated = text[0] != '0';
      } else if (out.dirty == "on") {
        gated = true;
      } else if (out.dirty == "off") {
        gated = false;
      } else {
        gated = size > gate_min && size <= gate_max;
        // sim.tune.region=auto on a design too large to gate: gated with its token regions when the regions
        // auto would take gated (auto_region_trial: the cost model's minimum, gain test and seams) are a large share of
        // it (mixed_soc 36k cycles: ungated 6.94 s, gated with regions 6.56 s).
        if (!gated && size > gate_max && region_mode == Region_mode::automatic) {
          const double share = auto_region_trial(tape, rise, region_min(true), name_of);
          gated = share >= Region_costs::get().gate_share;
          auto_gated = gated;
          if (timer.on) {
            std::fprintf(stderr, "lnast_llvm: regions: auto %s the design (%llu words, %.1f%% in regions)\n", gated ? "gates" : "does not gate",
                         static_cast<unsigned long long>(size), 100.0 * share);
          }
        }
      }
      // Readers of a register before its writer (rank_readers_first): a few rounds, each from the
      // order the one before produced. What an order costs is counted where it is paid, after the
      // cut: a word of register that is not written in place and a word crossing kernels (a store,
      // a load and a compare) -- reordering trades the first for the second, and the recorded order
      // has the fewest crossings (bitcoin, four kernels: 4.15M cycles/s as recorded, 3.77M with one
      // more register in place and 29 more words crossing; boom and minion gain a fifth and a
      // third: 3,100 and 1,100 fewer words copied at every commit). The cheapest order seen stays. Only
      // for a view that will be cut: in ONE kernel every register is in place whatever the order.
      // A view that will be cut is ordered deepest cone first. LHD_SIM_LNAST_ORDER (debug): rec, deep.
      for (View* v : {&rise, &fall, &settle}) {
        const char* how = livehd::debug::env<"LHD_SIM_LNAST_ORDER">();
        const auto words = view_size(tape, *v);
        v->chunk_words = chunk_target(gated, v->order.size(), words);
        v->deep = how != nullptr ? std::string_view(how) == "deep" : words > 4 * v->chunk_words;
        if (v->deep) {
          order_view(tape, *v);
        }
      }
      const auto cost = [&](View& v) {
        cut_kernels(tape, v, v.chunk_words, gated);
        uint64_t words = 0;
        absl::flat_hash_map<uint32_t, size_t> last;  // register read op -> last kernel reading it
        for (uint32_t p = 0; p < v.order.size(); ++p) {
          const auto i = v.order[p];
          words += v.spill[i] != 0 && !v.folded(i) ? op_size(tape, i) : 0;
          const auto k = v.kernel_of(i);
          view_operands(tape, v, i, [&](const Tape::Ref& r) {
            if (tape.ops[r.id].kind == Tape::K::input) {
              auto& l = last[r.id];
              l = std::max(l, k);
            }
          });
        }
        for (const auto& root : v.roots) {
          root_operands(v, root, [&](const Tape::Ref& r) {
            if (tape.ops[r.id].kind == Tape::K::input) {
              auto& l = last[r.id];
              l = std::max(l, root.kernel);
            }
          });
        }
        for (const auto& root : v.roots) {
          if (root.q != Tape::none && root_mode(v, root) != 0) {
            if (auto it = last.find(root.q); it != last.end() && it->second > root.kernel) {
              // Four times a crossing word: it is copied at every commit whether or not anything
              // ran, and under an enable it turns "nothing to do" into a mux, a store and a compare.
              words += 4 * std::max<uint64_t>(1, (root.value.width + 63) / 64);
            }
          }
        }
        return words;
      };
      for (View* v : {&rise, &fall}) {
        if (view_size(tape, *v) <= 4 * v->chunk_words) {
          continue;
        }
        std::vector<uint32_t> rank, best_rank;
        const uint64_t recorded = cost(*v);
        uint64_t best = recorded;
        size_t behind = rank_readers_first(tape, *v, rank);
        for (int round = 0; round < 3 && behind != 0; ++round) {
          v->rank = rank;
          order_view(tape, *v);
          const uint64_t now = cost(*v);
          if (now < best) {
            best = now;
            best_rank = v->rank;
          }
          std::vector<uint32_t> next;
          const size_t left = rank_readers_first(tape, *v, next);
          if (left >= behind) {
            break;
          }
          behind = left;
          rank = std::move(next);
        }
        v->rank = best_rank;
        order_view(tape, *v);
        if (timer.on) {
          std::fprintf(stderr, "lnast_llvm: ordering: cost %llu as recorded, %llu with readers first (%s)\n", static_cast<unsigned long long>(recorded),
                       static_cast<unsigned long long>(best), best_rank.empty() ? "kept as recorded" : "reordered");
        }
      }
    }
    // token regions of the rise view (LHD_SIM_LNAST_REGION, debug, off by default): each
    // becomes kernels of its own that the caller runs only while its predicate holds. Statistics only
    // under LHD_SIM_LNAST_TIME.
    // sim.tune.region (region_mode, above): on forms every region of the minimum size, auto only those the
    // cost model expects to pay (Region_policy), placed, then measured at their seams, then placed again without the
    // ones whose seams cost more than they save.
    const bool regions_on = region_mode != Region_mode::off;
    if (regions_on || timer.on) {
      const uint64_t min_words = region_min(gated);
      Region_policy policy;
      policy.cost_model = region_mode == Region_mode::automatic;
      policy.gated = gated;
      policy.chunk = rise.chunk_words;
      const bool one_kernel = view_size(tape, rise) <= 4 * rise.chunk_words;
      const bool form = regions_on && !(policy.cost_model && one_kernel && !gated);
      if (form && policy.cost_model) {
        const auto [declined, dropped] = place_auto_regions(tape, rise, min_words, policy, timer.on, name_of);
        if (timer.on) {
          std::fprintf(stderr, "lnast_llvm: regions: auto (%s, chunk %llu): %zu below the cost model, %zu dropped at their seams, %zu taken\n",
                       gated ? "gated" : "ungated", static_cast<unsigned long long>(policy.chunk), declined, dropped, rise.regions.size());
        }
      } else {
        assign_regions(tape, rise, min_words, form, timer.on, name_of, &policy);
      }
    }
    const size_t first_spill = tape.locs.size();
    for (View* v : {&rise, &fall, &settle}) {
      cut_kernels(tape, *v, v->chunk_words, gated);
      for (uint32_t i = 0; i < v->spill.size(); ++i) {
        if (v->spill[i] != 0) {
          give_slot(*v, i);
        }
      }
    }

    const size_t past_spill = tape.locs.size();

    // In place: the kernel that publishes register i's next value is the last kernel of its edge view
    // to read Q(i) (a kernel loads what it reads before it stores anything).
    size_t in_place = 0;
    for (View* v : {&rise, &fall}) {
      absl::flat_hash_map<uint32_t, std::ptrdiff_t> last_reader;  // input op -> last kernel reading it
      for (const auto i : v->order) {
        const auto mine = static_cast<std::ptrdiff_t>(v->kernel_of(i));
        view_operands(tape, *v, i, [&](const Tape::Ref& r) {
          if (tape.ops[r.id].kind == Tape::K::input) {
            auto& last = last_reader[r.id];
            last = std::max<std::ptrdiff_t>(last, mine);
          }
        });
      }
      absl::flat_hash_map<size_t, std::ptrdiff_t> writer;  // pending location -> the kernel publishing it
      for (const auto& root : v->roots) {
        root_operands(*v, root, [&](const Tape::Ref& r) {
          if (tape.ops[r.id].kind == Tape::K::input) {
            auto& last = last_reader[r.id];
            last = std::max<std::ptrdiff_t>(last, static_cast<std::ptrdiff_t>(root.kernel));
          }
        });
        writer[root.loc] = static_cast<std::ptrdiff_t>(root.kernel);
      }
      absl::flat_hash_map<size_t, size_t> redirect;  // pending location -> the register's own
      for (size_t i = 0; i < regs_.size(); ++i) {
        if (pending[i] == Tape::none || regs_[i].negedge != (v == &fall)) {
          continue;
        }
        const auto reader = last_reader.find(static_cast<uint32_t>(cur_[i].id));
        if (reader == last_reader.end() || reader->second <= writer.at(pending[i])) {
          redirect[pending[i]] = regs_[i].field.word;
          pending[i] = Tape::none;
          ++in_place;
        }
      }
      for (auto& root : v->roots) {
        if (auto it = redirect.find(root.loc); it != redirect.end()) {
          root.loc = it->second;
        }
      }
    }

    // The regions whose kernels may run on their predicate alone.
    if (!rise.regions.empty()) {
      const auto why = qualify_regions(tape, rise);
      if (timer.on) {
        size_t ok = 0, kernels = 0;
        for (const auto& r : rise.regions) {
          ok += r.ok ? 1 : 0;
          kernels += r.ok ? r.k_last - r.k_first + 1 : 0;
        }
        std::string reasons;
        for (const auto& [reason, count] : why) {
          reasons += std::format("{}{} {}", reasons.empty() ? "" : ", ", count, reason);
        }
        std::fprintf(stderr, "lnast_llvm: regions: %zu of %zu kept (%zu kernels of %zu)%s%s\n", ok, rise.regions.size(), kernels, rise.cut.size() - 1,
                     reasons.empty() ? "" : "; dropped: ", reasons.c_str());
      }
    }
    // A design auto gated for its regions (auto_region_trial) whose regions, once cut and qualified, no
    // longer cover the share that paid for it is planned again ungated (generate_sim): gated without them it runs the
    // small kernels a dense design loses at (see kGateMaxWords).
    if (auto_gated) {
      const double kept = region_words_share(tape, rise, true);
      if (kept < Region_costs::get().gate_share) {
        if (timer.on) {
          std::fprintf(stderr, "lnast_llvm: regions: %.1f%% of the words in qualified regions: planned again ungated\n", 100.0 * kept);
        }
        throw Ungate_retry{};
      }
    }
    // ---- activity gating: which kernels read and which write every state location (see Activity) ----
    Activity gate;
    {
      uint32_t kernels = 0;
      for (View* v : {&rise, &fall, &settle}) {
        v->published.resize(v->cut.empty() ? 0 : v->cut.size() - 1);
        for (const auto& root : v->roots) {
          if (root_mode(*v, root) != 0) {
            v->published.at(root.kernel).push_back(&root);
          }
        }
        v->first_bit = kernels;
        kernels += v->cut.empty() ? 0 : static_cast<uint32_t>(v->cut.size() - 1);
      }
      gate.bits = kernels;
      gate.on = kernels != 0 && gated;
    }
    if (gate.on) {
      using K = Tape::K;
      gate.dirty_loc = tape.new_loc(gate.words() * 64);
      gate.next_loc = tape.new_loc(gate.words() * 64);
      gate.readers.resize(tape.locs.size());
      gate.writers.resize(tape.locs.size());
      gate.array_readers.resize(tape.arrays.size());
      gate.array_writers.resize(tape.arrays.size());
      for (View* v : {&rise, &fall, &settle}) {
        for (size_t c = 0; c + 1 < v->cut.size(); ++c) {
          const auto bit = static_cast<uint32_t>(v->first_bit + c);
          const auto begin = v->cut[c], end = v->cut[c + 1];
          // A region kernel runs on its predicate alone: it reads without being a reader (no
          // producer compares or marks on its behalf).
          const bool guard_only = c < v->kguard.size() && v->kguard[c] >= 0;
          kernel_operands(tape, *v, c, begin, end, [&](uint32_t id) {
            if (guard_only) {
              return;
            }
            const auto& d = tape.ops[id];
            if (d.kind == K::input) {
              gate.readers[d.imm].push_back(bit);
            } else if (!Tape::is_free(d.kind) && !(v->pos[id] != Tape::none && v->pos[id] >= begin && v->pos[id] < end) && !v->folded(id)) {
              if (v->slot[id] == Tape::none) {
                bail("internal: a value crosses kernels without a state word");
              }
              gate.readers[v->slot[id]].push_back(bit);
            }
          });
          for (uint32_t p = begin; p < end; ++p) {
            const auto i = v->order[p];
            const auto& o = tape.ops[i];
            if (o.kind == K::array_read) {
              gate.array_readers[o.imm].push_back(bit);
            } else if (o.kind == K::array_write || o.kind == K::array_clear) {
              gate.array_writers[o.imm].push_back(bit);
            }
            if (v->spill[i] != 0 && !v->folded(i)) {
              gate.writers[v->slot[i]].push_back(bit);
            }
          }
        }
        for (const auto& root : v->roots) {
          if (root_mode(*v, root) != 0) {
            gate.writers[is_pending(root) ? root.home : root.loc].push_back(static_cast<uint32_t>(v->first_bit + root.kernel));
          }
        }
      }
      for (auto* lists : {&gate.readers, &gate.writers, &gate.array_readers, &gate.array_writers}) {
        for (auto& list : *lists) {
          std::ranges::sort(list);
          list.erase(std::unique(list.begin(), list.end()), list.end());
        }
      }
      for (auto& f : top_->in) {  // the testbench writes these: it marks their readers
        if (!top_->clocks.contains(f.name)) {
          f.marks = gate.readers_of(f.word);
        }
      }
      if (timer.on) {
        std::vector<std::pair<size_t, size_t>> by_readers;  // (readers, loc)
        for (size_t loc = 0; loc < gate.readers.size(); ++loc) {
          by_readers.emplace_back(gate.readers[loc].size(), loc);
        }
        std::ranges::sort(by_readers, std::greater<>{});
        absl::flat_hash_map<size_t, std::string> loc_name;
        for (const auto& reg : regs_) {
          loc_name.emplace(reg.field.word, reg.field.name);
        }
        for (const auto& f : top_->in) {
          loc_name.emplace(f.word, "input " + f.name);
        }
        for (size_t i = 0; i < std::min<size_t>(20, by_readers.size()); ++i) {
          const auto it = loc_name.find(by_readers[i].second);
          std::fprintf(stderr, "lnast_llvm: loc %zu read by %zu kernels: %s\n", by_readers[i].second, by_readers[i].first,
                       it == loc_name.end() ? "(boundary slot)" : it->second.c_str());
        }
        {  // where the ops live: emission run lengths per root, grouped by the register's hierarchical name
          absl::flat_hash_map<size_t, std::string> loc_to_name;
          for (const auto& reg : regs_) {
            loc_to_name.emplace(reg.field.word, reg.field.name);
          }
          absl::flat_hash_map<uint32_t, std::string> start_name;
          for (const auto& root : rise.roots) {
            const auto it = loc_to_name.find(root.home != Tape::none ? root.home : root.loc);
            if (it == loc_to_name.end()) {
              continue;
            }
            for (const auto id : {root.value.id, root.data.id, root.guard.id}) {
              if (id != Tape::none) {
                start_name.emplace(id, it->second);
              }
            }
          }
          absl::flat_hash_map<std::string, uint64_t> per;
          uint64_t unknown = 0;
          std::vector<absl::flat_hash_map<std::string, uint64_t>> kernel_keys(rise.cut.size());
          for (size_t g = 0; g < rise.groups.size(); ++g) {
            const uint32_t end = g + 1 < rise.groups.size() ? rise.groups[g + 1].second : static_cast<uint32_t>(rise.order.size());
            const auto size = static_cast<uint64_t>(end - rise.groups[g].second);
            const auto it = start_name.find(rise.groups[g].first);
            if (it == start_name.end()) {
              unknown += size;
              continue;
            }
            {
              std::string key;
              size_t dots = 0;
              for (const char ch : it->second) {
                if (ch == '.' && ++dots == 8) {
                  break;
                }
                key += ch;
              }
              const auto at = static_cast<uint32_t>(std::ranges::upper_bound(rise.cut, rise.groups[g].second) - rise.cut.begin());
              if (at > 0 && at - 1 < kernel_keys.size()) {
                kernel_keys[at - 1][key] += size;
              }
            }
            std::string key;
            size_t dots = 0;
            for (const char ch : it->second) {
              if (ch == '.'
                  && ++dots
                         == (it->second.starts_with("chip.system.tile_prci")
                                 ? 5u
                                 : (it->second.starts_with("chip.system.sbus") ? 6u : (it->second.starts_with("soc.soc.soc") ? 8u : 3u)))) {
                break;
              }
              key += ch;
            }
            per[key] += size;
          }
          if (livehd::debug::env<"LHD_SIM_LNAST_KERNEL_MODULES">() != nullptr) {
            for (size_t k = 0; k < kernel_keys.size(); ++k) {
              std::string best;
              uint64_t most = 0, all = 0;
              for (const auto& [name, n] : kernel_keys[k]) {
                all += n;
                if (n > most) {
                  most = n;
                  best = name;
                }
              }
              if (all != 0) {
                std::fprintf(stderr, "lnast_llvm: kernel-module e%zu %s %llu/%llu\n", k, best.c_str(), static_cast<unsigned long long>(most),
                             static_cast<unsigned long long>(all));
              }
            }
          }
          std::vector<std::pair<uint64_t, std::string>> rows;
          for (const auto& [k, n] : per) {
            rows.emplace_back(n, k);
          }
          std::ranges::sort(rows, std::greater<>{});
          std::fprintf(stderr, "lnast_llvm: ops by module (unattributed %llu):\n", static_cast<unsigned long long>(unknown));
          for (size_t i = 0; i < std::min<size_t>(60, rows.size()); ++i) {
            std::fprintf(stderr, "lnast_llvm:   %9llu %s\n", static_cast<unsigned long long>(rows[i].first), rows[i].second.c_str());
          }
          {
            std::vector<std::pair<uint64_t, std::string>> wide;
            uint64_t total_wide = 0;
            for (const auto& reg : regs_) {
              if (reg.field.bits >= 512) {
                wide.emplace_back(reg.field.bits, reg.field.name);
                total_wide += reg.field.bits;
              }
            }
            std::ranges::sort(wide, std::greater<>{});
            {
              std::vector<std::pair<uint64_t, std::string>> big;
              for (size_t i = 0; i < tape.arrays.size() && i < regs_.size(); ++i) {
                const auto& a = tape.arrays[i];
                if (a.size != 0 && a.bits * a.size >= 2048) {
                  big.emplace_back(a.bits * a.size, std::to_string(a.size) + "x" + std::to_string(a.bits) + " " + regs_[i].field.name);
                }
              }
              std::ranges::sort(big, std::greater<>{});
              std::fprintf(stderr, "lnast_llvm: big arrays (>=2048 bits): %zu\n", big.size());
              for (size_t i = 0; i < std::min<size_t>(60, big.size()); ++i) {
                std::fprintf(stderr, "lnast_llvm:   array %llu %s\n", static_cast<unsigned long long>(big[i].first), big[i].second.c_str());
              }
            }
            std::fprintf(stderr, "lnast_llvm: wide registers (>=512 bits): %zu totalling %llu bits\n", wide.size(),
                         static_cast<unsigned long long>(total_wide));
            for (size_t i = 0; i < std::min<size_t>(40, wide.size()); ++i) {
              std::fprintf(stderr, "lnast_llvm:   wide %llu %s\n", static_cast<unsigned long long>(wide[i].first), wide[i].second.c_str());
            }
          }
          {
            std::map<std::string, size_t> wide_ops;
            std::map<std::string, std::string> example;
            for (uint32_t id : rise.order) {
              const auto& o = tape.ops[id];
              if (o.width < 2048) {
                continue;
              }
              std::string key = "w" + std::to_string(o.width) + " kind " + std::to_string(static_cast<int>(o.kind)) + " bop " + std::to_string(o.bop);
              if (o.kind == K::input) {
                const auto it = loc_to_name.find(o.imm);
                key += " " + (it == loc_to_name.end() ? std::string("?") : it->second);
              }
              ++wide_ops[key];
            }
            std::fprintf(stderr, "lnast_llvm: wide ops (>=2048 bits) by kind: %zu groups\n", wide_ops.size());
            size_t shown = 0;
            for (const auto& [k, n] : wide_ops) {
              if (++shown > 80) {
                break;
              }
              std::fprintf(stderr, "lnast_llvm:   wideop %zu %s\n", n, k.c_str());
            }
          }
          if (const char* trace = livehd::debug::env<"LHD_SIM_LNAST_TRACE_USERS">()) {
            absl::flat_hash_map<uint32_t, std::vector<uint32_t>> users;
            for (uint32_t id : rise.order) {
              const auto& o = tape.ops[id];
              if (o.kind == K::concat) {
                for (uint32_t j = 0; j < o.n; ++j) {
                  users[tape.refs[o.x + j].id].push_back(id);
                }
                continue;
              }
              for (const auto r : {o.a.id, o.b.id, o.c.id}) {
                if (r != Tape::none) {
                  users[r].push_back(id);
                }
              }
            }
            absl::flat_hash_map<uint32_t, std::string> root_of;
            for (const auto& root : rise.roots) {
              const auto it = loc_to_name.find(root.home != Tape::none ? root.home : root.loc);
              for (const auto id : {root.value.id, root.data.id, root.guard.id}) {
                if (id != Tape::none && it != loc_to_name.end()) {
                  root_of.emplace(id, it->second);
                }
              }
            }
            std::function<void(uint32_t, int)> walk = [&](uint32_t id, int depth) {
              const auto& o = tape.ops[id];
              const auto rt = root_of.find(id);
              std::fprintf(stderr, "lnast_llvm: users %*s op %u kind %d bop %u w %u%s%s\n", depth * 2, "", id, static_cast<int>(o.kind), o.bop, o.width,
                           rt == root_of.end() ? "" : " ROOT ", rt == root_of.end() ? "" : rt->second.c_str());
              if (depth >= 7 || rt != root_of.end()) {
                return;
              }
              size_t shown = 0;
              const auto next = users[id];  // a copy: the recursion inserts into `users` (a rehash moves the vectors)
              for (const auto u : next) {
                if (++shown > 4) {
                  break;
                }
                walk(u, depth + 1);
              }
            };
            walk(static_cast<uint32_t>(std::strtoul(trace, nullptr, 10)), 0);
          }
          if (const char* trace = livehd::debug::env<"LHD_SIM_LNAST_TRACE_OP">()) {
            std::function<void(uint32_t, int, int)> dump = [&](uint32_t id, int depth, int max) {
              if (id == Tape::none || depth > max) {
                return;
              }
              const auto& o = tape.ops[id];
              std::string extra;
              if (o.kind == K::input) {
                const auto it = loc_to_name.find(o.imm);
                extra = it == loc_to_name.end() ? "?" : it->second;
              }
              std::fprintf(stderr, "lnast_llvm: trace %*s op %u kind %d bop %u w %u imm %llu %s\n", depth * 2, "", id, static_cast<int>(o.kind), o.bop, o.width,
                           static_cast<unsigned long long>(o.imm), extra.c_str());
              if (o.kind == K::concat) {
                for (uint32_t j = 0; j < std::min<uint32_t>(o.n, 6); ++j) {
                  dump(tape.refs[o.x + j].id, depth + 1, max);
                }
                return;
              }
              dump(o.a.id, depth + 1, max);
              dump(o.b.id, depth + 1, max);
              dump(o.c.id, depth + 1, max);
            };
            dump(static_cast<uint32_t>(std::strtoul(trace, nullptr, 10)), 0, 9);
          }
          if (livehd::debug::env<"LHD_SIM_LNAST_KERNEL_ROOTS">() != nullptr) {
            for (size_t k = 0; k < rise.published.size(); ++k) {
              std::string first;
              for (const auto* root : rise.published[k]) {
                const auto it = loc_to_name.find(root->home != Tape::none ? root->home : root->loc);
                if (it != loc_to_name.end()) {
                  first = it->second;
                  break;
                }
              }
              std::fprintf(stderr, "lnast_llvm: kernel %s%zu roots %zu first %s\n", rise.tag.c_str(), k, rise.published[k].size(), first.c_str());
              if (k + 1 < rise.cut.size()) {
                using K5 = Tape::K;
                size_t n = 0, loops = 0, reads = 0, writes = 0;
                std::string arrays;
                for (uint32_t p = rise.cut[k]; p < rise.cut[k + 1]; ++p) {
                  const auto& o = tape.ops[rise.order[p]];
                  ++n;
                  loops += o.kind == K5::loop_end;
                  if (o.kind == K5::array_read || o.kind == K5::array_write) {
                    (o.kind == K5::array_read ? reads : writes)++;
                    const auto name = o.imm < regs_.size() ? regs_[o.imm].field.name : std::string("?");
                    if (arrays.find(name) == std::string::npos && arrays.size() < 400) {
                      arrays += " " + name;
                    }
                  }
                }
                {
                  std::vector<std::pair<uint32_t, uint32_t>> stack;  // (loop_begin id, position)
                  for (uint32_t p = rise.cut[k]; p < rise.cut[k + 1]; ++p) {
                    const auto& o = tape.ops[rise.order[p]];
                    if (o.kind == K5::loop_begin) {
                      stack.emplace_back(rise.order[p], p);
                    } else if (o.kind == K5::loop_end && !stack.empty()) {
                      const auto& b = tape.ops[stack.back().first];
                      std::fprintf(stderr, "lnast_llvm: loop e%zu trip %llu body %u carries %u depth %zu\n", k, static_cast<unsigned long long>(b.imm),
                                   p - stack.back().second, b.n, stack.size());
                      stack.pop_back();
                    }
                  }
                }
                if (const char* detail = livehd::debug::env<"LHD_SIM_LNAST_KERNEL_DETAIL">()) {
                  const std::string want = std::string(",") + detail + ",";
                  if (want.find("," + std::to_string(k) + ",") != std::string::npos) {
                    for (uint32_t p = rise.cut[k]; p < rise.cut[k + 1]; ++p) {
                      const auto& o = tape.ops[rise.order[p]];
                      std::fprintf(stderr,
                                   "lnast_llvm: detail e%zu op %u kind %d bop %u width %u a (%u,%u) b (%u,%u) c (%u,%u) imm %llu x "
                                   "%u n %u\n",
                                   k, rise.order[p], static_cast<int>(o.kind), o.bop, o.width, o.a.id, o.a.width, o.b.id, o.b.width, o.c.id, o.c.width,
                                   static_cast<unsigned long long>(o.imm), o.x, o.n);
                    }
                  }
                }
                std::fprintf(stderr, "lnast_llvm: kernel-ops %s%zu ops %zu loops %zu array_reads %zu array_writes %zu arrays:%s\n", rise.tag.c_str(), k, n,
                             loops, reads, writes, arrays.c_str());
              }
            }
          }
        }
        {  // plain results that read their own register: hold-like logic the guard detection did not take
          size_t self_ref = 0, self_ref_1bit = 0, not_self = 0, mux_top = 0;
          absl::flat_hash_set<uint32_t> sels;
          std::vector<std::pair<uint32_t, int>> work;
          for (const auto& root : rise.roots) {
            if (root.guarded || root_mode(rise, root) == 0) {
              continue;
            }
            bool found = false;
            work.clear();
            work.emplace_back(root.value.id, 0);
            while (!work.empty() && !found) {
              const auto [id, depth] = work.back();
              work.pop_back();
              if (id == root.q) {
                found = true;
                break;
              }
              if (depth >= 4 || Tape::is_free(tape.ops[id].kind)) {
                continue;
              }
              tape.for_each_operand(tape.ops[id], [&](const Tape::Ref& r) { work.emplace_back(r.id, depth + 1); });
            }
            if (found) {
              ++self_ref;
              self_ref_1bit += root.value.width == 1 ? 1 : 0;
              if (tape.ops[root.value.id].kind == Tape::K::mux) {
                ++mux_top;
                sels.insert(tape.ops[root.value.id].a.id);
              }
            } else {
              ++not_self;
            }
          }
          size_t on_total = 0, on_mux_q = 0, on_self = 0, on_unconditional = 0;
          absl::flat_hash_set<uint32_t> on_sels;
          for (const auto& root : rise.roots) {
            if (!root.guarded || root_mode(rise, root) != 1) {
              continue;
            }
            ++on_total;
            const auto& d = tape.ops[root.data.id];
            if (d.kind == Tape::K::mux && (d.b.id == root.q || d.c.id == root.q)) {
              ++on_mux_q;
              on_sels.insert(d.a.id);
            }
            bool found = false;
            work.clear();
            work.emplace_back(root.data.id, 0);
            while (!work.empty() && !found) {
              const auto [id, depth] = work.back();
              work.pop_back();
              if (id == root.q) {
                found = true;
                break;
              }
              if (depth >= 4 || Tape::is_free(tape.ops[id].kind)) {
                continue;
              }
              tape.for_each_operand(tape.ops[id], [&](const Tape::Ref& r) { work.emplace_back(r.id, depth + 1); });
            }
            on_self += found ? 1 : 0;
            on_unconditional += (root.q == Tape::none) ? 1 : 0;
          }
          std::fprintf(stderr,
                       "lnast_llvm: always-on guarded results: %zu, data = mux with own register arm: %zu (%zu distinct selects), "
                       "reads own register within 4 ops: %zu, no register read op: %zu\n",
                       on_total, on_mux_q, on_sels.size(), on_self, on_unconditional);
          {
            absl::flat_hash_map<uint64_t, size_t> members;
            for (const auto& root : rise.roots) {
              if (root.guarded && root_mode(rise, root) == 2) {
                ++members[(static_cast<uint64_t>(root.guard.id) << 1) | (root.when_zero ? 1u : 0u)];
              }
            }
            size_t ones = 0, big = 0, mid = 0, total = 0;
            std::vector<size_t> counts;
            for (const auto& [key, n] : members) {
              counts.push_back(n);
              ones += n == 1 ? 1 : 0;
              mid += n >= 8 ? 1 : 0;
              big += n >= 64 ? 1 : 0;
              total += n;
            }
            std::ranges::sort(counts, std::greater<>{});
            std::fprintf(stderr,
                         "lnast_llvm: guard sharing: %zu guarded results under %zu guards, %zu guards with one result, %zu with "
                         ">=8, %zu with >=64; largest:",
                         total, members.size(), ones, mid, big);
            for (size_t i = 0; i < std::min<size_t>(8, counts.size()); ++i) {
              std::fprintf(stderr, " %zu", counts[i]);
            }
            std::fprintf(stderr, "\n");
          }
          {  // structural duplicates over the flattened tape (value numbering of the pure ops)
            using K3 = Tape::K;
            absl::flat_hash_map<uint32_t, uint32_t> vn;  // op id -> representative id
            absl::flat_hash_map<std::string, uint32_t> seen;
            size_t dup = 0, considered = 0, dup_by_kind[32] = {0}, count_by_kind[32] = {0};
            const auto rep = [&](const Tape::Ref& r) {
              const auto it = vn.find(r.id);
              return it == vn.end() ? r.id : it->second;
            };
            for (const auto i : rise.order) {
              const auto& o = tape.ops[i];
              switch (o.kind) {
                case K3::resize         :
                case K3::concat         :
                case K3::unary_not      :
                case K3::reduce_or      :
                case K3::count_bits     :
                case K3::bitfield_insert:
                case K3::sign_extend    :
                case K3::binary         :
                case K3::mux            :
                case K3::lane_get       : break;
                default                 : continue;
              }
              ++considered;
              ++count_by_kind[static_cast<size_t>(o.kind) & 31];
              std::string key;
              key.reserve(48);
              const auto put = [&](uint64_t x) { key.append(reinterpret_cast<const char*>(&x), sizeof x); };
              put(static_cast<uint64_t>(o.kind));
              put(o.bop);
              put(o.unsign);
              put(o.width);
              put(o.imm);
              for (const auto* r : {&o.a, &o.b, &o.c}) {
                put(r->id == Tape::none ? ~uint64_t{0} : rep(*r));
                put(r->width);
                put(r->unsign);
              }
              if (o.kind == K3::concat) {
                for (uint32_t j = 0; j < o.n; ++j) {
                  put(rep(tape.refs[o.x + j]));
                  put(tape.refs[o.x + j].width);
                }
              }
              auto [it, added] = seen.try_emplace(std::move(key), i);
              if (!added) {
                vn[i] = it->second;
                ++dup;
                ++dup_by_kind[static_cast<size_t>(o.kind) & 31];
              }
            }
            std::fprintf(stderr,
                         "lnast_llvm: value numbering: %zu of %zu pure ops duplicate an earlier op (mux %zu/%zu, binary %zu/%zu, "
                         "concat %zu/%zu, resize %zu/%zu)\n",
                         dup, considered, dup_by_kind[static_cast<size_t>(K3::mux)], count_by_kind[static_cast<size_t>(K3::mux)],
                         dup_by_kind[static_cast<size_t>(K3::binary)], count_by_kind[static_cast<size_t>(K3::binary)],
                         dup_by_kind[static_cast<size_t>(K3::concat)], count_by_kind[static_cast<size_t>(K3::concat)],
                         dup_by_kind[static_cast<size_t>(K3::resize)], count_by_kind[static_cast<size_t>(K3::resize)]);
          }
          {  // ops needed only under one guard: they could be computed inside its branch (region_tags,
             // counted by assign_regions, which always runs under LHD_SIM_LNAST_TIME)
            const auto [only_one, several, many, dead] = rise.tag_counts;
            std::fprintf(stderr,
                         "lnast_llvm: ops needed under exactly one guard: %zu, under several guards only: %zu, always: %zu, other: "
                         "%zu (of %zu)\n",
                         only_one, several, many, dead, rise.order.size());
          }
          {  // sequential liveness: what can influence an output (through registers and memories)?
            using K4 = Tape::K;
            std::vector<uint8_t> seen(tape.ops.size(), 0), reg_live(rise.roots.size(), 0);
            absl::flat_hash_map<size_t, std::vector<size_t>> roots_of_home;  // register field loc -> its roots in rise
            for (size_t r = 0; r < rise.roots.size(); ++r) {
              roots_of_home[rise.roots[r].home != Tape::none ? rise.roots[r].home : rise.roots[r].loc].push_back(r);
            }
            absl::flat_hash_map<uint64_t, std::vector<uint32_t>> writes_of_array;
            for (uint32_t i = 0; i < tape.ops.size(); ++i) {
              if (tape.ops[i].kind == K4::array_write || tape.ops[i].kind == K4::array_clear) {
                writes_of_array[tape.ops[i].imm].push_back(i);
              }
            }
            absl::flat_hash_set<uint64_t> array_live;
            std::vector<uint32_t> live_work;
            const auto push = [&](uint32_t id) {
              if (id != Tape::none && seen[id] == 0) {
                seen[id] = 1;
                live_work.push_back(id);
              }
            };
            for (const auto& root : settle.roots) {
              root_operands(settle, root, [&](const Tape::Ref& r) { push(r.id); });
            }
            for (const auto& [array, list] : writes_of_array) {  // conservative: every memory write stays
              array_live.insert(array);
              for (const auto w : list) {
                push(w);
              }
            }
            while (!live_work.empty()) {
              const auto id = live_work.back();
              live_work.pop_back();
              const auto& o = tape.ops[id];
              if (o.kind == K4::input) {
                if (auto it = roots_of_home.find(static_cast<size_t>(o.imm)); it != roots_of_home.end()) {
                  for (const auto r : it->second) {
                    if (reg_live[r] == 0) {
                      reg_live[r] = 1;
                      const auto& root = rise.roots[r];
                      if (root.guarded) {
                        push(root.guard.id);
                        push(root.data.id);
                      } else {
                        push(root.value.id);
                      }
                      push(root.q);
                    }
                  }
                }
                continue;
              }
              if (o.kind == K4::array_read && array_live.insert(o.imm).second) {
                for (const auto w : writes_of_array[o.imm]) {
                  push(w);
                }
              }
              tape.for_each_operand(o, [&](const Tape::Ref& r) { push(r.id); });
            }
            size_t live_roots = 0, live_ops = 0, total_ops = 0;
            for (size_t r = 0; r < rise.roots.size(); ++r) {
              live_roots += reg_live[r];
            }
            for (const auto i : rise.order) {
              ++total_ops;
              live_ops += seen[i];
            }
            std::fprintf(stderr, "lnast_llvm: observable from the outputs: %zu of %zu register results, %zu of %zu rise ops (%zu arrays read)\n", live_roots,
                         rise.roots.size(), live_ops, total_ops, array_live.size());
          }
          std::fprintf(stderr,
                       "lnast_llvm: plain results: %zu read their own register within 4 ops (%zu 1-bit, %zu top-level mux on %zu "
                       "distinct selects), %zu do not\n",
                       self_ref, self_ref_1bit, mux_top, sels.size(), not_self);
        }
        size_t plain = 0, guarded = 0, pend = 0, spills = 0, unread = 0;
        for (View* v : {&rise, &fall, &settle}) {
          for (const auto& root : v->roots) {
            const auto mode = root_mode(*v, root);
            if (mode == 0) {
              continue;
            }
            const auto self = static_cast<uint32_t>(v->first_bit + root.kernel);
            if (gate.marks(is_pending(root) ? root.home : root.loc, self).empty()) {
              ++unread;
            } else if (is_pending(root)) {
              ++pend;
            } else if (root.guarded && mode == 2) {
              ++guarded;
            } else {
              ++plain;
            }
          }
          for (const auto i : v->order) {
            spills += v->spill[i] != 0 && !v->folded(i) ? 1 : 0;
          }
        }
        std::fprintf(stderr,
                     "lnast_llvm: gating compares: %zu plain stores, %zu guarded, %zu pending, %zu boundary values; %zu results "
                     "nobody waits on\n",
                     plain, guarded, pend, spills, unread);
      }
    }

    // Dirty bits and input ports precede the instance state and its edge shadow banks.
    auto place = [&](size_t loc) {
      if (tape.locs[loc] == Tape::none) {
        tape.locs[loc] = words_;
        words_ += (tape.loc_bits[loc] + 63) / 64;
      }
    };
    if (gate.on) {
      place(gate.dirty_loc);
      place(gate.next_loc);
      gate.dirty_word = tape.locs[gate.dirty_loc];
      gate.next_word = tape.locs[gate.next_loc];
    }
    if (undefined_any_loc != Tape::none) {
      place(undefined_any_loc);
      gate.undefined_any_word = static_cast<int64_t>(tape.locs[undefined_any_loc]);
      gate.is_undefined_array.assign(tape.arrays.size(), 0);
      for (const auto& site : undefined_sites_) {
        gate.is_undefined_array[site.array] = 1;
      }
    }
    for (auto& f : top_->in) {
      if (!top_->clocks.contains(f.name)) {
        place(f.word);
      }
    }
    // collect_attrs visits each occurrence in declaration order before its
    // children. Give all current registers and memories that physical order:
    // another instance has the same offsets even if its clock schedule can
    // publish a different subset of registers in place.
    for (const auto& reg : regs_) {
      place(reg.field.word);
    }
    std::vector<Cgen_llvm::State_span> commit_spans[2];
    size_t d_base[2], q_words[2];
    for (int e = 0; e < 2; ++e) {
      d_base[e] = words_;
      for (size_t i = 0; i < regs_.size(); ++i) {
        if (pending[i] == Tape::none || regs_[i].negedge != (e == 1)) {
          continue;
        }
        const auto dest = tape.locs[regs_[i].field.word];
        const size_t start = words_;
        place(pending[i]);
        auto& spans = commit_spans[e];
        if (!spans.empty() && spans.back().word + spans.back().words == dest) {
          spans.back().words += words_ - start;
        } else {
          spans.push_back({dest, words_ - start});
        }
      }
      q_words[e] = words_ - d_base[e];
    }
    // Only private values crossing kernels occupy subwords. Each has its own
    // naturally aligned byte, halfword or word. Checkpoint-visible fields,
    // reset conditions and memory arrays keep their full-word ABI.
    tape.spill_byte.assign(tape.locs.size(), -1);
    size_t next_byte = 0;
    for (size_t loc = 0; loc < tape.locs.size(); ++loc) {
      if constexpr (std::endian::native == std::endian::little) {
        if (loc >= first_spill && loc < past_spill && tape.loc_bits[loc] <= 32) {
          const size_t bytes = std::bit_ceil((tape.loc_bits[loc] + 7u) / 8u);
          next_byte = ((next_byte == 0 ? words_ * 8 : next_byte) + bytes - 1) & ~(bytes - 1);
          tape.locs[loc] = next_byte / 8;
          tape.spill_byte[loc] = static_cast<int8_t>(next_byte % 8);
          next_byte += bytes;
          words_ = (next_byte + 7) / 8;
          continue;
        }
      }
      next_byte = 0;
      place(loc);  // memories, outputs, clock-gate latches and boundary words, in creation order
    }
    for (auto& f : top_->in) {
      if (!top_->clocks.contains(f.name)) {
        f.word = tape.locs[f.word];
      }
    }
    for (auto& r : regs_) {
      r.field.word = tape.locs[r.field.word];
    }
    for (auto& f : top_->out) {
      f.word = tape.locs[f.word];
    }
    timer.lap("prune + cut + layout");
    // Where the caller reads the predicate of each region kernel (lnast_llvm.hpp, edge_guards).
    if (std::ranges::any_of(rise.kguard, [](int32_t g) { return g >= 0; })) {
      res.edge_guards.assign(rise.cut.size() - 1, Result::Guard{});
      for (size_t c = 0; c < rise.kguard.size(); ++c) {
        if (rise.kguard[c] < 0) {
          continue;
        }
        const auto& r = rise.regions[static_cast<size_t>(rise.kguard[c])];
        const auto& d = tape.ops[r.pred.id];
        auto& g = res.edge_guards[c];
        if (d.kind == Tape::K::input) {
          g.word = static_cast<int64_t>(tape.locs[static_cast<size_t>(d.imm)]);
        } else {
          const auto loc = rise.slot[r.pred.id];
          const int byte = tape.spill_byte[loc];
          g.word = static_cast<int64_t>(tape.locs[loc]);
          g.shift = byte < 0 ? 0u : static_cast<uint32_t>(byte * 8);
        }
        g.width = std::min<uint32_t>(r.pred.width, d.width);
        g.neg = r.neg;
      }
    }

    // ---- kernels: replayed and compiled on the shared workers ----
    const auto stem = out.object.ends_with(".llvm.o") ? out.object.substr(0, out.object.size() - 7) : out.object;
    std::vector<Kernel_job> jobs;
    for (const View* v : {&rise, &fall, &settle}) {
      auto& names = v == &rise ? res.edge_functions : v == &fall ? res.fall_functions : res.settle_functions;
      for (size_t c = 0; c + 1 < v->cut.size(); ++c) {
        Kernel_job job;
        job.name = std::format("{}_{}{}", out.symbol, v->tag, c);
        job.object = std::format("{}-{}{}.llvm.o", stem, v->tag, c);
        job.view = v;
        job.index = c;
        job.begin = v->cut[c];
        job.end = v->cut[c + 1];
        names.push_back(job.name);
        jobs.push_back(std::move(job));
      }
    }
    plan_constant_bindings(tape, jobs);
    const size_t words = words_;
    {
      struct Encoded {
        std::string bitcode;
        Cgen_llvm::Kernel_binding binding;
      };
      std::vector<std::future<Encoded>> encoded;
      {
        livehd::sim::Compile_workers workers;
        for (const auto& job : jobs) {
          encoded.push_back(workers.submit(
              [&tape, &job, &gate, words] {
                Encoded item;
                build_kernel(tape, job, gate, words, item.bitcode, item.binding);
                return item;
              },
              std::max<uint64_t>(1, job.end - job.begin)));
        }
      }
      struct Group {
        size_t leader;
        std::vector<Cgen_llvm::Kernel_binding> instances;
      };
      absl::flat_hash_map<std::string, Group> groups;
      for (size_t i = 0; i < jobs.size(); ++i) {
        auto item = encoded[i].get();
        auto [it, added] = groups.try_emplace(std::move(item.bitcode), Group{i, {}});
        it->second.instances.push_back(std::move(item.binding));
        if (added) {
          res.objects.push_back(jobs[i].object);
        }
      }
      // Workers refer to immutable map entries. Join even when one fails.
      // Keep the object manifest in phase order, independent of worker order.
      std::vector<std::future<size_t>> running;
      livehd::sim::Compile_workers writers;
      for (const auto& [code, group] : groups) {
        const auto& job = jobs[group.leader];
        running.push_back(writers.submit(
            [&code, &group, &job, &out] {
              std::string error;
              size_t count;
              if (!Cgen_llvm::write_kernel_group(code, group.instances, job.object, out.incremental ? job.object.substr(0, job.object.size() - 1) + "k" : "",
                                                 out.dump_bitcode, count, error)) {
                bail("llvm: " + error);
              }
              return count;
            },
            std::max<uint64_t>(1, job.end - job.begin)));
      }
      for (auto& f : running) {
        res.instructions += f.get();
      }
    }
    timer.lap("kernels (LLVM, parallel)");

    // ---- the commit kernels: next state becomes state; a register in reset takes its initial value ----
    for (int e = 0; e < 2; ++e) {
      const auto& conditions = reset_conditions[e];
      if (q_words[e] == 0 && conditions.empty()) {
        continue;
      }
      const View& v = e == 0 ? rise : fall;
      std::vector<Cgen_llvm::State_input> layout;
      for (const auto id : conditions) {
        const auto& d = tape.ops[id];
        layout.push_back({tape.locs[d.kind == Tape::K::input ? static_cast<size_t>(d.imm) : v.slot[id]], d.width, d.unsign, 0});
      }
      auto& name = e == 0 ? res.commit_function : res.fall_commit_function;
      name = out.symbol + (e == 0 ? "_c" : "_d");
      Cgen_llvm k(name, Cgen_llvm::State_layout{words, layout});
      std::string error;
      // The reset conditions were stored by this edge's kernels: read them before the copy below.
      std::vector<V> active;
      for (size_t i = 0; i < conditions.size(); ++i) {
        const auto& d = tape.ops[conditions[i]];
        if (auto c = v.folded(conditions[i])) {
          active.push_back(k.constant(d.width, *c, d.unsign));
        } else {
          active.push_back(d.kind == Tape::K::constant ? k.constant(d.width, d.imm, d.unsign) : k.input(i));
        }
      }
      if (!k.commit_state(d_base[e], commit_spans[e], error)) {
        bail("commit: " + error);
      }
      // The registers just copied changed NOW: what their kernels marked for it becomes current.
      if (gate.on && q_words[e] != 0 && !k.merge_state_words(gate.dirty_word, gate.next_word, gate.words(), error)) {
        bail("commit: " + error);
      }
      for (size_t i = 0; i < conditions.size(); ++i) {
        std::vector<std::pair<size_t, V>> stores;
        for (const auto& item : reset_items_) {
          if (item.active.id == conditions[i] && regs_[item.idx].negedge == (e == 1)) {
            const auto& f = regs_[item.idx].field;
            stores.emplace_back(f.word, k.constant_words(f.bits, twos_words(item.init, f.bits), !f.sign));
          }
        }
        // A register in reset is not what its kernel stored: every kernel runs again (reset is rare).
        if (!k.state_store_if(active[i], stores, gate.all())) {
          bail("commit: register reset");
        }
      }
      const auto object = stem + (e == 0 ? "-c.llvm.o" : "-d.llvm.o");
      if (!k.write_object(object, error, true, out.incremental ? object.substr(0, object.size() - 1) + "k" : "", nullptr, out.dump_bitcode)) {
        bail("llvm: " + error);
      }
      res.instructions += k.instruction_count();
      res.objects.push_back(object);
    }
    timer.lap("commit kernels");
    if (timer.on) {
      std::fprintf(stderr,
                   "lnast_llvm: %zu ops (%zu rise, %zu fall, %zu settle live; %llu + %llu + %llu words of code), %zu + %zu + %zu "
                   "kernels%s, %zu state words, %zu registers in place, %zu + %zu words copied at commit, %zu latches\n",
                   tape.ops.size(), rise.count_live(), fall.count_live(), settle.count_live(), static_cast<unsigned long long>(rise.size),
                   static_cast<unsigned long long>(fall.size), static_cast<unsigned long long>(settle.size), res.edge_functions.size(),
                   res.fall_functions.size(), res.settle_functions.size(), gate.on ? " (activity gated)" : "", words, in_place, q_words[0], q_words[1],
                   latch_ops_.size());
      // What the rise view publishes: results by shape, and how many distinct enables the guarded ones share.
      size_t plain = 0, guarded = 0, guarded_in_place = 0, folded_on = 0;
      absl::flat_hash_set<uint32_t> guards;
      absl::flat_hash_map<uint32_t, size_t> kind_count;
      for (const auto& root : rise.roots) {
        const auto mode = root_mode(rise, root);
        if (mode == 0) {
          continue;
        }
        if (!root.guarded) {
          ++plain;
        } else {
          ++guarded;
          folded_on += mode == 1 ? 1 : 0;
          guarded_in_place += root.loc == root.home ? 1 : 0;
          guards.insert(root.guard.id);
        }
      }
      for (const auto i : rise.order) {
        ++kind_count[static_cast<uint32_t>(tape.ops[i].kind)];
      }
      std::fprintf(stderr, "lnast_llvm: rise roots: %zu plain, %zu guarded (%zu in place, %zu always on, %zu distinct guards)\n", plain, guarded,
                   guarded_in_place, folded_on, guards.size());
      std::string kinds;
      for (const auto& [k, n] : kind_count) {
        kinds += std::format(" k{}={}", k, n);
      }
      std::fprintf(stderr, "lnast_llvm: rise ops by kind:%s\n", kinds.c_str());
    }

    std::vector<Field> state_inputs;
    for (const auto& f : top_->in) {
      if (!top_->clocks.contains(f.name)) {
        state_inputs.push_back(f);
        if (livehd::graph_util::is_activation_port(f.name)) {
          state_inputs.back().has_init = true;
          state_inputs.back().init_words = {1};
        }
      } else {
        res.clocks.push_back(f.name);
      }
    }
    std::vector<Field> reg_fields;
    for (auto& r : regs_) {
      Field f = r.field;
      if (r.mem_size != 0) {
        f.entries = r.mem_size;
        f.entry_bits = r.field.bits;
        f.image_path = r.image_path;
        f.image_radix = r.image_radix;
        f.bits = static_cast<uint32_t>(Cgen_llvm::array_state_words(r.field.bits, r.mem_size) * 64);
        f.sign = false;
      }
      if (r.initial) {
        f.has_init = true;
        if (r.mem_size == 0) {
          f.init_words = twos_words(*r.initial, std::max<uint32_t>(f.bits, 1));
        } else if (r.image) {
          // Entry-major little-endian words, (entry_bits + 63) / 64 per entry: power_on puts each entry.
          const uint32_t whole = static_cast<uint32_t>(r.mem_size * r.field.bits);
          const auto all = twos_words(*r.image, whole);
          const size_t nw = (r.field.bits + 63) / 64;
          auto bit = [&](uint64_t i) { return ((all[i / 64] >> (i % 64)) & 1) != 0; };
          f.init_words.assign(nw * r.mem_size, 0);
          for (uint64_t e = 0; e < r.mem_size; ++e) {
            for (uint32_t b = 0; b < r.field.bits; ++b) {
              if (bit(e * r.field.bits + b)) {
                f.init_words[e * nw + b / 64] |= uint64_t{1} << (b % 64);
              }
            }
          }
        }
      } else if (r.mem_size != 0) {
        f.fill = r.reset_pin ? 2 : 0;  // a memory nothing initializes and nothing resets powers on zero
      } else {
        f.fill = r.reset_pin ? 2 : 1;
      }
      reg_fields.push_back(f);
    }
    for (const auto& u : unknown_sites_) {  // a drawn `?` literal: random at power-on whatever the init policy
      Field f;
      f.name = u.name;
      f.bits = u.bits;
      f.word = tape.locs[u.loc];
      f.fill = 2;
      reg_fields.push_back(f);
    }
    res.undefined_any_word = gate.undefined_any_word;
    res.checks_on_word = checks_on_ == Tape::none ? -1 : static_cast<int64_t>(tape.locs[tape.arrays[checks_on_].loc]);
    for (const auto& site : undefined_sites_) {
      res.undefined.push_back({site.what, site.where, tape.locs[tape.arrays[site.array].loc], livehd::graph_util::is_lgundef_error(site.what)});
    }
    for (const auto& h : hidden_) {  // a clock gate's enable latch: state like any other (checkpoints)
      Field f;
      f.name = h.name;
      f.bits = 1;
      f.word = tape.locs[h.loc];
      f.has_init = true;
      f.init_words.assign(1, 0);
      reg_fields.push_back(f);
    }
    res.inputs = state_inputs;
    res.outputs = top_->out;
    res.regs = reg_fields;
    res.words = words;
    res.gate_word = gate.dirty_word;
    res.gate_bits = gate.on ? gate.bits : 0;
    res.ok = true;
  } catch (const Unsupported& u) {
    res.ok = false;
    res.why = u.why;
  }
  return res;
}

}  // namespace

namespace {
std::string symbol_of(const Lnast& ln) {
  std::string name(ln.get_top_module_name());
  if (name.empty()) {
    name = "top";
  }
  for (auto& ch : name) {
    if (!std::isalnum(static_cast<unsigned char>(ch))) {
      ch = '_';
    }
  }
  return "lnast_" + name;
}
}  // namespace

Result generate(const Lnast& ln, const std::vector<std::shared_ptr<Lnast>>& lib, const std::string& dir) {
  std::filesystem::create_directories(dir);
  const auto symbol = symbol_of(ln);
  return generate_sim(ln, lib, Sim_objects{symbol, dir + "/kernel.llvm.o"});
}

Result generate_sim(const Lnast& ln, const std::vector<std::shared_ptr<Lnast>>& lib, const Sim_objects& out) {
  Sim_objects o = out;
  if (o.symbol.empty()) {
    o.symbol = symbol_of(ln);
  }
  absl::flat_hash_set<Loop_site> expanded;
  for (;;) {
    try {
      Gen g(ln, lib, o.symbol, expanded);
      return g.run(o);
    } catch (const Expand_loop& loop) {
      expanded.insert(loop.site);
    } catch (const Ungate_retry&) {
      o.dirty = "off";
    }
  }
}

}  // namespace livehd::lnast_llvm
