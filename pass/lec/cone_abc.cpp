// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// Bit-blast a cvc5 Boolean term into an ABC AIG and prove it UNSAT. See
// cone_abc.hpp for why the obligation is consumed as a TERM (no LGraph
// re-walk, hence no width/semantics drift versus encode.cpp).

#include "cone_abc.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <sstream>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "debug_env.hpp"
#include "fork_race.hpp"
#include "pass/synth/arith.hpp"

// clang-format off
// ABC headers must stay in dependency order: abc.h defines Abc_Frame_t (used by
// main.h) and the word/namespace macros. Do not sort. ABC's headers must never
// reach a LiveHD header -- they #define short names (word, ...) that poison
// cvc5/hhds in any TU that includes them.
extern "C" {
#include "base/abc/abc.h"
#include "base/main/abcapis.h"
#include "base/main/main.h"
#include "aig/gia/gia.h"
#include "proof/cec/cec.h"
#include "proof/fraig/fraig.h"
#include "misc/extra/extra.h"
extern Gia_Man_t* Cec5_ManSimulateTest3(Gia_Man_t*, int, int);
#include "sat/bmc/bmc.h"
#include "aig/saig/saig.h"
#include "proof/pdr/pdr.h"
#include "proof/fra/fra.h"
#include "sat/cnf/cnf.h"
#include "sat/bsat/satSolver.h"
#include "base/main/mainInt.h"
int        Abc_NtkDarBmc3(Abc_Ntk_t* pNtk, Saig_ParBmc_t* pPars, int fOrDecomp);
Aig_Man_t* Abc_NtkToDar(Abc_Ntk_t* pNtk, int fExors, int fRegisters);
int        Cec_ManHandleSpecialCases(Gia_Man_t* p, Cec_ParCec_t* pPars);
Aig_Man_t* Gia_ManToAig(Gia_Man_t* p, int fChoices);
}
// clang-format on

namespace livehd::lec {

namespace {

// How a cone's products and sums become gates, and which prover compares them. The first five build bit heaps (Blaster::Heap).
enum class Arithmetic_engine { written, matched, stages, columns, rows, correspondence, ivy, sweep, ripple, tree, array };
constexpr bool is_heap(Arithmetic_engine engine) { return engine <= Arithmetic_engine::rows; }

// Cec_ManVerify without its unbounded tail (owner rule 2026-12-02): the special
// cases and the SAT sweep run at `bt_limit` conflicts per call, and an undecided
// miter gets ONE final SAT call at `final_conflicts` instead of ABC's "old CEC
// engine" (Fra_FraigCec: escalating fraiging plus a 10,000,000-conflict last
// gasp, which only the retired wall stall used to cut). 1 = equivalent,
// 0 = not equivalent, -1 = undecided (the cone stays with cvc5).
int cec_counted(Gia_Man_t* init, int bt_limit, int final_conflicts) {
  Cec_ParCec_t pars;
  Cec_ManCecSetDefaultParams(&pars);
  pars.fSilent = 1;
  pars.nBTLimit = bt_limit;
  int rv = Cec_ManHandleSpecialCases(init, &pars);
  if (rv == 0 || rv == 1) {
    return rv;
  }
  Gia_Man_t* dup = Gia_ManDup(init);
  Gia_ManEquivFixOutputPairs(dup);
  Gia_Man_t* miter = Gia_ManCleanup(dup);
  Gia_ManStop(dup);
  Cec_ParFra_t fra;
  Cec_ManFraSetDefaultParams(&fra);
  fra.nItersMax = 20;
  fra.nBTLimit = bt_limit;
  fra.TimeLimit = 0;
  fra.fCheckMiter = 1;
  fra.fDualOut = 1;
  Gia_Man_t* swept = Cec_ManSatSweeping(miter, &fra, 1);
  if (swept == nullptr) {
    const bool cex = miter->pCexComb != nullptr;
    if (cex) {
      Gia_ManStop(miter);
      return 0;
    }
    swept = miter;  // undecided by the sweep: the final SAT call takes the whole miter
  } else {
    Gia_ManStop(miter);
  }
  rv = Cec_ManHandleSpecialCases(swept, &pars);
  if (rv != 0 && rv != 1) {
    Gia_Man_t* xored = Gia_ManTransformMiter(swept);
    Aig_Man_t* aig = Gia_ManToAig(xored, 0);
    Gia_ManStop(xored);
    rv = Fra_FraigSat(aig, static_cast<ABC_INT64_T>(final_conflicts), 0, 0, 0, 0, 1, 0, 0, 0);
    Aig_ManStop(aig);
  }
  Gia_ManStop(swept);
  return rv;
}

// Ivy fraiging's total node-inspection limit per cone (Prove_Params
// nTotalInspectLimit): with the conflict limits, the deterministic bound that
// replaced the retired 250 ms wall stall. ~5e6 inspections is about what the
// stall allowed on the 2026-12 reference host.
constexpr int kAbcInspectLimit = 5'000'000;
// Arithmetic / wide-mux cones above this many AND nodes skip ABC (see prove_one).
constexpr int kAbcArithmeticNodeCap = 3000;
// The conflict count a cone gets when formal.lec.conelimit is 0 (the documented default).
constexpr int64_t kDefaultConeConflicts = 10000;
// The arithmetic portfolio's engines each get backtrack_limit / this conflicts.
constexpr int64_t kArithmeticConflictShare = 100;
// The bit-heap engines have a size limit of their own: with the right heap most nodes merge within a few conflicts. A 64-bit
// multiply-add has 100000 nodes.
constexpr int kAbcHeapNodeCap = 120000;
// Counted work per AIG node (inputs + ANDs) of a network ABC handled: the deterministic stand-in for ABC's time in the caller's work
// allowance. ~10 us at 250 units per ~ms.
constexpr int64_t kAbcUnitsPerNode = 3;
// One that ran into its limits costs far more: 200 ms at 700 nodes, 10 s at 200000 (netlists of lhdtrack, blocks of XiangShan).
constexpr int64_t kAbcUnitsPerOpenNode = 12;
constexpr int64_t kAbcUnitsPerConflict = 6;
// Patterns the `matched` heap compares signals on, in words of 64.
constexpr size_t kMatchWords = 8;

using Bit = Abc_Obj_t*;  // AIG signal: node pointer with the complement bit in bit 0

// ABC's frame is a thread-local singleton (mainFrame.c s_GlobalFrame) that
// Abc_Start() allocates only when it is NULL, so call it every time rather than
// latching a once-flag: pass.abc / pass.liberty Abc_Stop() the frame between lec
// calls, and a stale latch would let a forked child run ABC on a NULL frame (it
// dies silently, the parent reads EOF, every remaining cone stays Unknown).
// Never Abc_Stop() here: those passes may share the frame within one lhd
// process, and lec's engine forks each get their own copy-on-write image that
// dies with the child.
void ensure_abc_started() { Abc_Start(); }

std::string kind_name(cvc5::Kind k) {
  std::ostringstream os;
  os << k;
  return os.str();
}

bool is_sum(const cvc5::Term& t) { return t.getKind() == cvc5::Kind::BITVECTOR_ADD || t.getKind() == cvc5::Kind::BITVECTOR_SUB; }

// The bit an extraction starts at, and the one it ends at.
std::pair<uint32_t, uint32_t> extracted(const cvc5::Term& t) { return {t.getOp()[1].getUInt32Value(), t.getOp()[0].getUInt32Value()}; }

// A term inside `t` with the same low `width` bits, below the extensions and truncations that do not touch those.
cvc5::Term low_part(cvc5::Term t, size_t width) {
  for (;;) {
    cvc5::Term inner;
    switch (t.getKind()) {
      case cvc5::Kind::BITVECTOR_CONCAT     : inner = t[t.getNumChildren() - 1]; break;
      case cvc5::Kind::BITVECTOR_ZERO_EXTEND:
      case cvc5::Kind::BITVECTOR_SIGN_EXTEND: inner = t[0]; break;
      case cvc5::Kind::BITVECTOR_EXTRACT:
        if (extracted(t).first == 0) {
          inner = t[0];
        }
        break;
      default: break;
    }
    if (inner.isNull() || inner.getSort().getBitVectorSize() < width) {
      return t;
    }
    t = inner;
  }
}

// The operands of the low `width` bits of a sum, true for those it subtracts. Sums that read each other are one sum, until it has
// `kMaxAddends` operands, and with `joined` also those with a truncation between them.
std::vector<std::pair<cvc5::Term, bool>> operands_of(const cvc5::Term& sum, size_t width, bool joined) {
  constexpr size_t kMaxAddends = 64;
  std::vector<std::pair<cvc5::Term, bool>> result, pending{
                                                       {sum, false}
  };
  while (!pending.empty()) {
    const auto [t, minus] = pending.back();
    pending.pop_back();
    if (!is_sum(t) || (t != sum && result.size() + pending.size() + t.getNumChildren() > kMaxAddends)) {
      result.emplace_back(t, minus);
      continue;
    }
    for (size_t c = t.getNumChildren(); c-- > 0;) {
      pending.emplace_back(joined ? low_part(t[c], width) : t[c], minus != (c > 0 && t.getKind() == cvc5::Kind::BITVECTOR_SUB));
    }
  }
  return result;
}

// A factor or an operand below its extensions.
struct Operand {
  cvc5::Term term;
  bool positive = false;  // extended with zeros, not with its sign

  [[nodiscard]] bool constant() const { return term.getKind() == cvc5::Kind::CONST_BITVECTOR; }
  [[nodiscard]] size_t bits() const { return term.getSort().getBitVectorSize(); }
  // The rows a constant adds, or subtracts: its ones or those of its negation.
  [[nodiscard]] size_t rows() const {
    const std::string v = (positive ? "0" : "") + term.getBitVectorValue(2);  // MSB first
    const auto last = v.rfind('1');
    if (last == std::string::npos) {
      return 0;
    }
    const auto above = static_cast<size_t>(std::count(v.begin(), v.begin() + static_cast<ptrdiff_t>(last), '1'));
    return 1 + std::min(above, last - above);
  }
};

Operand operand_of(cvc5::Term t) {
  for (bool positive = false;;) {
    const auto kind = t.getKind();
    const bool zeros = kind == cvc5::Kind::BITVECTOR_CONCAT && t.getNumChildren() == 2 && t[0].getKind() == cvc5::Kind::CONST_BITVECTOR
                       && t[0].getBitVectorValue(2).find('1') == std::string::npos;
    if (zeros || kind == cvc5::Kind::BITVECTOR_ZERO_EXTEND) {
      t = t[zeros ? 1 : 0];
      positive = true;
    } else if (kind == cvc5::Kind::BITVECTOR_SIGN_EXTEND && !positive) {
      t = t[0];
    } else {
      return {t, positive};
    }
  }
}

// A sum of three operands or more, which synthesis builds as a compressor tree. One of few bits, like the index of a register in a group,
// is a small table instead.
bool is_long_sum(const cvc5::Term& t) {
  const bool low = t.getKind() == cvc5::Kind::BITVECTOR_EXTRACT;
  const auto& sum = low ? t[0] : t;
  if (!is_sum(sum)) {
    return false;
  }
  const size_t width = low ? extracted(t).second + 1 : sum.getSort().getBitVectorSize();
  if (sum.getNumChildren() == 2 && !is_sum(low_part(sum[0], width)) && !is_sum(low_part(sum[1], width))) {
    return false;
  }
  constexpr size_t kTableBits = 12;
  size_t bits = 0;
  for (const auto& [operand, minus] : operands_of(sum, width, true)) {
    const auto below = operand_of(operand);
    bits += below.constant() ? 0 : std::min(width, below.bits());
  }
  return bits > kTableBits;
}

template <class Pred>
bool any_term(const cvc5::Term& root, Pred&& pred) {
  std::vector<cvc5::Term> pending{root};
  std::unordered_set<cvc5::Term> seen;
  while (!pending.empty()) {
    auto term = pending.back();
    pending.pop_back();
    if (!seen.insert(term).second) {
      continue;
    }
    if (pred(term)) {
      return true;
    }
    for (const auto& child : term) {
      pending.push_back(child);
    }
  }
  return false;
}

// Blasts a term DAG into `ntk`. Every term is visited once (memoized), so the
// shared structure a cut's two sides have in common collapses in the AIG the
// same way it does in the cvc5 term graph.
class Blaster {
public:
  // `scan`: of a caller that goes on with cones over the same logic.
  Blaster(Abc_Ntk_t* ntk, const Cone_merge_map* merge, Arithmetic_engine engine = Arithmetic_engine::correspondence, bool joined = false,
          Cone_scan* scan = nullptr)
      : ntk_(ntk)
      , man_(static_cast<Abc_Aig_t*>(ntk->pManFunc))
      , one_(Abc_AigConst1(ntk))
      , engine_(engine)
      , joined_(joined)
      , merge_(merge)
      , scan_(scan != nullptr ? *scan : own_scan_) {}

  // Fail as soon as the network has more nodes than this.
  void limit(int nodes) { node_cap_ = nodes; }

  // For the `matched` heap, before the first run(): blast what depends on no product or long sum, the mapped side, and note its
  // signals.
  void index_gates(std::span<const cvc5::Term> roots) {
    std::unordered_map<cvc5::Term, bool> arithmetic;
    std::vector<std::pair<cvc5::Term, bool>> pending;
    for (const auto& root : roots) {
      pending.emplace_back(root, false);
    }
    while (!pending.empty()) {
      const auto [t, expanded] = pending.back();
      pending.pop_back();
      if (arithmetic.contains(t)) {
        continue;
      }
      if (!expanded) {
        pending.emplace_back(t, true);
        for (const auto& child : t) {
          pending.emplace_back(child, false);
        }
        continue;
      }
      arithmetic[t] = t.getKind() == cvc5::Kind::BITVECTOR_MULT || is_long_sum(t)
                      || std::any_of(t.begin(), t.end(), [&](const cvc5::Term& c) { return arithmetic.at(c); });
    }
    std::vector<cvc5::Term> path(roots.begin(), roots.end());
    std::unordered_set<cvc5::Term> seen;
    while (!path.empty() && !bad_) {
      const auto t = path.back();
      path.pop_back();
      if (!seen.insert(t).second) {
        continue;
      }
      if (!arithmetic.at(t)) {
        if (!t.getSort().isArray()) {
          walk(t);
        }
        continue;
      }
      path.insert(path.end(), t.begin(), t.end());
    }
    if (Abc_NtkNodeNum(ntk_) == 0) {
      fail("no-gates");
      return;
    }
    gate_filter_.assign(size_t{1} << 18U, false);
    Abc_Obj_t* o;
    int i;
    Abc_NtkForEachObj(ntk_, o, i) {
      auto s = signature(o);
      if ((s[0] & 1U) != 0) {
        for (auto& w : s) {
          w = ~w;
        }
      }
      uint64_t h = 0;
      for (const auto w : s) {
        h = mix(h ^ w);
      }
      gate_signals_.insert(h);
      gate_filter_[mix(s[0]) % gate_filter_.size()] = true;
    }
  }

  // Returns the AIG bit for `root` (Boolean), or nullptr if the term left the
  // blastable fragment (then why() names the offending kind).
  Bit run(const cvc5::Term& root) {
    native_arithmetic_ = scan_(root).multiplier;
    walk(root);
    if (bad_) {
      return nullptr;
    }
    auto it = bl_.find(root);
    if (it == bl_.end()) {
      fail("root-not-boolean");
      return nullptr;
    }
    return it->second;
  }

  // Sequential use: blast a bit-vector term, and bind a free symbol to given
  // bits (a register output) before anything reads it.
  std::vector<Bit> run_bv(const cvc5::Term& t) {
    walk(t);
    auto it = bv_.find(t);
    return (bad_ || it == bv_.end()) ? std::vector<Bit>{} : it->second;
  }
  void preset(const cvc5::Term& sym, std::vector<Bit> bits) { sym_pi_[canon(sym)] = std::move(bits); }
  // A memory as registers: one bit vector per entry (all 2^addr entries).
  // SELECT / STORE / ITE over it then blast exactly instead of abstracting.
  using Entries = std::vector<std::vector<Bit>>;
  void preset_array(const cvc5::Term& sym, Entries e) { arr_[canon(sym)] = std::move(e); }
  Entries run_arr(const cvc5::Term& t) {
    walk(t);
    auto it = arr_.find(t);
    return (bad_ || it == arr_.end()) ? Entries{} : it->second;
  }
  const std::vector<Bit>* sym_bits(const cvc5::Term& sym) const {
    auto it = sym_pi_.find(canon(sym));
    return it == sym_pi_.end() ? nullptr : &it->second;
  }

  [[nodiscard]] bool bad() const { return bad_; }
  [[nodiscard]] const std::string& why() const { return why_; }
  [[nodiscard]] int pis() const { return npi_; }
  // True when some subterm was replaced by a free input (opaque_leaf). The AIG
  // is then an OVER-approximation: UNSAT still transfers, but SAT does NOT --
  // the counterexample may assign the abstracted leaves inconsistently. Callers
  // must degrade such a SAT to Unknown, never report it as a difference.
  [[nodiscard]] bool abstracted() const { return abstracted_; }
  [[nodiscard]] bool arithmetic() const { return native_arithmetic_; }

  std::vector<std::pair<Bit, Bit>> comparison_bits(const cvc5::Term& root) const {
    std::vector<std::pair<Bit, Bit>> result;
    if (root.getKind() != cvc5::Kind::DISTINCT || root.getNumChildren() != 2 || !root[0].getSort().isBitVector()) {
      return result;
    }
    auto a = bv_.find(root[0]);
    auto c = bv_.find(root[1]);
    if (a == bv_.end() || c == bv_.end() || a->second.size() != c->second.size()) {
      return result;
    }
    for (size_t i = 0; i < a->second.size(); ++i) {
      result.emplace_back(a->second[i], c->second[i]);
    }
    return result;
  }

private:
  // ---- AIG primitives ------------------------------------------------------
  Bit one() const { return one_; }
  Bit zero() const { return Abc_ObjNot(one_); }
  Bit inv(Bit a) const { return Abc_ObjNot(a); }
  Bit and2(Bit a, Bit b) { return Abc_AigAnd(man_, a, b); }
  Bit or2(Bit a, Bit b) { return Abc_AigOr(man_, a, b); }
  Bit xor2(Bit a, Bit b) { return Abc_AigXor(man_, a, b); }
  Bit mux(Bit c, Bit t, Bit e) { return Abc_AigMux(man_, c, t, e); }

  // Named after the symbol (or, for an abstracted subterm, its structural
  // digest) so the same input keeps its name in the next design version.
  Bit new_pi(const cvc5::Term& rep, uint32_t bit) {
    Abc_Obj_t* pi = Abc_NtkCreatePi(ntk_);
    std::string base = rep.hasSymbol() ? rep.getSymbol() : std::string{};
    if (base.empty()) {
      const std::string d = cone_digest(rep);
      base = d.empty() ? "v" + std::to_string(rep.getId()) : "o" + d;
    }
    std::string name = base + "_b" + std::to_string(bit);
    Abc_ObjAssignName(pi, const_cast<char*>(name.c_str()), nullptr);
    ++npi_;
    return pi;
  }

  // Resolve a symbol to its merge representative (identity when unmerged).
  cvc5::Term canon(const cvc5::Term& t) const {
    if (merge_ == nullptr) {
      return t;
    }
    auto it = merge_->find(t);
    return it == merge_->end() ? t : it->second;
  }

  void fail(std::string_view what) {
    if (!bad_) {
      bad_ = true;
      why_ = std::string{what};
    }
  }

