// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <tuple>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "backrequest.hpp"

namespace livehd::bsyn {
// Forms of a window function with more leaves or more cells than Cell_choices lists: up to nine leaves, and as many
// cells as asked for. The function is split on its exact truth table, with no search over netlists:
//  - one cell, wide AND/OR groups included, with inverters where a leaf or the output has the other phase,
//  - f = h(g(A), rest) for every set A of leaves that f reads through one signal,
//  - the latest leaf as the select between, or the enable of, the two functions the others leave.
// A form is dropped when another one is no larger and no slower from any leaf. Its output cell counts at the load that the
// form has to drive, with its best strength there, the cells inside at the reference load of the library.
// Drive strengths and the order of equivalent pins stay open for the path selection (backpath.hpp).
// It keeps what it found: the paths of a round and the rounds after it ask for the same functions again. Any number of
// callers may use one object at a time, and what one finds does not depend on what the others asked for.
class Deep_forms {
public:
  // `check`, or LHD_BSYN_CHECK=1, compares the price of every split with that of its cells and throws std::logic_error if they differ.
  Deep_forms(const Cell_choices& choices, const tmap::Match_library& library, unsigned gates, bool check = false);
  // `truth` and `high` as in Request. `order` lists the leaves by arrival, earliest first: among leaves the function
  // cannot tell apart the early ones go deeper. An input below `leaves` is a leaf, the others are earlier steps. The
  // last step is the root. The output drives `load` fF. Only forms of less area than `below` at the smallest strengths: a
  // caller that looks for a smaller form alone gets it in a fraction of the time.
  std::vector<std::vector<Step>> forms(uint64_t truth, std::span<const uint64_t> high, std::span<const unsigned> order, float load = 0,
                                       double below = std::numeric_limits<double>::infinity());
  // Forgets the functions when there are too many. No other call may run.
  void trim();

private:
  using Table = std::array<uint64_t, 8>;
  struct Sub {
    std::vector<Step> steps;
    unsigned out = 0;
    double area = 0;
    std::array<float, (tmap::kMaxGatePins + 4) / 4 * 4> depth{};  // from each leaf to the output, zero beyond the leaves
    // A split in the front of a search has no steps yet, but the parts to join and the leaves of the inner one: most are beaten
    // before the search ends. settle() joins the others.
    const Sub *root = nullptr, *inner = nullptr;
    unsigned inside = 0;
  };
  using Subs = std::vector<Sub>;
  // An area bound in steps of an inverter. It belongs to the key of what was found under it, and a finer one would seldom
  // meet the same key again.
  using Bound = uint16_t;
  static constexpr Bound unbounded = ~Bound{0};
  double limit(Bound bound) const;                // the area a form has to stay below
  Bound bounded(double area) const;               // rounded up
  Bound without(Bound bound, double area) const;  // what a part of that area leaves for the rest
  // What the output drives, in doublings of the load a cell is priced at. The cells inside a form drive pins.
  using Drive = uint8_t;
  static constexpr Drive drives = 8;
  Drive drive_of(float load) const;
  const Cell_choices& choices;
  const tmap::Match_library& lib;
  const unsigned gates;
  const bool check;
  // The functions solved so far, for every caller. An entry never changes and stays where it is until trim().
  enum Kind : uint8_t { cell, direct, direct_select, whole, whole_select };
  using Key = std::tuple<Table, uint8_t, Kind, Bound, Drive>;
  struct Shard {
    std::mutex guard;
    absl::flat_hash_map<Key, std::unique_ptr<const Subs>> found;
  };
  std::unique_ptr<std::array<Shard, 64>> memo;
  using Delays = std::array<float, tmap::kMaxGatePins>;
  std::array<std::vector<Delays>, drives> driving;     // per gate, at each load: the delays of its best strength there
  std::array<double, tmap::kMaxGatePins + 1> least{};  // no cells of less area read so many signals

  template <typename Solve>
  const Subs& known(const Table& f, unsigned n, Kind kind, Bound bound, Drive drive, const Solve& solve);
  const Subs& one(const Table& f, unsigned n, Drive drive = 0);
  const Subs& rooted(const Table& f, unsigned n, bool select, Bound bound, Drive drive);  // without an inverter behind the root
  const Subs& solve(const Table& f, unsigned n, bool select, Bound bound, Drive drive = 0);
  void single(const Table& f, unsigned n, Drive drive, Subs& out) const;
  void split(const Table& f, unsigned n, Bound bound, Drive drive, Subs& out);
  void late(const Table& f, unsigned n, Bound bound, Drive drive, Subs& out);
  void offer(Subs& front, Sub sub, unsigned n, Drive drive) const;
  // Offers the root with the inner function on one of its leaves. Most lose on their area and depth alone, which follow
  // from the two parts. With `inside`, the mask of the inner leaves, the parts outlive the front and are joined by settle().
  void offer(Subs& front, const Sub& root, std::span<const unsigned> root_leaves, unsigned hole, const Sub& inner, std::span<const unsigned> inner_leaves,
             unsigned n, Drive drive, unsigned inside = 0) const;
  void settle(Subs& front, unsigned n) const;
  void thin(Subs& front) const;
  void price(Sub& sub, unsigned n, Drive drive) const;
  Sub join(const Sub& root, std::span<const unsigned> root_leaves, unsigned hole, const Sub& inner, std::span<const unsigned> inner_leaves, unsigned n) const;
};
}  // namespace livehd::bsyn
