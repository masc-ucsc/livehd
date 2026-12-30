// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "multirow.hpp"

#include <algorithm>
#include <cmath>
#include <span>
#include <tuple>
#include <utility>

#include "multirow_packer.hpp"
#include "pg_rails.hpp"
#include "require.hpp"
#include "row_occupancy.hpp"

namespace livehd::placement {
namespace {
namespace ph = physical;
using multirow_internal::first_core_y;
using multirow_internal::Packer;
using multirow_internal::Refusal;
using multirow_internal::start_refusal;
}  // namespace

void include_core_site(const ph::Technology& tech, const ph::Macro& m, std::string& base) {
  if (m.site.empty() || m.site == base || !m.klass.starts_with("CORE")) {
    return;
  }
  if (base.empty() || std::tie(tech.sites.at(m.site).height, m.site) < std::tie(tech.sites.at(base).height, base)) {
    base = m.site;
  }
}

size_t multirow_rows(const ph::Technology& tech, const ph::Macro& m, const std::string& base) {
  const auto site = tech.sites.find(ph::placement_site(tech, m, base));
  if (!m.klass.starts_with("CORE") || site == tech.sites.end()) {
    return 0;
  }
  const auto row = std::llround(site->second.height * tech.dbu), height = std::llround(m.height * tech.dbu);
  return row > 0 && height % row == 0 && height / row >= 2 ? size_t(height / row) : 0;
}

std::map<std::string, int64_t> first_core_rows(const ph::Floorplan& fp) {
  std::map<std::string, int64_t> origins;
  for (const auto& row : fp.rows) {
    const auto [it, added] = origins.try_emplace(row.site, row.y);
    it->second = std::min(it->second, row.y);
  }
  return origins;
}

std::optional<std::string> multirow_start_master(const ph::Technology& tech, const ph::Floorplan& fp, size_t start_row, const std::string& master,
                                                 const Multirow_options& options) {
  const auto& row = fp.rows.at(start_row);
  const auto& m = tech.macros.at(master);
  const auto k = multirow_rows(tech, m, fp);
  const auto& site_name = multirow_site(tech, m, fp);
  require(k != 0, "multirow start check needs a multi-row CORE master");
  const auto row_height = std::llround(tech.sites.at(site_name).height * tech.dbu);
  const auto offset = row.y - first_core_y(fp, options, site_name);
  if (row.site != site_name || offset % row_height != 0) {
    return std::nullopt;
  }
  // The orientations of the rows the span covers: the first row segment of
  // the site at each row above the start (a missing row refuses nothing here:
  // row availability is not checked).
  std::vector<ph::Orientation> orientations{row.orientation};
  for (size_t h = 1; h < k; ++h) {
    const auto above
        = std::find_if(fp.rows.begin(), fp.rows.end(), [&](const ph::Row& r) { return r.site == site_name && r.y == row.y + int64_t(h) * row_height; });
    if (above == fp.rows.end()) {
      orientations.clear();  // unknown span: rails are not judged
      break;
    }
    orientations.push_back(above->orientation);
  }
  const Pg_rail_model rails(tech, fp);
  Refusal refusal = Refusal::none;
  if (orientations.empty()) {
    for (const auto* candidate : {&master, &multirow_internal::rail_twin(options, master)}) {
      if (!candidate->empty() && start_refusal(tech.macros.at(*candidate), *candidate, k, offset / row_height, row.orientation, options) == Refusal::none) {
        return *candidate;
      }
    }
    return std::nullopt;
  }
  const auto* chosen = multirow_internal::start_master(tech, rails, master, k, size_t(offset / row_height), row.orientation, orientations, options, refusal);
  return chosen ? std::optional<std::string>{*chosen} : std::nullopt;
}

bool multirow_start_allowed(const ph::Technology& tech, const ph::Floorplan& fp, size_t start_row, const std::string& master, const Multirow_options& options) {
  return multirow_start_master(tech, fp, start_row, master, options) == master;
}

bool has_compatible_rows(const ph::Technology& tech, const ph::Floorplan& fp, const std::string& master, const Multirow_options& options) {
  const auto& m = tech.macros.at(master);
  const auto w = std::llround(m.width * fp.dbu), h = std::llround(m.height * fp.dbu);
  if (w <= 0 || h <= 0) {
    return false;
  }
  const auto k = multirow_rows(tech, m, fp);
  const auto& site_name = multirow_site(tech, m, fp);
  for (size_t i = 0; i < fp.rows.size(); ++i) {
    const auto& r = fp.rows[i];
    const auto site = tech.sites.find(r.site);
    if (site == tech.sites.end() || r.step <= 0 || w > r.count * r.step) {
      continue;
    }
    if (!k) {
      if (std::llround(site->second.height * fp.dbu) != h) {
        continue;
      }
      if (m.site.empty() || m.site == r.site) {
        if (w % r.step == 0 && ph::orientation_allowed(m, r.orientation)) {
          return true;
        }
      } else {
        int64_t x = r.x;
        for (const auto& [child, orientation] : site->second.row_pattern) {
          if (auto o = ph::row_site_at(tech, r, m, x, w, fp.dbu); o && ph::orientation_allowed(m, *o)) {
            return true;
          }
          x += std::llround(tech.sites.at(child).width * fp.dbu);
        }
      }
      continue;
    }
    if (site_name != r.site || w % r.step || !ph::orientation_allowed(m, r.orientation)) {
      continue;
    }
    // A cut row can have several segments. Intersect site intervals across the full span.
    std::vector<multirow_internal::Interval> slots{
        {r.x, r.x + r.count * r.step}
    };
    for (size_t j = 1; j < k && !slots.empty(); ++j) {
      const auto y = r.y + int64_t(j) * (h / int64_t(k));
      std::vector<multirow_internal::Interval> next;
      for (const auto& above : fp.rows) {
        if (above.y == y && above.site == r.site && above.step == r.step && (above.x - r.x) % r.step == 0) {
          next.emplace_back(above.x, above.x + above.count * r.step);
        }
      }
      std::sort(next.begin(), next.end());
      slots = multirow_internal::intersect(slots, next);
    }
    if (std::ranges::any_of(slots, [&](const auto& gap) { return gap.second - gap.first >= w; }) && multirow_start_allowed(tech, fp, i, master, options)) {
      return true;
    }
  }
  return false;
}

Multirow_report anchor_multirow_cells(const ph::Technology& tech, ph::Floorplan& fp, const Multirow_options& options) {
  multirow_internal::require_controls(tech, fp, options);
  std::vector<size_t> cells;
  for (size_t i = 0; i < fp.components.size(); ++i) {
    const auto& c = fp.components[i];
    const auto master = tech.macros.find(c.macro);
    require(master != tech.macros.end() && c.place.is_valid(), "multirow packing requires known masters and seeded cells");
    const auto k = multirow_rows(tech, master->second, fp);
    if (!k || frame_role(tech, c) != Frame_role::movable) {
      continue;
    }
    if (c.place.height != std::llround(master->second.height * tech.dbu) || ph::swaps_axes(c.place.orientation)) {
      throw std::invalid_argument("multirow cell footprint differs from its LEF rows: " + c.name);
    }
    cells.push_back(i);
  }
  if (cells.empty()) {
    return {};
  }
  std::sort(cells.begin(), cells.end(), [&](size_t a, size_t b) {
    const auto &ca = fp.components[a], &cb = fp.components[b];
    if (options.compact) {
      // Keep cells of the same height in shelves. Within each size, preserve
      // the global placement's spatial order instead of the instance names.
      return std::tie(cb.place.height, cb.place.width, ca.place.y, ca.place.x, a) < std::tie(ca.place.height, ca.place.width, cb.place.y, cb.place.x, b);
    }
    return std::tie(cb.place.width, ca.name, a) < std::tie(ca.place.width, cb.name, b);
  });
  if (!options.domains.empty()) {
    // Reserve held anchor sites before nearby movable anchors can claim them.
    std::stable_partition(cells.begin(), cells.end(), [&](size_t i) { return options.domains[i].hold; });
  }
  auto proposal = fp;
  Packer packer(tech, proposal, options);
  for (size_t cell : cells) {
    packer.anchor(cell);
  }
  fp = std::move(proposal);
  return std::move(packer.report);
}

void reserve_multirow_anchors(const ph::Technology& tech, ph::Floorplan& frame, size_t count) {
  for (auto& c : std::span(frame.components).first(count)) {
    if (c.place.status == ph::Status::PLACED && is_multirow_core(tech, tech.macros.at(c.macro), frame)) {
      c.place.status = ph::Status::FIXED;
    }
  }
}

// What the packer reads of a frame, with every multi-row cell on its sites. The nets of a large frame are not copied.
static ph::Floorplan anchored_cells(const ph::Technology& tech, const ph::Floorplan& placed) {
  ph::Floorplan frame;
  frame.dbu = placed.dbu;
  frame.die = placed.die;
  frame.rows = placed.rows;
  frame.components = placed.components;
  frame.blockages = placed.blockages;
  reserve_multirow_anchors(tech, frame, frame.components.size());
  return frame;
}

struct Multirow_exchange::State {
  ph::Floorplan frame;
  Multirow_options options;
  Packer packer;

