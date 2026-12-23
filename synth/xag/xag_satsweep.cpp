// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "xag_satsweep.hpp"

#include <algorithm>
#include <limits>
#include <unordered_map>

// The C ABI of the SAT bridge compiled into the cvc5 package (packages/cvc5_sat.cpp): the same pinned,
// symbol-privatized CaDiCaL that placement uses. Only this file reaches it.
extern "C" {
void* lhd_sat_create(int);
void lhd_sat_destroy(void*);
void lhd_sat_variables(void*, unsigned);
void lhd_sat_clause(void*, const int*, unsigned);
int lhd_sat_solve(void*, const int*, unsigned, unsigned, unsigned);
int lhd_sat_value(void*, unsigned);
void lhd_sat_prefer(void*, int);
}

namespace livehd::xag {
namespace {
// SplitMix64: fixed seeds keep every pattern, phase and fill reproducible.
uint64_t mix(uint64_t& state) {
  state += 0x9E3779B97F4A7C15ULL;
  uint64_t z = state;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}
Xsignal flip(Xsignal s, bool inverted) { return {s.id, s.inverted != inverted}; }

constexpr uint32_t cex_fills = 8;         // patterns per counterexample (free inputs take random values)
constexpr uint32_t justify_words = 8;     // words per justification round
constexpr uint32_t justify_nodes = 4096;  // nodes visited per justified request
constexpr uint32_t justify_tries = 64;    // requests tried per pattern
constexpr uint32_t justify_pack = 16;     // requests packed per pattern
constexpr uint64_t hash_seed = 0x243F6A8885A308D3ULL;

// One 64-pattern word per node, in node order (ids are topological).
class Simulator {
public:
  explicit Simulator(const Xag& g) : g_(g) {
    for (Id id = 1; id < g.size(); ++id) {
      if (g.node(id).kind == Xag::Kind::source) {
        source_ids_.push_back(id);
      }
    }
  }
  size_t inputs() const { return source_ids_.size(); }
  Id source_id(uint32_t index) const { return source_ids_[index]; }
  const std::vector<Id>& source_ids() const { return source_ids_; }
  void run(std::span<const uint64_t> in, std::vector<uint64_t>& out) const {
    out.assign(g_.size(), 0);
    for (Id id = 1; id < g_.size(); ++id) {
      const auto& n = g_.node(id);
      if (n.kind == Xag::Kind::source) {
        out[id] = in[n.source_index];
      } else if (n.kind != Xag::Kind::constant) {
        const uint64_t a = out[n.inputs[0].id] ^ (n.inputs[0].inverted ? ~0ULL : 0);
        const uint64_t b = out[n.inputs[1].id] ^ (n.inputs[1].inverted ? ~0ULL : 0);
        out[id] = n.kind == Xag::Kind::and_gate ? (a & b) : (a ^ b);
      }
    }
  }

private:
  const Xag& g_;
  std::vector<Id> source_ids_;
};

// Complete words plus one word that collects counterexamples. Its unused bits
// hold the all-zero pattern, a valid assignment.
class Signatures {
public:
  Signatures(const Xag& g, const Simulator& sim) : g_(g), sim_(sim), cex_inputs_(sim.inputs(), 0) {
    sim_.run(cex_inputs_, zero_col_);
    cex_col_ = zero_col_;
  }
  size_t words() const { return cols_.size(); }
  void push(std::vector<uint64_t> col) {
    if (!keys_.empty()) {
      for (Id id = 0; id < col.size(); ++id) {
        keys_[id] = step(keys_[id], col[id], id);
      }
    }
    cols_.push_back(std::move(col));
  }
  void cache_keys() {
    keys_.assign(g_.size(), hash_seed);
    for (Id id = 0; id < g_.size(); ++id) {
      for (const auto& c : cols_) {
        keys_[id] = step(keys_[id], c[id], id);
      }
    }
  }
  bool phase(Id n) const { return cols_[0][n] & 1; }
  uint64_t key(Id n) const { return keys_[n]; }
  bool same(Id a, Id b) const {
    const uint64_t mask = phase(a) != phase(b) ? ~0ULL : 0;
    for (const auto& c : cols_) {
      if ((c[a] ^ mask) != c[b]) {
        return false;
      }
    }
    return (cex_col_[a] ^ mask) == cex_col_[b];
  }
  bool zero(Id n) const {
    const uint64_t mask = phase(n) ? ~0ULL : 0;
    for (const auto& c : cols_) {
      if ((c[n] ^ mask) != 0) {
        return false;
      }
    }
    return (cex_col_[n] ^ mask) == 0;
  }
  // Adds a counterexample (per source index: 1, 0 or -1 when free) to the
  // partial word. Returns true when an earlier full partial word became a
  // complete word, so the keys changed. Once max_words complete words exist and
  // the partial word is full, saturated() turns true and nothing is added.
  bool add(std::span<const int8_t> model, uint64_t& seed, uint32_t max_words) {
    bool rekeyed = false;
    if (cex_bits_ + cex_fills > 64) {
      if (cols_.size() >= max_words) {
        saturated_ = true;
        return false;
      }
      std::vector<uint64_t> full;
      sim_.run(cex_inputs_, full);
      push(std::move(full));
      std::fill(cex_inputs_.begin(), cex_inputs_.end(), 0);
      cex_bits_ = 0;
      rekeyed = true;
    }
    for (uint32_t f = 0; f < cex_fills; ++f) {
      const uint64_t bit = 1ULL << (cex_bits_ + f);
      for (size_t i = 0; i < cex_inputs_.size(); ++i) {
        const bool v = model[i] < 0 ? (mix(seed) & 1) : model[i] > 0;
        if (v) {
          cex_inputs_[i] |= bit;
        }
      }
    }
    cex_bits_ += cex_fills;
    sim_.run(cex_inputs_, cex_col_);
    return rekeyed;
  }
  bool saturated() const { return saturated_; }

private:
  uint64_t step(uint64_t h, uint64_t word, Id n) const {
    const uint64_t mask = phase(n) ? ~0ULL : 0;
    h = (h ^ (word ^ mask)) * 0x9E3779B97F4A7C15ULL;
    return h ^ (h >> 29);
  }
  const Xag& g_;
  const Simulator& sim_;
  std::vector<std::vector<uint64_t>> cols_;
  std::vector<uint64_t> keys_;
  std::vector<uint64_t> cex_inputs_;
  uint32_t cex_bits_ = 0;
  bool saturated_ = false;
  std::vector<uint64_t> cex_col_, zero_col_;
};

// SAT-free, incomplete backward justification of wanted node values to source
// values. The simulation decides which attempts worked, so a bad guess only
// costs a pattern.
class Justify {
public:
  Justify(const Xag& g, size_t inputs) : value_(inputs, 2), g_(g), mark_(g.size(), 0), epoch_(g.size(), 0) {}
  std::vector<uint32_t> touched;
  std::vector<uint8_t> value_;  // per source index: 0, 1, or 2 when unassigned

