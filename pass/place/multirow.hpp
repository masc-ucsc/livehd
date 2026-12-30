// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "inou/lefdef/physical.hpp"
#include "inou/lefdef/row_access.hpp"
#include "row_occupancy.hpp"

namespace livehd::placement {
// Anchor prepass for movable multi-row CORE cells.
// Terminal legalization packs only single-row cells, but reserves a FIXED
// multi-row CORE cell in every row it overlaps. The packer gives each
// multi-row cell one site-aligned x interval that is free in all of its
// consecutive rows, takes the start row's orientation (as check_legality
// requires) and marks it FIXED. Terminal legalization then packs the
// single-row cells around these anchors; release_multirow_anchors restores
// PLACED for the handoff. Free sites, obstacles and the bin capacity come from
// the row occupancy model terminal legalization builds (row_occupancy), so the
// anchors never exceed a bin cap that terminal legalization checks for its
// fixed input cells. The packer also keeps anchors off hard DEF placement
// blockages, which terminal legalization does not consult.
//
// PG rail parity (pg_rails.hpp) is checked on every start: a master whose
// edge rails do not match the rows of a start takes its rail twin there when
// it has one (a geometry template of the same function, pins and footprint
// with the other rail stack), else the start is refused.

// Row-access classes of a master's local rows, bottom row first, and
// its rail twin: the master to use on starts whose PG rails are the other
// parity (empty: none). A twin has the same SITE, size, SYMMETRY and signal
// pins; only its PG rails differ.
struct Multirow_template {
  std::vector<physical::Row_access> half;
  std::string rail_twin = {};
};
struct Multirow_options {
  // With both set, a master with a template starts only where each local half
  // lands on a row of its class; otherwise only LEF SYMMETRY filters starts.
  const physical::Row_access_convention* access = nullptr;
  const std::map<std::string, Multirow_template>* templates = nullptr;  // by master
  // Terminal legalization's controls (occupancy_controls of its options). Its
  // padding_sites are kept free on both sides of an anchor and of a fixed
  // logic cell, in every row they span.
  Occupancy_controls occupancy;
  // Start rows and sites searched on each side of the global-placement pose;
  // a cell without a legal pose there searches the whole core.
  unsigned window_rows = 8, window_sites = 256;
  // For a seed centred on a gcell these are the full gcell dimensions. Try to keep the entire footprint inside it.
  bool fit_window = false;
  // Retry fragmented full-core placements by filling rows from the bottom left.
  bool compact = false;
  bool window_only = false;   // post-GR anchors are bound to their local site window
  uint64_t work = 4'000'000;  // start rows and poses examined across all cells
  // The row-access origin by SITE: y of the first core row. Record it with
  // first_core_rows before rows are cut (macro halos, handoff taps), so a
  // removed bottom row does not flip every start's parity; a site absent here
  // counts from its lowest row in the frame.
  std::map<std::string, int64_t> core_origins;
  // Same per-component origin limits used in the following single-row solve.
  std::vector<Terminal_legalize_domain> domains{};
};
struct Multirow_anchor {
  size_t component;  // index into Floorplan::components
  Ann_place before;
};
struct Multirow_report {
  std::vector<Multirow_anchor> anchors;  // in packing order
  size_t candidates = 0;                 // poses checked against the bin cap
  // Start-row parity, counted from the first core row (the row-access origin).
  size_t even_starts = 0, odd_starts = 0;
  size_t rail_twins = 0;       // anchors that took their rail twin
  size_t full_core_scans = 0;  // cells without a pose in their window
  uint64_t work = 0;
  double total_displacement_um = 0, max_displacement_um = 0;  // Manhattan
};
// The reason names the cell; the frame is unchanged.
struct Multirow_failure : std::runtime_error {
  using std::runtime_error::runtime_error;
};
// Legal starts exist but none has sufficient free space or bin capacity.
struct Multirow_no_space : Multirow_failure {
  using Multirow_failure::Multirow_failure;
};
// Select the shortest mapped CORE site. Equal pitches break ties in generated
// band order so the anchor and DEF consumers see the same base on the first row.
void include_core_site(const physical::Technology&, const physical::Macro&, std::string& base);
// Count a CORE master's whole rows (at least two), using the declared
// site when no placement grid is available.
inline const std::string& multirow_site(const physical::Technology& tech, const physical::Macro& m, const physical::Floorplan& fp) {
  return fp.rows.empty() ? m.site : physical::placement_site(tech, m, fp.rows.front().site);
}
size_t multirow_rows(const physical::Technology&, const physical::Macro&, const std::string& base = {});
inline size_t multirow_rows(const physical::Technology& tech, const physical::Macro& m, const physical::Floorplan& fp) {
  return multirow_rows(tech, m, fp.rows.empty() ? m.site : fp.rows.front().site);
}
inline bool is_multirow_core(const physical::Technology& tech, const physical::Macro& m) { return multirow_rows(tech, m) != 0; }
inline bool is_multirow_core(const physical::Technology& tech, const physical::Macro& m, const physical::Floorplan& fp) {
  return multirow_rows(tech, m, fp) != 0;
}
// The lowest row y of each SITE in the frame.
std::map<std::string, int64_t> first_core_rows(const physical::Floorplan&);
// The master that may start on fp.rows[start_row] with that row's
// orientation: `master` itself, else its rail twin, else nullopt. Its LEF
// SYMMETRY must permit the orientation; under a template each local half must
// land on a row of its access class; and its PG rails must match the rows it
// spans (the first row segment of the site at each row above; unknown rails
// pass). Rows count from the master site's first core row
// (Multirow_options::core_origins). Row availability is not checked.
std::optional<std::string> multirow_start_master(const physical::Technology&, const physical::Floorplan&, size_t start_row, const std::string& master,
                                                 const Multirow_options&);
// multirow_start_master gives `master` itself.
bool multirow_start_allowed(const physical::Technology&, const physical::Floorplan&, size_t start_row, const std::string& master, const Multirow_options&);
// A structural eligibility check before inserting a new master. Occupancy is decided by legalization.
bool has_compatible_rows(const physical::Technology&, const physical::Floorplan&, const std::string& master, const Multirow_options& = {});
// Anchor every movable multi-row CORE cell the options admit, widest first,
// then by name. Each
// takes the legal pose nearest its current one (Manhattan distance), within
// the window or else anywhere in the core, and the master that pose needs
// (itself or its rail twin). Atomic: on failure throws Multirow_failure and
// leaves fp unchanged.
Multirow_report anchor_multirow_cells(const physical::Technology&, physical::Floorplan&, const Multirow_options&);
// FIXED -> PLACED for every anchor; throws std::invalid_argument when one is
// no longer FIXED.
void release_multirow_anchors(physical::Floorplan&, const Multirow_report&);
// PLACED -> FIXED for the multi-row CORE cells among the first `count` components, so that another cell keeps off their sites.
void reserve_multirow_anchors(const physical::Technology&, physical::Floorplan&, size_t count);

// Which other masters the placed multi-row cells of a frame can have. They got their sites before the cells of one row, and nothing moves
// them again. Each therefore keeps its corner. The sites that a wider one needs on its right have to be free of everything but movable
// cells of one row, which make room. Two such cells never compete for a site: only the one on the left can grow into the gap between them.
class Multirow_exchange {
public:
  // The technology and what `options` point to have to outlive the result.
  Multirow_exchange(const physical::Technology&, const physical::Floorplan&, Multirow_options);
  ~Multirow_exchange();
  Multirow_exchange(Multirow_exchange&&) noexcept;
  // `component` as an index into Floorplan::components. A cell of one row can have every master.
  [[nodiscard]] bool allows(size_t component, const std::string& master) const;

private:
  struct State;
  std::unique_ptr<State> state_;  // none without a multi-row cell
};
}  // namespace livehd::placement