  // ---- multi-bit helpers (all vectors are LSB-first) ------------------------
  struct Ops {
    Blaster& b;
    Bit zero() { return b.zero(); }
    Bit one() { return b.one(); }
    Bit inv(Bit a) { return b.inv(a); }
    Bit and_(Bit a, Bit c) { return b.and2(a, c); }
    Bit or_(Bit a, Bit c) { return b.or2(a, c); }
    Bit xor_(Bit a, Bit c) { return b.xor2(a, c); }
  };

  bool ripple_arithmetic() const { return engine_ == Arithmetic_engine::tree || engine_ == Arithmetic_engine::array; }

  std::vector<Bit> add(const std::vector<Bit>& a, const std::vector<Bit>& b, Bit cin) {
    if (native_arithmetic_ && a.size() >= 16 && !ripple_arithmetic()) {
      Ops ops{*this};
      return synth::arith::prefix_add(ops, a, b, cin).sum;
    }
    std::vector<Bit> r(a.size());
    Bit c = cin;
    for (size_t i = 0; i < a.size(); ++i) {
      Bit ab = xor2(a[i], b[i]);
      r[i] = xor2(ab, c);
      c = or2(and2(a[i], b[i]), and2(c, ab));
    }
    return r;
  }

  std::vector<Bit> bv_not(std::vector<Bit> a) {
    for (auto& b : a) {
      b = inv(b);
    }
    return a;
  }

  std::vector<Bit> neg(const std::vector<Bit>& a) {
    std::vector<Bit> zeros(a.size(), zero());
    return add(bv_not(a), zeros, one());  // ~a + 1
  }

  std::vector<Bit> mul(const std::vector<Bit>& a, const std::vector<Bit>& b) {
    if (is_heap(engine_)) {
      const auto two = compress(product_heap(factor(a), factor(b), a.size()), true);
      return ripple(two[0], two[1], zero());
    }
    Ops ops{*this};
    return synth::arith::build_mul(
        engine_ == Arithmetic_engine::tree    ? synth::arith::Mult_kind::tree
        : engine_ == Arithmetic_engine::array ? synth::arith::Mult_kind::array
                                              : synth::arith::Mult_kind::csa,
        (engine_ == Arithmetic_engine::ripple || ripple_arithmetic()) ? synth::arith::Adder_kind::rca : synth::arith::Adder_kind::prefix, 0, ops, a, b,
        static_cast<int>(a.size()));
  }

  // ---- bit heaps -----------------------------------------------------------
  // A product or a sum as a heap: column i holds bits of weight 2^i, and the value counts modulo 2^columns. A step takes two or
  // three bits of a column, leaves their sum there and puts the carry into the next one, so the heap keeps its value whichever
  // bits it takes. The engines differ in that choice alone. It guesses how the gates on the other side were built, and a wrong
  // guess costs a proof but cannot make one. The generators of pass/synth are not used: an error there must not hide in both sides.
  struct Weighted {
    Bit bit;
    uint32_t level;
  };
  using Column = std::vector<Weighted>;
  using Heap = std::vector<Column>;
  using Rows = std::array<std::vector<Bit>, 2>;
  struct Factor {
    std::vector<Bit> bits;
    bool is_signed;
  };
  struct Addend {
    std::vector<Bit> bits;
    bool minus;
  };

  std::vector<Bit> ripple(const std::vector<Bit>& a, const std::vector<Bit>& b, Bit carry) {
    std::vector<Bit> r(a.size());
    for (size_t i = 0; i < a.size(); ++i) {
      std::tie(r[i], carry) = full_add(a[i], b[i], carry);
    }
    return r;
  }

  std::pair<Bit, Bit> full_add(Bit x, Bit y, Bit z) {
    const Bit xy = xor2(x, y);
    return {xor2(xy, z), or2(and2(x, y), and2(z, xy))};
  }

  // Deepest first: the shallowest bit is at the back.
  static void push(Column& column, Bit bit, uint32_t level) {
    const auto at = std::find_if(column.begin(), column.end(), [level](const Weighted& w) { return w.level < level; });
    column.insert(at, {bit, level});
  }

  // Add 2^at to the number, or subtract it, modulo 2^size.
  static void add_power(std::vector<bool>& number, size_t at, bool minus) {
    for (; at < number.size(); ++at) {
      number[at] = !number[at];
      if (number[at] != minus) {
        break;
      }
    }
  }

  // The bits a factor has of its own, without the copies of a zero or sign extension.
  Factor factor(std::vector<Bit> v) const {
    const size_t width = v.size();
    while (v.size() > 1 && v.back() == zero()) {
      v.pop_back();
    }
    if (v.size() < width) {
      return {std::move(v), false};
    }
    while (v.size() > 1 && v.back() == v[v.size() - 2]) {
      v.pop_back();
    }
    const bool is_signed = v.size() < width;
    return {std::move(v), is_signed};
  }

  // The partial products. The sign bit of a signed factor has a negative weight, so a term with one of them counts negative:
  // -t = ~t - 1. Those ones add up to 2^(n-1) + 2^(m-1) - 2^(n+m-1) for signed factors of n and m bits.
  Heap product_heap(Factor a, Factor b, size_t width) {
    const bool is_signed = a.is_signed || b.is_signed;
    for (auto* f : {&a, &b}) {
      if (is_signed && !f->is_signed) {
        f->bits.push_back(zero());
      }
    }
    const size_t n = a.bits.size(), m = b.bits.size();
    const bool square = a.bits == b.bits;  // its terms ij and ji are equal: one of them, a column higher
    Heap heap(width);
    for (size_t i = 0; i < n; ++i) {
      for (size_t j = square ? i : 0; j < m; ++j) {
        const size_t at = i + j + (square && j > i ? 1 : 0);
        if (at >= width) {
          break;
        }
        const Bit t = and2(a.bits[i], b.bits[j]);
        push(heap[at], is_signed && (i + 1 == n) != (j + 1 == m) ? inv(t) : t, 0);
      }
    }
    if (is_signed) {
      for (const size_t at : {n - 1, m - 1}) {
        if (at < width) {
          push(heap[at], one(), 0);
        }
      }
      for (size_t at = n + m - 1; at < width; ++at) {
        push(heap[at], one(), 0);
      }
    }
    return heap;
  }

  // Whether `t`, read the way `extended` extends it, is the exact product of its factors.
  std::optional<Heap> exact_product(const cvc5::Term& t, size_t width) {
    const bool extended = t.getKind() == cvc5::Kind::BITVECTOR_SIGN_EXTEND || t.getKind() == cvc5::Kind::BITVECTOR_ZERO_EXTEND;
    const cvc5::Term p = extended ? t[0] : t;
    if (p.getKind() != cvc5::Kind::BITVECTOR_MULT || p.getNumChildren() != 2) {
      return std::nullopt;
    }
    auto a = factor(bits_of(p[0])), b = factor(bits_of(p[1]));
    if (extended) {
      const bool is_signed = a.is_signed || b.is_signed;
      const size_t need = a.bits.size() + b.bits.size() + (t.getKind() == cvc5::Kind::BITVECTOR_SIGN_EXTEND && !is_signed ? 1 : 0);
      if (need > p.getSort().getBitVectorSize() || (is_signed && t.getKind() == cvc5::Kind::BITVECTOR_ZERO_EXTEND)) {
        return std::nullopt;
      }
    }
    return product_heap(std::move(a), std::move(b), width);
  }

  // The low `width` bits of a sum.
  std::vector<Bit> heap_sum(const cvc5::Term& t, size_t width) {
    if (engine_ == Arithmetic_engine::written) {
      std::vector<Bit> sum;
      for (size_t c = 0; c < t.getNumChildren(); ++c) {
        auto bits = bits_of(t[c]);
        if (bad_) {
          return {};
        }
        bits.resize(width);
        const bool minus = c > 0 && t.getKind() == cvc5::Kind::BITVECTOR_SUB;
        sum = c == 0 ? std::move(bits) : ripple(sum, minus ? bv_not(bits) : bits, minus ? one() : zero());
      }
      return sum;
    }
    std::vector<Addend> addends;
    for (const auto& [operand, minus] : operands_of(t, width, joined_)) {
      if (auto product = engine_ == Arithmetic_engine::rows ? exact_product(operand, width) : std::nullopt) {
        for (auto& row : compress(std::move(*product), true)) {
          addends.push_back({std::move(row), minus});
        }
      } else {
        auto bits = bits_of(operand);
        if (!bad_) {
          bits.resize(width);
        }
        addends.push_back({std::move(bits), minus});
      }
    }
    if (bad_) {
      return {};
    }
    if (addends.size() == 2 && !addends[0].minus) {
      return ripple(addends[0].bits, addends[1].minus ? bv_not(addends[1].bits) : addends[1].bits, addends[1].minus ? one() : zero());
    }
    Heap heap(width);
    std::vector<bool> ones(width);
    for (const auto& [bits, minus] : addends) {
      for (size_t i = 0; i < width; ++i) {
        if (bits[i] == zero()) {
          continue;
        }
        if (bits[i] == one()) {
          add_power(ones, i, minus);
          continue;
        }
        push(heap[i], minus ? inv(bits[i]) : bits[i], 0);
        if (minus) {
          add_power(ones, i, true);  // -b = ~b - 1
        }
      }
    }
    // The final adder takes one more bit of the first column.
    Bit carry = zero();
    if (engine_ != Arithmetic_engine::matched) {
      if (ones[0]) {
        carry = one();
        ones[0] = false;
      } else if (width > 1 && heap[0].size() > std::max<size_t>(2, heap[1].size())) {
        carry = heap[0].back().bit;
        heap[0].pop_back();
      }
    }
    for (size_t i = 0; i < width; ++i) {
      if (ones[i]) {
        push(heap[i], one(), 0);
      }
    }
    const auto two = compress(std::move(heap), false);
    return ripple(two[0], two[1], carry);
  }

  // Leave at most two bits in every column.
  Rows compress(Heap heap, bool product) {
    const size_t width = heap.size();
    if (engine_ == Arithmetic_engine::matched) {
      match(heap);
    } else {
      if (!product || engine_ != Arithmetic_engine::columns) {
        reduce_in_stages(heap);
      }
      for (size_t i = 0; i < width; ++i) {
        while (heap[i].size() > 2) {
          std::array<Weighted, 3> in;
          for (auto& w : in) {
            w = heap[i].back();
            heap[i].pop_back();
          }
          const auto [sum, carry] = full_add(in[0].bit, in[1].bit, in[2].bit);
          const auto level = product ? in[2].level + 1 : std::max(in[1].level + 1, in[2].level);
          push(heap[i], sum, level + 1);
          if (i + 1 < width) {
            push(heap[i + 1], carry, level);
          }
        }
      }
    }
    Rows rows{std::vector<Bit>(width, zero()), std::vector<Bit>(width, zero())};
    for (size_t i = 0; i < width; ++i) {
      for (size_t k = 0; k < heap[i].size(); ++k) {
        rows[k][i] = heap[i][k].bit;
      }
    }
    return rows;
  }

  // Dadda: every stage works on all columns at once and lowers them to the next of the heights 2, 3, 4, 6, 9, ...
  void reduce_in_stages(Heap& heap) {
    const size_t width = heap.size();
    size_t height = 0;
    for (const auto& column : heap) {
      height = std::max(height, column.size());
    }
    std::vector<size_t> targets;
    for (size_t h = 2; h < height; h += h / 2) {
      targets.push_back(h);
    }
    for (; !targets.empty(); targets.pop_back()) {
      Heap next(width);
      for (size_t i = 0; i < width; ++i) {
        auto& in = heap[i];
        while (in.size() + next[i].size() > targets.back()) {
          const bool half = in.size() + next[i].size() == targets.back() + 1;
          std::array<Weighted, 3> w{
              Weighted{zero(), 0},
              Weighted{zero(), 0},
              Weighted{zero(), 0}
          };
          for (size_t k = 0; k < (half ? 2U : 3U); ++k) {
            w[k] = in.back();
            in.pop_back();
          }
          const auto [sum, carry] = full_add(w[0].bit, w[1].bit, w[2].bit);
          const auto level = std::max(w[1].level + 1, w[2].level);
          push(next[i], sum, level + 1);
          if (i + 1 < width) {
            push(next[i + 1], carry, level);
          }
        }
        for (const auto& w : in) {
          push(next[i], w.bit, w.level);
        }
      }
      heap = std::move(next);
    }
  }

  // What a signal is on fixed input patterns, up to complement. Equal signatures only suggest equal signals.
  using Signature = std::array<uint64_t, kMatchWords>;

  Signature signature(Bit bit) {
    for (int id = static_cast<int>(signatures_.size()); id <= static_cast<int>(Abc_ObjId(Abc_ObjRegular(bit))); ++id) {
      Abc_Obj_t* o = Abc_NtkObj(ntk_, id);
      Signature s{};
      if (o == one_) {
        s.fill(~uint64_t{0});
      } else if (o != nullptr && Abc_ObjIsPi(o)) {
        for (size_t k = 0; k < s.size(); ++k) {  // rare carries need dense ones, borrows dense zeros
          s[k] = patterns_();
          s[k] = k % 4 == 1 ? s[k] | patterns_() : k % 4 == 2 ? s[k] | patterns_() | patterns_() : k % 4 == 3 ? s[k] & patterns_() : s[k];
        }
      } else if (o != nullptr && Abc_ObjIsNode(o)) {
        const auto& a = signatures_[Abc_ObjFaninId0(o)];
        const auto& c = signatures_[Abc_ObjFaninId1(o)];
        for (size_t k = 0; k < s.size(); ++k) {
          s[k] = (Abc_ObjFaninC0(o) != 0 ? ~a[k] : a[k]) & (Abc_ObjFaninC1(o) != 0 ? ~c[k] : c[k]);
        }
      }
      signatures_.push_back(s);
    }
    auto s = signatures_[Abc_ObjId(Abc_ObjRegular(bit))];
    if (Abc_ObjIsComplement(bit) != 0) {
      for (auto& w : s) {
        w = ~w;
      }
    }
    return s;
  }

  static uint64_t mix(uint64_t h) {
    h *= 0xff51afd7ed558ccdULL;
    return h ^ (h >> 33U);
  }

  // Whether the gates have the signal, given by its words. The first word alone rules out nearly all others.
  template <class Word>
  bool in_gates(const Word& word) const {
    const uint64_t flip = (word(0) & 1U) != 0 ? ~uint64_t{0} : 0;
    if (!gate_filter_[mix(word(0) ^ flip) % gate_filter_.size()]) {
      return false;
    }
    uint64_t h = 0;
    for (size_t k = 0; k < kMatchWords; ++k) {
      h = mix(h ^ word(k) ^ flip);
    }
    return gate_signals_.contains(h);
  }

  // Take the bits whose sum and carry are both signals of the gates, then those where one of them is.
  void match(Heap& heap) {
    struct Item {
      Bit bit;
      uint32_t level;
      Signature s;
    };
    struct Step {
      uint64_t cost;  // what the gates lack, then the depth
      size_t a, b, c;  // numbers of items
    };
    constexpr size_t kNone = ~size_t{0};
    constexpr unsigned kLacksShift = 48;
    const size_t width = heap.size();
    // The constant part of the heap is one number.
    std::vector<bool> ones(width);
    std::vector<std::vector<Item>> columns(width);
    for (size_t i = 0; i < width; ++i) {
      for (const auto& w : heap[i]) {
        if (w.bit == one()) {
          add_power(ones, i, false);
        } else if (w.bit != zero()) {
          columns[i].push_back({w.bit, w.level, signature(w.bit)});
        }
      }
    }
    for (size_t i = 0; i < width; ++i) {
      if (ones[i]) {
        columns[i].push_back({one(), 0, signature(one())});
      }
    }
    const auto has_sum = [&](const Signature& x, const Signature& y, const Signature& z) { return in_gates([&](size_t k) { return x[k] ^ y[k] ^ z[k]; }); };
    const auto has_carry = [&](const Signature& x, const Signature& y, const Signature& z) {
      return in_gates([&](size_t k) { return (x[k] & y[k]) | (z[k] & (x[k] | y[k])); });
    };
    const Signature none{};
    const auto add = [&](size_t i, const Item& x, const Item& y, const Item* z) {
      const auto [sum, carry] = full_add(x.bit, y.bit, z != nullptr ? z->bit : zero());
      const auto level = std::max({x.level, y.level, z != nullptr ? z->level : 0});
      if (sum != zero()) {
        columns[i].push_back({sum, level + 2, signature(sum)});
      }
      if (i + 1 < width && carry != zero()) {
        columns[i + 1].push_back({carry, level + 1, signature(carry)});
      }
    };
    const auto lacks_nothing = [](const Step& step) { return step.cost >> kLacksShift == 0; };
    std::vector<Step> steps, known;
    for (size_t i = 0; i < width; ++i) {
      // Two bits of the last column may stay for the final adder. If the gates go on with their carry they have a half adder
      // there: the carry is an item of this column (`open`), and the first match that takes it settles the question.
      std::vector<Item> items;  // of this column, by number, also those already taken
      items.swap(columns[i]);
      std::vector<size_t> left(items.size());  // the numbers of the others: the new ones first, an open carry last
      std::iota(left.begin(), left.end(), size_t{0});
      size_t open = kNone;
      if (i > 0 && columns[i - 1].size() == 2 && has_sum(columns[i - 1][0].s, columns[i - 1][1].s, none)) {
        const auto& x = columns[i - 1][0];
        const auto& y = columns[i - 1][1];
        const Bit carry = and2(x.bit, y.bit);
        open = items.size();
        left.push_back(open);
        items.push_back({carry, std::max(x.level, y.level) + 1, signature(carry)});
      }
      known.clear();
      for (size_t fresh = left.size();;) {
        const size_t n = left.size(), closed = n - (open != kNone ? 1 : 0);
        if (n < (open != kNone ? 2U : 3U)) {
          break;
        }
        std::vector<size_t> place(items.size());
        for (size_t k = 0; k < n; ++k) {
          place[left[k]] = k;
        }
        const auto step_of = [&](unsigned lacks, size_t a, size_t b, size_t c) {
          const uint64_t la = items[a].level, lb = items[b].level, lc = c != kNone ? items[c].level : 0;
          return Step{(uint64_t{lacks} << kLacksShift) + (std::max({la, lb, lc}) << 24U) + la + lb + lc, a, b, c};
        };
        // The steps without a new item are known, or lack everything.
        for (size_t first = 0; first < fresh; ++first) {
          const auto& x = items[left[first]];
          for (size_t second = first + 1; second < n; ++second) {
            const auto& y = items[left[second]];
            for (size_t third = second + 1; third < n; ++third) {
              const auto& z = items[left[third]];
              const bool sum = has_sum(x.s, y.s, z.s), carry = has_carry(x.s, y.s, z.s);
              if (sum || carry) {
                known.push_back(step_of(sum && carry ? 0 : sum ? 1 : 3, left[first], left[second], left[third]));
              }
            }
            // The gates of a full adder can contain the half adder of two of its inputs, so that comes second.
            if (x.bit != one() && y.bit != one() && has_sum(x.s, y.s, none) && has_carry(x.s, y.s, none)) {
              known.push_back(step_of(2, left[first], left[second], kNone));
            }
          }
        }
        const auto before = [&](const Step& x, const Step& y) {
          const auto key = [&](const Step& step) { return std::tuple(step.cost, place[step.a], place[step.b], step.c != kNone ? place[step.c] : n); };
          return key(x) < key(y);
        };
        steps.clear();
        std::ranges::copy_if(known, std::back_inserter(steps), [&](const Step& step) { return n == 2 || lacks_nothing(step); });
        if (steps.empty()) {
          if (closed < 3) {
            break;
          }
          std::ranges::copy_if(known, std::back_inserter(steps),
                               [&](const Step& step) { return step.a != open && step.b != open && (open == kNone || step.c != open); });
          if (const auto best = std::ranges::min_element(steps, before); best != steps.end()) {
            steps.assign(1, Step{*best});
          } else {  // the lowest three
            std::vector<size_t> low(left.begin(), left.begin() + static_cast<ptrdiff_t>(closed));
            std::ranges::partial_sort(low, low.begin() + 3, {}, [&](size_t k) { return std::pair(items[k].level, place[k]); });
            std::sort(low.begin(), low.begin() + 3, [&](size_t x, size_t y) { return place[x] < place[y]; });
            steps.push_back(step_of(4, low[0], low[1], low[2]));
          }
        }
        std::ranges::sort(steps, before);
        std::vector<bool> used(items.size());
        for (const auto& [cost, a, b, c] : steps) {
          if (used[a] || used[b] || (c != kNone && used[c])) {
            continue;
          }
          used[a] = used[b] = true;
          if (c != kNone) {
            used[c] = true;
          }
          add(i, items[a], items[b], c != kNone ? &items[c] : nullptr);
        }
        std::erase_if(known, [&](const Step& step) { return used[step.a] || used[step.b] || (step.c != kNone && used[step.c]); });
        std::vector<size_t> next(columns[i].size());
        std::iota(next.begin(), next.end(), items.size());
        fresh = next.size();
        items.insert(items.end(), columns[i].begin(), columns[i].end());
        columns[i].clear();
        std::ranges::copy_if(left, std::back_inserter(next), [&](size_t k) { return !used[k]; });
        left = std::move(next);
        if (open != kNone && used[open]) {
          const auto pair = columns[i - 1];
          const auto [sum, carry] = full_add(pair[0].bit, pair[1].bit, zero());
          columns[i - 1].assign(1, {sum, items[open].level + 1, signature(sum)});
          open = kNone;
        }
      }
      for (const size_t k : left) {
        if (k != open) {
          columns[i].push_back(items[k]);
        }
      }
    }
    for (size_t i = 0; i < width; ++i) {
      heap[i].clear();
      for (const auto& item : columns[i]) {
        heap[i].push_back({item.bit, item.level});
      }
    }
  }

