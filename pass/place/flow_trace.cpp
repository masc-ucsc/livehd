// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "flow_trace.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <utility>

namespace livehd::placement::flow_trace {
namespace {
// The categories in flow order (resume skips the ones before the resumed one).
constexpr std::string_view kOrder[] = {"fp_plan", "macro_plan", "final_plan", "global_router", "detail_router", "signoff"};
int rank(std::string_view category) {
  const auto* it = std::find(std::begin(kOrder), std::end(kOrder), category);
  return it == std::end(kOrder) ? -1 : static_cast<int>(it - std::begin(kOrder));
}
struct Open {
  std::mutex mu;  // current: a worker may name a step while the main thread moves on
  std::string current;
  int floor = -1;  // after resume: the rank of the resumed category; earlier ones are not entered again
  bench::Scope scope;
  std::function<void(std::string_view)> hook;
  bool stages = false;
};
Open& open() {
  static auto* o = new Open;  // never destroyed: a phase may end after main returned
  return *o;
}
}  // namespace

void enter(std::string_view category) {
  auto& o = open();
  {
    std::lock_guard lock(o.mu);
    if (o.current == category) {
      return;
    }
    if (o.floor >= 0) {
      const int r = rank(category);
      if (r >= 0 && r < o.floor) {
        return;  // a restart already holds this category's phases
      }
      o.floor = -1;
    }
    o.current.assign(category);
  }
  if (o.hook) {
    o.hook(category);
    return;
  }
  o.scope.end();
  o.scope.begin_phase(category);
}

void resume(std::string_view category) {
  if (category.empty()) {
    return;
  }
  auto& o = open();
  {
    std::lock_guard lock(o.mu);
    o.current.assign(category);
    o.floor = rank(category);
  }
  if (o.hook) {
    o.hook(category);
    return;
  }
  o.scope.end();
  o.scope.begin_phase(category);
}

void leave() {
  auto& o = open();
  {
    std::lock_guard lock(o.mu);
    o.floor = -1;
    if (o.current.empty()) {
      return;
    }
    o.current.clear();
  }
  if (o.hook) {
    o.hook({});
    return;
  }
  o.scope.end();
}

void set_hook(std::function<void(std::string_view)> hook) {
  auto& o = open();
  o.scope.end();
  o.hook = std::move(hook);
}

Stages::Stages(bool own) : previous_(std::exchange(open().stages, own)) {}
Stages::~Stages() { open().stages = previous_; }

void stage(std::string_view category) {
  if (open().stages) {
    enter(category);
  }
}

std::string current() {
  auto& o = open();
  std::lock_guard lock(o.mu);
  return o.current;
}

std::string name(std::string_view step) {
  auto category = current();
  if (category.empty()) {
    return std::string(step);
  }
  category += '.';
  category += step;
  return category;
}

Step::Step(std::string_view step) {
  if (bench::on()) {
    scope_.begin_phase(name(step));
  }
}

void dreamplace_parts(uint64_t start_ns, uint64_t end_ns, double legalize_macros_s, double legalize_cells_s, double detail_s) noexcept {
  try {
    const auto base = name("dreamplace.");
    const auto ns = [](double s) { return std::isfinite(s) && s > 0 ? static_cast<uint64_t>(s * 1e9) : uint64_t{0}; };
    // DREAMPlace runs them in this order, at the end of the call
    uint64_t at = end_ns;
    const auto part = [&](const char* what, uint64_t dur) {
      const auto from = std::max(start_ns, at > dur ? at - dur : start_ns);
      bench::slice("place", base + what, from, at);
      at = from;
    };
    part("detail", ns(detail_s));
    part("legalize_cells", ns(legalize_cells_s));
    part("legalize_macros", ns(legalize_macros_s));
    part("gp", at - start_ns);
  } catch (...) {  // NOLINT(bugprone-empty-catch) -- a lost slice must never fail the placement it describes
  }
}

}  // namespace livehd::placement::flow_trace
