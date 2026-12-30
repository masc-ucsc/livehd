// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// Fidelity of the table-driven attribute carrier (graph/attr_carry.hpp).
//
// The point of the header is that a graph->graph rebuild cannot silently drop
// an attribute. So the test stamps EVERY carried tag onto a source node/pin,
// carries, and demands each one come back. The carriers expand the same
// LIVEHD_FOR_EACH_ATTR_TAG list graph/cell.cpp registers from, so a new tag is
// carried without touching this header; the static_asserts below then fail
// until the test stamps and checks it too.

#include "attr_carry.hpp"

#include <string>

#include "ann_place.hpp"
#include "attrs.hpp"
#include "cell.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "hhds/graph.hpp"
#include "node_util.hpp"

namespace gu = livehd::graph_util;
namespace la = livehd::attrs;

namespace {

// Count what the test actually exercises, so "I stamped every tag" is checked
// against the count the header DERIVES from the tag list rather than by
// eyeball: a tag added to LIVEHD_FOR_EACH_ATTR_TAG moves one of these and the
// static_assert below says which value is missing here.
constexpr std::size_t kNodeTagsStamped = gu::kNodeAttrTagCount;
constexpr std::size_t kPinTagsStamped = gu::kPinAttrTagCount;

}  // namespace

TEST(AttrCarry, EveryNodeAttributeSurvivesARebuild) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_attr_carry_node");
  auto gio = lib.create_io("carry_node");
  auto g = gio->create_graph();

  auto src = gu::create_typed_node(*g, Ntype_op::Or);
  auto dst = gu::create_typed_node(*g, Ntype_op::Or);

  // One value per carried node-kind tag (see attr_carry.hpp).
  src.attr(hhds::attrs::name).set(std::string{"carried_name"});
  src.attr(la::color).set(int32_t{7});
  src.attr(la::critical).set();
  src.attr(la::preroute_exclude).set();
  src.attr(la::sta).set(std::string{"timing_evidence"});
  src.attr(la::synth_region).set(std::string{"reg_A"});
  src.attr(la::synth_region_id).set(uint32_t{11});
  livehd::graph_util::Color_group::set(src, std::string{"color_group_A"});
  src.attr(la::synth_policy).set(std::string{"color=ex0"});
  src.attr(la::pcrs_clock_buffer).set(la::pcrs_clock_buffer_t::value_type{});
  src.attr(la::resynth).set(la::resynth_t::value_type{});
  src.attr(la::native_comb_boundary).set(la::native_comb_boundary_t::value_type{});
  src.attr(la::user_cell).set(la::user_cell_t::value_type{});
  src.attr(la::timed_buffers).set(la::timed_buffers_t::value_type{});
  src.attr(la::trees_planned).set(la::trees_planned_t::value_type{});
  src.attr(la::wire_span).set({1.5F, 2.5F});
  src.attr(la::place).set(Ann_place{1.0F, 2.0F, 3.0F, 4.0F});
  src.attr(la::coloring_info).set(std::string{"info_blob"});
  src.attr(la::region_nesting).set(std::string{"nesting_blob"});
  src.attr(la::placement_rc).set(std::string{"physical_rc_blob"});
  livehd::graph_util::Placement_block::set(src, std::string{"region:7"});
  src.attr(la::simulation_init).set(std::string{"simulation_init_blob"});
  src.attr(la::valid_port_inputs).set(std::string{"x__valid"});
  src.attr(la::proven).set(uint32_t{3});
  src.attr(la::runtime_check).set(uint32_t{5});
  src.attr(la::mem_address_proven).set(uint32_t{1});
  src.attr(la::mem_address_declared).set(uint64_t{5});
  src.attr(la::rem_wraps_once).set(uint32_t{1});
  src.attr(la::pcrs_stage).set(uint32_t{2});
  src.attr(la::memory_async_reset).set(uint32_t{1});
  src.attr(la::memory_spec).set(std::string{"ports=1rw;"});
  src.attr(la::memory_port_src).set(std::string{"0\t3\t5\ta.prp\n"});
  src.attr(la::memory_shape).set(std::string{"bits=8;size=16;"});
  src.attr(la::memory_module).set(uint8_t{1});
  src.attr(la::ware_module).set(std::string{"sum/i0:13:1/o0:21:1"});
  src.attr(la::ware_slot).set(uint64_t{(3ULL << 32) | 5ULL});
  src.attr(la::specialization_origin).set(std::string{"original.module"});
  src.attr(la::aggregate_origin).set(std::string{"origin"});
  src.attr(la::aggregate_source_index).set(uint32_t{2});
  src.attr(la::aggregate_lane_ordinal).set(uint32_t{4});
  src.attr(la::aggregate_bit_offset).set(uint32_t{8});
  src.attr(la::aggregate_bit_width).set(uint32_t{16});
  src.attr(la::packed_lsb).set(-8);
  src.attr(la::aggregate_extent).set(uint32_t{32});
  src.attr(la::lut).set(std::string{"1010"});
  src.attr(la::legalize_inlined).set(std::string{"callee.split"});
  src.attr(la::comb_reach).set(std::string{"s 0 1\no 2 0\n"});
  src.attr(la::stage_tokens).set(uint8_t{1});
  src.attr(la::held_outputs).set(std::string{"3:h 4:s "});
  src.attr(la::physical_open_inputs).set(std::vector<std::string>{"A", "B2"});
  gu::set_match(src, 9);  // the NODE overload of the dual-role `match`
  static_assert(kNodeTagsStamped == 51, "a node-kind tag was added to LIVEHD_FOR_EACH_ATTR_TAG: stamp and check it here");

  gu::carry_node_attrs(src, dst);

  EXPECT_EQ(dst.attr(hhds::attrs::name).get(), "carried_name");
  EXPECT_EQ(dst.attr(la::color).get(), 7);
  EXPECT_TRUE(dst.attr(la::critical).has());
  EXPECT_TRUE(dst.attr(la::preroute_exclude).has());
  EXPECT_EQ(dst.attr(la::sta).get(), "timing_evidence");
  EXPECT_EQ(dst.attr(la::synth_region).get(), "reg_A");
  EXPECT_EQ(dst.attr(la::synth_region_id).get(), 11u);
  EXPECT_EQ(livehd::graph_util::Color_group::text(dst), "color_group_A");
  EXPECT_EQ(dst.attr(la::synth_policy).get(), "color=ex0");
  EXPECT_TRUE(dst.attr(la::resynth).has());
  EXPECT_TRUE(dst.attr(la::pcrs_clock_buffer).has());
  EXPECT_TRUE(dst.attr(la::native_comb_boundary).has());
  EXPECT_TRUE(dst.attr(la::user_cell).has());
  EXPECT_TRUE(dst.attr(la::timed_buffers).has());
  EXPECT_TRUE(dst.attr(la::trees_planned).has());
  EXPECT_FLOAT_EQ(dst.attr(la::wire_span).get().front_um, 1.5F);
  EXPECT_FLOAT_EQ(dst.attr(la::wire_span).get().behind_um, 2.5F);
  EXPECT_TRUE(dst.attr(la::place).has());
  EXPECT_EQ(dst.attr(la::place).get(), Ann_place(1.0F, 2.0F, 3.0F, 4.0F));
  EXPECT_EQ(dst.attr(la::coloring_info).get(), "info_blob");
  EXPECT_EQ(dst.attr(la::region_nesting).get(), "nesting_blob");
  EXPECT_EQ(dst.attr(la::placement_rc).get(), "physical_rc_blob");
  EXPECT_EQ(livehd::graph_util::Placement_block::text(dst), "region:7");
  EXPECT_EQ(dst.attr(la::simulation_init).get(), "simulation_init_blob");
  EXPECT_EQ(dst.attr(la::valid_port_inputs).get(), "x__valid");
  EXPECT_EQ(dst.attr(la::proven).get(), 3u);
  EXPECT_EQ(dst.attr(la::runtime_check).get(), 5u);
  EXPECT_EQ(dst.attr(la::mem_address_proven).get(), 1u);
  EXPECT_EQ(dst.attr(la::mem_address_declared).get(), 5u);
  EXPECT_EQ(dst.attr(la::rem_wraps_once).get(), 1u);
  EXPECT_EQ(dst.attr(la::pcrs_stage).get(), 2u);
  EXPECT_EQ(dst.attr(la::memory_async_reset).get(), 1u);
  EXPECT_EQ(dst.attr(la::memory_spec).get(), "ports=1rw;");
  EXPECT_EQ(dst.attr(la::memory_port_src).get(), "0\t3\t5\ta.prp\n");
  EXPECT_EQ(dst.attr(la::memory_shape).get(), "bits=8;size=16;");
  EXPECT_EQ(dst.attr(la::memory_module).get(), 1u);
  EXPECT_EQ(dst.attr(la::ware_module).get(), "sum/i0:13:1/o0:21:1");
  EXPECT_EQ(dst.attr(la::ware_slot).get(), (3ULL << 32) | 5ULL);
  EXPECT_EQ(dst.attr(la::specialization_origin).get(), "original.module");
  EXPECT_EQ(dst.attr(la::aggregate_origin).get(), "origin");
  EXPECT_EQ(dst.attr(la::physical_open_inputs).get(), (std::vector<std::string>{"A", "B2"}));
  EXPECT_EQ(dst.attr(la::aggregate_source_index).get(), 2u);
  EXPECT_EQ(dst.attr(la::aggregate_lane_ordinal).get(), 4u);
  EXPECT_EQ(dst.attr(la::aggregate_bit_offset).get(), 8u);
  EXPECT_EQ(dst.attr(la::aggregate_bit_width).get(), 16u);
  EXPECT_EQ(dst.attr(la::packed_lsb).get(), -8);
  EXPECT_EQ(dst.attr(la::aggregate_extent).get(), 32u);
  EXPECT_EQ(dst.attr(la::lut).get(), "1010");
  EXPECT_EQ(dst.attr(la::legalize_inlined).get(), "callee.split");
  EXPECT_EQ(dst.attr(la::comb_reach).get(), "s 0 1\no 2 0\n");
  EXPECT_EQ(dst.attr(la::stage_tokens).get(), 1u);
  EXPECT_EQ(dst.attr(la::held_outputs).get(), "3:h 4:s ");
  EXPECT_EQ(gu::match_of(dst), 9u) << "node-level match (semdiff stamps it, lhd tool reads it) must ride the node";
}

