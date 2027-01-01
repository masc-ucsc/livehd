// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <filesystem>

#include "fp_chunks.hpp"
#include "inou/lefdef/physical.hpp"
#include "inou/lefdef/tech_profile.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
struct Prects_library;
struct Pg_profile;
Chunk_contact_grid chunk_contact_grid(const physical::Floorplan&, const physical::Technology&, double share);
// The final legalizer and ECO trials can replace the placement input.
// The projected supply geometry belongs to the original packet throughout.
struct Chunk_frame {
  std::string path;
  physical::Floorplan fixed, supply;
  explicit Chunk_frame(const std::string& file);
  physical::Floorplan read(const std::string& file, const physical::Floorplan* known) const;
  void check_supply(const physical::Floorplan& delivered) const;
};
// Keep the chip grid in the fixed worker frame, in chip coordinates.
void project_chunk_grid(const physical::Technology&, const physical::Floorplan& grid, physical::Floorplan& worker);
physical::Floorplan apply_chunk_grid(const physical::Technology&, const physical::Floorplan& grid, const physical::Floorplan& worker, const Pg_profile&);
// Split the actual macro handoff, including the cells, ties and cut pins
// of the accepted plan. Each worker keeps the original DBU coordinate system.
void write_chunk_frames(const std::filesystem::path& root, const physical::Technology&, const physical::Floorplan&, const Chunk_plan&,
                        const std::map<Name, int>& homes, std::vector<bool> clock_nets, const Prects_library& roles, const Pg_profile* grid,
                        const physical::Tech_profile* policy, double contact_share = 1);
// Replace the parent's data graph with the optimized workers, joining
// cut terminals by ordinal. Wires and power grids stay at the workers.
struct Chunk_terminal {
  int64_t x, y;
  bool clock;
  bool input = false, metal = false;
  std::string layer{};
  Pin_label anchor{};
  std::vector<physical::Shape> shapes{};
};
using Chunk_terminals = std::vector<std::map<Name, Chunk_terminal>>;
// Keep each cut net and nearby conductors. Release the rest of the
// worker's wiring before reading the next frame.
struct Chunk_routes {
  struct Report {
    size_t checked = 0;
    std::map<Name, std::string> opens;
  };
  std::map<Name, size_t> net_by_contact;
  std::map<size_t, std::vector<physical::Wire>> wires;
  std::map<Name, physical::Net> supplies;  // Only the paths within reach of a worker edge.
  // Count regions connected across worker edges separately from coverage.
  // An omitted worker cannot be detected by counting components alone.
  std::map<Name, size_t> supply_islands, supply_workers;
  struct Supply_short {
    Name first, second;
    size_t first_worker, second_worker;
    std::string layer;
    physical::Rect contact;
  };
  std::vector<Supply_short> supply_shorts;  // One witness for each pair of shorted grids.
  Report verify(const physical::Technology&, const physical::Floorplan& parent, const physical::Floorplan& crossings) const;
  physical::Floorplan boundary_frame(const physical::Floorplan& parent, const physical::Floorplan& crossings) &&;
};
Chunk_terminals join_chunk_frames(const physical::Technology&, physical::Floorplan& parent, const std::filesystem::path& workers,
                                  const std::vector<std::filesystem::path>& inputs, Chunk_routes* routes = nullptr);
// Join each pair of reserved half tracks with one continuous fixed wire.
// Each half is already owned by the corresponding worker's terminal.
physical::Floorplan route_chunk_crossings(const physical::Technology&, const physical::Floorplan&, const Chunk_terminals&);
struct Chunk_rc_stats {
  size_t local = 0, joined = 0, estimated_links = 0, fallback = 0;
};
Chunk_rc_stats join_chunk_rc(physical::Parasitics& rc, const physical::Floorplan& frame, const Net_wire_rc& wires, const Chunk_terminals& ports,
                             const std::vector<std::filesystem::path>& files, bool planning = false);
}  // namespace livehd::placement
