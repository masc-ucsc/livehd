// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "state_classes.hpp"

#include <algorithm>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <utility>

#include "absl/container/flat_hash_set.h"
#include "absl/hash/hash.h"

namespace livehd::lec {
namespace {
// The terms below the next states, children first, each known by its index.
class Term_table {
public:
  explicit Term_table(const std::vector<State_member>& members) {
    std::unordered_map<cvc5::Term, uint32_t> member_of;
    for (uint32_t i = 0; i < members.size(); ++i) {
      member_of.emplace(members[i].state, i);
    }
    std::unordered_map<cvc5::Term, uint32_t> index;
    std::unordered_map<cvc5::Op, uint32_t> ops;
    std::vector<std::pair<cvc5::Term, bool>> todo;
    for (const auto& m : members) {
      todo.emplace_back(m.next, false);
      while (!todo.empty()) {
        const auto [term, expanded] = todo.back();
        if (index.contains(term)) {
          todo.pop_back();
          continue;
        }
        const auto member = member_of.find(term);
        if (!expanded && member == member_of.end() && term.getNumChildren() > 0) {
          todo.back().second = true;
          for (const auto& child : term) {
            todo.emplace_back(child, false);
          }
          continue;
        }
        todo.pop_back();
        const auto n = static_cast<uint32_t>(nodes_.size());
        index.emplace(term, n);
        auto& node = nodes_.emplace_back();
        node.first = static_cast<uint32_t>(children_.size());
        if (member != member_of.end()) {
          state_nodes_.emplace_back(n, member->second);
          node.reads_state = true;
        } else if (expanded) {
          node.op = ops.try_emplace(term.getOp(), static_cast<uint32_t>(ops.size())).first->second;
          for (const auto& child : term) {
            const auto c = index.at(child);
            children_.push_back(c);
            node.reads_state |= nodes_[c].reads_state;
          }
          node.count = static_cast<uint32_t>(children_.size()) - node.first;
          if (node.reads_state) {
            inner_.push_back(n);
          }
        }
      }
      next_.push_back(index.at(m.next));
    }
    equal_.resize(nodes_.size());
    for (uint32_t n = 0; n < nodes_.size(); ++n) {
      equal_[n] = n;  // a term that reads no state equals only itself
    }
  }

  // Afterwards next_state(i) == next_state(j) iff the two next states are equal when every state is read as its class.
  void number(const std::vector<State_member>& members) {
    absl::flat_hash_map<size_t, uint32_t> first_of_class;
    for (const auto& [n, member] : state_nodes_) {
      equal_[n] = first_of_class.try_emplace(members[member].cls, n).first->second;
    }
    const auto same_hash = [this](uint32_t n) { return absl::HashOf(nodes_[n].op, absl::MakeConstSpan(numbers(n))); };
    const auto same = [this](uint32_t a, uint32_t b) { return nodes_[a].op == nodes_[b].op && numbers(a) == numbers(b); };
    absl::flat_hash_set<uint32_t, decltype(same_hash), decltype(same)> known(inner_.size(), same_hash, same);
    for (const auto n : inner_) {
      equal_[n] = *known.insert(n).first;
    }
  }
  uint32_t next_state(size_t member) const { return equal_[next_[member]]; }

private:
  struct Node {
    uint32_t op = 0, first = 0, count = 0;
    bool reads_state = false;
  };
  absl::InlinedVector<uint32_t, 4> numbers(uint32_t n) const {
    absl::InlinedVector<uint32_t, 4> out;
    for (uint32_t i = 0; i < nodes_[n].count; ++i) {
      out.push_back(equal_[children_[nodes_[n].first + i]]);
    }
    return out;
  }
  std::vector<Node> nodes_;
  std::vector<uint32_t> children_;
  std::vector<uint32_t> inner_;                             // the nodes with children that read a state
  std::vector<std::pair<uint32_t, uint32_t>> state_nodes_;  // node, member
  std::vector<uint32_t> next_;                              // per member
  std::vector<uint32_t> equal_;                             // node -> the first node with the same value
};
}  // namespace

void refine_state_classes(std::vector<State_member>& members, int max_rounds) {
  if (members.empty()) {
    return;
  }
  Term_table terms(members);
  size_t classes = 0;
  for (const auto& m : members) {
    classes = std::max(classes, m.cls + 1);
  }
  for (int round = 0; round < max_rounds; ++round) {
    terms.number(members);
    absl::flat_hash_map<std::pair<size_t, uint32_t>, size_t> split;
    for (size_t i = 0; i < members.size(); ++i) {
      members[i].cls = split.try_emplace({members[i].cls, terms.next_state(i)}, split.size()).first->second;
    }
    if (split.size() == classes) {
      break;
    }
    classes = split.size();
  }
}

absl::flat_hash_map<std::string, std::string> state_partners(std::vector<State_member> members) {
  refine_state_classes(members);
  absl::flat_hash_map<size_t, const std::string*> paired;
  for (const auto& m : members) {
    if (m.paired) {
      paired.try_emplace(m.cls, &m.key);
    }
  }
  absl::flat_hash_map<std::string, std::string> partners;
  for (const auto& m : members) {
    if (const auto it = paired.find(m.cls); !m.paired && it != paired.end()) {
      partners.emplace(m.key, *it->second);
    }
  }
  return partners;
}
}  // namespace livehd::lec