  // Barrel shifter. `fill` is what enters the vacated positions (0 for shl/lshr,
  // the sign bit for ashr) and is also the saturated result when the shift
  // amount is >= the width -- the SMT-LIB semantics.
  std::vector<Bit> shift(const std::vector<Bit>& a, const std::vector<Bit>& amt, bool left, Bit fill) {
    const size_t w = a.size();
    size_t stages = 0;
    while ((size_t{1} << stages) < w) {
      ++stages;
    }
    std::vector<Bit> cur = a;
    for (size_t k = 0; k < stages && k < amt.size(); ++k) {
      const size_t sh = size_t{1} << k;
      std::vector<Bit> nxt(w);
      for (size_t i = 0; i < w; ++i) {
        Bit src;
        if (left) {
          src = i >= sh ? cur[i - sh] : fill;
        } else {
          src = i + sh < w ? cur[i + sh] : fill;
        }
        nxt[i] = mux(amt[k], src, cur[i]);
      }
      cur = std::move(nxt);
    }
    // Any amount bit above the addressable range saturates the whole result.
    Bit ovf = zero();
    for (size_t k = stages; k < amt.size(); ++k) {
      ovf = or2(ovf, amt[k]);
    }
    for (size_t i = 0; i < w; ++i) {
      cur[i] = mux(ovf, fill, cur[i]);
    }
    return cur;
  }

  // a < b, unsigned: scanning LSB->MSB keeps the verdict of the most
  // significant differing bit.
  Bit ult(const std::vector<Bit>& a, const std::vector<Bit>& b) {
    Bit lt = zero();
    for (size_t i = 0; i < a.size(); ++i) {
      lt = mux(xor2(a[i], b[i]), and2(inv(a[i]), b[i]), lt);
    }
    return lt;
  }

  // a < b, signed: differing sign bits decide it (a negative => smaller).
  Bit slt(const std::vector<Bit>& a, const std::vector<Bit>& b) {
    const size_t msb = a.size() - 1;
    return mux(xor2(a[msb], b[msb]), a[msb], ult(a, b));
  }

  Bit eq_bits(const std::vector<Bit>& a, const std::vector<Bit>& b) {
    Bit e = one();
    for (size_t i = 0; i < a.size(); ++i) {
      e = and2(e, inv(xor2(a[i], b[i])));
    }
    return e;
  }

  // ---- traversal -----------------------------------------------------------
  bool done(const cvc5::Term& t) const { return bv_.count(t) != 0 || bl_.count(t) != 0 || arr_.count(t) != 0; }

  // An array term built from preset memories by STORE / ITE (memoized).
  bool arr_ok(const cvc5::Term& a) {
    if (arr_.empty() || !a.getSort().isArray()) {
      return false;
    }
    if (auto it = arr_okm_.find(a); it != arr_okm_.end()) {
      return it->second;
    }
    bool ok = false;
    switch (a.getKind()) {
      case cvc5::Kind::CONSTANT:
      case cvc5::Kind::VARIABLE: ok = arr_.contains(canon(a)); break;
      case cvc5::Kind::STORE   : ok = arr_ok(a[0]); break;
      case cvc5::Kind::ITE     : ok = arr_ok(a[1]) && arr_ok(a[2]); break;
      default                  : break;
    }
    arr_okm_[a] = ok;
    return ok;
  }

  // A subterm outside the blastable fragment (an array SELECT, a UF
  // application, a divide) but whose OWN sort is BitVector/Boolean is
  // abstracted to a free primary input KEYED BY THE TERM: identical terms share
  // an input, distinct ones get independent ones. Replacing a subterm by a free
  // variable is an OVER-approximation, so UNSAT on the abstraction is UNSAT on
  // the original -- the only direction this pass may conclude (a SAT verdict is
  // already just a lead: the cut goes to cvc5 either way, and the caller marks
  // the obligations whose SAT is not a sound refutation). Without this one
  // `select(a_cur, i)` anywhere in a cone made the whole cut "unsupported",
  // which is what kept a whole-array register file written from a function of
  // ITSELF (`ex_mask_rf_q <= f(ex_mask_rf_q)`) out of reach: every bulk-update
  // obligation reads the array it is writing.
  bool opaque_leaf(const cvc5::Term& t) {
    const cvc5::Sort srt = t.getSort();
    if (!srt.isBitVector() && !srt.isBoolean()) {
      return false;  // an Array-sorted term is not a value: let supported() refuse it
    }
    switch (t.getKind()) {
      case cvc5::Kind::SELECT        : return !arr_ok(t[0]);
      case cvc5::Kind::APPLY_UF      :
      case cvc5::Kind::BITVECTOR_UDIV:
      case cvc5::Kind::BITVECTOR_UREM:
      case cvc5::Kind::BITVECTOR_SDIV:
      case cvc5::Kind::BITVECTOR_SREM:
      case cvc5::Kind::BITVECTOR_SMOD: return true;
      default                        : return false;
    }
  }

  void emit_opaque(const cvc5::Term& t) {
    abstracted_ = true;
    const cvc5::Term rep = canon(t);
    if (t.getSort().isBitVector()) {
      auto it = sym_pi_.find(rep);
      if (it == sym_pi_.end()) {
        const uint32_t w = t.getSort().getBitVectorSize();
        std::vector<Bit> r(w);
        for (uint32_t i = 0; i < w; ++i) {
          r[i] = new_pi(rep, i);
        }
        it = sym_pi_.emplace(rep, std::move(r)).first;
      }
      bv_.emplace(t, it->second);
    } else {
      auto it = sym_bit_.find(rep);
      if (it == sym_bit_.end()) {
        it = sym_bit_.emplace(rep, new_pi(rep, 0)).first;
      }
      bl_.emplace(t, it->second);
    }
  }

  bool supported(const cvc5::Term& t) {
    const cvc5::Sort srt = t.getSort();
    if (srt.isArray() && arr_ok(t)) {
      return true;
    }
    if (t.getKind() == cvc5::Kind::SELECT && arr_ok(t[0])) {
      return true;
    }
    if (!srt.isBitVector() && !srt.isBoolean()) {
      fail("sort:" + srt.toString());
      return false;
    }
    switch (t.getKind()) {
      case cvc5::Kind::CONSTANT             :
      case cvc5::Kind::VARIABLE             :
      case cvc5::Kind::CONST_BITVECTOR      :
      case cvc5::Kind::CONST_BOOLEAN        :
      case cvc5::Kind::ITE                  :
      case cvc5::Kind::NOT                  :
      case cvc5::Kind::AND                  :
      case cvc5::Kind::OR                   :
      case cvc5::Kind::XOR                  :
      case cvc5::Kind::IMPLIES              :
      case cvc5::Kind::EQUAL                :
      case cvc5::Kind::DISTINCT             :
      case cvc5::Kind::BITVECTOR_NOT        :
      case cvc5::Kind::BITVECTOR_AND        :
      case cvc5::Kind::BITVECTOR_OR         :
      case cvc5::Kind::BITVECTOR_XOR        :
      case cvc5::Kind::BITVECTOR_NAND       :
      case cvc5::Kind::BITVECTOR_NOR        :
      case cvc5::Kind::BITVECTOR_XNOR       :
      case cvc5::Kind::BITVECTOR_CONCAT     :
      case cvc5::Kind::BITVECTOR_EXTRACT    :
      case cvc5::Kind::BITVECTOR_ZERO_EXTEND:
      case cvc5::Kind::BITVECTOR_SIGN_EXTEND:
      case cvc5::Kind::BITVECTOR_ADD        :
      case cvc5::Kind::BITVECTOR_SUB        :
      case cvc5::Kind::BITVECTOR_NEG        :
      case cvc5::Kind::BITVECTOR_MULT       :
      case cvc5::Kind::BITVECTOR_SHL        :
      case cvc5::Kind::BITVECTOR_LSHR       :
      case cvc5::Kind::BITVECTOR_ASHR       :
      case cvc5::Kind::BITVECTOR_ULT        :
      case cvc5::Kind::BITVECTOR_ULE        :
      case cvc5::Kind::BITVECTOR_UGT        :
      case cvc5::Kind::BITVECTOR_UGE        :
      case cvc5::Kind::BITVECTOR_SLT        :
      case cvc5::Kind::BITVECTOR_SLE        :
      case cvc5::Kind::BITVECTOR_SGT        :
      case cvc5::Kind::BITVECTOR_SGE        : return true;
      default:
        // Arrays (SELECT/STORE), uninterpreted functions and division live
        // outside the blastable fragment: the cut stays with cvc5.
        fail(kind_name(t.getKind()));
        return false;
    }
  }

  void walk(const cvc5::Term& root) {
    std::vector<std::pair<cvc5::Term, bool>> st;
    st.emplace_back(root, false);
    while (!st.empty() && !bad_) {
      auto entry = st.back();
      if (done(entry.first)) {
        st.pop_back();
        continue;
      }
      if (!entry.second) {
        if (opaque_leaf(entry.first)) {  // abstract: a leaf, so do NOT descend into it
          st.pop_back();
          emit_opaque(entry.first);
          continue;
        }
        if (!supported(entry.first)) {
          return;
        }
        st.back().second = true;
        for (size_t i = 0; i < entry.first.getNumChildren(); ++i) {
          st.emplace_back(entry.first[i], false);
        }
      } else if (Abc_NtkNodeNum(ntk_) > node_cap_) {
        fail("size");
      } else {
        st.pop_back();
        emit(entry.first);
      }
    }
  }

  const std::vector<Bit>& bits_of(const cvc5::Term& t) {
    auto it = bv_.find(t);
    if (it == bv_.end()) {
      fail("missing-bv-child");
      static const std::vector<Bit> empty;
      return empty;
    }
    return it->second;
  }

  Bit bool_of(const cvc5::Term& t) {
    auto it = bl_.find(t);
    if (it == bl_.end()) {
      fail("missing-bool-child");
      return zero();
    }
    return it->second;
  }

  // index == k, for an index given as bits (LSB first)
  Bit index_is(const std::vector<Bit>& ix, size_t k) {
    Bit e = one();
    for (size_t i = 0; i < ix.size(); ++i) {
      e = and2(e, ((k >> i) & 1) != 0 ? ix[i] : inv(ix[i]));
    }
    return (ix.size() < 64 && (k >> ix.size()) != 0) ? zero() : e;
  }

  void emit_arr(const cvc5::Term& t) {
    Entries r;
    switch (t.getKind()) {
      case cvc5::Kind::CONSTANT:
      case cvc5::Kind::VARIABLE: r = arr_.at(canon(t)); break;
      case cvc5::Kind::STORE   : {
        r = arr_.at(t[0]);
        const auto& ix = bits_of(t[1]);
        const auto& v = bits_of(t[2]);
        for (size_t k = 0; k < r.size() && !bad_; ++k) {
          const Bit hit = index_is(ix, k);
          for (size_t i = 0; i < r[k].size() && i < v.size(); ++i) {
            r[k][i] = mux(hit, v[i], r[k][i]);
          }
        }
        break;
      }
      case cvc5::Kind::ITE: {
        const Bit c = bool_of(t[0]);
        r = arr_.at(t[1]);
        const auto& e = arr_.at(t[2]);
        for (size_t k = 0; k < r.size(); ++k) {
          for (size_t i = 0; i < r[k].size(); ++i) {
            r[k][i] = mux(c, r[k][i], e[k][i]);
          }
        }
        break;
      }
      default: fail(kind_name(t.getKind())); return;
    }
    if (!bad_) {
      arr_.emplace(t, std::move(r));
    }
  }

  void emit(const cvc5::Term& t) {
    if (t.getSort().isArray()) {
      emit_arr(t);
      return;
    }
    if (t.getSort().isBitVector()) {
      auto v = emit_bv(t);
      if (!bad_) {
        bv_.emplace(t, std::move(v));
      }
    } else {
      Bit b = emit_bool(t);
      if (!bad_) {
        bl_.emplace(t, b);
      }
    }
  }

  std::vector<Bit> emit_bv(const cvc5::Term& t) {
    const uint32_t w = t.getSort().getBitVectorSize();
    switch (t.getKind()) {
      case cvc5::Kind::CONST_BITVECTOR: {
        const std::string s = t.getBitVectorValue(2);  // MSB-first, exactly w chars
        std::vector<Bit> r(w);
        for (uint32_t i = 0; i < w; ++i) {
          r[i] = s[w - 1 - i] == '1' ? one() : zero();
        }
        return r;
      }
      case cvc5::Kind::CONSTANT:
      case cvc5::Kind::VARIABLE: {
        // A free symbol: shared state, a primary input, or a memory dout. This
        // is the cone's boundary -- unconstrained here, which is what makes the
        // ABC obligation at least as strong as cvc5's. A merged symbol reuses its
        // representative's inputs (a DISCHARGED assumption -- see the header).
        const cvc5::Term rep = canon(t);
        if (auto it = sym_pi_.find(rep); it != sym_pi_.end()) {
          return it->second;
        }
        std::vector<Bit> r(w);
        for (uint32_t i = 0; i < w; ++i) {
          r[i] = new_pi(rep, i);
        }
        sym_pi_.emplace(rep, r);
        return r;
      }
      case cvc5::Kind::BITVECTOR_NOT : return bv_not(bits_of(t[0]));
      case cvc5::Kind::BITVECTOR_NEG : return neg(bits_of(t[0]));
      case cvc5::Kind::BITVECTOR_AND :
      case cvc5::Kind::BITVECTOR_OR  :
      case cvc5::Kind::BITVECTOR_XOR :
      case cvc5::Kind::BITVECTOR_NAND:
      case cvc5::Kind::BITVECTOR_NOR :
      case cvc5::Kind::BITVECTOR_XNOR: {
        const auto k = t.getKind();
        std::vector<Bit> acc = bits_of(t[0]);
        for (size_t c = 1; c < t.getNumChildren(); ++c) {
          const auto& o = bits_of(t[c]);
          for (uint32_t i = 0; i < w; ++i) {
            switch (k) {
              case cvc5::Kind::BITVECTOR_AND :
              case cvc5::Kind::BITVECTOR_NAND: acc[i] = and2(acc[i], o[i]); break;
              case cvc5::Kind::BITVECTOR_OR  :
              case cvc5::Kind::BITVECTOR_NOR : acc[i] = or2(acc[i], o[i]); break;
              default                        : acc[i] = xor2(acc[i], o[i]); break;
            }
          }
        }
        if (k == cvc5::Kind::BITVECTOR_NAND || k == cvc5::Kind::BITVECTOR_NOR || k == cvc5::Kind::BITVECTOR_XNOR) {
          acc = bv_not(std::move(acc));
        }
        return acc;
      }
      case cvc5::Kind::BITVECTOR_CONCAT: {
        // cvc5 concat is MSB-first: the LAST child holds the low bits.
        std::vector<Bit> r;
        r.reserve(w);
        for (size_t c = t.getNumChildren(); c-- > 0;) {
          const auto& o = bits_of(t[c]);
          r.insert(r.end(), o.begin(), o.end());
        }
        return r;
      }
      case cvc5::Kind::BITVECTOR_EXTRACT: {
        const auto [lo, hi] = extracted(t);
        if (is_heap(engine_) && joined_ && is_sum(t[0])) {
          const auto low = heap_sum(t[0], hi + 1);
          return bad_ ? std::vector<Bit>{} : std::vector<Bit>(low.begin() + lo, low.end());
        }
        const auto& a = bits_of(t[0]);
        if (bad_ || hi >= a.size() || lo > hi) {
          fail("extract-range");
          return {};
        }
        return std::vector<Bit>(a.begin() + lo, a.begin() + hi + 1);
      }
      case cvc5::Kind::BITVECTOR_ZERO_EXTEND:
      case cvc5::Kind::BITVECTOR_SIGN_EXTEND: {
        std::vector<Bit> r = bits_of(t[0]);
        if (bad_ || r.empty()) {
          fail("extend-empty");
          return {};
        }
        const Bit pad = t.getKind() == cvc5::Kind::BITVECTOR_SIGN_EXTEND ? r.back() : zero();
        r.resize(w, pad);
        return r;
      }
      case cvc5::Kind::BITVECTOR_ADD: {
        if (is_heap(engine_)) {
          return heap_sum(t, t.getSort().getBitVectorSize());
        }
        if (!native_arithmetic_) {
          auto acc = bits_of(t[0]);
          for (size_t c = 1; c < t.getNumChildren(); ++c) {
            acc = add(acc, bits_of(t[c]), zero());
          }
          return acc;
        }
        std::vector<synth::arith::Sum_operand<Bit>> operands;
        for (size_t c = 0; c < t.getNumChildren(); ++c) {
          operands.push_back({bits_of(t[c]), false, false});
        }
        Ops ops{*this};
        return synth::arith::build_sum(w >= 16 && !ripple_arithmetic() ? synth::arith::Adder_kind::prefix : synth::arith::Adder_kind::rca, 0, ops, operands,
                                       static_cast<int>(w));
      }
      case cvc5::Kind::BITVECTOR_SUB: {
        if (is_heap(engine_)) {
          return heap_sum(t, t.getSort().getBitVectorSize());
        }
        std::vector<Bit> acc = bits_of(t[0]);
        for (size_t c = 1; c < t.getNumChildren(); ++c) {
          acc = native_arithmetic_ ? add(acc, bv_not(bits_of(t[c])), one()) : add(acc, neg(bits_of(t[c])), zero());
        }
        return acc;
      }
      case cvc5::Kind::BITVECTOR_MULT: {
        std::vector<Bit> acc = bits_of(t[0]);
        for (size_t c = 1; c < t.getNumChildren(); ++c) {
          acc = mul(acc, bits_of(t[c]));
        }
        return acc;
      }
      case cvc5::Kind::BITVECTOR_SHL : return shift(bits_of(t[0]), bits_of(t[1]), /*left=*/true, zero());
      case cvc5::Kind::BITVECTOR_LSHR: return shift(bits_of(t[0]), bits_of(t[1]), /*left=*/false, zero());
      case cvc5::Kind::BITVECTOR_ASHR: {
        const auto& a = bits_of(t[0]);
        if (bad_ || a.empty()) {
          fail("ashr-empty");
          return {};
        }
        return shift(a, bits_of(t[1]), /*left=*/false, a.back());
      }
      case cvc5::Kind::ITE: {
        const Bit c = bool_of(t[0]);
        const auto& x = bits_of(t[1]);
        const auto& y = bits_of(t[2]);
        if (bad_) {
          return {};
        }
        std::vector<Bit> r(w);
        for (uint32_t i = 0; i < w; ++i) {
          r[i] = mux(c, x[i], y[i]);
        }
        return r;
      }
      case cvc5::Kind::SELECT: {  // a preset memory: a mux over its entries
        const auto& e = arr_.at(t[0]);
        const auto& ix = bits_of(t[1]);
        std::vector<Bit> r(w, zero());
        for (size_t k = 0; k < e.size() && !bad_; ++k) {
          const Bit hit = index_is(ix, k);
          for (uint32_t i = 0; i < w && i < e[k].size(); ++i) {
            r[i] = or2(r[i], and2(hit, e[k][i]));
          }
        }
        return r;
      }
      default: fail(kind_name(t.getKind())); return {};
    }
  }

