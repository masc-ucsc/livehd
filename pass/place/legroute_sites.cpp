// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// The sites that the cells of a frame take in the gcells: the density limits of a global route.
#include <algorithm>
#include <cmath>
#include <set>

#include "legroute_internal.hpp"

namespace livehd::placement {
namespace lr {
Body cell_body(const physical::Macro& macro, const Ann_place& place, double dbu) {
  const bool swap = physical::swaps_axes(place.orientation);
  return {double(place.x), double(place.y), (swap ? macro.height : macro.width) * dbu, (swap ? macro.width : macro.height) * dbu};
}

bool takes_sites(const Design& d, size_t component) {
  const auto* macro = d.macro[component];
  const auto status = d.fp.components[component].place.status;
  return macro && macro->klass.starts_with("CORE") && status != physical::Status::FIXED && status != physical::Status::LOCKED;
}

double site_fill(double all, double repeaters, double free, double margin) { return std::max(free > 0 ? (all - repeaters) / free : 0., all / (free + margin)); }

std::optional<double> Site_use::density(const Grid& g, int tile, int reach) const {
  const bool open = g.placeable_sites[size_t(tile)] > 0;
  if (!open && std::min(margin[size_t(tile)], repeaters[size_t(tile)]) <= 0) {
    return {};
  }
  double all = 0, some = 0, free = 0, beside = 0;
  for (int c = std::max(0, g.col(tile) - reach); c <= std::min(g.cols - 1, g.col(tile) + reach); ++c) {
    for (int r = std::max(0, g.row(tile) - reach); r <= std::min(g.rows - 1, g.row(tile) + reach); ++r) {
      const auto t = size_t(g.tile(c, r));
      all += cells[t];
      some += repeaters[t];
      free += double(g.placeable_sites[t]);
      beside += margin[t];
    }
  }
  return open ? site_fill(all, some, free, beside) : all / (free + beside);
}

double clock_buffer_sites(const Design& d, const Grid& g) {
  const auto& proxy = d.tech.macros.at(d.opt.virtual_clock_master);
  return std::ceil(proxy.width * g.dbu / g.site) * std::max(1., std::round(proxy.height * g.dbu / g.row_h));
}

static bool uses_margins(const Grid& g, const physical::Component& c) { return !g.repeater_sites.empty() && gcell::placed_late(c.name.view()); }

Site_use site_use(const Design& d, const Grid& g, const Clock_charge& clock) {
  Site_use use{std::vector<bool>(d.fp.components.size(), false), std::vector<double>(g.size(), 0), std::vector<double>(g.size(), 0),
               std::vector<double>(g.size(), 0)};
  for (size_t t = 0; t < g.repeater_sites.size(); ++t) {
    use.margin[t] = double(g.repeater_sites[t] - g.placeable_sites[t]);
  }
  if (!clock.buffers.empty()) {
    const double sites = clock_buffer_sites(d, g);
    for (size_t t = 0; t < g.size(); ++t) {
      use.cells[t] += clock.buffers[t] * sites;
      use.repeaters[t] += clock.buffers[t] * sites;  // they may stand in the margins once they exist
    }
  }
  for (size_t c = 0; c < d.fp.components.size(); ++c) {
    if (!takes_sites(d, c)) {
      continue;
    }
    const auto& cell = d.fp.components[c];
    use.repeater[c] = uses_margins(g, cell);
    split_sites(g, cell_body(*d.macro[c], cell.place, d.fp.dbu), [&](int t, double sites) {
      use.cells[size_t(t)] += sites;
      if (use.repeater[c]) {
        use.repeaters[size_t(t)] += sites;
      }
    });
  }
  return use;
}
}  // namespace lr

struct Site_room::State {
  const physical::Technology& tech;
  lr::Grid grid;
  lr::Site_use use;

  void split(const physical::Component& cell, const std::function<void(int, double)>& visit) const {
    lr::split_sites(grid, lr::cell_body(tech.macros.at(cell.macro), cell.place, double(grid.dbu)), visit);
  }
  void charge(const physical::Component& cell, double sign) {
    const bool repeater = lr::uses_margins(grid, cell);
    split(cell, [&](int t, double sites) {
      use.cells[size_t(t)] += sign * sites;
      if (repeater) {
        use.repeaters[size_t(t)] += sign * sites;
      }
    });
  }
};

Site_room::Site_room(const physical::Technology& tech, physical::Floorplan& frame, const Legroute_options& options) {
  const auto design = lr::build_design(tech, frame, {}, options);
  auto grid = lr::build_grid(design, {});
  auto use = lr::site_use(design, grid, lr::planned_clock_charge(design, grid));
  state_ = std::make_unique<State>(tech, std::move(grid), std::move(use));
}
Site_room::~Site_room() = default;
Site_room::Site_room(Site_room&&) noexcept = default;

bool Site_room::fits(const physical::Component& was, const physical::Component& now) {
  const auto& g = state_->grid;
  std::set<int> tiles;  // whose windows change
  for (const auto* cell : {&was, &now}) {
    state_->split(*cell, [&](int t, double) {
      for (int c = std::max(0, g.col(t) - lr::kDensityReach); c <= std::min(g.cols - 1, g.col(t) + lr::kDensityReach); ++c) {
        for (int r = std::max(0, g.row(t) - lr::kDensityReach); r <= std::min(g.rows - 1, g.row(t) + lr::kDensityReach); ++r) {
          tiles.insert(g.tile(c, r));
        }
      }
    });
  }
  const auto densities = [&] {
    std::vector<double> found;
    for (const int t : tiles) {
      found.push_back(state_->use.density(g, t, lr::kDensityReach).value_or(0));
    }
    return found;
  };
  const auto before = densities();
  change(was, now);
  const auto after = densities();
  change(now, was);
  constexpr double rounding = 1e-9;
  return std::ranges::equal(after, before, [&](double a, double b) { return a <= std::max(1., b + rounding); });
}

std::optional<double> Site_room::fill(double x, double y) const {
  const auto& g = state_->grid;
  const int t = g.tile_of(x, y);
  return g.placeable_sites[size_t(t)] > 0 ? state_->use.density(g, t, lr::kDensityReach) : std::nullopt;
}

void Site_room::change(const physical::Component& was, const physical::Component& now) {
  state_->charge(was, -1);
  state_->charge(now, 1);
}
}  // namespace livehd::placement