TEST(AttrCarry, EveryPinAttributeSurvivesARebuild) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_attr_carry_pin");
  auto gio = lib.create_io("carry_pin");
  auto g = gio->create_graph();

  auto src = gu::create_typed_node(*g, Ntype_op::Or).create_driver_pin(0);
  auto dst = gu::create_typed_node(*g, Ntype_op::Or).create_driver_pin(0);

  src.attr(la::bits).set(int32_t{13});
  src.attr(la::pin_signed).set();
  src.attr(la::pin_delay).set(float{2.5});
  src.attr(la::signal_roles).set(la::signal_clock | la::signal_reset);
  src.attr(la::mapped_net).set(std::string{"g12"});
  src.attr(la::pcrs_clock_driver).set(1);
  src.attr(la::preroute_net_exclude).set();
  src.attr(la::pin_place).set(Ann_place{10, 20, 0, 0});
  src.attr(la::place_weight).set(2.0);
  src.attr(la::match).set(uint32_t{42});
  src.attr(la::pin_name).set(std::string{"wire_x"});
  src.attr(la::pin_offset).set(int32_t{6});
  src.attr(la::time_range).set(la::time_range_t::value_type{.min = 0, .max = 3});
  src.attr(la::pending_time).set(la::pending_time_t::value_type{.min = 1, .max = 2});
  src.attr(la::declared_port_range).set(la::declared_port_range_t::value_type{.min = 0, .max = 4});
  src.attr(la::drive_port).set(7U);
  src.attr(la::pad_port).set(8U);
  src.attr(la::planned_tree)
      .set({
          {},
          {.root = 2, .width = 4, .spare_ps = 1.5F}
  });
  src.attr(la::tree_direct).set();
  static_assert(kPinTagsStamped == 19, "a pin-kind tag was added to LIVEHD_FOR_EACH_ATTR_TAG: stamp and check it here");

  gu::carry_pin_attrs(src, dst);

  EXPECT_EQ(dst.attr(la::bits).get(), 13);
  EXPECT_TRUE(dst.attr(la::pin_signed).has());
  EXPECT_FLOAT_EQ(dst.attr(la::pin_delay).get(), 2.5F);
  EXPECT_TRUE(dst.attr(la::pcrs_clock_driver).has());
  EXPECT_EQ(dst.attr(la::signal_roles).get(), la::signal_clock | la::signal_reset);
  EXPECT_EQ(dst.attr(la::mapped_net).get(), "g12");
  EXPECT_TRUE(dst.attr(la::preroute_net_exclude).has());
  EXPECT_EQ(dst.attr(la::pin_place).get(), Ann_place(10, 20, 0, 0));
  EXPECT_EQ(dst.attr(la::place_weight).get(), 2.0);
  EXPECT_EQ(dst.attr(la::match).get(), 42u);
  EXPECT_EQ(dst.attr(la::pin_name).get(), "wire_x");
  EXPECT_EQ(dst.attr(la::pin_offset).get(), 6);
  EXPECT_EQ(dst.attr(la::time_range).get().max, 3);
  EXPECT_EQ(dst.attr(la::pending_time).get().min, 1);
  EXPECT_EQ(dst.attr(la::declared_port_range).get().max, 4);
  EXPECT_EQ(dst.attr(la::drive_port).get(), 7U);
  EXPECT_EQ(dst.attr(la::pad_port).get(), 8U);
  ASSERT_EQ(dst.attr(la::planned_tree).get().size(), 2U);
  EXPECT_EQ(dst.attr(la::planned_tree).get()[1].width, 4);
  EXPECT_TRUE(dst.attr(la::tree_direct).has());
}