  Bit emit_bool(const cvc5::Term& t) {
    switch (t.getKind()) {
      case cvc5::Kind::CONST_BOOLEAN: return t.getBooleanValue() ? one() : zero();
      case cvc5::Kind::CONSTANT     :
      case cvc5::Kind::VARIABLE     : {
        const cvc5::Term rep = canon(t);
        auto it = sym_bit_.find(rep);
        if (it == sym_bit_.end()) {
          it = sym_bit_.emplace(rep, new_pi(rep, 0)).first;
        }
        return it->second;
      }
      case cvc5::Kind::NOT: return inv(bool_of(t[0]));
      case cvc5::Kind::AND: {
        Bit acc = one();
        for (size_t c = 0; c < t.getNumChildren(); ++c) {
          acc = and2(acc, bool_of(t[c]));
        }
        return acc;
      }
      case cvc5::Kind::OR: {
        Bit acc = zero();
        for (size_t c = 0; c < t.getNumChildren(); ++c) {
          acc = or2(acc, bool_of(t[c]));
        }
        return acc;
      }
      case cvc5::Kind::XOR: {
        Bit acc = bool_of(t[0]);
        for (size_t c = 1; c < t.getNumChildren(); ++c) {
          acc = xor2(acc, bool_of(t[c]));
        }
        return acc;
      }
      case cvc5::Kind::IMPLIES : return or2(inv(bool_of(t[0])), bool_of(t[1]));
      case cvc5::Kind::ITE     : return mux(bool_of(t[0]), bool_of(t[1]), bool_of(t[2]));
      case cvc5::Kind::EQUAL   :
      case cvc5::Kind::DISTINCT: {
        if (t.getNumChildren() != 2) {
          fail("nary-equality");  // n-ary DISTINCT is pairwise; the encoder never builds one
          return zero();
        }
        Bit e;
        if (t[0].getSort().isBitVector()) {
          const auto& a = bits_of(t[0]);
          const auto& b = bits_of(t[1]);
          if (bad_ || a.size() != b.size()) {
            fail("equality-width");
            return zero();
          }
          e = eq_bits(a, b);
        } else if (t[0].getSort().isBoolean()) {
          e = inv(xor2(bool_of(t[0]), bool_of(t[1])));
        } else {
          fail("equality-sort:" + t[0].getSort().toString());
          return zero();
        }
        return t.getKind() == cvc5::Kind::EQUAL ? e : inv(e);
      }
      case cvc5::Kind::BITVECTOR_ULT: return ult(bits_of(t[0]), bits_of(t[1]));
      case cvc5::Kind::BITVECTOR_UGT: return ult(bits_of(t[1]), bits_of(t[0]));
      case cvc5::Kind::BITVECTOR_ULE: return inv(ult(bits_of(t[1]), bits_of(t[0])));
      case cvc5::Kind::BITVECTOR_UGE: return inv(ult(bits_of(t[0]), bits_of(t[1])));
      case cvc5::Kind::BITVECTOR_SLT: return slt(bits_of(t[0]), bits_of(t[1]));
      case cvc5::Kind::BITVECTOR_SGT: return slt(bits_of(t[1]), bits_of(t[0]));
      case cvc5::Kind::BITVECTOR_SLE: return inv(slt(bits_of(t[1]), bits_of(t[0])));
      case cvc5::Kind::BITVECTOR_SGE: return inv(slt(bits_of(t[0]), bits_of(t[1])));
      default                       : fail(kind_name(t.getKind())); return zero();
    }
  }

  Abc_Ntk_t* ntk_ = nullptr;
  Abc_Aig_t* man_ = nullptr;
  Bit one_ = nullptr;
  bool bad_ = false;
  bool abstracted_ = false;
  bool native_arithmetic_ = false;
  Arithmetic_engine engine_ = Arithmetic_engine::correspondence;
  bool joined_ = false;  // see operands_of
  int npi_ = 0;
  int node_cap_ = std::numeric_limits<int>::max();
  std::string why_;

  const Cone_merge_map* merge_ = nullptr;
  Cone_scan own_scan_;
  Cone_scan& scan_;
  std::unordered_map<cvc5::Term, std::vector<Bit>> bv_;
  std::unordered_map<cvc5::Term, Bit> bl_;
  std::unordered_map<cvc5::Term, std::vector<Bit>> sym_pi_;  // representative -> its PIs
  std::unordered_map<cvc5::Term, Bit> sym_bit_;              // representative -> its PI (bool)
  std::unordered_map<cvc5::Term, Entries> arr_;              // memory terms, as entries
  std::unordered_map<cvc5::Term, bool> arr_okm_;

  // The `matched` heap: every signal's values, and which of them the gates have.
  std::vector<Signature> signatures_;
  std::unordered_set<uint64_t> gate_signals_;
  std::vector<bool> gate_filter_;
  std::mt19937_64 patterns_{1};
};

// The nodes of `ntk` as a GIA, with the literal of each in `literals`.
Gia_Man_t* gia_nodes(Abc_Ntk_t* ntk, std::vector<int>& literals) {
  Gia_Man_t* gia = Gia_ManStart(Abc_NtkObjNumMax(ntk));
  literals.assign(static_cast<size_t>(Abc_NtkObjNumMax(ntk)), 0);
  literals[Abc_ObjId(Abc_AigConst1(ntk))] = 1;
  Abc_Obj_t* obj;
  int index;
  Abc_NtkForEachPi(ntk, obj, index) { literals[Abc_ObjId(obj)] = Gia_ManAppendCi(gia); }
  Abc_NtkForEachNode(ntk, obj, index) {
    const int a = literals[Abc_ObjFaninId0(obj)] ^ Abc_ObjFaninC0(obj);
    const int c = literals[Abc_ObjFaninId1(obj)] ^ Abc_ObjFaninC1(obj);
    literals[Abc_ObjId(obj)] = Gia_ManAppendAnd(gia, a, c);
  }
  return gia;
}

struct Heap_engine {
  Arithmetic_engine tree;
  bool joined;  // see operands_of
};

struct Arithmetic_result {
  Cone_verdict verdict = Cone_verdict::Unknown;
  Cone_stats stats;
};

// What one sweep says about the cones it took, the first `proven.size()` of those it was given.
struct Heap_result {
  std::vector<bool> proven;
  Cone_stats stats;           // of all of them together
  int open = 0, outputs = 0;  // output bits it left unproven, of how many the sweep had to prove
};

// The outputs again, each as the parity of what does not cancel below its exclusive ors. The top bit of a sum is the parity of a
// column, which the gates can have in any order. SAT needs exponentially many conflicts to compare two orders of a long parity,
// but after a sweep equal signals are one node.
Gia_Man_t* cancel_parities(Gia_Man_t* gia) {
  Gia_Man_t* result = Gia_ManStart(Gia_ManObjNum(gia));
  Gia_Obj_t* obj;
  int index;
  Gia_ManConst0(gia)->Value = 0;
  Gia_ManForEachCi(gia, obj, index) { obj->Value = static_cast<unsigned>(Gia_ManAppendCi(result)); }
  Gia_ManForEachAnd(gia, obj, index) { obj->Value = static_cast<unsigned>(Gia_ManAppendAnd(result, Gia_ObjFanin0Copy(obj), Gia_ObjFanin1Copy(obj))); }
  std::vector<int> outputs;
  Gia_ManForEachCo(gia, obj, index) {
    int parity = 0;
    std::set<int> odd;  // the nodes it reads an odd number of times
    const auto toggle = [&](int literal) {
      parity ^= Abc_LitIsCompl(literal);
      if (const int node = Abc_Lit2Var(literal); node != 0 && odd.erase(node) == 0) {
        odd.insert(node);
      }
    };
    toggle(Gia_ObjFaninLit0p(gia, obj));
    while (!odd.empty()) {
      const int node = *odd.rbegin();  // fanins have lower numbers: nothing toggles this node again
      odd.erase(node);
      Gia_Obj_t *a, *b;
      if (Gia_ObjRecognizeExor(Gia_ManObj(gia, node), &a, &b) != 0) {
        toggle(Gia_Obj2Lit(gia, a));
        toggle(Gia_Obj2Lit(gia, b));
      } else {
        parity = Gia_ManAppendXor2(result, parity, static_cast<int>(Gia_ManObj(gia, node)->Value));
      }
    }
    outputs.push_back(parity);
  }
  for (const int literal : outputs) {
    Gia_ManAppendCo(result, literal);
  }
  Gia_Man_t* clean = Gia_ManCleanup(result);
  Gia_ManStop(result);
  return clean;
}

// Sweep the cones, in one AIG, with their products and sums as heaps: merge the signals that match in simulation and that at most
// `conflicts` conflicts each prove equal, from the inputs up. A cone is proven when none of its output bits can differ. An
// unproven cone means nothing: this never refutes.
Heap_result sweep_heaps(std::span<const cvc5::Term> diffs, int conflicts, const Cone_merge_map* merge, Heap_engine engine) {
  Heap_result result;
  ensure_abc_started();
  Abc_Ntk_t* ntk = Abc_NtkAlloc(ABC_NTK_STRASH, ABC_FUNC_AIG, 1);
  ntk->pName = Extra_UtilStrsav(const_cast<char*>("lec_heap"));
  Blaster b(ntk, merge, engine.tree, engine.joined);
  b.limit(kAbcHeapNodeCap);
  if (engine.tree == Arithmetic_engine::matched) {
    b.index_gates(diffs);
  }
  std::vector<std::pair<Bit, Bit>> compared;
  std::vector<size_t> ends;  // per cone, where its bits in `compared` end
  for (size_t i = 0; i < diffs.size() && !b.bad(); ++i) {
    const Bit root = b.run(diffs[i]);
    if (b.bad() || root == nullptr || Abc_NtkNodeNum(ntk) > kAbcHeapNodeCap) {
      break;
    }
    const auto bits = b.comparison_bits(diffs[i]);
    compared.insert(compared.end(), bits.begin(), bits.end());
    if (bits.empty()) {
      compared.emplace_back(root, Abc_ObjNot(Abc_AigConst1(ntk)));
    }
    ends.push_back(compared.size());
  }
  std::vector<int> literals;
  Gia_Man_t* pairs = gia_nodes(ntk, literals);
  const auto literal = [&](Bit bit) { return literals[Abc_ObjId(Abc_ObjRegular(bit))] ^ static_cast<int>(Abc_ObjIsComplement(bit)); };
  for (const auto& [a, c] : compared) {
    Gia_ManAppendCo(pairs, literal(a));
    Gia_ManAppendCo(pairs, literal(c));
  }
  result.stats.pis = b.pis();
  result.stats.ands = Abc_NtkNodeNum(ntk);
  result.stats.units = kAbcUnitsPerNode * (int64_t{result.stats.pis} + result.stats.ands);
  Abc_NtkDelete(ntk);
  if (ends.empty()) {
    Gia_ManStop(pairs);
    return result;
  }
  Gia_Man_t* used = Gia_ManCleanup(pairs);
  Gia_ManStop(pairs);
  Gia_Man_t* gia = Gia_ManTransformMiter(used);
  Gia_ManStop(used);
  result.stats.ands = Gia_ManAndNum(gia);
  const int64_t nodes = int64_t{result.stats.pis} + result.stats.ands;
  result.stats.units = kAbcUnitsPerNode * nodes;
  const int bits = static_cast<int>(compared.size());
  for (int i = 0; i < bits; ++i) {  // a bit both sides mask off says nothing about the heap
    result.outputs += Gia_ManPoIsConst0(gia, i) ? 0 : 1;
  }
  result.open = result.outputs;
  result.proven.assign(ends.size(), false);
  for (const bool again : {false, true}) {
    if (again) {
      Gia_Man_t* reduced = cancel_parities(gia);
      Gia_ManStop(gia);
      gia = reduced;
    }
    Gia_Man_t* swept = Cec5_ManSimulateTest3(gia, conflicts, 0);
    Gia_ManStop(gia);
    gia = swept;
    if (gia == nullptr || Gia_ManPoNum(gia) != bits) {
      break;
    }
    result.open = 0;
    int output = 0;
    for (size_t i = 0; i < ends.size(); ++i) {
      int open = 0;
      for (; output < static_cast<int>(ends[i]); ++output) {
        open += Gia_ManPoIsConst0(gia, output) ? 0 : 1;
      }
      result.proven[i] = open == 0;
      result.open += open;
    }
    if (result.open == 0 || 2 * result.open > result.outputs) {
      break;  // done, or not a heap like the gates'
    }
  }
  if (gia != nullptr) {
    Gia_ManStop(gia);
  }
  if (result.open > 0) {
    result.stats.units = kAbcUnitsPerOpenNode * nodes;
  }
  return result;
}

}  // namespace

namespace {
// Whether `t` is a multiplier. A product with two rows or fewer is one adder at most, and one of a constant and few bits is a small table.
// An index scaled by the size of an element is such a product, and it must not send every cone behind it to the engines for multipliers.
bool is_multiplier(const cvc5::Term& t) {
  constexpr size_t kAdderRows = 2;
  constexpr size_t kTableBits = 8;
  if (t.getKind() != cvc5::Kind::BITVECTOR_MULT) {
    return false;
  }
  if (t.getNumChildren() != 2) {
    return true;
  }
  const auto a = operand_of(t[0]), b = operand_of(t[1]);
  if (a.constant() || b.constant()) {
    const auto& [number, other] = a.constant() ? std::tie(a, b) : std::tie(b, a);
    return !other.constant() && number.rows() > kAdderRows && other.bits() > kTableBits;
  }
  return std::min(a.bits(), b.bits()) > kAdderRows;
}
}  // namespace

Cone_arithmetic Cone_scan::operator()(const cvc5::Term& root) {
  std::vector<std::pair<cvc5::Term, bool>> pending{
      {root, false}
  };
  while (!pending.empty()) {
    const auto [t, expanded] = pending.back();
    if (seen_.contains(t)) {
      pending.pop_back();
      continue;
    }
    if (!expanded) {
      pending.back().second = true;
      for (const auto& child : t) {
        pending.emplace_back(child, false);
      }
      continue;
    }
    pending.pop_back();
    Cone_arithmetic found{is_multiplier(t), is_long_sum(t)};
    for (const auto& child : t) {
      const auto& c = seen_.at(child);
      found.multiplier |= c.multiplier;
      found.long_sum |= c.long_sum;
    }
    seen_.emplace(t, found);
  }
  return seen_.at(root);
}

namespace {
Cone_verdict prove_one(const cvc5::Term& diff, int64_t backtrack_limit, Cone_stats* st, const Cone_merge_map* merge,
                       Arithmetic_engine engine = Arithmetic_engine::correspondence, Cone_scan* scan = nullptr) {
  // Deterministic in every mode: 0 ("ABC's own default", unlimited) is the
  // default formal.lec.conelimit instead -- ABC without a conflict count was
  // bounded only by the retired wall stall.
  if (backtrack_limit <= 0) {
    backtrack_limit = kDefaultConeConflicts;
  }
  if (diff.isNull() || !diff.getSort().isBoolean()) {
    return Cone_verdict::Unsupported;
  }
  ensure_abc_started();

  Abc_Ntk_t* ntk = Abc_NtkAlloc(ABC_NTK_STRASH, ABC_FUNC_AIG, 1);
  ntk->pName = Extra_UtilStrsav(const_cast<char*>("lec_cone"));

  Blaster b(ntk, merge, engine, false, scan);
  Bit po_bit = b.run(diff);
  if (b.bad() || po_bit == nullptr) {
    if (st != nullptr) {
      st->why = b.why();
    }
    Abc_NtkDelete(ntk);
    return Cone_verdict::Unsupported;
  }
  Abc_Obj_t* po = Abc_NtkCreatePo(ntk);
  Abc_ObjAddFanin(po, po_bit);
  Abc_ObjAssignName(po, const_cast<char*>("diff"), nullptr);
  const int64_t nodes = int64_t{b.pis()} + Abc_NtkNodeNum(ntk);
  if (st != nullptr) {
    st->pis = b.pis();
    st->ands = Abc_NtkNodeNum(ntk);
    st->units = kAbcUnitsPerNode * nodes;
  }
  if (Abc_NtkCheck(ntk) == 0) {
    Abc_NtkDelete(ntk);
    return Cone_verdict::Unsupported;
  }

  // Structural hashing alone often settles a cut (the two sides collapse to the
  // same AIG node): const-0 output = UNSAT, const-1 = always different.
  // A SAT/"always different" answer is only reportable when the blast was
  // EXACT: with an abstracted subterm the AIG over-approximates, so SAT proves
  // nothing (see Blaster::abstracted). Proven transfers either way.
  const bool exact = !b.abstracted();
  const int cst = Abc_NtkMiterIsConstant(ntk);
  if (cst == 1) {
    Abc_NtkDelete(ntk);
    return Cone_verdict::Proven;
  }
  if (cst == 0) {
    Abc_NtkDelete(ntk);
    return exact ? Cone_verdict::Refuted : Cone_verdict::Unknown;
  }

  const bool wide_mux_cone = b.pis() >= 512 && Abc_NtkNodeNum(ntk) >= 1000;
  // A deterministic size gate (owner rule 2026-12-02) in place of the retired
  // 250 ms wall stall: a word-level arithmetic or wide-mux cone above
  // kAbcArithmeticNodeCap AND nodes is left to cvc5 -- ABC's SAT sweeping and
  // mitering on it is bounded by conflicts but can take minutes per cone (a
  // 32-bit multiplier commutativity miter: >10 min), which the stall used to
  // abandon after 250 ms. A wide-mux cone (memory read muxes, no arithmetic)
  // is not gated: correspondence CEC settles it in a few ms under its counted
  // conflicts at any size the blaster accepts.
  if (b.arithmetic() && Abc_NtkNodeNum(ntk) > kAbcArithmeticNodeCap) {
    Abc_NtkDelete(ntk);
    return Cone_verdict::Unknown;
  }
  if ((b.arithmetic() || wide_mux_cone) && engine != Arithmetic_engine::ivy) {
    // The current CEC engine finds internal correspondences before solving the
    // output miter. The legacy Ivy prover below can miss those correspondences
    // between a mapped multiplier and its exact arithmetic expansion.
    std::vector<int> literals;
    Gia_Man_t* gia = gia_nodes(ntk, literals);
    Abc_Obj_t* obj;
    int index;
    if (engine == Arithmetic_engine::sweep) {
      Gia_Man_t* single = Gia_ManDup(gia);
      Gia_ManAppendCo(single, literals[Abc_ObjId(Abc_ObjRegular(po_bit))] ^ Abc_ObjIsComplement(po_bit));
      Gia_Man_t* swept = Cec5_ManSimulateTest3(single, backtrack_limit > 0 ? static_cast<int>(backtrack_limit) : 10000, 0);
      const bool proven = swept != nullptr && Gia_ManPoNum(swept) == 1 && Gia_ManPoIsConst0(swept, 0);
      if (swept != nullptr) {
        Gia_ManStop(swept);
      }
      Gia_ManStop(single);
      if (proven) {
        Gia_ManStop(gia);
        Abc_NtkDelete(ntk);
        return Cone_verdict::Proven;
      }
    }
    const auto comparisons = b.comparison_bits(diff);
    if (!comparisons.empty()) {
      for (const auto& [a, c] : comparisons) {
        Gia_ManAppendCo(gia, literals[Abc_ObjId(Abc_ObjRegular(a))] ^ Abc_ObjIsComplement(a));
        Gia_ManAppendCo(gia, literals[Abc_ObjId(Abc_ObjRegular(c))] ^ Abc_ObjIsComplement(c));
      }
    } else {
      Abc_NtkForEachPo(ntk, obj, index) {
        Gia_ManAppendCo(gia, literals[Abc_ObjFaninId0(obj)] ^ Abc_ObjFaninC0(obj));
        Gia_ManAppendCo(gia, 0);  // CEC consumes pairs: diff must equal constant zero.
      }
    }
    Cec_ParCec_t cec;
    Cec_ManCecSetDefaultParams(&cec);
    cec.fSilent = 1;
    // Start with cheap correspondence checks. CEC raises this limit as needed;
    // spending the entire cone limit on each initial candidate can stall large
    // multipliers before their useful internal correspondences are found.
    const int initial_limit = 100;
    cec.nBTLimit = backtrack_limit > 0 ? static_cast<int>(std::min<int64_t>(initial_limit, backtrack_limit)) : initial_limit;
    const int cec_result = cec_counted(gia, cec.nBTLimit, backtrack_limit > 0 ? static_cast<int>(backtrack_limit) : 10000);
    Gia_ManStop(gia);
    if (cec_result >= 0) {
      Abc_NtkDelete(ntk);
      return cec_result == 1 ? Cone_verdict::Proven : exact ? Cone_verdict::Refuted : Cone_verdict::Unknown;
    }
  }

  // This is an OPPORTUNISTIC pre-pass, not a last-resort prover: a cone that is
  // not easy for the bit-level engine must fall to cvc5 FAST, because cvc5 is
  // still going to be asked the same question. That makes ABC's `cec` settings
  // exactly wrong here -- Ivy_FraigProve escalates its SAT budget geometrically
  // (miter 5000*2^iter, node 2*8^iter) across nItersMax iterations and only
  // consults nTotalBacktrackLimit BETWEEN iterations, so with nItersMax=5 a
  // single hard cone (16-bit multiplier reassociation is the standard example)
  // runs effectively forever and no global limit can stop it.
  //
  // One non-escalating iteration instead: rewrite + fraig + one miter SAT call
  // capped at `backtrack_limit` conflicts. Easy cones (a tech-mapped netlist
  // against its RTL -- the case this exists for) collapse in fraiging; hard ones
  // hit the cap in bounded time and go back to cvc5.
  Prove_Params_t params;
  Prove_ParamsSetDefault(&params);
  params.nItersMax = 1;
  params.nMiteringLimitLast = static_cast<int>(backtrack_limit);
  if (backtrack_limit > 0) {
    params.nMiteringLimitStart = static_cast<int>(backtrack_limit);
    params.nTotalBacktrackLimit = backtrack_limit;
  }
  // Fraiging's node inspections, a deterministic count (it replaced the wall
  // stall that used to kill a cone ABC could not settle quickly).
  params.nTotalInspectLimit = kAbcInspectLimit;
  const int rv = Abc_NtkIvyProve(&ntk, &params);  // NOTE: replaces ntk
  Abc_NtkDelete(ntk);
  if (rv != 0 && rv != 1 && st != nullptr) {
    st->units = kAbcUnitsPerOpenNode * nodes + kAbcUnitsPerConflict * backtrack_limit;
  }
  if (rv == 1) {
    return Cone_verdict::Proven;
  }
  return (rv == 0 && exact) ? Cone_verdict::Refuted : Cone_verdict::Unknown;
}

// Conflicts per node that tell a heap like the gates' own from the others.
constexpr int kScreenConflicts = 100;

// Compare the cones with bit heaps built in several ways. A heap that has the gates' own adders leaves the sweep nothing hard.
// The first result that proves all it took stands alone; without one, every engine's result is there.
Race_result<Heap_result> race_heaps(std::span<const cvc5::Term> diffs, const Cone_merge_map* merge, std::span<const Heap_engine> engines) {
  return fork_race<Heap_result>(
      static_cast<int>(engines.size()), [&](int i) { return sweep_heaps(diffs, kScreenConflicts, merge, engines[i]); },
      [](const Heap_result& r) {
        std::string proven;
        for (const bool p : r.proven) {
          proven += p ? '1' : '0';
        }
        return std::format("{} {} {} {} {} {}", r.stats.pis, r.stats.ands, r.stats.units, r.open, r.outputs, proven);
      },
      [&](std::string_view blob, Heap_result& r) {
        std::istringstream input{std::string{blob}};
        std::string proven;
        if (!(input >> r.stats.pis >> r.stats.ands >> r.stats.units >> r.open >> r.outputs)) {
          return false;
        }
        input >> proven;
        for (const char p : proven) {
          r.proven.push_back(p == '1');
        }
        return r.proven.size() <= diffs.size();
      },
      [](int, const Heap_result& r) { return !r.proven.empty() && r.open == 0; });
}

// One cone with a product. A truncation between two sums can be the end of an adder or not: `joined` heaps get their turn when the
// others prove nothing. Of all these, the one with the fewest open outputs goes on with more conflicts.
Arithmetic_result prove_product(const cvc5::Term& diff, int64_t backtrack_limit, const Cone_merge_map* merge) {
  constexpr std::array trees{Arithmetic_engine::matched, Arithmetic_engine::columns, Arithmetic_engine::stages, Arithmetic_engine::rows};
  const std::span<const cvc5::Term> one{&diff, 1};
  const bool truncated = any_term(diff, [](const cvc5::Term& t) { return t.getKind() == cvc5::Kind::BITVECTOR_EXTRACT && is_long_sum(t); });
  Arithmetic_result result;  // undecided, it still says what the attempt cost
  std::optional<Heap_engine> best;
  int fewest = 0;
  for (const bool joined : {false, true}) {
    if (joined && !truncated) {
      continue;
    }
    std::array<Heap_engine, trees.size()> engines{};
    std::ranges::transform(trees, engines.begin(), [joined](Arithmetic_engine tree) { return Heap_engine{tree, joined}; });
    const auto race = race_heaps(one, merge, engines);
    if (!race.forked) {
      return {};
    }
    if (race.winner >= 0) {
      return {Cone_verdict::Proven, race.results[race.winner].stats};
    }
    for (size_t i = 0; i < engines.size(); ++i) {
      const auto& r = race.results[i];
      result.stats.pis = r.stats.pis;
      result.stats.ands += r.stats.ands;
      result.stats.units += r.stats.units;
      if (r.open > 0 && 2 * r.open <= r.outputs && (!best || r.open < fewest)) {
        best = engines[i];
        fewest = r.open;
      }
    }
  }
  for (int64_t conflicts = 10 * kScreenConflicts; best && conflicts <= backtrack_limit; conflicts *= 10) {
    const auto r = sweep_heaps(one, static_cast<int>(conflicts), merge, *best);
    if (!r.proven.empty() && r.open == 0) {
      return {Cone_verdict::Proven, r.stats};
    }
    result.stats.ands += r.stats.ands;
    result.stats.units += r.stats.units;
  }
  return result;
}

// Cones with sums of three operands or more. The bits of a sum are often cones of their own, so they go together. Calls
// `proven(cone, stats)` for those a heap settles and `work(units)` for what else the heaps cost, until `stop()`.
template <class Proven, class Work, class Stop>
void prove_sums(const std::vector<cvc5::Term>& diffs, const Cone_merge_map* merge, Proven&& proven, Work&& work, Stop&& stop) {
  constexpr std::array engines{
      Heap_engine{Arithmetic_engine::written, false},
      Heap_engine{Arithmetic_engine::matched,  true},
      Heap_engine{ Arithmetic_engine::stages,  true}
  };
  constexpr size_t kMaxGroup = 256;
  constexpr int kMaxMisses = 4;  // cones too big for a heap come in numbers, one for every bit of a register file
  int misses = 0;
  for (size_t first = 0; first < diffs.size() && !stop();) {
    const std::span group{diffs.data() + first, std::min(kMaxGroup, diffs.size() - first)};
    const auto race = race_heaps(group, merge, engines);
    if (!race.forked) {
      return;
    }
    size_t taken = 0;  // the cones that every engine with a result took
    for (int i = 0; i < static_cast<int>(engines.size()); ++i) {
      const size_t n = race.winner < 0 || race.winner == i ? race.results[i].proven.size() : 0;
      taken = n > 0 && (taken == 0 || n < taken) ? n : taken;
    }
    if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr) {
      cvc5::Term sum;
      any_term(group[0], [&](const cvc5::Term& t) {
        sum = is_long_sum(t) ? t : sum;
        return !sum.isNull();
      });
      std::fprintf(stderr, "[LEC_CONE] long sums: cones %zu.. of %zu, %zu taken, winner %d, %d %d %d gates: %.300s\n", first, diffs.size(), taken, race.winner,
                   race.results[0].stats.ands, race.results[1].stats.ands, race.results[2].stats.ands, sum.isNull() ? "-" : sum.toString().c_str());
    }
    int64_t rest = 0;
    if (race.winner < 0) {
      for (const auto& r : race.results) {
        rest += r.stats.units;
      }
    }
    for (size_t cone = 0; cone < taken; ++cone) {
      for (int i = 0; i < static_cast<int>(engines.size()); ++i) {
        const auto& r = race.results[i];
        if ((race.winner < 0 || race.winner == i) && cone < r.proven.size() && r.proven[cone]) {
          auto stats = r.stats;
          stats.ands /= static_cast<int>(r.proven.size());
          stats.units /= static_cast<int64_t>(r.proven.size());
          rest -= stats.units;
          proven(first + cone, stats);
          break;
        }
      }
    }
    if (rest > 0) {
      work(rest);
    }
    misses = taken == 0 ? misses + 1 : 0;
    if (misses == kMaxMisses) {
      return;
    }
    first += std::max<size_t>(1, taken);
  }
}

Cone_verdict prove_arithmetic_portfolio(const cvc5::Term& diff, int64_t backtrack_limit, Cone_stats* stats, const Cone_merge_map* merge) {
  const auto heaps = prove_product(diff, backtrack_limit > 0 ? backtrack_limit : kDefaultConeConflicts, merge);
  if (stats != nullptr) {
    *stats = heaps.stats;  // also undecided: the caller counts the work
  }
  if (heaps.verdict == Cone_verdict::Proven) {
    return heaps.verdict;
  }
  // Each engine sees the original exact obligation, bounded by its conflict
  // limits; the LOWEST-index engine that settles wins (fork_race reveals in
  // index order), so the answer never depends on which engine is quicker on
  // this host. No candidate match or simulation result is itself sufficient to
  // prove equivalence.
  const std::array engines{Arithmetic_engine::correspondence, Arithmetic_engine::ivy,  Arithmetic_engine::sweep,
                           Arithmetic_engine::ripple,         Arithmetic_engine::tree, Arithmetic_engine::array};
  const auto race = fork_race<Arithmetic_result>(
      static_cast<int>(engines.size()),
      [&](int i) {
        Arithmetic_result result;
        // A tenth of the cone's conflict limit per engine: six engines share
        // what the retired 250 ms wall stall used to allow one cone.
        result.verdict = prove_one(diff, std::max<int64_t>(100, (backtrack_limit > 0 ? backtrack_limit : kDefaultConeConflicts) / kArithmeticConflictShare),
                                   &result.stats, merge, engines[i]);
        return result;
      },
      [](const Arithmetic_result& result) {
        return std::format("{} {} {} {}", static_cast<int>(result.verdict), result.stats.pis, result.stats.ands, result.stats.units);
      },
      [](std::string_view blob, Arithmetic_result& result) {
        std::istringstream input{std::string{blob}};
        int verdict;
        if (!(input >> verdict >> result.stats.pis >> result.stats.ands >> result.stats.units) || verdict < 0
            || verdict > static_cast<int>(Cone_verdict::Unknown)) {
          return false;
        }
        result.verdict = static_cast<Cone_verdict>(verdict);
        return true;
      },
      [](int, const Arithmetic_result& result) { return result.verdict == Cone_verdict::Proven || result.verdict == Cone_verdict::Refuted; });
  if (!race.forked) {
    return prove_one(diff, backtrack_limit, stats, merge);
  }
  if (race.winner >= 0) {
    const auto& result = race.results[race.winner];
    if (stats != nullptr) {
      *stats = result.stats;
      stats->units += heaps.stats.units;
    }
    return result.verdict;
  }
  if (stats != nullptr) {
    for (const auto& result : race.results) {
      stats->units += result.stats.units;
    }
  }
  return Cone_verdict::Unknown;
}

}  // namespace

