// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "backedit.hpp"

namespace livehd::bsyn {
// Time edits on the graph the timer holds without binding it again. Every
// occurrence of the edited color is patched in the timed netlist, and the
// engine propagates from the patched pins only while a value changes: an edit
// costs its own cone, not the design. The wires of the nets an edit does not
// touch keep the spacing of the bound graph.
//
// Setup only. A trial orders and combines proposals. The graph with the chosen
// edits is bound and timed in full before it is published.
class Trial_session {
public:
  struct Result {
    float worst, total;
    double area;
  };
  // `current` and `seed` supply the endpoint floors accept() will use.
  Trial_session(Timer& timer, const Score& seed, const Score& current);
  ~Trial_session();
  Trial_session(const Trial_session&) = delete;
  Trial_session& operator=(const Trial_session&) = delete;

  size_t mark();
  // Install the members at `revision`, revision + 1, ... as backedit's install
  // does. False: the session cannot patch them and is back at the last mark.
  bool apply(const Edit& lead, std::span<const Edit> others, unsigned revision);
  void undo(size_t to);
  Result result();
  // No endpoint falls below what accept() lets it trade.
  bool protects(const Result& next);

private:
  struct Added {
    uint32_t cell, context;
    unsigned owner;
    std::string name;
  };
  struct Floor {
    uint32_t pin;
    const Endpoint *seed, *current;
  };
  struct Saved {
    size_t mark, added, gone;
    double area;
  };
  bool place(const Edit& edit, unsigned revision);
  bool place(const Edit& edit, const Cut& cut, uint32_t root, unsigned revision);
  void connect(uint32_t driver, std::vector<uint32_t> sinks);
  uint32_t find(const std::string& module, std::string_view name, uint32_t context);
  const std::vector<uint32_t>* named(const std::string& module, std::string_view name);
  bool removed(uint32_t cell) const { return gone_set_.contains(cell); }

  Timer& timer_;
  const fast::Bound_graph& b_;
  const fast::Netlist& nl_;
  fast::Engine& engine_;
  fast::Star_estimate star_;
  const Score &seed_, &current_;
  std::vector<uint32_t> type_;                                       // timing type per library gate
  absl::flat_hash_map<std::string, std::vector<uint32_t>> modules_;  // cells by definition name
  absl::flat_hash_map<std::string, absl::flat_hash_map<std::string_view, std::vector<uint32_t>>> names_;
  std::vector<Floor> floors_;
  std::vector<Added> added_;
  std::vector<uint32_t> gone_;
  absl::flat_hash_set<uint32_t> gone_set_;
  std::vector<Saved> saved_;
  double area_ = 0;  // standard cells
  size_t start_ = 0;
};
}  // namespace livehd::bsyn