  State(const ph::Technology& tech, const ph::Floorplan& placed, Multirow_options controls)
      : frame(anchored_cells(tech, placed)), options(std::move(controls)), packer(tech, frame, options) {}
};
Multirow_exchange::Multirow_exchange(const ph::Technology& tech, const ph::Floorplan& frame, Multirow_options options) {
  if (std::ranges::any_of(frame.components, [&](const auto& c) { return is_multirow_core(tech, tech.macros.at(c.macro), frame); })) {
    state_ = std::make_unique<State>(tech, frame, std::move(options));
  }
}
Multirow_exchange::~Multirow_exchange() = default;
Multirow_exchange::Multirow_exchange(Multirow_exchange&&) noexcept = default;

bool Multirow_exchange::allows(size_t component, const std::string& master) const {
  if (!state_) {
    return true;
  }
  const auto& [frame, options, packer] = *state_;
  const auto& tech = packer.tech;
  return !is_multirow_core(tech, tech.macros.at(frame.components.at(component).macro), frame) || state_->packer.fits_corner(component, master);
}

void release_multirow_anchors(ph::Floorplan& fp, const Multirow_report& report) {
  for (const auto& anchor : report.anchors) {
    if (anchor.component >= fp.components.size() || fp.components[anchor.component].place.status != ph::Status::FIXED) {
      throw std::invalid_argument("multirow anchor is no longer fixed");
    }
  }
  for (const auto& anchor : report.anchors) {
    fp.components[anchor.component].place.status = ph::Status::PLACED;
  }
}
}  // namespace livehd::placement