Cone_verdict abc_prove_unsat(const cvc5::Term& diff, int64_t backtrack_limit, Cone_stats* st) { return prove_one(diff, backtrack_limit, st, nullptr); }

// One streamed result: which cone, what verdict, and its size (diagnostics).
namespace {
constexpr size_t kRecord = 17;                                    // u32 index | u8 verdict | u32 pis | u32 ands | u32 units
constexpr size_t kNoCone = std::numeric_limits<uint32_t>::max();  // the index of a record that only charges work

void put_u32(unsigned char* p, uint32_t v) {
  p[0] = static_cast<unsigned char>(v & 0xffU);
  p[1] = static_cast<unsigned char>((v >> 8U) & 0xffU);
  p[2] = static_cast<unsigned char>((v >> 16U) & 0xffU);
  p[3] = static_cast<unsigned char>((v >> 24U) & 0xffU);
}

uint32_t get_u32(const unsigned char* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) | (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}

}  // namespace

std::vector<Cone_verdict> abc_prove_unsat_batch(const std::vector<cvc5::Term>& diffs, int64_t backtrack_limit, int64_t work_ticks, std::vector<Cone_stats>* st,
                                                const Cone_merge_map* merge) {
  // Unknown = "not proven" = the cut stays in the cvc5 obligation, so every
  // early return below degrades soundly.
  std::vector<Cone_verdict> out(diffs.size(), Cone_verdict::Unknown);
  if (st != nullptr) {
    st->assign(diffs.size(), Cone_stats{});
  }
  if (diffs.empty()) {
    return out;
  }
  // DETERMINISTIC (owner rule 2026-12-02). Every ABC engine below is bounded
  // by COUNTS -- the per-cone SAT conflict limit (`backtrack_limit`,
  // formal.lec.conelimit), Ivy's total backtrack and inspect limits
  // (kAbcInspectLimit), one non-escalating iteration -- so each cone ends at
  // the same point on any machine. The retired per-cone wall stall (250 ms or
  // 1/20 of the deadline, then SIGKILL) and the batch wall deadline made the
  // set of cones ABC proved depend on the host's load; a cone that hangs in
  // un-counted ABC work is caught by the process watchdog (formal.watchdog_s).
  // The batch as a whole ends by the same count the caller is charged: no cone
  // starts once those before it used up `work_ticks`.
  std::vector<bool> arithmetic(diffs.size(), false);
  std::vector<cvc5::Term> sums;
  std::vector<size_t> sum_at;
  Cone_scan scan;
  for (size_t i = 0; i < diffs.size(); ++i) {
    const auto found = scan(diffs[i]);
    arithmetic[i] = found.multiplier;
    if (!found.multiplier && found.long_sum) {
      sums.push_back(diffs[i]);
      sum_at.push_back(i);
    }
  }

  ensure_abc_started();  // in the parent: every child inherits the frame copy-on-write

  int fds[2];
  if (pipe(fds) != 0) {
    return out;
  }
  const pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return out;
  }

  if (pid == 0) {  // ---- child: ABC in its own process (a crash cannot take lhd down) ----
    close(fds[0]);
    // ABC chatters on stdout ("Reached global limit on conflicts..."), which
    // would corrupt lhd's machine-readable stdout. The child has nothing else to
    // say there; diagnostics go through the parent.
    if (int devnull = open("/dev/null", O_WRONLY); devnull >= 0) {
      dup2(devnull, STDOUT_FILENO);
      close(devnull);
    }
    ensure_abc_started();
    int64_t spent = 0;
    const int64_t allowed = livehd::work_clock::units_of_ms(work_ticks);
    const auto stop = [&] { return work_ticks > 0 && spent >= allowed; };
    const auto report = [&](size_t i, Cone_verdict v, const Cone_stats& one) {
      spent += one.units;
      unsigned char rec[kRecord];
      put_u32(rec, static_cast<uint32_t>(i));
      rec[4] = static_cast<unsigned char>(v);
      put_u32(rec + 5, static_cast<uint32_t>(one.pis));
      put_u32(rec + 9, static_cast<uint32_t>(one.ands));
      put_u32(rec + 13, static_cast<uint32_t>(std::min<int64_t>(one.units, std::numeric_limits<uint32_t>::max())));
      return write(fds[1], rec, kRecord) == static_cast<ssize_t>(kRecord);
    };
    std::vector<bool> settled(diffs.size(), false);
    prove_sums(
        sums, merge, [&](size_t k, const Cone_stats& one) { settled[sum_at[k]] = report(sum_at[k], Cone_verdict::Proven, one); },
        [&](int64_t units) { report(kNoCone, Cone_verdict::Unknown, {.units = units}); }, stop);
    for (size_t i = 0; i < diffs.size() && !stop(); ++i) {
      if (settled[i]) {
        continue;
      }
      if (arithmetic[i] && livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr) {
        any_term(diffs[i], [&](const cvc5::Term& t) {
          if (is_multiplier(t)) {
            std::fprintf(stderr, "[LEC_CONE] cone %zu/%zu has a multiplier: %.300s\n", i, diffs.size(), t.toString().c_str());
            return true;
          }
          return false;
        });
      }
      Cone_stats one;
      const Cone_verdict v = arithmetic[i] ? prove_arithmetic_portfolio(diffs[i], backtrack_limit, &one, merge)
                                           : prove_one(diffs[i], backtrack_limit, &one, merge, Arithmetic_engine::correspondence, &scan);
      if (!report(i, v, one)) {
        break;  // parent stopped listening
      }
    }
    close(fds[1]);
    _exit(0);  // never run the parent's atexit handlers / flush its buffers
  }

  // ---- parent: collect every record until the child closes its pipe -------
  close(fds[1]);
  unsigned char rec[kRecord];
  size_t have = 0;
  for (;;) {
    const ssize_t n = read(fds[0], rec + have, kRecord - have);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      break;
    }
    have += static_cast<size_t>(n);
    if (have < kRecord) {
      continue;
    }
    have = 0;
    const uint32_t idx = get_u32(rec);
    const auto v = static_cast<Cone_verdict>(rec[4]);
    if (idx < out.size() && rec[4] <= static_cast<unsigned char>(Cone_verdict::Unknown)) {
      out[idx] = v;
    }
    Cone_stats one;
    one.pis = static_cast<int>(get_u32(rec + 5));
    one.ands = static_cast<int>(get_u32(rec + 9));
    if (st != nullptr && idx < st->size()) {
      (*st)[idx].pis = one.pis;
      (*st)[idx].ands = one.ands;
    }
    // Counted work for the caller's shared allowance (livehd::work_clock): a
    // deterministic stand-in for ABC's time on this cone.
    livehd::work_clock::charge(get_u32(rec + 13));
  }
  close(fds[0]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  // Nothing kills this child: any signal or a non-zero exit is an ABC crash, and
  // it must not read as "every cone stays Unknown".
  if (WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) != 0)) {
    std::fprintf(stderr, "livehd:error: lec ABC cone-proof child died (%s %d): this is a crash, not an undecided proof\n",
                 WIFSIGNALED(status) ? "signal" : "exit", WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
    std::abort();
  }
  return out;
}

