// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Stable cone identity and verdict spelling do not require the ABC accelerator.
#include <format>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cone_abc.hpp"
#include "hash_util.hpp"

namespace livehd::lec {
// ---- canonical cone digest --------------------------------------------------
namespace {

using livehd::hash_util::combine64;
using livehd::hash_util::mix64;

constexpr uint64_t kLaneB = 0x5851f42d4c957f2dULL;

// The bits of a term that DEFINE it, as text. Kind + sort pin the shape; the
// leaf payloads pin the identity (a symbol is its name -- two cones over the
// same boundary symbol are the same obligation, which is the whole point).
//
// Returns false when the term has NO stable identity, which makes the whole
// cone undigestable (and so uncacheable). A symbol gets no number here: its
// index within the group of its name goes behind the payload.
bool node_payload(const cvc5::Term& t, std::string& p) {
  p = std::to_string(static_cast<int>(t.getKind())) + "|" + t.getSort().toString();
  switch (t.getKind()) {
    case cvc5::Kind::CONSTANT:
    case cvc5::Kind::VARIABLE:
      // An UNNAMED symbol has no identity we may persist: cvc5 prints it as
      // "var_<id>", an allocation-order number that differs between processes.
      // Baking that into a stored key would let two DIFFERENT cones collide on
      // one digest and silently transfer a PROVEN -- the single failure mode
      // this pass must never have. Refuse to digest instead; the cone is simply
      // re-proven every run. (Same ruling as semdiff's anonymous state cells,
      // semdiff.cpp: a per-run debug nid is not a cross-process identity.)
      if (!t.hasSymbol()) {
        return false;
      }
      p += "|v:" + t.getSymbol() + "#";
      break;
    case cvc5::Kind::CONST_BITVECTOR: p += "|k:" + t.getBitVectorValue(2); break;
    case cvc5::Kind::CONST_BOOLEAN  : p += t.getBooleanValue() ? "|b:1" : "|b:0"; break;
    case cvc5::Kind::CONST_ARRAY    : p += "|a:" + t.getConstArrayBase().toString(); break;  // the element is no child
    default:
      if (t.getNumChildren() == 0) {
        return false;  // a leaf this table does not know: its value would be missing
      }
      break;
  }
  if (t.hasOp()) {  // EXTRACT/ZERO_EXTEND/... indices are part of the operator
    const cvc5::Op op = t.getOp();
    for (size_t i = 0; i < op.getNumIndices(); ++i) {
      p += "|i:" + cvc5::Op(op)[i].toString();
    }
  }
  return true;
}

bool is_symbol(const cvc5::Term& t) { return t.getKind() == cvc5::Kind::CONSTANT || t.getKind() == cvc5::Kind::VARIABLE; }

}  // namespace

Cone_digests::Cone_digests(std::span<const cvc5::Term> roots, Numbers numbers) : numbers_(numbers) {
  std::vector<cvc5::Term> pending;
  std::unordered_set<cvc5::Term> found;
  for (size_t i = roots.size(); i-- > 0;) {
    if (!roots[i].isNull()) {
      pending.push_back(roots[i]);
    }
  }
  while (!pending.empty()) {
    const auto t = pending.back();
    pending.pop_back();
    if (!found.insert(t).second) {
      continue;
    }
    if (is_symbol(t) && t.hasSymbol()) {
      const auto name = t.getSymbol();
      symbols_.emplace(t, Symbol{name, names_[name]++});
    }
    for (size_t i = t.getNumChildren(); i-- > 0;) {  // the first child, of a cut the side of the reference, comes first
      pending.push_back(t[i]);
    }
  }
}

// `t` alone; its children are in `seen_`.
Cone_digests::Entry Cone_digests::entry_of(const cvc5::Term& t) const {
  Entry e;
  std::string payload;
  e.stable = node_payload(t, payload);
  const bool symbol = is_symbol(t);
  if (symbol && e.stable) {
    const auto name = symbols_.find(t);
    if (name == symbols_.end()) {
      throw std::logic_error("lec: a cone digest of a term that is not part of the roots");
    }
    e.local = numbers_ == Numbers::per_cone && names_.at(name->second.name) > 1;
    if (!e.local) {
      payload += std::to_string(name->second.number);
    }
  }
  for (const auto& child : t) {
    const auto& c = seen_.at(child);
    e.stable &= c.stable;
    e.local |= c.local;
  }
  if (!e.stable) {
    return e;
  }
  // For a symbol that needs its number the lanes stay open: operator() ends them.
  e.hash.a = livehd::hash_util::fnv1a64(payload, livehd::hash_util::kFnv1a64_offset);
  e.hash.b = livehd::hash_util::fnv1a64(payload, 0x9ae16a3b2f90404fULL);
  if (symbol && e.local) {
    return e;
  }
  e.hash = {mix64(e.hash.a), mix64(e.hash.b)};
  if (!e.local) {
    for (const auto& child : t) {
      const auto& c = seen_.at(child).hash;
      e.hash = {combine64(e.hash.a, c.a), combine64(e.hash.b, c.b ^ kLaneB)};
    }
  }
  return e;
}

std::string Cone_digests::operator()(const cvc5::Term& t) {
  if (t.isNull()) {
    return {};
  }
  // Two independent lanes -> 128 bits. A collision would silently transfer a
  // PROVEN between two DIFFERENT obligations, so 64 bits (birthday-bound ~2^32
  // cones) is not enough margin to rely on.
  //
  // A name is NOT an identity: mkConst does not hash-cons on it, and the ind
  // engine encodes BOTH designs with an empty prefix (query.cpp), so each
  // side's memory read dout and comb-box output are DISTINCT symbols with
  // the SAME name (":rd0", "cb:..."). Keying on the name alone would give
  // DISTINCT(f(a), f(b)) -- SAT, two free vars -- the same digest as
  // DISTINCT(f(a), f(a)) -- UNSAT -- and replay a PROVEN onto a cone nobody
  // proved. Number the symbols within each name group, in first-encounter
  // order of this deterministic walk: equal digests then mean the terms are
  // equal up to a BIJECTIVE renaming inside each group, which preserves
  // satisfiability, so a PROVEN still transfers. Shared numbers, one per symbol
  // of the roots, mean the same; an edit that changes which symbol of a name
  // comes first costs hits, never soundness. A name with one symbol has the
  // number 0 in every cone, and what reads only such symbols one hash.
  std::unordered_map<cvc5::Term, Lanes> local;           // of this cone
  std::unordered_map<std::string, uint32_t> next_index;  // per name
  const auto hash_of = [&](const cvc5::Term& term) {
    const auto& e = seen_.at(term);
    return e.local ? local.at(term) : e.hash;
  };
  std::vector<std::pair<cvc5::Term, bool>> st;
  st.emplace_back(t, false);
  while (!st.empty()) {
    const auto [term, expanded] = st.back();
    auto known = seen_.find(term);
    if (known != seen_.end() && !known->second.stable) {
      return {};  // no stable identity anywhere in the DAG => never cache this cone
    }
    if (known != seen_.end() && (!known->second.local || local.contains(term))) {
      st.pop_back();
      continue;
    }
    if (!expanded) {
      st.back().second = true;
      for (const auto& child : term) {
        st.emplace_back(child, false);
      }
      continue;
    }
    st.pop_back();
    if (known == seen_.end()) {
      known = seen_.emplace(term, entry_of(term)).first;
      if (!known->second.stable) {
        return {};
      }
      if (!known->second.local) {
        continue;
      }
    }
    Lanes h = known->second.hash;
    if (is_symbol(term)) {
      const auto number = std::to_string(next_index[symbols_.at(term).name]++);
      h = {mix64(livehd::hash_util::fnv1a64(number, h.a)), mix64(livehd::hash_util::fnv1a64(number, h.b))};
    }
    for (const auto& child : term) {
      const auto c = hash_of(child);
      h = {combine64(h.a, c.a), combine64(h.b, c.b ^ kLaneB)};
    }
    local.emplace(term, h);
  }
  const auto h = hash_of(t);
  return std::format("{:016x}{:016x}", h.a, h.b);
}

std::string cone_digest(const cvc5::Term& t) { return Cone_digests({&t, 1})(t); }

std::string_view cone_verdict_name(Cone_verdict v) {
  switch (v) {
    case Cone_verdict::Proven     : return "PROVEN";
    case Cone_verdict::Refuted    : return "DIFF";
    case Cone_verdict::Unsupported: return "unsupported";
    default                       : return "undecided";
  }
}

}  // namespace livehd::lec