  void clear() {
    for (auto i : touched) {
      value_[i] = 2;
    }
    touched.clear();
  }
  // Extends the current assignment so every (node, value) holds, or leaves it as it was.
  bool add(std::span<const std::pair<Id, bool>> wanted, uint64_t& seed) {
    const size_t mark = touched.size();
    if (++now_ == 0) {
      std::fill(epoch_.begin(), epoch_.end(), 0);
      now_ = 1;
    }
    stack_.assign(wanted.rbegin(), wanted.rend());
    uint32_t budget = justify_nodes;
    bool ok = true;
    while (!stack_.empty()) {
      const auto [node, want] = stack_.back();
      stack_.pop_back();
      if (budget-- == 0) {
        ok = false;
        break;
      }
      if (epoch_[node] != now_) {
        epoch_[node] = now_;
        mark_[node] = 0;
      }
      const uint8_t bit = want ? 2 : 1;
      if (mark_[node] & bit) {
        continue;
      }
      if (mark_[node]) {  // wanted at both values
        ok = false;
        break;
      }
      mark_[node] |= bit;
      const auto& n = g_.node(node);
      if (n.kind == Xag::Kind::source) {
        auto& v = value_[n.source_index];
        if (v == 2) {
          v = want;
          touched.push_back(n.source_index);
        } else if (v != want) {
          ok = false;
          break;
        }
        continue;
      }
      if (n.kind == Xag::Kind::constant) {
        if (want) {  // node 0 is the constant false
          ok = false;
          break;
        }
        continue;
      }
      const auto a = n.inputs[0], b = n.inputs[1];
      if (n.kind == Xag::Kind::and_gate) {
        if (want) {
          stack_.push_back({b.id, !b.inverted});
          stack_.push_back({a.id, !a.inverted});
        } else {
          // One controlling input suffices: prefer one already there.
          const std::pair<Id, bool> ca{a.id, a.inverted}, cb{b.id, b.inverted};
          stack_.push_back(holds(ca) ? ca : (holds(cb) || (mix(seed) & 1)) ? cb : ca);
        }
      } else {
        // XOR: keep the value one input already has, else pick it at random.
        const auto known = [&](Xsignal s) -> int {
          if (epoch_[s.id] == now_ && (mark_[s.id] == 1 || mark_[s.id] == 2)) {
            return (mark_[s.id] == 2) != s.inverted;
          }
          const auto& m = g_.node(s.id);
          if (m.kind == Xag::Kind::source && value_[m.source_index] != 2) {
            return (value_[m.source_index] == 1) != s.inverted;
          }
          return -1;
        };
        int va = known(a);
        if (va < 0) {
          const int vb = known(b);
          va = vb >= 0 ? (want != (vb == 1)) : static_cast<int>(mix(seed) & 1);
        }
        const bool vb = want != (va == 1);  // signal values: va ^ vb == want
        stack_.push_back({b.id, vb != b.inverted});
        stack_.push_back({a.id, (va == 1) != a.inverted});
      }
    }
    if (!ok) {
      for (size_t i = mark; i < touched.size(); ++i) {
        value_[touched[i]] = 2;
      }
      touched.resize(mark);
    }
    return ok;
  }

private:
  bool holds(std::pair<Id, bool> x) const {
    if (epoch_[x.first] == now_ && (mark_[x.first] & (x.second ? 2 : 1))) {
      return true;
    }
    const auto& m = g_.node(x.first);
    return m.kind == Xag::Kind::source && value_[m.source_index] == static_cast<uint8_t>(x.second);
  }
  const Xag& g_;
  std::vector<uint8_t> mark_;
  std::vector<uint32_t> epoch_;
  uint32_t now_ = 0;
  std::vector<std::pair<Id, bool>> stack_;
};

// Patterns that try to separate apparently constant nodes from their constant
// and apparently equivalent nodes from each other.
bool justify_classes(const Xag& g, const Simulator& sim, Signatures& sig, std::span<const Id> cone, const Sat_sweep_options& o, uint64_t& seed, Budget& work) {
  Justify j(g, sim.inputs());
  for (uint32_t round = 0; round < o.justify_rounds; ++round) {
    std::vector<std::array<std::pair<Id, bool>, 2>> wanted;
    std::unordered_map<uint64_t, Id> first;
    if (!work.spend(g.size() * (sig.words() + 1))) {
      return false;
    }
    sig.cache_keys();
    for (const auto n : cone) {
      if (g.node(n).kind == Xag::Kind::source) {
        first.try_emplace(sig.key(n), n);
        continue;
      }
      if (sig.zero(n)) {
        wanted.push_back({
            std::pair{n, !sig.phase(n)},
            std::pair{n, !sig.phase(n)}
        });
      } else if (const auto it = first.find(sig.key(n)); it != first.end()) {
        if (sig.same(it->second, n)) {
          const bool flip_value = wanted.size() & 1;
          wanted.push_back({
              std::pair{it->second, sig.phase(it->second) != flip_value},
              std::pair{         n,         !sig.phase(n) != flip_value}
          });
        }
      } else {
        first.emplace(sig.key(n), n);
      }
    }
    if (wanted.empty()) {
      break;
    }
    std::vector<size_t> pending(wanted.size());
    for (size_t i = 0; i < pending.size(); ++i) {
      pending[i] = i;
    }
    size_t head = 0;  // pending is a queue: [head, end)
    for (uint32_t w = 0; w < justify_words && head < pending.size() && sig.words() < o.max_words; ++w) {
      if (!work.spend(g.size() + 64 * justify_tries)) {
        return false;
      }
      std::vector<uint64_t> words(sim.inputs());
      for (auto& word : words) {
        word = mix(seed);
      }
      for (uint32_t bit = 0; bit < 64; ++bit) {
        j.clear();
        uint32_t tries = static_cast<uint32_t>(std::min<size_t>(pending.size() - head, justify_tries)), packed = 0;
        while (tries > 0 && packed < justify_pack && head < pending.size()) {
          --tries;
          const auto request = pending[head++];
          if (j.add(wanted[request], seed)) {
            ++packed;
          } else {
            pending.push_back(request);
          }
        }
        for (const auto i : j.touched) {
          if (j.value_[i] == 1) {
            words[i] |= 1ULL << bit;
          } else {
            words[i] &= ~(1ULL << bit);
          }
        }
      }
      j.clear();
      std::vector<uint64_t> col;
      sim.run(words, col);
      sig.push(std::move(col));
    }
  }
  return true;
}

// Incremental Tseitin encoding of the cones of the new graph.
class Cnf {
public:
  explicit Cnf(const Xag& g) : g_(g) {}
  ~Cnf() { reset(); }
  Cnf(const Cnf&) = delete;
  Cnf& operator=(const Cnf&) = delete;
  void reset() {
    if (solver_) {
      lhd_sat_destroy(solver_);
    }
    solver_ = nullptr;
    variables_ = 0;
    var_.clear();
  }
  // DIMACS literal of a non-constant signal; encodes its cone. Returns 0 when
  // the work budget refuses the encoding.
  int literal(Xsignal s, Budget& work) {
    if (!solver_) {
      solver_ = lhd_sat_create(0);
    }
    if (var_.size() < g_.size()) {
      var_.resize(g_.size(), 0);
    }
    if (!var_[s.id]) {
      // Collect the unencoded cone, then number it inputs-first.
      todo_.clear();
      order_.clear();
      todo_.push_back(s.id);
      while (!todo_.empty()) {
        const auto id = todo_.back();
        if (var_[id] > 0) {
          todo_.pop_back();
          continue;
        }
        const auto& n = g_.node(id);
        if (n.kind == Xag::Kind::source || var_[id] < 0) {
          todo_.pop_back();
          var_[id] = static_cast<int>(++variables_);
          order_.push_back(id);
          continue;
        }
        var_[id] = -1;  // inputs pushed; number it when it surfaces again
        for (const auto in : n.inputs) {
          if (!var_[in.id]) {
            todo_.push_back(in.id);
          }
        }
      }
      if (!work.spend(4 * order_.size() + 1)) {
        return 0;
      }
      lhd_sat_variables(solver_, variables_);
      for (const auto id : order_) {
        const auto& n = g_.node(id);
        if (n.kind == Xag::Kind::source) {
          continue;
        }
        const int z = var_[id], a = lit(n.inputs[0]), b = lit(n.inputs[1]);
        if (n.kind == Xag::Kind::and_gate) {
          clause({-z, a});
          clause({-z, b});
          clause({z, -a, -b});
        } else {
          clause({-z, a, b});
          clause({-z, -a, -b});
          clause({z, -a, b});
          clause({z, a, -b});
        }
      }
    }
    return lit(s);
  }
  // 10 SAT, 20 UNSAT, 0 undecided at the conflict cap.
  int solve(std::span<const int> assumptions, uint32_t conflicts, std::span<const Id> sources, uint64_t& seed) {
    for (const auto id : sources) {
      if (id < var_.size() && var_[id] > 0) {
        lhd_sat_prefer(solver_, (mix(seed) & 1) ? var_[id] : -var_[id]);
      }
    }
    return lhd_sat_solve(solver_, assumptions.data(), static_cast<unsigned>(assumptions.size()), conflicts, std::numeric_limits<unsigned>::max());
  }
  // Per source (in source order): 1, 0, or -1 when the cone left it free.
  void model(std::span<const Id> sources, std::vector<int8_t>& out) const {
    out.assign(sources.size(), -1);
    for (size_t i = 0; i < sources.size(); ++i) {
      const auto id = sources[i];
      if (id < var_.size() && var_[id] > 0) {
        out[i] = lhd_sat_value(solver_, static_cast<unsigned>(var_[id])) > 0 ? 1 : 0;
      }
    }
  }

private:
  int lit(Xsignal s) const { return s.inverted ? -var_[s.id] : var_[s.id]; }
  void clause(std::initializer_list<int> lits) { lhd_sat_clause(solver_, lits.begin(), static_cast<unsigned>(lits.size())); }
  const Xag& g_;
  void* solver_ = nullptr;
  unsigned variables_ = 0;
  std::vector<int> var_;
  std::vector<Id> todo_, order_;
};

// Rebuild only the cones of `outputs`, every source first in its order.
bool compact(const Xag& g, std::span<const Xsignal> outputs, Xag& out, std::vector<Xsignal>& mapped, Budget& work) {
  if (!work.spend(g.size() + outputs.size())) {
    return false;
  }
  std::vector<bool> live(g.size(), false);
  for (const auto s : outputs) {
    live[s.id] = true;
  }
  for (size_t end = g.size(); end > 1; --end) {
    const auto id = static_cast<Id>(end - 1);
    const auto& n = g.node(id);
    if (live[id] && (n.kind == Xag::Kind::and_gate || n.kind == Xag::Kind::xor_gate)) {
      live[n.inputs[0].id] = live[n.inputs[1].id] = true;
    }
  }
  std::vector<Xsignal> img(g.size());
  for (Id id = 1; id < g.size(); ++id) {
    if (g.node(id).kind == Xag::Kind::source) {
      img[id] = out.input(g.input_names()[g.node(id).source_index], g.node(id).level);
    }
  }
  for (Id id = 1; id < g.size(); ++id) {
    const auto& n = g.node(id);
    if (!live[id] || (n.kind != Xag::Kind::and_gate && n.kind != Xag::Kind::xor_gate)) {
      continue;
    }
    const auto a = flip(img[n.inputs[0].id], n.inputs[0].inverted), b = flip(img[n.inputs[1].id], n.inputs[1].inverted);
    img[id] = n.kind == Xag::Kind::and_gate ? out.land(a, b) : out.lxor(a, b);
  }
  mapped.clear();
  for (const auto s : outputs) {
    mapped.push_back(flip(img[s.id], s.inverted));
  }
  return true;
}
}  // namespace

Sat_sweep_result sat_sweep_xag(const Xag& source, std::span<const Xsignal> outputs, const Sat_sweep_options& o, Budget& work) {
  Sat_sweep_result result;
  if (o.conflicts == 0 || o.words == 0 || o.max_words < o.words || o.recycle == 0) {
    return result;
  }
  for (const auto s : outputs) {
    if (s.id >= source.size()) {
      return result;
    }
  }
  if (source.size() > o.max_nodes) {
    result.status = Status::search_exhausted;
    return result;
  }
  const auto refuse = [&] {
    result.status = Status::search_exhausted;
    result.limited = true;
    result.graph = Xag{};
    result.outputs.clear();
    return std::move(result);
  };
  // The cone, in topological (id) order; sources are always class members.
  std::vector<bool> live(source.size(), false);
  for (const auto s : outputs) {
    live[s.id] = true;
  }
  if (!work.spend(source.size() + outputs.size())) {
    return refuse();
  }
  std::vector<Id> cone;
  for (size_t end = source.size(); end > 1; --end) {
    const auto id = static_cast<Id>(end - 1);
    const auto& n = source.node(id);
    if (n.kind == Xag::Kind::source) {
      live[id] = true;
    } else if (live[id] && n.kind != Xag::Kind::constant) {
      live[n.inputs[0].id] = live[n.inputs[1].id] = true;
    }
  }
  for (Id id = 1; id < source.size(); ++id) {
    if (live[id]) {
      cone.push_back(id);
    }
  }
  Simulator sim(source);
  Signatures sig(source, sim);
  uint64_t seed = 0x5EED1234ULL;
  for (uint32_t w = 0; w < o.words; ++w) {
    if (!work.spend(source.size() + sim.inputs())) {
      return refuse();
    }
    std::vector<uint64_t> in(sim.inputs());
    for (auto& word : in) {
      word = mix(seed);
    }
    std::vector<uint64_t> col;
    sim.run(in, col);
    sig.push(std::move(col));
  }
  if (!justify_classes(source, sim, sig, cone, o, seed, work)) {
    return refuse();
  }
  sig.cache_keys();
  // Bail out before any solver or rebuild when simulation leaves no class with
  // two members and no apparent constant: the incumbent is already swept.
  {
    std::unordered_map<uint64_t, Id> first;
    for (const auto n : cone) {
      const bool gate = source.node(n).kind != Xag::Kind::source;
      if (gate && sig.zero(n)) {
        ++result.candidates;
      } else if (const auto it = first.find(sig.key(n)); it != first.end()) {
        result.candidates += gate && sig.same(it->second, n);
      } else {
        first.emplace(sig.key(n), n);
      }
    }
  }
  if (result.candidates == 0) {
    result.status = Status::feasible;
    if (!compact(source, outputs, result.graph, result.outputs, work)) {
      return refuse();
    }
    return result;
  }
  Xag ng;
  std::vector<Xsignal> img(source.size());
  std::vector<Id> new_sources;
  for (const auto id : sim.source_ids()) {
    img[id] = ng.input(source.input_names()[source.node(id).source_index], source.node(id).level);
    new_sources.push_back(img[id].id);
  }
  std::unordered_map<uint64_t, std::vector<Id>> classes;
  std::vector<Id> members;
  for (const auto id : sim.source_ids()) {
    classes[sig.key(id)].push_back(id);
    members.push_back(id);
  }
  const auto rekey = [&] {
    classes.clear();
    for (const auto m : members) {
      classes[sig.key(m)].push_back(m);
    }
  };
  Cnf cnf(ng);
  uint32_t since_recycle = 0;
  std::vector<int8_t> model;
  bool stopped = false;  // call cap or work budget: no more proofs, finish the rebuild
  // One proof: UNSAT of every assumption set means proven.
  const auto prove = [&](std::initializer_list<std::initializer_list<Xsignal>> queries) -> int {
    if (since_recycle >= o.recycle) {
      cnf.reset();
      since_recycle = 0;
    }
    ++since_recycle;
    for (const auto& q : queries) {
      if (result.sat_calls >= o.max_calls || !work.spend(o.conflicts)) {
        stopped = result.limited = true;
        return 0;
      }
      std::vector<int> assumptions;
      for (const auto s : q) {
        const int l = cnf.literal(s, work);
        if (!l) {
          stopped = result.limited = true;
          return 0;
        }
        assumptions.push_back(l);
      }
      ++result.sat_calls;
      const int r = cnf.solve(assumptions, o.conflicts, new_sources, seed);
      if (r == 10) {
        cnf.model(new_sources, model);
        return 10;
      }
      if (r != 20) {
        return 0;
      }
    }
    return 20;
  };
  const auto refute = [&]() -> bool {
    ++result.refuted;
    if (!work.spend(source.size())) {
      stopped = result.limited = true;
      return false;
    }
    const bool rekeyed = sig.add(model, seed, o.max_words);
    if (sig.saturated()) {
      stopped = result.limited = true;
      return false;
    }
    if (rekeyed) {
      if (!work.spend(members.size())) {
        stopped = result.limited = true;
        return false;
      }
      rekey();
      return true;
    }
    return false;
  };
  for (const auto id : cone) {
    const auto& n = source.node(id);
    if (n.kind == Xag::Kind::source) {
      continue;
    }
    if (!work.spend(1)) {
      return refuse();
    }
    const auto x = flip(img[n.inputs[0].id], n.inputs[0].inverted);
    const auto y = flip(img[n.inputs[1].id], n.inputs[1].inverted);
    auto l = n.kind == Xag::Kind::and_gate ? ng.land(x, y) : ng.lxor(x, y);
    const bool inv = sig.phase(id);
    bool merged = l.id == 0;
    if (!merged && !stopped && sig.zero(id)) {
      // A difference from the constant `inv` is an assignment where the node is !inv.
      const int r = prove({{flip(l, inv)}});
      if (r == 20) {
        l = ng.constant(inv);
        merged = true;
        ++result.constants;
      } else if (r == 10) {
        refute();
      } else if (!stopped) {
        ++result.undecided;
      }
    }
    // Without proofs left only a node that is its representative already could match, and that changes nothing.
    for (size_t k = 0; !merged && !stopped;) {
      const auto it = classes.find(sig.key(id));
      if (it == classes.end() || k >= it->second.size()) {
        break;
      }
      const auto r = it->second[k++];
      if (!sig.same(id, r)) {
        continue;
      }
      const auto cand = flip(img[r], sig.phase(r) != inv);
      if (cand == l) {
        merged = true;
        break;
      }
      if (cand.id == 0 || stopped) {
        continue;
      }
      // Never deepen the node: a deeper representative could lengthen the
      // paths through it (prefix carries merged into ripple duplicates).
      if (ng.node(cand.id).level > ng.node(l.id).level) {
        ++result.deeper;
        continue;
      }
      const int v = prove({
          { l, ~cand},
          {~l,  cand}
      });
      if (v == 20) {
        l = cand;
        merged = true;
        ++result.merged;
      } else if (v == 10) {
        if (refute()) {
          k = 0;  // the keys changed: rescan this node's new class
        }
      } else if (!stopped) {
        ++result.undecided;
      }
    }
    if (!merged) {
      classes[sig.key(id)].push_back(id);
      members.push_back(id);
    }
    img[id] = l;
  }
  std::vector<Xsignal> rebuilt;
  for (const auto s : outputs) {
    rebuilt.push_back(flip(img[s.id], s.inverted));
  }
  if (!compact(ng, rebuilt, result.graph, result.outputs, work)) {
    return refuse();
  }
  result.status = Status::feasible;
  return result;
}

bool sat_sweep_residual(Residual_network& network, const Residual_options& options, Budget& search, Residual_report& report) {
  Sat_sweep_options sweep;
  sweep.conflicts = options.sat_sweep_conflicts;
  sweep.max_calls = options.sat_sweep_calls;
  sweep.max_nodes = options.max_nodes;
  // A fixed allowance per region keeps the sweep deterministic. Only process admission (memory/time refusal) is
  // shared and stays sticky.
  Budget trial_work{options.sat_sweep_work};
  trial_work.admission = search.admission;
  trial_work.admission_interval = search.admission_interval;
  auto trial = sat_sweep_xag(network.graph, network.outputs, sweep, trial_work);
  if (trial_work.resource_exhausted) {
    search.resource_exhausted = search.exhausted = true;
  }
  report.sat_sweep_candidates += trial.candidates;
  report.sat_sweep_calls += trial.sat_calls;
  report.sat_sweep_refuted += trial.refuted;
  report.sat_sweep_undecided += trial.undecided;
  report.sat_sweep_work += trial_work.consumed;
  if (trial.limited || trial.status != Status::feasible) {
    report.limits.push_back("SAT sweep call/work bound");
  }
  if (trial.status != Status::feasible || trial.merged + trial.constants == 0) {
    return false;
  }
  // Live AND/XOR weights, the scale of Residual_network::estimated_cost.
  const auto cost = [&](const Xag& graph, std::span<const Xsignal> outputs) {
    uint64_t total = 0;
    std::vector<bool> live(graph.size());
    for (const auto output : outputs) {
      live[output.id] = true;
    }
    for (size_t end = graph.size(); end > 1; --end) {
      const auto& node = graph.node(static_cast<Id>(end - 1));
      if (live[end - 1] && (node.kind == Xag::Kind::and_gate || node.kind == Xag::Kind::xor_gate)) {
        total += node.kind == Xag::Kind::and_gate ? options.and_cost : options.xor_cost;
        live[node.inputs[0].id] = live[node.inputs[1].id] = true;
      }
    }
    return total;
  };
  const auto before = cost(network.graph, network.outputs), after = cost(trial.graph, trial.outputs);
  bool deeper = false;
  for (size_t i = 0; i < trial.outputs.size(); ++i) {
    deeper |= trial.graph.node(trial.outputs[i].id).level > network.graph.node(network.outputs[i].id).level;
  }
  if (after >= before || deeper) {
    return false;
  }
  report.sat_sweep_merged += trial.merged + trial.constants;
  network.graph = std::move(trial.graph);
  network.outputs = std::move(trial.outputs);
  network.estimated_cost = after;
  report.cost_after = after;
  return true;
}
}  // namespace livehd::xag