namespace {
// Constant bits, LSB first; empty if `t` is not a bit-vector constant.
std::vector<Bit> const_bits(Abc_Ntk_t* ntk, const cvc5::Term& t) {
  if (t.isNull() || t.getKind() != cvc5::Kind::CONST_BITVECTOR) {
    return {};
  }
  const std::string v = t.getBitVectorValue(2);
  Bit one = Abc_AigConst1(ntk);
  std::vector<Bit> r(v.size());
  for (size_t i = 0; i < v.size(); ++i) {
    r[i] = v[v.size() - 1 - i] == '1' ? one : Abc_ObjNot(one);
  }
  return r;
}

// ---- Cross-version reuse ---------------------------------------------------
// A property's sequential AIG reduced to its cone of influence, with inputs
// and registers named after design signals so a later version can be matched
// by name. Literal 2*v+c; var 0 is constant 0; then inputs, registers, ANDs.
struct Lit_model {
  std::vector<std::string> pis, regs;  // sorted names
  std::vector<int> next;               // per register
  std::vector<std::array<int, 2>> ands;
  int target = 0;  // bad: assumes held so far, property fails
  int ok = 1;      // assumes held so far
  bool exact = false;
  int nvars() const { return 1 + static_cast<int>(pis.size() + regs.size() + ands.size()); }
  int reg_var(size_t i) const { return 1 + static_cast<int>(pis.size() + i); }
};

std::string esc_name(std::string_view s) {
  std::string o;
  for (unsigned char c : s) {
    if (c <= ' ' || c == '%' || c > '~') {
      o += std::format("%{:02x}", c);
    } else {
      o += static_cast<char>(c);
    }
  }
  return o;
}

std::string model_text(const Lit_model& m) {
  std::string s = std::format("lhdm1 {} {} {} {} {} {}\n", m.pis.size(), m.regs.size(), m.ands.size(), m.target, m.ok, m.exact ? 1 : 0);
  for (const auto& p : m.pis) {
    s += esc_name(p) + "\n";
  }
  for (size_t i = 0; i < m.regs.size(); ++i) {
    s += esc_name(m.regs[i]) + " " + std::to_string(m.next[i]) + "\n";
  }
  for (const auto& a : m.ands) {
    s += std::to_string(a[0]) + " " + std::to_string(a[1]) + "\n";
  }
  return s;
}

std::string unesc_name(std::string_view s) {  // inverse of esc_name
  std::string o;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) && std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
      o += static_cast<char>(std::stoi(std::string{s.substr(i + 1, 2)}, nullptr, 16));
      i += 2;
    } else {
      o += s[i];
    }
  }
  return o;
}

bool model_parse(const std::string& s, Lit_model& m) {
  std::istringstream in{s};
  std::string tag;
  size_t np = 0, nr = 0, na = 0;
  int ex = 0;
  if (!(in >> tag >> np >> nr >> na >> m.target >> m.ok >> ex) || tag != "lhdm1") {
    return false;
  }
  m.exact = ex != 0;
  m.pis.resize(np);
  m.regs.resize(nr);
  m.next.resize(nr);
  m.ands.resize(na);
  for (auto& p : m.pis) {
    in >> p;
    p = unesc_name(p);
  }
  for (size_t i = 0; i < nr; ++i) {
    in >> m.regs[i] >> m.next[i];
    m.regs[i] = unesc_name(m.regs[i]);
  }
  for (auto& a : m.ands) {
    in >> a[0] >> a[1];
  }
  return static_cast<bool>(in);
}

std::string read_file(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    return {};
  }
  std::string s;
  char buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) {
    s.append(buf, n);
  }
  std::fclose(f);
  return s;
}

void write_file(const std::string& path, const std::string& s) {  // atomic: tmp + rename
  const std::string tmp = path + ".tmp" + std::to_string(getpid());
  std::FILE* f = std::fopen(tmp.c_str(), "wb");
  if (f == nullptr) {
    return;
  }
  const bool ok = std::fwrite(s.data(), 1, s.size(), f) == s.size();
  if (std::fclose(f) == 0 && ok) {
    std::rename(tmp.c_str(), path.c_str());
  } else {
    std::remove(tmp.c_str());
  }
}

// The cone of `target` (and `ok`) in `ntk`. `reg_name` names each latch
// output; a name used twice makes the model unusable (empty).
std::optional<Lit_model> extract_model(Abc_Ntk_t* ntk, Bit target, Bit ok, const std::unordered_map<Abc_Obj_t*, std::string>& reg_name, bool exact) {
  const Abc_Obj_t* c1 = Abc_AigConst1(ntk);
  std::vector<Abc_Obj_t*> pis, bos, ands;
  std::unordered_set<Abc_Obj_t*> seen;
  std::vector<std::pair<Abc_Obj_t*, bool>> st;  // (object, fanins done)
  auto push = [&](Bit b) {
    Abc_Obj_t* o = Abc_ObjRegular(b);
    if (o != c1 && !seen.contains(o)) {
      st.emplace_back(o, false);
    }
  };
  push(target);
  push(ok);
  while (!st.empty()) {
    auto [o, done] = st.back();
    st.pop_back();
    if (seen.contains(o)) {
      continue;
    }
    if (Abc_ObjIsPi(o)) {
      seen.insert(o);
      pis.push_back(o);
    } else if (Abc_ObjIsBo(o)) {
      seen.insert(o);
      bos.push_back(o);
      push(Abc_ObjChild0(Abc_ObjFanin0(Abc_ObjFanin0(o))));  // bo <- latch <- bi <- next
    } else if (Abc_ObjIsNode(o)) {
      if (done) {
        seen.insert(o);
        ands.push_back(o);
      } else {
        st.emplace_back(o, true);
        push(Abc_ObjChild0(o));
        push(Abc_ObjChild1(o));
      }
    } else {
      return std::nullopt;
    }
  }
  Lit_model m;
  std::unordered_map<const Abc_Obj_t*, int> var;
  std::vector<std::pair<std::string, Abc_Obj_t*>> pn, rn;
  for (auto* p : pis) {
    pn.emplace_back(Abc_ObjName(p), p);
  }
  for (auto* b : bos) {
    auto it = reg_name.find(b);
    if (it == reg_name.end()) {
      return std::nullopt;
    }
    rn.emplace_back(it->second, b);
  }
  std::sort(pn.begin(), pn.end());
  std::sort(rn.begin(), rn.end());
  for (size_t i = 0; i + 1 < pn.size(); ++i) {
    if (pn[i].first == pn[i + 1].first) {
      return std::nullopt;
    }
  }
  for (size_t i = 0; i + 1 < rn.size(); ++i) {
    if (rn[i].first == rn[i + 1].first) {
      return std::nullopt;
    }
  }
  int v = 1;
  for (auto& [n, o] : pn) {
    m.pis.push_back(n);
    var[o] = v++;
  }
  for (auto& [n, o] : rn) {
    m.regs.push_back(n);
    var[o] = v++;
  }
  auto lit = [&](Bit b) {
    const Abc_Obj_t* o = Abc_ObjRegular(b);
    const int c = Abc_ObjIsComplement(b) ? 1 : 0;
    return o == c1 ? 1 ^ c : 2 * var.at(o) + c;
  };
  for (auto* a : ands) {  // post-order: fanins first
    m.ands.push_back({lit(Abc_ObjChild0(a)), lit(Abc_ObjChild1(a))});
    var[a] = v++;
  }
  for (auto& [n, o] : rn) {
    m.next.push_back(lit(Abc_ObjChild0(Abc_ObjFanin0(Abc_ObjFanin0(o)))));
  }
  m.target = lit(target);
  m.ok = lit(ok);
  m.exact = exact;
  return m;
}

// Builds an ABC network from models that share inputs by name. `out` gets the
// literal-to-AIG map of each model and returns the single output.
Abc_Ntk_t* build_ntk(const std::vector<const Lit_model*>& ms, const std::function<Bit(Abc_Aig_t*, const std::vector<std::vector<Bit>>&)>& out) {
  Abc_Ntk_t* ntk = Abc_NtkAlloc(ABC_NTK_STRASH, ABC_FUNC_AIG, 1);
  ntk->pName = Extra_UtilStrsav(const_cast<char*>("lhd_reuse"));
  auto* man = static_cast<Abc_Aig_t*>(ntk->pManFunc);
  const Bit one = Abc_AigConst1(ntk);
  std::map<std::string, Bit> pi;
  for (const auto* m : ms) {
    for (const auto& n : m->pis) {
      if (!pi.contains(n)) {
        Abc_Obj_t* p = Abc_NtkCreatePi(ntk);
        Abc_ObjAssignName(p, const_cast<char*>(n.c_str()), nullptr);
        pi[n] = p;
      }
    }
  }
  std::vector<std::vector<Bit>> val(ms.size());
  std::vector<std::vector<Abc_Obj_t*>> bis(ms.size());
  for (size_t k = 0; k < ms.size(); ++k) {
    const auto& m = *ms[k];
    val[k].assign(static_cast<size_t>(m.nvars()), nullptr);
    val[k][0] = Abc_ObjNot(one);
    size_t v = 1;
    for (const auto& n : m.pis) {
      val[k][v++] = pi[n];
    }
    for (size_t i = 0; i < m.regs.size(); ++i) {
      Abc_Obj_t* l = Abc_NtkCreateLatch(ntk);
      Abc_Obj_t* bi = Abc_NtkCreateBi(ntk);
      Abc_Obj_t* bo = Abc_NtkCreateBo(ntk);
      const std::string nm = "m" + std::to_string(k) + ":" + m.regs[i];
      Abc_ObjAddFanin(l, bi);
      Abc_ObjAddFanin(bo, l);
      Abc_LatchSetInit0(l);
      Abc_ObjAssignName(bo, const_cast<char*>(nm.c_str()), nullptr);
      Abc_ObjAssignName(l, const_cast<char*>(nm.c_str()), const_cast<char*>("_L"));
      Abc_ObjAssignName(bi, const_cast<char*>(nm.c_str()), const_cast<char*>("_in"));
      bis[k].push_back(bi);
      val[k][v++] = bo;
    }
    auto bit = [&](int l) { return Abc_ObjNotCond(val[k][static_cast<size_t>(l >> 1)], l & 1); };
    for (const auto& a : m.ands) {
      val[k][v++] = Abc_AigAnd(man, bit(a[0]), bit(a[1]));
    }
    for (size_t i = 0; i < m.regs.size(); ++i) {
      Abc_ObjAddFanin(bis[k][i], bit(m.next[i]));
    }
  }
  Abc_Obj_t* po = Abc_NtkCreatePo(ntk);
  Abc_ObjAddFanin(po, out(man, val));
  Abc_ObjAssignName(po, const_cast<char*>("target"), nullptr);
  Abc_NtkOrderCisCos(ntk);  // ToDar: inputs before latch outputs, outputs before latch inputs
  if (Abc_NtkCheck(ntk) == 0) {
    Abc_NtkDelete(ntk);
    return nullptr;
  }
  return ntk;
}

Bit model_bit(const std::vector<Bit>& val, int l) { return Abc_ObjNotCond(val[static_cast<size_t>(l >> 1)], l & 1); }

// A cube to block: (register index, value). The invariant is "no cube holds".
using Cube = std::vector<std::pair<int, bool>>;

Bit inv_bit(Abc_Aig_t* man, const std::vector<Bit>& val, const Lit_model& m, const std::vector<Cube>& inv) {
  const Bit one = Abc_ObjNot(val[0]);  // var 0 is constant 0
  Bit all = one;
  for (const auto& c : inv) {
    Bit cube = one;
    for (auto [r, v] : c) {
      const Bit q = val[static_cast<size_t>(m.reg_var(static_cast<size_t>(r)))];
      cube = Abc_AigAnd(man, cube, v ? q : Abc_ObjNot(q));
    }
    all = Abc_AigAnd(man, all, Abc_ObjNot(cube));
  }
  return all;
}

Abc_Ntk_t* model_ntk(const Lit_model& m, const std::vector<Cube>& inv = {}) {
  return build_ntk({&m}, [&](Abc_Aig_t* man, const std::vector<std::vector<Bit>>& val) {
    const Bit t = model_bit(val[0], m.target);
    return inv.empty() ? t : Abc_AigAnd(man, t, inv_bit(man, val[0], m, inv));
  });
}

std::vector<Cube> inv_parse(const std::string& s, const Lit_model& m) {
  std::unordered_map<std::string, int> ix;
  for (size_t i = 0; i < m.regs.size(); ++i) {
    ix[esc_name(m.regs[i])] = static_cast<int>(i);
  }
  std::vector<Cube> out;
  std::istringstream in{s};
  std::string line;
  while (std::getline(in, line)) {
    if (line.starts_with("#")) {
      continue;
    }
    std::istringstream ls{line};
    std::string tok;
    Cube c;
    bool known = true;
    while (ls >> tok) {
      auto it = tok.size() > 2 ? ix.find(tok.substr(2)) : ix.end();
      if (it == ix.end()) {
        known = false;  // the register is gone: drop the whole cube
        break;
      }
      c.emplace_back(it->second, tok[0] == '1');
    }
    if (known && !c.empty()) {
      out.push_back(std::move(c));
    }
  }
  return out;
}

std::string inv_text(const std::vector<Cube>& inv, const Lit_model& m) {
  std::string s = "#inv\n";  // present even when empty: the property needed no strengthening
  for (const auto& c : inv) {
    for (auto [r, v] : c) {
      s += std::string(v ? "1=" : "0=") + esc_name(m.regs[static_cast<size_t>(r)]) + " ";
    }
    s += "\n";
  }
  return s;
}

// Houdini: keep the cubes whose blocking clauses hold at reset and are
// inductive together. Returns true when they also exclude `target`, i.e. the
// property holds in every cycle. On any early return `inv` is cleared: an
// unfiltered seed must never reach pdr_prove.
bool houdini(const Lit_model& m, std::vector<Cube>& inv) {
  std::erase_if(inv, [](const Cube& c) {  // reset state is all-zero: a cube of zeros blocks it
    return std::all_of(c.begin(), c.end(), [](auto rv) { return !rv.second; });
  });
  Abc_Ntk_t* ntk = model_ntk(m);
  if (ntk == nullptr) {
    inv.clear();
    return false;
  }
  Aig_Man_t* aig = Abc_NtkToDar(ntk, 0, 1);
  Abc_NtkDelete(ntk);
  // LHD_TEST_HOUDINI_ABORT forces this path (test only)
  if (aig == nullptr || Aig_ManRegNum(aig) != static_cast<int>(m.regs.size()) || std::getenv("LHD_TEST_HOUDINI_ABORT") != nullptr) {
    if (aig != nullptr) {
      Aig_ManStop(aig);
    }
    inv.clear();
    return false;
  }
  // One frame as a combinational circuit: latch outputs become inputs and
  // latch inputs outputs, so each output gets its own variable, none forced.
  const int nreg = Aig_ManRegNum(aig);
  const int npi = Saig_ManPiNum(aig);
  const int npo = Saig_ManPoNum(aig);
  Aig_ManSetRegNum(aig, 0);
  Cnf_Dat_t* cnf = Cnf_Derive(aig, Aig_ManCoNum(aig));
  auto* s = static_cast<sat_solver*>(Cnf_DataWriteIntoSolver(cnf, 1, 0));
  bool proved = false;
  if (s != nullptr && nreg == static_cast<int>(m.regs.size())) {
    auto lo = [&](int r) { return cnf->pVarNums[Aig_ObjId(Aig_ManCi(aig, npi + r))]; };
    auto li = [&](int r) { return cnf->pVarNums[Aig_ObjId(Aig_ManCo(aig, npo + r))]; };
    const int base = cnf->nVars;
    sat_solver_setnvars(s, base + static_cast<int>(inv.size()));
    for (size_t j = 0; j < inv.size(); ++j) {
      std::vector<lit> cl{Abc_Var2Lit(base + static_cast<int>(j), 1)};
      for (auto [r, v] : inv[j]) {
        cl.push_back(Abc_Var2Lit(lo(r), v ? 1 : 0));  // register differs from the cube
      }
      sat_solver_addclause(s, cl.data(), cl.data() + cl.size());
    }
    std::vector<char> alive(inv.size(), 1);
    for (bool changed = true; changed;) {
      changed = false;
      for (size_t j = 0; j < inv.size(); ++j) {
        if (!alive[j]) {
          continue;
        }
        std::vector<lit> as;
        for (size_t k = 0; k < inv.size(); ++k) {
          if (alive[k]) {
            as.push_back(Abc_Var2Lit(base + static_cast<int>(k), 0));
          }
        }
        for (auto [r, v] : inv[j]) {
          as.push_back(Abc_Var2Lit(li(r), v ? 0 : 1));  // next state inside the cube
        }
        if (sat_solver_solve(s, as.data(), as.data() + as.size(), 100000, 0, 0, 0) != l_False) {
          alive[j] = 0;
          changed = true;
        }
      }
    }
    std::vector<Cube> keep;
    std::vector<lit> as;
    for (size_t k = 0; k < inv.size(); ++k) {
      if (alive[k]) {
        keep.push_back(inv[k]);
        as.push_back(Abc_Var2Lit(base + static_cast<int>(k), 0));
      }
    }
    as.push_back(Abc_Var2Lit(cnf->pVarNums[Aig_ObjId(Aig_ManCo(aig, 0))], 0));
    proved = sat_solver_solve(s, as.data(), as.data() + as.size(), 100000, 0, 0, 0) == l_False;
    inv = std::move(keep);
  } else {
    inv.clear();
  }
  if (s != nullptr) {
    sat_solver_delete(s);
  }
  Cnf_DataFree(cnf);
  Aig_ManStop(aig);
  return proved;
}

// PDR on the model, strengthened by `inv` (already inductive, so the
// reachable states are the same). On a proof, `inv` becomes the full invariant.
bool pdr_prove(const Lit_model& m, std::vector<Cube>& inv, int conflicts) {
  Abc_Ntk_t* ntk = model_ntk(m, inv);
  if (ntk == nullptr) {
    return false;
  }
  Aig_Man_t* aig = Abc_NtkToDar(ntk, 0, 1);
  Abc_NtkDelete(ntk);
  if (aig == nullptr) {
    return false;
  }
  Pdr_Par_t pars;
  Pdr_ManSetDefaultParams(&pars);
  pars.nTimeOut = 0;  // never a wall clock (owner rule 2026-12-02): a total conflict count
  pars.nConfLimit = std::max(1, conflicts);
  pars.fSilent = 1;
  Abc_FrameSetInv(nullptr);
  const int rv = Pdr_ManSolve(aig, &pars);
  if (rv == 1) {
    if (Vec_Int_t* v = Abc_FrameGetGlobalFrame()->pAbcWlcInv; v != nullptr && Vec_IntSize(v) > 0) {
      int* p = Vec_IntArray(v);
      int n = p[0], at = 1;
      for (int c = 0; c < n; ++c) {
        const int len = p[at++];
        Cube cube;
        for (int i = 0; i < len; ++i, ++at) {
          if (p[at] >= 0) {
            cube.emplace_back(Abc_Lit2Var(p[at]), !Abc_LitIsCompl(p[at]));
          }
        }
        if (!cube.empty()) {
          inv.push_back(std::move(cube));
        }
      }
    }
  }
  Aig_ManStop(aig);
  return rv == 1;
}

