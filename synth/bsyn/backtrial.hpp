// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <functional>
#include <memory>
#include <mutex>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "backedit.hpp"
#include "core/worker_pool.hpp"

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
  // The same session on a copy of the netlist of `from` and an engine over it. No session that shares the graph may
  // read it without `graph`.
  Trial_session(const Trial_session& from, const fast::Netlist& netlist, fast::Engine& engine, std::mutex& graph);
  ~Trial_session();
  // From here on other sessions read the graph too.
  void share(std::mutex& graph) { graph_ = &graph; }
  Trial_session(const Trial_session&) = delete;
  Trial_session& operator=(const Trial_session&) = delete;

  size_t mark();
  // Install the members at `revision`, revision + 1, ... as backedit's install
  // does. False: the session cannot patch them and is back at the last mark.
  bool apply(const Edit& lead, std::span<const Edit> others, unsigned revision);
  void undo(size_t to);
  // The edits applied so far stay until the session ends: every earlier mark is void. The timer then keeps one old
  // value per changed one, however many kept edits changed it.
  void keep();
  Result result();
  // No endpoint falls below what accept() lets it trade.
  bool protects(const Result& next);
  // The nets of the cells added since the last mark stay within their slew, capacitance and fanout limits, or no further
  // beyond them than the bound graph is there. No net gets readers in other colors that the export check would refuse.
  bool within_limits();

private:
  struct Added {
    uint32_t cell, context;
    uint32_t root;  // the cell of the bound graph whose color it joins
    unsigned owner;
    std::string name;
  };
  struct Floor {
    size_t place;  // of the endpoint in the engine
    const Endpoint *seed, *current;
  };
  // How far a net is beyond its electrical limits: how often its pins break one, and the worst of them.
  struct Excess {
    unsigned count = 0;
    float worst = 0;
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
  // The window over these cells, null when read_cut refuses it. The graph does not change while a session lives.
  const Cut* window(const Edit& edit, const std::vector<uint32_t>& members);
  bool removed(uint32_t cell) const { return gone_set_.contains(cell); }
  // More readers in other colors than the crossing rule allows.
  bool crowded(uint32_t net) const;
  void begin();
  // What the graph says, read once for all the sessions on it.
  using Names = absl::flat_hash_map<std::string_view, std::vector<uint32_t>>;
  struct Read {
    std::mutex guard;
    absl::flat_hash_map<std::string, std::shared_ptr<const Names>> names;
    absl::flat_hash_map<std::vector<uint32_t>, std::shared_ptr<const Cut>> cuts;
  };

  Timer& timer_;
  const fast::Bound_graph& b_;
  const fast::Netlist& nl_;
  fast::Engine& engine_;
  fast::Star_estimate star_;
  const Score &seed_, &current_;
  std::vector<uint32_t> type_;                                       // timing type per library gate
  absl::flat_hash_map<std::string, std::vector<uint32_t>> modules_;  // cells by definition name
  absl::flat_hash_map<std::string, std::shared_ptr<const Names>> names_;
  absl::flat_hash_map<std::vector<uint32_t>, std::shared_ptr<const Cut>> cuts_;
  std::shared_ptr<Read> read_;
  std::shared_ptr<const std::vector<Floor>> floors_;     // by place
  std::shared_ptr<const fast::Engine::Setup_guards> guards_;
  std::shared_ptr<const std::vector<uint32_t>> limits_;  // readers per net of the graph. Null: nets over them are trees.
  std::shared_ptr<const absl::flat_hash_map<uint32_t, Excess>> over_;                // for each pin of such a net of the graph
  std::shared_ptr<const absl::flat_hash_map<uint32_t, Timer::Crossing>> crossings_;  // null outside the cell rounds
  std::vector<Added> added_;
  std::vector<uint32_t> gone_;
  absl::flat_hash_set<uint32_t> gone_set_;
  std::vector<Saved> saved_;
  double area_ = 0;  // standard cells
  size_t start_ = 0;
  size_t kept_ = 0;  // journal entries after the last keep() that dropped some
  bool copy_ = false;  // of another session: its engine ends with it, and nobody takes the kept edits back
  std::mutex* graph_ = nullptr;
};

// Of `lanes`, those that fit: each one after the first takes `size` bytes of the room.
size_t lanes_within(size_t lanes, uint64_t size, uint64_t room);

// The same trials on several threads. Every lane holds the state of the session it was made from: a trial undoes
// itself, and the caller repeats a kept edit on all lanes. The result of a trial depends on neither the lane nor the
// trials before it.
class Trial_pool {
public:
  // At most `threads` lanes, and those that fit in the memory for parallel work. One whose timing is not exactly that of the
  // timer is dropped.
  Trial_pool(Timer& timer, const Score& seed, const Score& current, size_t threads);
  Trial_pool(const Trial_pool&) = delete;
  Trial_pool& operator=(const Trial_pool&) = delete;
  [[nodiscard]] size_t lanes() const { return used_; }
  // Go on with the first `lanes` only. The others miss the edits kept from here on, so there is no way back.
  void narrow(size_t lanes);
  Trial_session& front() { return *lanes_.front().session; }
  // work(session, i) for every i < count, each on one lane.
  void each(size_t count, const std::function<void(Trial_session&, size_t)>& work);
  // work(session) on every lane.
  void all(const std::function<void(Trial_session&)>& work);

private:
  struct Lane {
    std::unique_ptr<fast::Netlist> netlist;  // null: the timer's
    std::unique_ptr<fast::Engine> engine;
    std::unique_ptr<Trial_session> session;
  };
  std::mutex graph_;
  std::vector<Lane> lanes_;
  size_t used_ = 0;
  Worker_crew crew_;
};
}  // namespace livehd::bsyn
