// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <tuple>
#include <vector>

#include "backrequest.hpp"

namespace livehd::bsyn {
// Forms of a window function with more leaves or more cells than Cell_choices lists: up to nine leaves, and as many
// cells as asked for. The function is split on its exact truth table, with no search over netlists:
//  - one cell, wide AND/OR groups included, with inverters where a leaf or the output has the other phase,
//  - f = h(g(A), rest) for every set A of leaves that f reads through one signal,
//  - the latest leaf as the select between, or the enable of, the two functions the others leave.
// A form is dropped when another one is no larger and no slower from any leaf, at the reference load of the library.
// Drive strengths and the order of equivalent pins stay open for the path selection (backpath.hpp).
// It keeps what it found. Not for concurrent callers: give each its own copy, which shares the finished windows.
class Deep_forms {
public:
  Deep_forms(const Cell_choices& choices, const tmap::Match_library& library, unsigned gates);
  // `truth` and `high` as in Request. `order` lists the leaves by arrival, earliest first: among leaves the function
  // cannot tell apart the early ones go deeper. An input below `leaves` is a leaf, the others are earlier steps. The
  // last step is the root.
  std::vector<std::vector<Step>> forms(uint64_t truth, std::span<const uint64_t> high, std::span<const unsigned> order);

private:
  using Table = std::array<uint64_t, 8>;
  struct Sub {
    std::vector<Step> steps;
    unsigned out = 0;
    double area = 0;
    std::array<float, tmap::kMaxGatePins + 1> depth{};  // from each leaf to the output
  };
  using Subs = std::vector<Sub>;
  const Cell_choices& choices;
  const tmap::Match_library& lib;
  const unsigned gates;
  using Key = std::tuple<Table, unsigned, bool>;
  std::map<Key, Subs> memo, direct;
  std::map<std::pair<Table, unsigned>, Subs> cells;  // one cell and inverters
  // Finished windows, for every copy of this object: the paths of a round and the rounds after it ask for them again.
  struct Shared {
    std::mutex guard;
    std::map<std::pair<Table, unsigned>, Subs> forms;
  };
  std::shared_ptr<Shared> shared;

  const Subs& one(const Table& f, unsigned n);
  const Subs& rooted(const Table& f, unsigned n, bool select);  // without an inverter behind the root
  const Subs& solve(const Table& f, unsigned n, bool select);
  void single(const Table& f, unsigned n, Subs& out) const;
  void split(const Table& f, unsigned n, Subs& out);
  void late(const Table& f, unsigned n, Subs& out);
  void offer(Subs& front, Sub sub, unsigned n) const;
  // Offers the root with the inner function on one of its leaves. Most lose on their area and depth alone, which follow
  // from the two parts.
  void offer(Subs& front, const Sub& root, std::span<const unsigned> root_leaves, unsigned hole, const Sub& inner, std::span<const unsigned> inner_leaves,
             unsigned n) const;
  void thin(Subs& front, unsigned n) const;
  void price(Sub& sub, unsigned n) const;
  Sub join(const Sub& root, std::span<const unsigned> root_leaves, unsigned hole, const Sub& inner, std::span<const unsigned> inner_leaves, unsigned n) const;
};
}  // namespace livehd::bsyn