// Same register names, and every next-state function and the target equal
// as combinational functions of inputs and registers (one SAT call). Same
// reset state (all zero) and same transitions: sequentially equivalent.
// Returns 0 (not shown equal), 1 (equal by structure), 2 (equal by CEC).
int comb_equal(const Lit_model& a, const Lit_model& b) {
  if (a.target <= 1 && a.target == b.target) {
    return 1;  // the bad state is structurally impossible in both
  }
  if (a.regs != b.regs) {
    return 0;
  }
  // One AIG over shared inputs and registers; CEC (SAT sweeping, Mishchenko
  // et al.) proves each output pair equal: the targets, then every next state.
  Gia_Man_t* gia = Gia_ManStart(a.nvars() + b.nvars() + 16);
  Gia_ManHashAlloc(gia);
  std::map<std::string, int> in;
  auto input = [&](const std::string& n) {
    auto it = in.find(n);
    if (it == in.end()) {
      it = in.emplace(n, Gia_ManAppendCi(gia)).first;
    }
    return it->second;
  };
  auto blast = [&](const Lit_model& m) {
    std::vector<int> val(static_cast<size_t>(m.nvars()));
    val[0] = 0;
    size_t v = 1;
    for (const auto& n : m.pis) {
      val[v++] = input("i:" + n);
    }
    for (const auto& n : m.regs) {
      val[v++] = input("r:" + n);
    }
    auto lit = [&](int l) { return Abc_LitNotCond(val[static_cast<size_t>(l >> 1)], l & 1); };
    for (const auto& x : m.ands) {
      val[v++] = Gia_ManHashAnd(gia, lit(x[0]), lit(x[1]));
    }
    std::vector<int> outs{lit(m.target)};
    for (int n : m.next) {
      outs.push_back(lit(n));
    }
    return outs;
  };
  const auto oa = blast(a);
  const auto ob = blast(b);
  bool same = true;
  for (size_t i = 0; i < oa.size() && same; ++i) {
    same = oa[i] == ob[i];  // structural hashing already merged it
  }
  int rv = 1;
  if (!same) {
    for (size_t i = 0; i < oa.size(); ++i) {
      Gia_ManAppendCo(gia, oa[i]);
      Gia_ManAppendCo(gia, ob[i]);
    }
    Gia_ManHashStop(gia);
    rv = cec_counted(gia, 1000, 100000);  // counted conflicts only (comb_equal: the formal verify reuse tier)
  }
  Gia_ManStop(gia);
  return rv != 1 ? 0 : same ? 1 : 2;
}

int dsec_bounded(const Lit_model& a, const Lit_model& b, int conflicts);

// Sequential equivalence of two models' `target` outputs, inputs matched by
// name: the structural tier above, then SAT sweeping + induction (ABC's
// `dsec`, Mishchenko et al.) for register renames and retimed logic.
// Returns 0 (not shown equal), 1 (structure), 2 (CEC), 3 (dsec).
int seq_equal(const Lit_model& a, const Lit_model& b, int conflicts) {
  if (model_text(a) == model_text(b)) {
    return 1;
  }
  if (const int c = comb_equal(a, b); c != 0) {
    return c;
  }
  // Free initial values are inputs named after their register: if they do not
  // match, the start states are unrelated and the miter cannot be proven.
  auto inits = [](const Lit_model& m) {
    std::vector<std::string> v;
    for (const auto& n : m.pis) {
      if (n.starts_with("init:")) {
        v.push_back(n);
      }
    }
    return v;
  };
  if (inits(a) != inits(b)) {
    return 0;
  }
  return dsec_bounded(a, b, conflicts);
}

// ABC's dsec on the miter of the two targets: 3 if proven equal, else 0.
int dsec_equal(const Lit_model& a, const Lit_model& b, int conflicts) {
  Abc_Ntk_t* ntk = build_ntk({&a, &b}, [&](Abc_Aig_t* man, const std::vector<std::vector<Bit>>& val) {
    return Abc_AigXor(man, model_bit(val[0], a.target), model_bit(val[1], b.target));
  });
  if (ntk == nullptr) {
    return 0;
  }
  int rv = -1;
  if (const int cst = Abc_NtkMiterIsConstant(ntk); cst == 1) {
    rv = 1;
  } else if (cst == 0) {
    rv = 0;
  } else if (Abc_NtkLatchNum(ntk) == 0) {
    rv = 0;  // combinational and not constant: unequal for some input
  } else if (Aig_Man_t* aig = Abc_NtkToDar(ntk, 0, 1); aig != nullptr) {
    Fra_Sec_t sp;
    Fra_SecSetDefaultParams(&sp);
    sp.TimeLimit = 0;  // never a wall clock: the global induction conflict count bounds it
    sp.nBTLimitGlobal = std::max(1, conflicts);
    sp.fSilent = 1;
    sp.fVerbose = 0;
    sp.fUsePdr = 0;         // SAT sweeping + induction only: PDR, interpolation and
    sp.fInterpolation = 0;  // BDD reachability would re-prove the property itself
    sp.fReachability = 0;
    rv = Fra_FraigSec(aig, &sp, nullptr);
    Aig_ManStop(aig);
  }
  Abc_NtkDelete(ntk);
  return rv == 1 ? 3 : 0;
}

// dsec in a child process, so an ABC crash cannot take lhd down. Bounded by its
// conflict counts only (the retired wall kill made the answer load-dependent).
int dsec_bounded(const Lit_model& a, const Lit_model& b, int conflicts) {
  int fds[2];
  if (pipe(fds) != 0) {
    return 0;
  }
  const pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return 0;
  }
  if (pid == 0) {
    close(fds[0]);
    const auto r = static_cast<unsigned char>(dsec_equal(a, b, conflicts));
    (void)!write(fds[1], &r, 1);
    _exit(0);
  }
  close(fds[1]);
  unsigned char r = 0;
  ssize_t n = 0;
  while ((n = read(fds[0], &r, 1)) < 0 && errno == EINTR) {
  }
  if (n != 1) {
    r = 0;  // the child died without an answer
  }
  close(fds[0]);
  while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
  }
  return r;
}

constexpr int kKeepModels = 3;  // past models kept per property for reuse=equiv

// One stored answer: what a run concluded for this model.
struct Stored_answer {
  int frame = kSeqUnknown;
  int frames = 0;
  bool unbounded = false;
  bool exact = false;
  std::string run;  // the lhd run that stored it
};

std::optional<Stored_answer> answer_parse(const std::string& s) {
  std::istringstream in{s};
  Stored_answer a;
  int u = 0, e = 0;
  if (!(in >> a.frame >> a.frames >> u >> e)) {
    return std::nullopt;
  }
  in >> a.run;
  a.unbounded = u != 0;
  a.exact = e != 0;
  return a;
}

// Input trace of a counterexample: per frame, the inputs that are 1.
using Trace = std::vector<std::unordered_set<std::string>>;

Trace trace_parse(const std::string& s) {
  Trace t;
  std::istringstream in{s};
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ls{line};
    std::string tok;
    t.emplace_back();
    while (ls >> tok) {
      t.back().insert(tok);
    }
  }
  return t;
}

// Simulates the model on `tr`; returns the first frame where target is 1, if
// the assumes still hold at the last of `frames` frames (cvc5's rule).
int replay(const Lit_model& m, const Trace& tr, int frames) {
  std::vector<uint8_t> v(static_cast<size_t>(m.nvars()), 0);
  std::vector<uint8_t> st(m.regs.size(), 0);
  std::vector<std::string> pn;
  for (const auto& p : m.pis) {
    pn.push_back(esc_name(p));
  }
  auto bit = [&](int l) { return static_cast<uint8_t>(v[static_cast<size_t>(l >> 1)] ^ (l & 1)); };
  int hit = -1;
  for (int f = 0; f < frames; ++f) {
    size_t x = 1;
    for (const auto& p : pn) {
      v[x++] = f < static_cast<int>(tr.size()) && tr[static_cast<size_t>(f)].contains(p) ? 1 : 0;
    }
    for (auto s : st) {
      v[x++] = s;
    }
    for (const auto& a : m.ands) {
      v[x++] = bit(a[0]) & bit(a[1]);
    }
    if (hit < 0 && bit(m.target) != 0) {
      hit = f;
    }
    if (f == frames - 1 && bit(m.ok) == 0) {
      return -1;
    }
    for (size_t i = 0; i < st.size(); ++i) {
      st[i] = bit(m.next[i]);
    }
  }
  return hit;
}

// bmc3 on the model alone: true when target cannot be 1 in `frames` frames.
bool model_bmc_clean(const Lit_model& m, int frames, int conflicts) {
  if (frames <= 0) {
    return true;
  }
  Abc_Ntk_t* ntk = model_ntk(m);
  if (ntk == nullptr) {
    return false;
  }
  Saig_ParBmc_t pars;
  Saig_ParBmcSetDefaultParams(&pars);
  pars.nFramesMax = frames;
  pars.nTimeOut = 0;  // a conflict count, never a wall clock
  pars.nConfLimit = conflicts;
  pars.fSilent = 1;
  const int rv = Abc_NtkDarBmc3(ntk, &pars, 0);
  Abc_NtkDelete(ntk);
  return rv == 1 || (rv == -1 && pars.iFrame + 1 >= frames);
}

// Debug (LHD_REPLAY=<file> from LHD_WITNESS_DUMP): simulate a cvc5 trace on
// this exact model and report, per cycle, assumes / target and the first
// registers whose value differs from the one cvc5 chose.
void replay_debug(const Lit_model& m, const char* file, const std::string& name, int frames) {
  std::istringstream in{read_file(file)};
  std::string line, want = esc_name(name);
  bool mine = false;
  int at = -1;
  std::map<std::pair<int, std::string>, char> pi_bit, reg_bit;  // (cycle, escaped bit name) -> '0'/'1'
  while (std::getline(in, line)) {
    std::istringstream ls{line};
    std::string tag, nm, val;
    int c = 0;
    ls >> tag;
    if (tag == "P") {
      ls >> nm >> c;
      if (mine) {
        break;
      }
      mine = nm == want;
      at = c;
      continue;
    }
    if (!mine || !(ls >> c >> nm >> val)) {
      continue;
    }
    for (size_t k = 0; k < val.size(); ++k) {
      const std::string bit = std::to_string(val.size() - 1 - k);
      if (tag == "I") {
        pi_bit[{c, "ab_i_" + nm + "_b" + bit}] = val[k];
      } else {
        reg_bit[{c, "ab_s_" + nm + "_b" + bit}] = val[k];
        if (c == 0) {
          pi_bit[{0, "init:ab_s_" + nm + "_b" + bit}] = val[k];
        }
      }
    }
  }
  if (at < 0) {
    return;
  }
  std::fprintf(stderr, "replay %s: cvc5 refutes at %d\n", name.c_str(), at);
  std::vector<std::string> pn, rn;
  for (const auto& p : m.pis) {
    pn.push_back(esc_name(p));
  }
  for (const auto& r : m.regs) {
    rn.push_back(esc_name(r));
  }
  std::vector<uint8_t> v(static_cast<size_t>(m.nvars()), 0), st(m.regs.size(), 0);
  auto bit = [&](int l) { return static_cast<uint8_t>(v[static_cast<size_t>(l >> 1)] ^ (l & 1)); };
  int shown = 0;
  for (int f = 0; f <= at && f < frames; ++f) {
    size_t x = 1;
    for (const auto& p : pn) {
      auto it = pi_bit.find({f, p});
      v[x++] = it != pi_bit.end() && it->second == '1' ? 1 : 0;
    }
    std::string diff;
    int nd = 0;
    for (size_t i = 0; i < st.size(); ++i) {
      v[x++] = st[i];
      auto it = reg_bit.find({f, rn[i]});
      if (f > 0 && it != reg_bit.end() && (it->second == '1') != (st[i] != 0)) {
        if (++nd <= 8) {
          diff += " " + rn[i] + (st[i] ? "=1(cvc5 0)" : "=0(cvc5 1)");
        }
      }
    }
    for (const auto& a : m.ands) {
      v[x++] = bit(a[0]) & bit(a[1]);
    }
    std::fprintf(stderr, "replay f%d ok=%d target=%d reg-diffs=%d%s\n", f, bit(m.ok), bit(m.target), nd, diff.c_str());
    if (nd > 0 && ++shown >= 3) {
      break;
    }
    for (size_t i = 0; i < st.size(); ++i) {
      st[i] = bit(m.next[i]);
    }
  }
}

