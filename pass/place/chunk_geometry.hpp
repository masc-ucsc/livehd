// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "fp_chunks.hpp"

namespace livehd::placement {
struct Chunk_edit {
  std::string move;
  std::array<double, 2> to{};
  double overlap = 0;
  std::vector<std::string> locks;
  bool lock = false;
  std::string all_but;
  std::string reshape;
  double aspect = 0;
  std::map<std::string, std::vector<Chunk_box>> regions;
  std::string step, peer;
  double depth = 0, band = 0, offset = 0;
};
using Chunk_edits = std::vector<Chunk_edit>;
Chunk_edits read_chunk_edits(const metadata::Bundle*, const std::string& design);
// Start from a disjoint tiling and apply the ordered physical-instance edits.
// On exact replay the reference tiling has already been validated and restored.
void edit_chunk_boxes(Chunk_plan&, const Chunk_edits&, const std::vector<Chunk_object>&, Chunk_box, std::array<double, 2>);
// Exchange equal-area strips on an exclusive edge shared by two physical homes.
void apply_chunk_step(Chunk_plan&, const Chunk_edit&, const std::vector<Chunk_object>&, std::array<double, 2>);
// Apply site-aligned usable regions together so adjacent homes may exchange land.
void apply_chunk_regions(Chunk_plan&, const std::map<std::string, std::vector<Chunk_box>>&, const std::vector<Chunk_object>&, Chunk_box core,
                         std::array<double, 2> pitch);
struct Floorplan_color {
  std::vector<int> members;
  uint64_t bytes = 0;
  std::string_view family;
};
using Slot_packer = std::function<bool(const std::vector<int>&, const std::vector<Chunk_box>&, std::vector<Chunk_box>*)>;
// Spread before forming any tiles. A worker count can only coarsen the resulting mosaic.
void spread_footprints(std::vector<Chunk_box>& footprints, const std::vector<Floorplan_color>& colors, Chunk_box core);
void tile_colors(Chunk_plan&, Chunk_box core, const std::vector<Floorplan_color>&, const std::vector<Chunk_object>&, double flop_span,
                 const std::map<std::vector<int>, unsigned>& nets, uint64_t capacity, size_t target, const Slot_packer&, double learn_work = 0,
                 double tracks_per_dbu = 0, const Chunk_contact_grid& contacts = {});
// One Jacobi update: all overlap edges read the same previous color centers.
void relax_shared_colors(const Chunk_plan&, const std::vector<Chunk_object>&, const std::vector<std::array<double, 2>>& previous,
                         std::vector<std::array<double, 2>>& next);
}  // namespace livehd::placement
