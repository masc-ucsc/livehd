// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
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
}  // namespace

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
  if (control.before_legalize) {
    reduced.before_legalize = [&](dp::Design& snapshot) {
      control.before_legalize(expand(snapshot));
      snapshot.net_weights = d.net_weights;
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
        dreamplace(frame, repair);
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