// HHDS aliases the sink and driver attribute slots at a port ID. Rewiring
// the sink must preserve the new driver's own width and signal role.
TEST(AttrCarry, SinkCopyLeavesTheDestinationDriverIntact) {
  hhds::GraphLibrary lib;
  auto graph = lib.create_io("sink_copy")->create_graph();
  auto src = gu::create_typed_node(*graph, Ntype_op::Not, 8);
  auto dst = gu::create_typed_node(*graph, Ntype_op::Not, 1);
  src.create_driver_pin(0).attr(la::signal_roles).set(la::signal_reset);
  auto from = src.create_sink_pin(0);
  from.attr(la::pin_offset).set(3);
  auto to = dst.create_sink_pin(0);
  gu::carry_pin_attrs(from, to);
  EXPECT_EQ(to.attr(la::pin_offset).get(), 3);
  auto driver = dst.create_driver_pin(0);
  EXPECT_EQ(gu::bits_of(driver), 1);
  EXPECT_FALSE(driver.attr(la::signal_roles).has());
}

// An absent attribute must stay absent -- a carrier that stamps defaults would
// turn "no color" into "color 0", which pass.partition reads as a real region.
TEST(AttrCarry, AbsentAttributesAreNotMaterialized) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_attr_carry_absent");
  auto gio = lib.create_io("carry_absent");
  auto g = gio->create_graph();

  auto src = gu::create_typed_node(*g, Ntype_op::Or);
  auto dst = gu::create_typed_node(*g, Ntype_op::Or);
  src.attr(la::color).set(int32_t{4});  // the only one set

  gu::carry_node_attrs(src, dst);

  EXPECT_EQ(dst.attr(la::color).get(), 4);
  EXPECT_FALSE(dst.attr(la::critical).has());
  EXPECT_FALSE(dst.attr(la::sta).has());
  EXPECT_FALSE(livehd::graph_util::Color_group::has(dst));
  EXPECT_FALSE(dst.attr(hhds::attrs::name).has());
  EXPECT_FALSE(dst.attr(la::proven).has());
  EXPECT_FALSE(dst.attr(la::lut).has());
  EXPECT_FALSE(dst.attr(la::coloring_info).has());
  EXPECT_FALSE(dst.attr(la::region_nesting).has());
  EXPECT_FALSE(dst.attr(la::simulation_init).has());
}
