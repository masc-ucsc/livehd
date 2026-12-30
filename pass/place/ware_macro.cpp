// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "ware_macro.hpp"

#include <ranges>

#include "place_internal.hpp"

namespace livehd::placement::place_impl {
namespace {
// A temporary macro encloses the LEF footprints. Pack by word
// and bit into near-square shelves, giving the last cell its real width.
struct Bank {
  std::vector<int> members;
  double area = 0, width = 0, height = 0;
  double x = 0, y = 0;
  bool storage = false, constrained = false;
  std::optional<dp::PositionBox> bounds;
};

struct Offset {
  double x = 0, y = 0;
};

bool pack(Bank& b, const View& v, std::vector<Offset>& at) {
  const auto& d = v.design;
  if (b.constrained || b.members.size() < 2) {
    return false;
  }
  std::stable_sort(b.members.begin(), b.members.end(),
                   [&](int i, int j) { return v.cells[i].node.attr(attrs::ware_slot).get() < v.cells[j].node.attr(attrs::ware_slot).get(); });
  for (int i : b.members) {
    double a = d.node_size_x[i] * d.node_size_y[i];
    b.area += a;
    b.x += a * (d.node_x[i] + d.node_size_x[i] / 2);
    b.y += a * (d.node_y[i] + d.node_size_y[i] / 2);
  }
  const auto target = std::sqrt(b.area);
  double x = 0, y = 0, row = 0;
  for (int i : b.members) {
    const double w = d.node_size_x[i], h = d.node_size_y[i];
    if (x && x + w > target) {
      x = 0;
      y += row;
      row = 0;
    }
    at[i] = {x, y};
    x += w;
    row = std::max(row, h);
    b.width = std::max(b.width, x);
  }
  b.height = y + row;
  const auto& l = d.layout;
  double xl = l.xl, yl = l.yl, xh = l.xh - b.width, yh = l.yh - b.height;
  if (!d.node_boxes.empty()) {
    for (int i : b.members) {
      const auto& box = d.node_boxes[i];
      xl = std::max(xl, box.xl - at[i].x);
      yl = std::max(yl, box.yl - at[i].y);
      xh = std::min(xh, box.xh - at[i].x);
      yh = std::min(yh, box.yh - at[i].y);
    }
  }
  if (xl > xh || yl > yh) {
    for (int i : b.members) {
      at[i] = {};
    }
    return false;
  }
  b.bounds = dp::PositionBox{xl, yl, xh, yh};
  b.x = std::clamp(b.x / b.area - b.width / 2, xl, xh);
  b.y = std::clamp(b.y / b.area - b.height / 2, yl, yh);
  return true;
}
double nearest(std::vector<std::pair<double, double>>& intervals, double at, double lo, double hi, double origin, double pitch) {
  std::ranges::sort(intervals);
  double right = at, left = at;
  for (const auto& [a, b] : intervals) {
    if (a < right && right < b) {
      right = origin + std::ceil((b - origin) / pitch) * pitch;
    }
  }
  for (const auto& [a, b] : std::views::reverse(intervals)) {
    if (a < left && left < b) {
      left = origin + std::floor((a - origin) / pitch) * pitch;
    }
  }
  if (left >= lo && (right > hi || at - left <= right - at)) {
    return left;
  }
  return right <= hi ? right : std::numeric_limits<double>::infinity();
}

struct Block {
  int id;
  double width, height, hx, hy;
};

// With pinned banks a full-width row may not exist. The set of blocked
// x intervals changes only at obstacle edges. Try those rows and the GP
// row, nearest first, stopping when vertical displacement alone loses.
bool seed_between_anchors(const dp::Design& frame, const std::vector<Block>& blocks, std::vector<dp::PositionBox>& obstacles, std::vector<double>& x,
                          std::vector<double>& y) {
  const auto& l = frame.layout;
  const auto ceil_x = [&](double p) { return l.xl + std::ceil((p - l.xl) / l.site_width) * l.site_width; };
  const auto floor_x = [&](double p) { return l.xl + std::floor((p - l.xl) / l.site_width) * l.site_width; };
  const auto ceil_y = [&](double p) { return l.yl + std::ceil((p - l.yl) / l.row_height) * l.row_height; };
  const auto floor_y = [&](double p) { return l.yl + std::floor((p - l.yl) / l.row_height) * l.row_height; };
  std::vector<double> rows;
  std::vector<std::pair<double, double>> blocked;
  for (const auto& b : blocks) {
    double xl = l.xl, xh = floor_x(l.xh - b.width), yl = l.yl, yh = floor_y(l.yh - b.height);
    if (!frame.node_boxes.empty()) {
      const auto& box = frame.node_boxes[b.id];
      xl = std::max(xl, ceil_x(box.xl - b.hx));
      xh = std::min(xh, floor_x(box.xh - b.hx));
      yl = std::max(yl, ceil_y(box.yl - b.hy));
      yh = std::min(yh, floor_y(box.yh - b.hy));
    }
    if (xl > xh || yl > yh) {
      return false;
    }
    const auto gx = std::clamp(floor_x(x[b.id] - b.hx + l.site_width / 2), xl, xh);
    const auto gy = std::clamp(floor_y(y[b.id] - b.hy + l.row_height / 2), yl, yh);
    rows.clear();
    rows.push_back(gy);
    for (const auto& r : obstacles) {
      const auto above = ceil_y(r.yh), below = floor_y(r.yl - b.height);
      if (above > gy && above <= yh) {
        rows.push_back(above);
      }
      if (below < gy && below >= yl) {
        rows.push_back(below);
      }
    }
    std::ranges::sort(rows, {}, [&](double row) { return std::pair{std::abs(row - gy), row}; });
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    double best = std::numeric_limits<double>::infinity();
    for (const auto row : rows) {
      if (std::abs(row - gy) >= best) {
        break;
      }
      blocked.clear();
      for (const auto& r : obstacles) {
        if (row < r.yh && row + b.height > r.yl) {
          blocked.emplace_back(r.xl - b.width, r.xh);
        }
      }
      const double left = nearest(blocked, gx, xl, xh, l.xl, l.site_width);
      const double cost = std::abs(row - gy) + std::abs(left - gx);
      if (cost < best) {
        best = cost;
        x[b.id] = left + b.hx;
        y[b.id] = row + b.hy;
      }
    }
    if (!std::isfinite(best)) {
      return false;
    }
    const auto left = x[b.id] - b.hx, bottom = y[b.id] - b.hy;
    obstacles.push_back({left, bottom, left + b.width, bottom + b.height});
  }
  return true;
}
}  // namespace

bool seed_macro_rows(dp::Design& frame) {
  const auto& l = frame.layout;
  std::vector<dp::PositionBox> obstacles;
  std::vector<Block> blocks;
  const auto up = [](double value, double pitch) { return std::ceil(value / pitch - 1e-9) * pitch; };
  for (int i = 0; i < int(frame.node_x.size()); ++i) {
    if ((!frame.legalization_fixed(i) && !frame.node_macro[i]) || frame.placement_mask(i) == dp::PlacementMask::soft || frame.node_size_x[i] <= 0
        || frame.node_size_y[i] <= 0) {
      continue;
    }
    const double hx = frame.node_halo_x.empty() ? 0 : up(frame.node_halo_x[i], l.site_width);
    const double hy = frame.node_halo_y.empty() ? 0 : up(frame.node_halo_y[i], l.row_height);
    if (frame.legalization_fixed(i)) {
      obstacles.push_back(
          {frame.node_x[i] - hx, frame.node_y[i] - hy, frame.node_x[i] + frame.node_size_x[i] + hx, frame.node_y[i] + frame.node_size_y[i] + hy});
      continue;
    }
    const double w = up(frame.node_size_x[i], l.site_width) + 2 * hx;
    const double h = up(frame.node_size_y[i], l.row_height) + 2 * hy;
    if (w > l.xh - l.xl) {
      return false;
    }
    blocks.push_back({i, w, h, hx, hy});
  }
  if (blocks.empty() || dp::macros_are_legal(frame)) {
    return false;
  }
  // Group equal-height blocks by their GP ordinate. Order the rows
  // by their mean ordinate and restore horizontal order within each.
  std::ranges::stable_sort(
      blocks, [&](const Block& a, const Block& b) { return a.height != b.height ? a.height > b.height : frame.node_y[a.id] < frame.node_y[b.id]; });
  auto x = frame.node_x, y = frame.node_y;
  if (!obstacles.empty()) {
    if (!seed_between_anchors(frame, blocks, obstacles, x, y)) {
      return false;
    }
  } else {
    struct Row {
      double height, used = 0, center = 0;
      std::vector<Block> members{};
    };
    std::vector<Row> rows;
    double total = 0;
    for (const auto& b : blocks) {
      if (rows.empty() || rows.back().used + b.width > l.xh - l.xl) {
        total += b.height;
        if (total > l.yh - l.yl) {
          return false;
        }
        rows.push_back({b.height});
      }
      auto& row = rows.back();
      row.used += b.width;
      row.members.push_back(b);
      row.center += (frame.node_y[b.id] - row.center) / row.members.size();
    }
    std::ranges::stable_sort(rows, {}, &Row::center);
    const auto gap = [](double space, size_t count, double pitch) { return std::floor(space / (count + 1) / pitch) * pitch; };
    const double dy = gap(l.yh - l.yl - total, rows.size(), l.row_height);
    double bottom = l.yl + dy;
    for (auto& row : rows) {
      std::ranges::stable_sort(row.members, [&](const Block& a, const Block& b) { return x[a.id] < x[b.id]; });
      const double dx = gap(l.xh - l.xl - row.used, row.members.size(), l.site_width);
      double left = l.xl + dx;
      for (const auto& b : row.members) {
        x[b.id] = left + b.hx;
        y[b.id] = bottom + b.hy;
        if (!frame.node_boxes.empty()) {
          const auto& box = frame.node_boxes[b.id];
          if (x[b.id] < box.xl || x[b.id] > box.xh || y[b.id] < box.yl || y[b.id] > box.yh) {
            return false;
          }
        }
        left += b.width + dx;
      }
      bottom += row.height + dy;
    }
  }
  frame.node_x.swap(x);
  frame.node_y.swap(y);
  if (dp::macros_are_legal(frame)) {
    return true;
  }
  frame.node_x.swap(x);
  frame.node_y.swap(y);
  return false;
}

bool clear_ware_overlaps(dp::Design& frame) {
  const auto& l = frame.layout;
  auto x = frame.node_x;
  auto y = frame.node_y;
  // Track alignment moves a fixed anchor by a fraction of a placement
  // site. Try the nearest free origin on the same row or column first.
  for (int i = 0; i < frame.num_movable; ++i) {
    const auto w = frame.node_size_x[i], h = frame.node_size_y[i];
    const auto box = frame.node_boxes.empty() ? dp::PositionBox{l.xl, l.yl, l.xh - w, l.yh - h} : frame.node_boxes[i];
    std::vector<std::pair<double, double>> blocked_x, blocked_y;
    bool overlap = false;
    for (size_t j = 0; j < x.size(); ++j) {
      if (j == size_t(i) || !frame.node_size_x[j] || !frame.node_size_y[j] || frame.placement_mask(j) == dp::PlacementMask::soft) {
        continue;
      }
      const auto hx = frame.node_halo_x.empty() ? 0 : std::ceil(frame.node_halo_x[j] / l.site_width) * l.site_width;
      const auto hy = frame.node_halo_y.empty() ? 0 : std::ceil(frame.node_halo_y[j] / l.row_height) * l.row_height;
      const double xl = x[j] - hx - w, xh = x[j] + frame.node_size_x[j] + hx;
      const double yl = y[j] - hy - h, yh = y[j] + frame.node_size_y[j] + hy;
      const bool in_x = x[i] > xl && x[i]<xh, in_y = y[i]> yl && y[i] < yh;
      if (in_y) {
        blocked_x.emplace_back(xl, xh);
      }
      if (in_x) {
        blocked_y.emplace_back(yl, yh);
      }
      overlap |= in_x && in_y;
    }
    if (!overlap) {
      continue;
    }
    const auto nx = nearest(blocked_x, x[i], std::max(l.xl, box.xl), std::min(l.xh - w, box.xh), l.xl, l.site_width);
    const auto ny = nearest(blocked_y, y[i], std::max(l.yl, box.yl), std::min(l.yh - h, box.yh), l.yl, l.row_height);
    if (!std::isfinite(nx) && !std::isfinite(ny)) {
      return false;
    }
    if (std::abs(nx - x[i]) <= std::abs(ny - y[i])) {
      x[i] = nx;
    } else {
      y[i] = ny;
    }
  }
  x.swap(frame.node_x);
  y.swap(frame.node_y);
  if (dp::macros_are_legal(frame)) {
    return true;
  }
  x.swap(frame.node_x);
  y.swap(frame.node_y);
  return false;
}

std::optional<dp::Result> place_ware_macros(View& v, const dp::Options& control, const Options& options) {
  v.ware_macros.clear();
  auto& d = v.design;
  // A topology-changing or interactive callback needs live cell identities.
  // Leave that solve on its ordinary full representation.
  if (control.magnet.enabled || control.macro_pull_update || control.movable_update || control.interact || control.macro_motion_observer || control.trial_timing
      || control.route_external || control.route_physical_snapshot || !d.cohesion_groups.empty() || !d.centroid_groups.empty() || !d.order_edges.empty()
      || !d.density_reservations.empty() || (control.legalize && !control.macro_only_legalize)) {
    diag::stat("pass.place", "ware-macro", "progress").msg("kept individual WARE cells for constrained macro planning").emit();
    return {};
  }
  std::map<std::string_view, Bank> banks;
  for (int i = 0; i < int(v.cells.size()); ++i) {
    const auto& cell = v.cells[i];
    if (cell.node.is_invalid() || !cell.node.attr(attrs::ware_slot).has()) {
      continue;
    }
    const auto name = cell.name.view();
    const auto pos = name.find_last_of("./");
    auto& b = banks[name.substr(0, pos == name.npos ? 0 : pos)];
    b.constrained |= d.legalization_fixed(i) || d.node_macro[i];
    b.members.push_back(i);
    b.storage |= name.substr(pos == name.npos ? 0 : pos + 1).starts_with("_mem[");
  }
  if (banks.empty()) {
    return {};
  }
  const size_t n = d.node_x.size();
  std::vector<Offset> at(n);
  std::vector<int> owner(n);
  std::iota(owner.begin(), owner.end(), 0);
  size_t memories = 0, adders = 0, cells = 0;
  for (auto& [name, b] : banks) {
    // Only a generated add occurrence is eligible. Multipliers use the
    // same slot metadata and may contain carry-propagate cells too.
    const auto leaf = name.substr(name.find_last_of("./") + 1);
    const bool selected = b.storage ? options.ware_as_macro.contains("memory") : options.ware_as_macro.contains("add") && leaf.starts_with("_g_add_");
    if (!selected || !pack(b, v, at)) {
      continue;
    }
    ++(b.storage ? memories : adders);
    cells += b.members.size();
    for (int i : b.members) {
      owner[i] = b.members.front();
    }
  }
  if (!memories && !adders) {
    return {};
  }
  // Retain the original ordering of all other nodes, including terminals.
  // The original View, pin ids and net ids remain the host's interface.
  std::vector<int> index(n);
  std::vector<int> source;
  source.reserve(n);
  int kept = 0;
  for (size_t i = 0; i < n; ++i) {
    if (owner[i] == int(i)) {
      index[i] = kept++;
      source.push_back(i);
    }
  }
  for (size_t i = 0; i < n; ++i) {
    index[i] = index[owner[i]];
  }
  auto model = d;
  auto compact = [&](auto& a) {
    if (a.empty()) {
      return;
    }
    for (size_t i = 0; i < n; ++i) {
      if (owner[i] == int(i)) {
        a[index[i]] = a[i];
      }
    }
    a.resize(kept);
  };
  compact(model.node_x);
  compact(model.node_y);
  compact(model.node_size_x);
  compact(model.node_size_y);
  compact(model.node_macro);
  compact(model.node_placement_mask);
  compact(model.node_align_class);
  compact(model.node_snap_class);
  compact(model.node_blocked_capacity_h);
  compact(model.node_blocked_capacity_v);
  compact(model.node_legalize_weights);
  compact(model.node_legalize_fixed);
  compact(model.node_legalize_last);
  compact(model.node_legalize_anchor_x);
  compact(model.node_legalize_anchor_y);
  compact(model.node_halo_x);
  compact(model.node_halo_y);
  compact(model.node_orientation);
  compact(model.node_orientation_fixed);
  compact(model.node_group_id);
  compact(model.node_boxes);
  compact(model.node_inflatable);
  compact(model.node_centroid_color);
  compact(model.centroid_node_area);
  model.num_movable -= int(n) - kept;
  std::vector<int> temporary;
  std::vector<std::string> names;
  std::vector<std::pair<double, double>> sizes;
  // Temporary macros have no LEF routing obstruction or halo. Keep their physical
  // outlines in the native macro solve through snap and legalization.
  const int next_align = model.node_align_class.empty() ? 0 : *std::ranges::max_element(model.node_align_class) + 1;
  const int next_snap = model.node_snap_class.empty() ? 0 : *std::ranges::max_element(model.node_snap_class) + 1;
  std::map<std::pair<double, double>, int> classes;
  bool pair = false;
  for (auto& [name, b] : banks) {
    if (!b.bounds) {
      continue;
    }
    int j = index[b.members.front()];
    temporary.push_back(j);
    names.emplace_back(name.empty() ? "_ware" : name);
    sizes.emplace_back(b.width, b.height);
    model.node_macro[j] = 1;
    model.node_halo_x[j] = model.node_halo_y[j] = 0;
    if (v.global_macro_alignment) {
      auto [it, inserted] = classes.try_emplace(sizes.back(), next_align + int(classes.size()));
      pair |= !inserted;
      model.node_align_class[j] = it->second;
    }
    model.node_size_x[j] = b.width;
    model.node_size_y[j] = b.height;
    model.node_x[j] = b.x;
    model.node_y[j] = b.y;
    if (!model.node_inflatable.empty()) {
      model.node_inflatable[j] = 0;
    }
    if (!model.node_boxes.empty()) {
      model.node_boxes[j] = *b.bounds;
    }
  }
  if (v.hierarchy_snap) {
    const auto snap = hierarchy_macro_classes(names, sizes, std::vector<uint8_t>(temporary.size(), 1), int(temporary.size()));
    for (size_t i = 0; i < temporary.size(); ++i) {
      model.node_snap_class[temporary[i]] = next_snap + snap[i];
    }
  }
  for (auto& anchor : model.pair_anchors) {
    anchor.first = index[anchor.first];
    anchor.second = index[anchor.second];
  }
  for (size_t p = 0; p < model.pin2node.size(); ++p) {
    int i = d.pin2node[p];
    model.pin2node[p] = index[i];
    model.pin_offset_x[p] += at[i].x;
    model.pin_offset_y[p] += at[i].y;
  }
  size_t internal = 0;
  for (size_t net = 0; net < model.net_mask.size(); ++net) {
    if (!model.net_mask[net]) {
      continue;
    }
    const auto first = model.flat_net2pin.begin() + model.flat_net2pin_start[net];
    const auto end = model.flat_net2pin.begin() + model.flat_net2pin_start[net + 1];
    if (first != end && std::any_of(first, end, [&](int p) { return d.pin2node[p] != d.pin2node[*first]; })
        && std::all_of(first, end, [&](int p) { return model.pin2node[p] == model.pin2node[*first]; })) {
      model.net_mask[net] = 0;
      ++internal;
    }
  }
  model.build_maps();
  // The wires inside a unit keep their length: a pull between two of its pins has nothing to do.
  const auto drop_inner_pulls = [&](std::optional<dp::PinTiming>& timing) {
    for (size_t p = 0; timing && p < timing->weight.size(); ++p) {
      if (!model.net_mask[model.pin2net[p]]) {
        timing->driver[p] = -1;
        timing->weight[p] = 0;
      }
    }
  };
  drop_inner_pulls(model.pin_timing);
  diag::stat("pass.place", "ware-macro", "progress")
      .msg("{} RF blocks, {} adders, {} cells, {} internal nets, {} movable nodes", memories, adders, cells, internal, model.num_movable)
      .emit();

  // All host callbacks see real cells at their translated locations.
  // Track and PDN rules apply to real SRAMs only.
  const auto expand = [&](const dp::Design& from) -> dp::Design& {
    for (size_t i = 0; i < n; ++i) {
      d.node_x[i] = from.node_x[index[i]] + at[i].x;
      d.node_y[i] = from.node_y[index[i]] + at[i].y;
      if (!d.node_orientation.empty() && d.node_macro[i]) {
        d.node_orientation[i] = from.node_orientation[index[i]];
      }
    }
    d.net_weights = from.net_weights;
    for (size_t p = 0; p < d.pin2node.size(); ++p) {
      if (!d.node_macro[d.pin2node[p]]) {
        continue;
      }
      d.pin_offset_x[p] = from.pin_offset_x[p];
      d.pin_offset_y[p] = from.pin_offset_y[p];
    }
    return d;
  };
  auto reduced = control;
  if (pair) {
    reduced.macro_align_weight = options.macro_align_weight;
  }
  if (control.terminal_update) {
    reduced.terminal_update = [&](const dp::Design& snapshot, int step) {
      auto updated = control.terminal_update(expand(snapshot), step);
      for (auto& pin : updated) {
        pin.node = index.at(pin.node);
      }
      return updated;
    };
  }
  if (control.checkpoint) {
    reduced.checkpoint = [&](const dp::Design& snapshot, int step) {
      auto delta = control.checkpoint(expand(snapshot), step);
      if (delta.replacement || !delta.node_size_x.empty() || !delta.node_size_y.empty() || !delta.pin_offset_x.empty() || !delta.pin_offset_y.empty()
          || delta.cohesion_groups || delta.pair_anchors || delta.density_reservations) {
        throw std::invalid_argument("WARE macro planning requires fixed topology during macro GP");
      }
      drop_inner_pulls(delta.pin_timing);
      return delta;
    };
  }
  if (control.observer) {
    reduced.observer = [&](const dp::Design& snapshot, dp::PlacementStage stage, int step) { control.observer(expand(snapshot), stage, step); };
  }
  // A grid induced by two edges per macro on both axes can exceed a
  // million search points per block. In a dense mixed-size frame give
  // the native legalizer a feasible seed before it searches this grid.
  double macro_area = 0;
  if (control.macro_only_legalize && std::ranges::count(model.node_macro, 1) >= 512) {
    for (size_t i = 0; i < model.node_x.size(); ++i) {
      if ((model.node_macro[i] || model.legalization_fixed(i)) && model.placement_mask(i) != dp::PlacementMask::soft) {
        macro_area += (model.node_size_x[i] + 2 * model.node_halo_x[i]) * (model.node_size_y[i] + 2 * model.node_halo_y[i]);
      }
    }
  }
  const auto& layout = model.layout;
  const bool dense_macros = 2 * macro_area > (layout.xh - layout.xl) * (layout.yh - layout.yl);
  if (control.before_legalize || dense_macros) {
    reduced.before_legalize = [&](dp::Design& snapshot) {
      if (control.before_legalize) {
        control.before_legalize(expand(snapshot));
        snapshot.net_weights = d.net_weights;
      }
      if (dense_macros && seed_macro_rows(snapshot)) {
        diag::stat("pass.place", "ware-macro", "progress").msg("seeded legal rows for joint macro placement").emit();
      }
    };
  }
  if (control.after_macro_legalize) {
    reduced.after_macro_legalize = [&](dp::Design& snapshot) {
      control.after_macro_legalize(expand(snapshot));
      for (int i = 0; i < d.num_movable; ++i) {
        if (d.node_macro[i]) {
          snapshot.node_x[index[i]] = d.node_x[i];
          snapshot.node_y[index[i]] = d.node_y[i];
        }
      }
      // Host track alignment can move a real macro over a just-legalized
      // temporary macro. Preserve all SRAM anchors and resolve only those conflicts.
      if (!dp::macros_are_legal(snapshot)) {
        dp::Design frame;
        frame.layout = snapshot.layout;
        const auto append = [&](int j) {
          frame.node_x.push_back(snapshot.node_x[j]);
          frame.node_y.push_back(snapshot.node_y[j]);
          frame.node_size_x.push_back(snapshot.node_size_x[j]);
          frame.node_size_y.push_back(snapshot.node_size_y[j]);
          frame.node_macro.push_back(snapshot.node_macro[j]);
          frame.node_halo_x.push_back(snapshot.node_halo_x[j]);
          frame.node_halo_y.push_back(snapshot.node_halo_y[j]);
          frame.node_placement_mask.push_back(snapshot.placement_mask(j));
          if (!snapshot.node_boxes.empty()) {
            frame.node_boxes.push_back(snapshot.node_boxes[j]);
          }
          if (!snapshot.node_snap_class.empty()) {
            frame.node_snap_class.push_back(snapshot.node_snap_class[j]);
          }
          if (!snapshot.node_align_class.empty()) {
            frame.node_align_class.push_back(snapshot.node_align_class[j]);
          }
        };
        for (int j : temporary) {
          append(j);
        }
        frame.num_movable = int(temporary.size());
        for (int i = 0; i < int(n); ++i) {
          if (d.node_macro[i] || i >= d.num_movable) {
            append(index[i]);
          }
        }
        frame.build_maps();
        dp::Options repair;
        repair.max_iterations = 0;
        repair.legalize = repair.macro_only_legalize = true;
        repair.detailed_place = false;
        repair.macro_snap = control.macro_snap;
        repair.macro_snap_weight = control.macro_snap_weight;
        repair.macro_snap_tolerance = control.macro_snap_tolerance;
        repair.macro_snap_regular = control.macro_snap_regular;
        repair.macro_snap_options = control.macro_snap_options;
        if (!clear_ware_overlaps(frame) && !(dense_macros && seed_macro_rows(frame))) {
          dreamplace(frame, repair);
        }
        for (size_t i = 0; i < temporary.size(); ++i) {
          snapshot.node_x[temporary[i]] = frame.node_x[i];
          snapshot.node_y[temporary[i]] = frame.node_y[i];
        }
      }
    };
  }
  auto result = dreamplace(model, reduced);
  // Alignment diagnostics refer to the complete View, never compact ids.
  for (size_t k = 0; k < temporary.size(); ++k) {
    const int j = temporary[k];
    v.ware_macros.emplace(source[j],
                          View::Ware_macro{names[k], model.node_snap_class.empty() ? -1 : model.node_snap_class[j],
                                           model.node_align_class.empty() ? -1 : model.node_align_class[j], model.node_size_x[j], model.node_size_y[j]});
  }
  for (auto& c : result.alignment.constraints) {
    c.a = source.at(c.a);
    c.b = source.at(c.b);
  }
  for (auto& g : result.alignment.groups) {
    for (int& i : g.nodes) {
      i = source.at(i);
    }
  }
  for (auto& c : result.alignment.regularity.circles) {
    c.name = std::to_string(source.at(std::stoi(c.name)));
  }
  expand(model);
  result.hpwl = dp::hpwl(d);
  return result;
}
}  // namespace livehd::placement::place_impl