// One query: build the sequential AIG and run bmc3.
Seq_answer seq_bmc_one(const Seq_model& m, size_t pix, int conflicts) {
  Seq_answer ans;
  Abc_Ntk_t* ntk = Abc_NtkAlloc(ABC_NTK_STRASH, ABC_FUNC_AIG, 1);
  ntk->pName = Extra_UtilStrsav(const_cast<char*>("lhd_bmc"));
  auto* man = static_cast<Abc_Aig_t*>(ntk->pManFunc);
  const Bit one = Abc_AigConst1(ntk);
  const Bit zero = Abc_ObjNot(one);
  std::vector<std::pair<Abc_Obj_t*, Bit>> next;          // latch input, its next value
  std::unordered_map<Abc_Obj_t*, std::string> reg_name;  // latch output -> stable name
  auto latch = [&](std::string name) {
    Abc_Obj_t* l = Abc_NtkCreateLatch(ntk);
    Abc_Obj_t* bi = Abc_NtkCreateBi(ntk);
    Abc_Obj_t* bo = Abc_NtkCreateBo(ntk);
    Abc_ObjAddFanin(l, bi);
    Abc_ObjAddFanin(bo, l);
    Abc_LatchSetInit0(l);
    reg_name[bo] = std::move(name);
    return std::pair<Abc_Obj_t*, Bit>{bi, bo};
  };
  auto pi = [&](const std::string& nm) {
    Abc_Obj_t* p = Abc_NtkCreatePi(ntk);
    Abc_ObjAssignName(p, const_cast<char*>(nm.c_str()), nullptr);
    return p;
  };
  auto fail = [&](std::string_view) {  // the reason is for debugging only
    Abc_NtkDelete(ntk);
    return ans;
  };
  // A saturating counter and "counter < k" / "counter == k" over it.
  auto counter = [&](int limit, const std::string& nm) {
    int kb = 1;
    while ((1 << kb) <= limit) {
      ++kb;
    }
    std::vector<Bit> cnt;
    std::vector<Abc_Obj_t*> cnt_bi;
    for (int i = 0; i < kb; ++i) {
      auto [bi, bo] = latch(nm + std::to_string(i));
      cnt_bi.push_back(bi);
      cnt.push_back(bo);
    }
    return std::pair{cnt, cnt_bi};
  };
  auto less = [&](const std::vector<Bit>& cnt, int k) {
    Bit lt = zero;  // unsigned, LSB to MSB
    for (size_t i = 0; i < cnt.size(); ++i) {
      const Bit h = ((k >> i) & 1) ? one : zero;
      lt = Abc_AigMux(man, Abc_AigXor(man, cnt[i], h), Abc_AigAnd(man, Abc_ObjNot(cnt[i]), h), lt);
    }
    return lt;
  };
  auto equal = [&](const std::vector<Bit>& cnt, int k) {
    Bit e = one;
    for (size_t i = 0; i < cnt.size(); ++i) {
      e = Abc_AigAnd(man, e, ((k >> i) & 1) ? cnt[i] : Abc_ObjNot(cnt[i]));
    }
    return e;
  };
  auto step = [&](const std::vector<Bit>& cnt, const std::vector<Abc_Obj_t*>& cnt_bi, Bit inc) {
    Bit carry = inc;
    for (size_t i = 0; i < cnt.size(); ++i) {
      next.emplace_back(cnt_bi[i], Abc_AigXor(man, cnt[i], carry));
      carry = Abc_AigAnd(man, cnt[i], carry);
    }
  };

  // `started` is 0 only in cycle 0, so registers read their init values there.
  auto [s_bi, started] = latch("_started");
  next.emplace_back(s_bi, one);

  // Reset-hold counter: in_reset while it is below reset_hold, then it stops.
  Bit in_reset = zero;
  if (m.reset_hold > 0) {
    auto [cnt, cnt_bi] = counter(m.reset_hold, "_rc");
    in_reset = less(cnt, m.reset_hold);
    step(cnt, cnt_bi, in_reset);
  }
  const Seq_prop& p = m.props[pix];
  // Cycle counter for modes 1 and 2 (stops at the last frame).
  Bit is_last = one, at_now = zero;
  if (p.mode != 0) {
    auto [fc, fc_bi] = counter(m.frames, "_fc");
    is_last = equal(fc, m.frames - 1);
    at_now = p.at >= 0 ? equal(fc, p.at) : zero;
    step(fc, fc_bi, Abc_ObjNot(is_last));
  }

  Blaster b(ntk, nullptr);
  for (const auto& pin : m.pins) {
    auto r = const_bits(ntk, pin.in_reset);
    auto a = const_bits(ntk, pin.after_reset);
    if (r.empty() || r.size() != a.size()) {
      return fail("reset pin not constant");
    }
    for (size_t i = 0; i < r.size(); ++i) {
      r[i] = Abc_AigMux(man, in_reset, r[i], a[i]);
    }
    b.preset(pin.sym, std::move(r));
  }
  std::vector<std::vector<Bit>> cur(m.regs.size());
  std::vector<std::vector<Abc_Obj_t*>> cur_bi(m.regs.size());
  std::vector<std::vector<Abc_Obj_t*>> init_pi(m.regs.size());  // a free start's bits, LSB first (a counterexample's start state)
  std::vector<std::string> init_name(m.regs.size());
  for (size_t ri = 0; ri < m.regs.size(); ++ri) {
    const auto& r = m.regs[ri];
    const uint32_t w = r.cur.getSort().getBitVectorSize();
    auto init = const_bits(ntk, r.init);
    const std::string rn = r.cur.hasSymbol() ? r.cur.getSymbol() : "r" + std::to_string(ri);
    init_name[ri] = "init:" + rn;
    for (uint32_t i = 0; i < w; ++i) {
      auto [bi, bo] = latch(rn + "_b" + std::to_string(i));
      Bit iv = nullptr;
      if (i < init.size()) {
        iv = init[i];
      } else {
        iv = pi("init:" + rn + "_b" + std::to_string(i));
        init_pi[ri].push_back(iv);
      }
      cur[ri].push_back(Abc_AigMux(man, started, bo, iv));
      cur_bi[ri].push_back(bi);
    }
    b.preset(r.cur, cur[ri]);
  }
  // Memories: one latch per entry bit, free initial contents (as in cvc5).
  std::vector<std::vector<std::vector<Abc_Obj_t*>>> mem_bi(m.mems.size());
  for (size_t mi = 0; mi < m.mems.size(); ++mi) {
    const auto& mm = m.mems[mi];
    const auto so = mm.cur.getSort();
    const uint32_t aw = so.getArrayIndexSort().getBitVectorSize();
    const uint32_t dw = so.getArrayElementSort().getBitVectorSize();
    const std::string nm = mm.cur.hasSymbol() ? mm.cur.getSymbol() : "mem" + std::to_string(mi);
    Blaster::Entries ent(size_t{1} << aw);
    mem_bi[mi].resize(ent.size());
    for (size_t k = 0; k < ent.size(); ++k) {
      for (uint32_t i = 0; i < dw; ++i) {
        const std::string bn = nm + "[" + std::to_string(k) + "]_b" + std::to_string(i);
        auto [bi, bo] = latch(bn);
        ent[k].push_back(Abc_AigMux(man, started, bo, pi("init:" + bn)));
        mem_bi[mi][k].push_back(bi);
      }
    }
    b.preset_array(mm.cur, std::move(ent));
  }
  for (const auto& [sym, val] : m.binds) {  // asynchronous reads: dout := select(...)
    auto v = b.run_bv(val);
    if (b.bad() || v.size() != sym.getSort().getBitVectorSize()) {
      return fail(b.bad() ? b.why() : "bind width");
    }
    b.preset(sym, std::move(v));
  }
  for (size_t mi = 0; mi < m.mems.size(); ++mi) {
    auto e = b.run_arr(m.mems[mi].next);
    if (b.bad() || e.size() != mem_bi[mi].size()) {
      return fail(b.bad() ? b.why() : "memory next");
    }
    for (size_t k = 0; k < e.size(); ++k) {
      for (size_t i = 0; i < e[k].size() && i < mem_bi[mi][k].size(); ++i) {
        next.emplace_back(mem_bi[mi][k][i], e[k][i]);
      }
    }
  }
  for (size_t ri = 0; ri < m.regs.size(); ++ri) {
    const auto& r = m.regs[ri];
    auto nb = b.run_bv(r.next);
    if (b.bad() || nb.size() != cur[ri].size()) {
      return fail(b.bad() ? b.why() : "next-state width");
    }
    for (size_t i = 0; i < nb.size(); ++i) {
      const Bit v = r.hold_in_reset ? Abc_AigMux(man, in_reset, cur[ri][i], nb[i]) : nb[i];
      next.emplace_back(cur_bi[ri][i], v);
    }
  }

  // Environment: `viol` latches once an assume fails; later cycles do not count.
  Bit e_now = one;
  for (int ei : p.envs) {
    Bit e = b.run(m.envs[static_cast<size_t>(ei)]);
    if (b.bad()) {
      return fail(b.why());
    }
    if (m.after_reset.contains(ei)) {
      e = Abc_AigOr(man, in_reset, e);
    }
    e_now = Abc_AigAnd(man, e_now, e);
  }
  auto [v_bi, viol] = latch("_viol");
  next.emplace_back(v_bi, Abc_AigOr(man, viol, Abc_ObjNot(e_now)));
  const Bit ok = Abc_AigAnd(man, Abc_ObjNot(viol), e_now);
  const Bit window = p.always ? one : Abc_ObjNot(in_reset);
  Bit target = zero;
  if (p.mode == 1) {
    target = Abc_AigAnd(man, ok, is_last);
  } else {
    const Bit h = b.run(p.holds);
    if (b.bad() || h == nullptr) {
      return fail(b.bad() ? b.why() : "property not boolean");
    }
    const Bit failing = Abc_AigAnd(man, window, Abc_ObjNot(h));
    if (p.mode == 0) {
      target = Abc_AigAnd(man, ok, failing);
    } else {
      auto [f_bi, failed] = latch("_failed");  // failed exactly at cycle `at`, envs still holding
      const Bit hit = Abc_AigAnd(man, Abc_AigAnd(man, at_now, failing), ok);
      next.emplace_back(f_bi, Abc_AigOr(man, failed, hit));
      target = Abc_AigAnd(man, Abc_AigAnd(man, ok, is_last), Abc_AigOr(man, failed, hit));
    }
  }
  Abc_Obj_t* po = Abc_NtkCreatePo(ntk);
  Abc_ObjAddFanin(po, target);
  Abc_ObjAssignName(po, const_cast<char*>("target"), nullptr);
  for (auto& [bi, v] : next) {
    Abc_ObjAddFanin(bi, v);
  }
  // Witness inputs, before CI reordering changes nothing about object identity.
  std::vector<const std::vector<Bit>*> wbits;
  for (const auto& w : m.watch) {
    wbits.push_back(b.sym_bits(w));
  }
  ans.exact = !b.abstracted() && !m.inexact;
  // Memories abstracted make the network inexact, but a property whose cone
  // reads only real inputs and free initial values still gets real traces.
  if (!ans.exact) {
    std::unordered_set<std::string> real;
    for (const auto& w : m.watch) {
      if (w.hasSymbol()) {
        real.insert(w.getSymbol());
      }
    }
    if (auto cm = extract_model(ntk, target, ok, reg_name, false)) {
      ans.exact = std::all_of(cm->pis.begin(), cm->pis.end(), [&](const std::string& n) {
        const auto u = n.rfind("_b");
        return n.starts_with("init:") || (u != std::string::npos && real.contains(n.substr(0, u)));
      });
      if (!ans.exact && livehd::debug::env<"LHD_REUSE_DEBUG">() != nullptr) {
        for (const auto& n : cm->pis) {
          const auto u = n.rfind("_b");
          if (!n.starts_with("init:") && (u == std::string::npos || !real.contains(n.substr(0, u)))) {
            std::fprintf(stderr, "inexact[%zu] mode%d: %s\n", pix, p.mode, esc_name(n).c_str());
          }
        }
      }
    }
  }
  Abc_NtkOrderCisCos(ntk);  // ToDar wants primary inputs before latch outputs
  Abc_NtkAddDummyBoxNames(ntk);
  if (Abc_NtkCheck(ntk) == 0) {
    return fail("Abc_NtkCheck");
  }

  // Cross-version reuse and PDR (mode 0), on the property's own cone.
  std::optional<Lit_model> lm;
  const bool dbg = livehd::debug::env<"LHD_REUSE_DEBUG">() != nullptr;
  const char* replay_file = livehd::debug::env<"LHD_REPLAY">();
  if (p.mode == 0 && (!p.store.empty() || p.pdr || replay_file != nullptr)) {
    lm = extract_model(ntk, target, ok, reg_name, ans.exact);
    if (dbg) {
      std::fprintf(stderr, "reuse[%zu]: model %s pis=%zu regs=%zu ands=%zu store=%s\n", pix, lm ? "ok" : "none", lm ? lm->pis.size() : 0,
                   lm ? lm->regs.size() : 0, lm ? lm->ands.size() : 0, p.store.c_str());
    }
  }
  if (lm && replay_file != nullptr && !p.name.empty()) {
    replay_debug(*lm, replay_file, p.name, m.frames);
  }
  const std::string& dir = p.store;
  std::vector<Cube> seed;            // cubes of the old invariant that are still inductive
  auto finish = [&](Seq_answer a) {  // keep what this run concluded for the next version
    if (lm && !dir.empty() && a.frame != kSeqUnknown) {
      const std::string txt = model_text(*lm);
      if (read_file(dir + "/model.txt") != txt) {  // a new model: shift the older ones down
        for (int k = kKeepModels - 1; k > 0; --k) {
          const std::string from = k == 1 ? "" : std::to_string(k - 1);
          std::rename((dir + "/model" + from + ".txt").c_str(), (dir + "/model" + std::to_string(k) + ".txt").c_str());
          std::rename((dir + "/answer" + from + ".txt").c_str(), (dir + "/answer" + std::to_string(k) + ".txt").c_str());
        }
      }
      write_file(dir + "/model.txt", txt);
      write_file(dir + "/answer.txt",
                 std::format("{} {} {} {} {}\n", a.frame, m.frames, a.unbounded ? 1 : 0, a.exact ? 1 : 0, m.run_id.empty() ? "-" : m.run_id));
    }
    Abc_NtkDelete(ntk);
    return a;
  };
  const auto last_ans = lm && !dir.empty() ? answer_parse(read_file(dir + "/answer.txt")) : std::nullopt;
  const bool same_run = last_ans && !m.run_id.empty() && last_ans->run == m.run_id;  // a sibling strategy, not a version
  if (lm && !dir.empty() && !same_run) {
    // 1. Counterexample replay: the old trace still fails (first failure).
    if ((p.reuse & kReuseCex) && lm->exact) {
      const Trace tr = trace_parse(read_file(dir + "/cex.txt"));
      const int f = tr.empty() ? -1 : replay(*lm, tr, m.frames);
      const int w0 = p.always ? 0 : m.reset_hold;  // nothing can fail earlier
      if (f >= 0 && (f <= w0 || model_bmc_clean(*lm, f, conflicts))) {
        Seq_answer a;
        a.frame = f;
        a.exact = true;
        a.how = "cex";
        for (int c = 0; c <= f; ++c) {
          std::vector<std::string> row;
          for (const auto& w : m.watch) {
            const uint32_t wd = w.getSort().getBitVectorSize();
            const std::string nm = w.hasSymbol() ? w.getSymbol() : std::string{};
            std::string v(wd, '0');
            for (uint32_t bit = 0; bit < wd && !nm.empty(); ++bit) {
              if (tr[static_cast<size_t>(c)].contains(esc_name(nm + "_b" + std::to_string(bit)))) {
                v[wd - 1 - bit] = '1';
              }
            }
            row.push_back(std::move(v));
          }
          a.values.push_back(std::move(row));
        }
        a.init.assign(m.regs.size(), std::string{});
        for (size_t ri = 0; ri < m.regs.size() && !tr.empty(); ++ri) {
          auto& v = a.init[ri];
          v.assign(init_pi[ri].size(), '0');
          for (size_t bit = 0; bit < init_pi[ri].size(); ++bit) {
            if (tr[0].contains(esc_name(init_name[ri] + "_b" + std::to_string(bit)))) {
              v[init_pi[ri].size() - 1 - bit] = '1';
            }
          }
        }
        return finish(a);
      }
    }
    // 2. Equivalence: an old model (the last 3 kept) is sequentially equal, so
    // its answer holds. The cheap tiers try all; SAT sweeping only the newest.
    std::optional<Stored_answer> old_ans;
    int tier = 0;  // which check proved it: 1 structure, 2 CEC, 3 dsec
    for (int k = 0; k < kKeepModels && !old_ans && (p.reuse & kReuseEquiv); ++k) {
      const std::string sfx = k == 0 ? "" : std::to_string(k);
      Lit_model old;
      auto oa = answer_parse(read_file(dir + "/answer" + sfx + ".txt"));
      if (oa && (m.run_id.empty() || oa->run != m.run_id) && model_parse(read_file(dir + "/model" + sfx + ".txt"), old)
          && (tier = k == 0                               ? seq_equal(old, *lm, m.sec_conflicts)
                     : model_text(old) == model_text(*lm) ? 1
                                                          : comb_equal(old, *lm))
                 != 0) {
        old_ans = oa;
      }
    }
    if (old_ans) {
      Seq_answer a;
      a.exact = lm->exact;
      a.how = tier == 1 ? "equiv:struct" : tier == 2 ? "equiv:cec" : "equiv:dsec";
      if (old_ans->unbounded) {
        a.frame = kSeqClean;
        a.unbounded = true;
      } else if (old_ans->frame >= 0 && old_ans->frame < m.frames) {
        a.frame = old_ans->frame;
      } else if (old_ans->frames >= m.frames && (old_ans->frame == kSeqClean || old_ans->frame >= m.frames)) {
        a.frame = kSeqClean;
      }
      if (a.frame != kSeqUnknown) {
        return finish(a);
      }
    }
    // 3. Invariant: the old PDR invariant, Houdini-filtered, still blocks it.
    if (p.reuse & kReuseInv) {
      const std::string it = read_file(dir + "/inv.txt");
      seed = inv_parse(it, *lm);
      if (!it.empty() && houdini(*lm, seed)) {
        write_file(dir + "/inv.txt", inv_text(seed, *lm));
        Seq_answer a;
        a.frame = kSeqClean;
        a.unbounded = true;
        a.exact = ans.exact;
        a.how = "inv";
        return finish(a);
      }
    }
  }

  Saig_ParBmc_t pars;
  Saig_ParBmcSetDefaultParams(&pars);
  pars.nFramesMax = m.frames;
  pars.nTimeOut = 0;  // a conflict count, never a wall clock
  pars.nConfLimit = conflicts;
  pars.fSilent = 1;
  const int rv = Abc_NtkDarBmc3(ntk, &pars, 0);
  if (rv == 0 && ntk->pSeqModel != nullptr) {
    const Abc_Cex_t* cex = ntk->pSeqModel;
    ans.frame = p.mode == 2 ? p.at : cex->iFrame;
    if (p.mode == 2) {
      // Inputs the failure does not depend on read as 0 (as in a cvc5 model).
      Aig_Man_t* aig = Abc_NtkToDar(ntk, 0, 1);
      Abc_Cex_t* care = aig != nullptr ? Bmc_CexCareMinimize(aig, Saig_ManPiNum(aig), const_cast<Abc_Cex_t*>(cex), 4, 0, 0) : nullptr;
      auto is_1 = [&](int idx) { return Abc_InfoHasBit(const_cast<unsigned*>(cex->pData), idx) && (care == nullptr || Abc_InfoHasBit(care->pData, idx)); };
      std::unordered_map<Abc_Obj_t*, int> pi_ix;
      Abc_Obj_t* obj;
      int k;
      Abc_NtkForEachPi(ntk, obj, k) { pi_ix[obj] = k; }
      for (int f = 0; f <= p.at; ++f) {
        std::vector<std::string> row;
        for (size_t wi = 0; wi < m.watch.size(); ++wi) {
          const uint32_t w = m.watch[wi].getSort().getBitVectorSize();
          std::string v(w, '0');
          for (uint32_t bit = 0; wbits[wi] != nullptr && bit < w && bit < wbits[wi]->size(); ++bit) {
            auto it = pi_ix.find(Abc_ObjRegular((*wbits[wi])[bit]));
            if (it != pi_ix.end() && is_1(cex->nRegs + f * cex->nPis + it->second)) {
              v[w - 1 - bit] = Abc_ObjIsComplement((*wbits[wi])[bit]) ? '0' : '1';
            } else if (it != pi_ix.end()) {
              v[w - 1 - bit] = Abc_ObjIsComplement((*wbits[wi])[bit]) ? '1' : '0';
            }
          }
          row.push_back(std::move(v));
        }
        ans.values.push_back(std::move(row));
      }
      ans.init.assign(m.regs.size(), std::string{});
      for (size_t ri = 0; ri < m.regs.size(); ++ri) {
        auto& v = ans.init[ri];
        v.assign(init_pi[ri].size(), '0');
        for (size_t bit = 0; bit < init_pi[ri].size(); ++bit) {
          if (auto it = pi_ix.find(Abc_ObjRegular(init_pi[ri][bit])); it != pi_ix.end() && is_1(cex->nRegs + it->second)) {
            v[init_pi[ri].size() - 1 - bit] = '1';
          }
        }
      }
      if (!p.store.empty() && (p.reuse & kReuseCex)) {  // the trace, for replay on the next version
        std::string tr;
        Abc_Obj_t* tr_pi;
        int k2;
        for (int f = 0; f <= cex->iFrame; ++f) {
          Abc_NtkForEachPi(ntk, tr_pi, k2) {
            if (is_1(cex->nRegs + f * cex->nPis + k2)) {
              tr += esc_name(Abc_ObjName(tr_pi)) + " ";
            }
          }
          tr += "\n";
        }
        write_file(p.store + "/cex.txt", tr);
      }
      if (care != nullptr) {
        Abc_CexFree(care);
      }
      if (aig != nullptr) {
        Aig_ManStop(aig);
      }
    }
  } else if (rv == 1 || (rv == -1 && pars.iFrame + 1 >= m.frames)) {
    ans.frame = kSeqClean;
  }
  // 4. PDR: an all-cycles proof, seeded with the surviving old invariant.
  if (dbg) {
    std::fprintf(stderr, "reuse[%zu]: bmc3 frame=%d\n", pix, ans.frame);
  }
  if (lm && p.pdr && ans.frame == kSeqClean) {
    std::vector<Cube> inv = seed;
    if (pdr_prove(*lm, inv, m.pdr_conflicts)) {
      ans.unbounded = true;
      ans.how = seed.empty() ? "pdr" : "pdr+inv";
      if (!dir.empty()) {
        write_file(dir + "/inv.txt", inv_text(inv, *lm));
      }
    }
  }
  return finish(ans);
}

std::string pack(const Seq_answer& a) {
  std::string s = std::to_string(a.frame) + " " + (a.exact ? "1" : "0") + " " + std::to_string(a.values.size()) + " " + (a.unbounded ? "1" : "0") + " "
                  + (a.how.empty() ? std::string{"-"} : a.how) + "\n";
  for (const auto& row : a.values) {
    for (const auto& v : row) {
      s += v + " ";
    }
    s += "\n";
  }
  s += std::to_string(a.init.size());  // the free starts, "-" for a constant one
  for (const auto& v : a.init) {
    s += " " + (v.empty() ? std::string{"-"} : v);
  }
  s += "\n";
  return s;
}

bool unpack(std::string_view s, size_t nwatch, Seq_answer& a) {
  std::istringstream in{std::string{s}};
  int ex = 0, ub = 0;
  size_t nrow = 0;
  if (!(in >> a.frame >> ex >> nrow >> ub >> a.how)) {
    return false;
  }
  a.exact = ex != 0;
  a.unbounded = ub != 0;
  if (a.how == "-") {
    a.how.clear();
  }
  a.values.assign(nrow, std::vector<std::string>(nwatch));
  for (auto& row : a.values) {
    for (auto& v : row) {
      if (!(in >> v)) {
        return false;
      }
    }
  }
  size_t ninit = 0;
  if (!(in >> ninit)) {
    return false;
  }
  a.init.assign(ninit, std::string{});
  for (auto& v : a.init) {
    if (!(in >> v)) {
      return false;
    }
    if (v == "-") {
      v.clear();
    }
  }
  return true;
}
}  // namespace

std::vector<Seq_answer> abc_seq_bmc(const Seq_model& m, int64_t conflicts) {
  std::vector<Seq_answer> out(m.props.size());
  if (m.props.empty() || m.frames <= 0) {
    return out;
  }
  ensure_abc_started();
  int fds[2];
  if (pipe(fds) != 0) {
    return out;
  }
  const pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return out;
  }
  if (pid == 0) {  // child: ABC in its own process (a crash cannot take lhd down)
    close(fds[0]);
    if (int devnull = open("/dev/null", O_WRONLY); devnull >= 0) {
      dup2(devnull, STDOUT_FILENO);
      close(devnull);
    }
    ensure_abc_started();
    const int climit = static_cast<int>(std::clamp<int64_t>(conflicts, 0, INT32_MAX));
    for (size_t i = 0; i < m.props.size(); ++i) {
      const std::string body = pack(seq_bmc_one(m, i, climit));
      unsigned char hdr[8];
      put_u32(hdr, static_cast<uint32_t>(i));
      put_u32(hdr + 4, static_cast<uint32_t>(body.size()));
      if (write(fds[1], hdr, sizeof hdr) != static_cast<ssize_t>(sizeof hdr) || write(fds[1], body.data(), body.size()) != static_cast<ssize_t>(body.size())) {
        break;
      }
    }
    close(fds[1]);
    _exit(0);
  }
  close(fds[1]);
  std::string buf;
  for (;;) {
    while (buf.size() >= 8) {  // complete records
      const auto idx = get_u32(reinterpret_cast<const unsigned char*>(buf.data()));
      const auto len = get_u32(reinterpret_cast<const unsigned char*>(buf.data()) + 4);
      if (buf.size() < 8 + static_cast<size_t>(len)) {
        break;
      }
      Seq_answer a;
      if (idx < out.size() && unpack(std::string_view{buf}.substr(8, len), m.watch.size(), a)) {
        out[idx] = std::move(a);
      }
      buf.erase(0, 8 + static_cast<size_t>(len));
    }
    pollfd pf{fds[0], POLLIN, 0};
    const int pr = poll(&pf, 1, -1);
    if (pr == 0) {
      continue;
    }
    if (pr < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    char chunk[4096];
    const ssize_t n = read(fds[0], chunk, sizeof chunk);
    if (n <= 0) {
      break;
    }
    buf.append(chunk, static_cast<size_t>(n));
  }
  close(fds[0]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return out;
}

}  // namespace livehd::lec
