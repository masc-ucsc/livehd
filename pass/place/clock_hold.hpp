// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "clock_bounds.hpp"
#include "inou/lefdef/physical.hpp"
#include "pass/place/pcrs/clock_tree.hpp"
#include "row_occupancy.hpp"
#include "satlegalize.hpp"

#include <set>

namespace livehd::placement {
struct Hold_delay {
  physical::Component               cell;
  std::string                       input, output, source_net, new_net;
  size_t                            net_index;
  std::vector<physical::Connection> sinks;
  double                            area_um2;
  double                            hpwl_delta_um = 0;
};
struct Hold_repair_options {
  double                                 area_um2;
  const liberty::timing::Library&        timing;
  std::vector<const pcrs::Clock_driver*> drivers;
  unsigned                               padding_sites = 0;
  int64_t                                halo_x_dbu = 0, halo_y_dbu = 0;
  const Satlegalize_route_grid*          pin_access = nullptr;
  bool                                   batch      = false;  // synth.place.pcrs.hold_batch
  double                                 target_ps  = 0;      // synth.place.pcrs.hold_target_ps
  unsigned                               max_cells  = 0;      // synth.place.pcrs.hold_max_cells (0: no cap)
};
void reserve_hold_pin_access(std::vector<Row_gaps>& rows, const Satlegalize_route_grid& grid);
struct Hold_candidate {
  size_t                    net;
  const pcrs::Clock_driver* driver;
  double                    gain_per_area, worst_hold, area;
};
std::vector<Hold_candidate> rank_hold_delays(const physical::Floorplan&, const physical::Technology&, const Hold_repair_options&,
                                             const Endpoint_hold&, double remaining_area, const Endpoint_hold* setup = nullptr,
                                             const std::set<std::pair<size_t, std::string>>& rejected = {});
std::optional<Hold_delay>   plan_hold_delay(const physical::Floorplan&, const physical::Technology&, const pcrs::Clock_driver&,
                                            const Endpoint_hold&, size_t net_index, const std::vector<Row_gaps>* rows = nullptr,
                                            unsigned padding_sites = 0);
void                        insert_hold_delay(physical::Floorplan&, const Hold_delay&);

// One target of the batched hold repair (synth.place.pcrs.hold_batch): a chain of delay cells (source side first, the
// last one drives `sinks`) inserted on net `net`. `sinks` are failing endpoints of that net, or every sink of a net whose
// fanout ends, within three cell levels, only at failing endpoints (`endpoints` are then the endpoints behind it).
struct Hold_batch_target {
  size_t                                 net;
  std::vector<physical::Connection>      sinks;
  std::vector<const pcrs::Clock_driver*> chain;
  std::vector<Pin_label>                 endpoints;
  double                                 delay_ps = 0, worst_hold = 0, area = 0;
};
// The setup slack a repaired endpoint keeps: the target, or the design's worst setup slack when larger, so a delay chain
// never makes an endpoint the new critical one.
double                         hold_setup_floor(const Endpoint_hold& setup, double target_ps);
// Estimated delay of a delay cell at a load (the faster transition, as hold sees it).
double                         hold_driver_delay_ps(const pcrs::Clock_driver&, double load_ff);
// Plans one round: each failing endpoint (hold below options.target_ps) wants target - hold, bounded by its setup slack
// above hold_setup_floor; endpoints in `blocked` are left alone. A chain on a shared net is bounded by the setup slack
// of the pins it delays (`pin_setup`, the timer's slack at any pin; without it only endpoints are known). Targets are ordered worst
// hold first and fit `remaining_area`.
std::vector<Hold_batch_target> plan_hold_batch(const physical::Floorplan&, const physical::Technology&, const Hold_repair_options&,
                                               const Endpoint_hold& hold, const Endpoint_hold& setup, double remaining_area,
                                               const std::set<Pin_label>& blocked = {}, const Endpoint_hold* pin_setup = nullptr);
// Inserts a target's chain (plan_hold_delay per cell on `rows`). Returns the edits in insertion order; an empty result
// leaves the floorplan unchanged, a chain cut short by a missing site keeps the cells already inserted.
std::vector<Hold_delay>        insert_hold_chain(physical::Floorplan&, const physical::Technology&, const Hold_batch_target&,
                                                 std::vector<Row_gaps>& rows, unsigned padding_sites);
}  // namespace livehd::placement
