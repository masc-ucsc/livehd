// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The native mapping backend: a region arrives translated (synth::Region_blast, or the
// region hook's rewrite of it), becomes an AND/XOR subject graph, is covered with cells of the Liberty library by
// tmap::map and leaves as a synth::Cell_netlist. No ABC object is involved. Latches are kept as crossed.
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include "mapper.hpp"
#include "match_library.hpp"
#include "physical_record.hpp"
#include "region_backend.hpp"
#include "tmap.hpp"

namespace livehd::tmap {

struct Backend_options : synth::Driver_options {
  uint32_t max_fanout = 16;  // 0: no buffer trees
  bool prove_seed = false;
  std::string backsynth_seed = "off";  // off: the ordinary cover of a placed cone
  std::string backsynth_topology{synth::kDefaultBsynTopology};
  bool backsynth_prefix = true;  // Tmap_options::seed_prefix
  std::shared_ptr<synth::Backsynth_seeds> backsynth_seeds;
  uint32_t cut_limit = 12;
  uint32_t flow_rounds = 2, exact_rounds = 2;  // 0 and 0: map for delay alone
  bool sizing = true;                          // size the gates of every region against its budget (sizer.hpp)
  uint32_t depth_max = 0;
  bool depth_protect = false;
  bool adaptive_cuts = false;
  uint32_t wire_cost = 0;                      // price of a live net in percent of minimum inverter area
  float color_wire = 0;                        // Map_options::color_wire
  bool peephole = false;                       // rewrite small cones after the cover (Map_options::peephole)
  // The workdir physical record: a region with the measured logic is timed and sized with the measured wires.
  std::shared_ptr<const synth::Depth_feedback> feedback;
  std::shared_ptr<const synth::Physical_record> physical;
  std::optional<double> timing_window_percent;  // recorded timing in cold cover rounds, when selected
};

class Tmap_backend final : public synth::Region_backend {
public:
  explicit Tmap_backend(const Backend_options& options) : base_(options) {}

  [[nodiscard]] std::unique_ptr<synth::Region_backend> lane() const override { return std::make_unique<Tmap_backend>(base_); }
  Start start(const synth::Region_ctx& ctx) override;
  void stop() override {}
  [[nodiscard]] bool started() const override { return library_ != nullptr; }
  [[nodiscard]] std::shared_ptr<void> region_scope() override;
  [[nodiscard]] synth::Region_plan plan(const synth::Region_ctx& ctx) override;
  [[nodiscard]] std::optional<synth::Cell_netlist> map(const synth::Region_ctx& ctx, const synth::Region_blast& blast, synth::Region_qor& q) override;
  [[nodiscard]] const synth::Cell_library& cells() const override;
  [[nodiscard]] float register_slope(const liberty::Dff_cell& cell) const override;
  void boundary_times(synth::Tree_context& trees) const override;
  void end_region() override {}
  [[nodiscard]] uint64_t projected_memory(uint64_t aig_nodes) const override;
  // Whole-design sizing against the exact boundary is the sizing engine's (step 6): nothing changes here.
  uint64_t refine(hhds::GraphLibrary&, std::string_view, const synth::Design_ctx&) override { return 0; }
  synth::Ware_score score(hhds::GraphLibrary&, std::string_view, const synth::Design_ctx&) override { return {}; }

  // The recipe fragment of these options: what a cached region body depends on besides its logic.
  [[nodiscard]] static std::string recipe(const Backend_options& options);

private:
  Map_result map_subject(const synth::Region_ctx& ctx, const synth::Region_blast& blast, const Subject& subject, std::span<const uint32_t> late,
                         std::string& structure, bool own_miss = false);
  // Cell_library caches graph declarations on first use. Keep those with the backend that owns the output.
  synth::Cell_library cells_;
  Backend_options base_;
  uint64_t measured_occurrences_ = 0;
  std::vector<float> arrival_, required_;  // of the last map()
  std::shared_ptr<const Match_library> library_;
};

}  // namespace livehd::tmap
