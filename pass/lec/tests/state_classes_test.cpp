// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "state_classes.hpp"

#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "gtest/gtest.h"
using namespace livehd::lec;
using cvc5::Kind;
namespace {
// The definition: two members stay together while their next states are one term once every state symbol is replaced by its class.
void refine_by_substitution(cvc5::TermManager& tm, std::vector<State_member>& members) {
  std::vector<cvc5::Term> states;
  size_t classes = 0;
  for (const auto& m : members) {
    states.push_back(m.state);
    classes = std::max(classes, m.cls + 1);
  }
  for (int round = 0; round < 32; ++round) {
    std::vector<cvc5::Term> symbols(classes), values;
    for (const auto& m : members) {
      if (symbols[m.cls].isNull()) {
        symbols[m.cls] = tm.mkConst(m.state.getSort());
      }
      values.push_back(symbols[m.cls]);
    }
    std::map<size_t, std::unordered_map<cvc5::Term, size_t>> split;
    size_t next = 0;
    for (auto& m : members) {
      const auto [it, added] = split[m.cls].try_emplace(m.next.substitute(states, values), next);
      next += added ? 1 : 0;
      m.cls = it->second;
    }
    if (next == classes) {
      break;
    }
    classes = next;
  }
}
std::vector<size_t> classes_of(const std::vector<State_member>& members) {
  std::vector<size_t> out;
  for (const auto& m : members) {
    out.push_back(m.cls);
  }
  return out;
}
}  // namespace

TEST(StateClasses, SameClassesAsSubstitution) {
  size_t merged = 0;
  for (unsigned seed = 0; seed < 60; ++seed) {
    SCOPED_TRACE(seed);
    std::mt19937 random(seed);
    const auto pick = [&](size_t n) { return static_cast<size_t>(random() % n); };
    cvc5::TermManager tm;
    const auto bits = tm.mkBitVectorSort(4);
    const std::vector<cvc5::Term> inputs = {tm.mkConst(bits, "a"), tm.mkConst(bits, "b"), tm.mkBitVector(4, 3)};
    std::vector<State_member> members;
    const size_t n = 4 + pick(20);
    for (size_t i = 0; i < n; ++i) {
      members.push_back({.key = "r" + std::to_string(i), .state = tm.mkConst(bits, "r" + std::to_string(i)), .next = {}, .paired = pick(2) == 0, .cls = 0});
    }
    // Copies of a few small machines, some with one difference.
    for (size_t i = 0; i < n; ++i) {
      const size_t shape = pick(3);
      const auto state = [&](size_t distance) { return members[(i + distance * 3) % n].state; };
      cvc5::Term next = tm.mkTerm(shape == 0 ? Kind::BITVECTOR_ADD : Kind::BITVECTOR_XOR, {state(0), inputs[pick(8) == 0 ? 1 : 0]});
      if (shape != 2) {
        const auto low = tm.mkTerm(tm.mkOp(Kind::BITVECTOR_EXTRACT, {pick(10) == 0 ? 2U : 1U, pick(10) == 0 ? 1U : 0U}), {state(1)});
        const auto enable = tm.mkTerm(Kind::EQUAL, {low, tm.mkTerm(tm.mkOp(Kind::BITVECTOR_EXTRACT, {low.getSort().getBitVectorSize() - 1, 0U}), {inputs[1]})});
        next = tm.mkTerm(Kind::ITE, {enable, next, pick(6) == 0 ? inputs[2] : state(0)});
      }
      members[i].next = pick(12) == 0 ? state(pick(3)) : next;
    }
    size_t classes = 1 + pick(2);
    for (size_t i = 0; i < n; ++i) {
      members[i].cls = i < classes ? i : pick(classes);
    }
    auto expected = members;
    refine_by_substitution(tm, expected);
    refine_state_classes(members);
    const auto found = classes_of(members);
    EXPECT_EQ(found, classes_of(expected));
    merged += n - std::set<size_t>(found.begin(), found.end()).size();
  }
  EXPECT_GT(merged, 100U);  // the machines do have equal registers
}

TEST(StateClasses, PartnerIsTheFirstPairedRegisterOfTheClass) {
  cvc5::TermManager tm;
  const auto bits = tm.mkBitVectorSort(8);
  const auto d = tm.mkConst(bits, "d");
  const auto member = [&](const std::string& key, bool paired) {
    const auto state = tm.mkConst(bits, key);
    return State_member{.key = key, .state = state, .next = tm.mkTerm(Kind::BITVECTOR_ADD, {state, d}), .paired = paired, .cls = 0};
  };
  std::vector<State_member> members = {member("copy", false), member("other", false), member("first", true), member("second", true)};
  members[1].next = d;
  const auto partners = state_partners(members);
  ASSERT_EQ(partners.size(), 1U);
  EXPECT_EQ(partners.at("copy"), "first");
  EXPECT_TRUE(state_partners({}).empty());
}

// One pass per round: a chain of n registers needs no work per pair of registers.
TEST(StateClasses, ManyRegisters) {
  cvc5::TermManager tm;
  const auto bits = tm.mkBitVectorSort(1);
  const auto d = tm.mkConst(bits, "d");
  std::vector<State_member> members;
  for (size_t i = 0; i < 40000; ++i) {
    const auto state = tm.mkConst(bits);
    members.push_back({.key = std::to_string(i),
                       .state = state,
                       .next = tm.mkTerm(Kind::BITVECTOR_AND, {i < 2 ? state : members[i - 2].state, d}),
                       .paired = i % 2 == 1,
                       .cls = 0});
  }
  EXPECT_EQ(state_partners(members).size(), 20000U);
}
