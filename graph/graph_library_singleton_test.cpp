// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "graph_library_singleton.hpp"

#include <cstdlib>
#include <filesystem>
#include <stdexcept>

#include "gtest/gtest.h"
#include "node_util.hpp"

namespace {
using Registry = livehd::Hhds_graph_library;
class GraphLibrarySingleton : public ::testing::Test {
protected:
  std::string path;
  void SetUp() override {
    path = (std::filesystem::temp_directory_path() / "livehd-library-XXXXXX").string();
    ASSERT_NE(mkdtemp(path.data()), nullptr);
  }
  void TearDown() override { std::filesystem::remove_all(path); }
};

TEST_F(GraphLibrarySingleton, ClockCellPinIdsSurviveReload) {
  namespace gu = livehd::graph_util;
  constexpr auto op = Ntype_op::Clock_cell;
  EXPECT_EQ(Ntype::get_sink_pid(op, "clk_ref"), 2);
  EXPECT_EQ(Ntype::get_sink_pid(op, "div"), 3);
  EXPECT_EQ(Ntype::get_sink_pid(op, "en"), 4);
  EXPECT_EQ(Ntype::get_sink_pid(op, "invert"), 6);
  EXPECT_EQ(Ntype::get_sink_pid(op, "clock_gate_optional_enable"), 7);
  EXPECT_EQ(Ntype::get_sink_pid(op, "clock_gate_optional_enable_extra"), hhds::Port_invalid);
  EXPECT_EQ(Ntype::get_sink_name(op, 7), "clock_gate_optional_enable");
  {
    Registry::Scoped_instance scope(path);
    auto io = Registry::instance(path).create_io("cell");
    io->add_input("parent", 1);
    io->add_input("required", 2);
    io->add_input("optional", 3);
    io->add_output("out", 4);
    auto graph = io->create_graph();
    auto cell = gu::create_typed_node(*graph, op);
    graph->get_input_pin("parent").connect_sink(gu::setup_sink_by_name(cell, "clk_ref"));
    graph->get_input_pin("required").connect_sink(gu::setup_sink_by_name(cell, "en"));
    graph->get_input_pin("optional").connect_sink(gu::setup_sink_by_name(cell, "clock_gate_optional_enable"));
    cell.create_driver_pin(0).connect_sink(graph->get_output_pin("out"));
    Registry::save(path);
  }
  Registry::Scoped_instance scope(path);
  const auto io = Registry::instance(path).find_io("cell");
  ASSERT_TRUE(io);
  const auto graph = io->get_graph();
  ASSERT_TRUE(graph);
  unsigned count = 0;
  for (const auto& n : graph->body().nodes()) {
    if (gu::type_op_of(n) == op) {
      ++count;
      EXPECT_EQ(gu::get_driver_of_sink_name(n, "clk_ref"), graph->get_input_pin("parent"));
      EXPECT_EQ(gu::get_driver_of_sink_name(n, "en"), graph->get_input_pin("required"));
      EXPECT_EQ(gu::get_driver_of_sink_name(n, "clock_gate_optional_enable"), graph->get_input_pin("optional"));
    }
  }
  EXPECT_EQ(count, 1u);
}

TEST_F(GraphLibrarySingleton, RepeatedScopesReleaseBodiesAndLeaveDiskUntouched) {
  const auto count = Registry::registered_instances();
  std::weak_ptr<hhds::GraphIO> weak;
  for (unsigned i = 0; i < 32; ++i) {
    {
      Registry::Scoped_instance scope(path);
      auto& library = Registry::instance(path + "/./");
      auto io = library.find_io("saved");
      if (i == 0) {
        ASSERT_FALSE(io);
        io = library.create_io("saved");
        io->add_input("a", 1);
        io->add_output("y", 2);
        auto graph = io->create_graph();
        graph->get_input_pin("a").connect_sink(graph->get_output_pin("y"));
        Registry::save(path);
      } else {
        ASSERT_TRUE(io);
        ASSERT_TRUE(io->get_graph());
      }
      weak = io;
      EXPECT_EQ(Registry::registered_instances(), count + 1);
    }
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(Registry::registered_instances(), count);
    EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(path) / "library.txt"));
  }
}

TEST_F(GraphLibrarySingleton, RetryReadsTheNewArtifactWithoutThePreviousSpecializations) {
  for (const auto* name : {"first", "second"}) {
    Registry::Scoped_instance scope(path, Registry::Scoped_instance::Load::on_first_use);
    EXPECT_THROW(Registry::Scoped_instance duplicate(path), std::logic_error);
    hhds::GraphLibrary artifact;
    auto body = artifact.create_io(name)->create_graph();
    ASSERT_TRUE(body);
    artifact.save(path);
    Registry::save(path);  // A reserved path has no in-memory changes to publish.
    auto& lib = Registry::instance(path);
    ASSERT_TRUE(lib.find_io(name));
    EXPECT_FALSE(lib.find_io("specialized"));
    ASSERT_TRUE(lib.create_io("specialized")->create_graph());
  }
}

TEST_F(GraphLibrarySingleton, ExceptionReleasesScopeAndNestedClaimCannotReplaceIt) {
  const auto count = Registry::registered_instances();
  std::weak_ptr<hhds::GraphIO> weak;
  EXPECT_THROW(
      {
        Registry::Scoped_instance scope(path);
        auto& library = Registry::instance(path);
        weak = library.create_io("private");
        EXPECT_THROW(Registry::Scoped_instance duplicate(path + "/./"), std::logic_error);
        EXPECT_TRUE(library.find_io("private"));
        throw std::runtime_error("injected failure");
      },
      std::runtime_error);
  EXPECT_TRUE(weak.expired());
  EXPECT_EQ(Registry::registered_instances(), count);
}

TEST_F(GraphLibrarySingleton, PermanentRegistrationCannotBeScoped) {
  auto& library = Registry::instance(path);
  auto io = library.create_io("permanent");
  EXPECT_THROW(Registry::Scoped_instance scope(path), std::logic_error);
  EXPECT_EQ(Registry::instance(path).find_io("permanent"), io);
}
}  // namespace

// copy_with_callees brings every module a body calls, a body-less
// declaration included: a saved copy whose Sub names a missing module breaks
// every later reader.
TEST_F(GraphLibrarySingleton, CopyWithCalleesKeepsBodyLessDeclarations) {
  hhds::GraphLibrary src;
  auto marker = src.create_io("marker");  // declaration only
  marker->add_input("cond", 1);
  marker->set_bits("cond", 1);
  marker->set_unsign("cond", true);
  auto leaf = src.create_io("leaf");
  leaf->add_input("a", 1);
  leaf->add_output("y", 2);
  auto leaf_body = leaf->create_graph();
  leaf_body->get_input_pin("a").connect_sink(leaf_body->get_output_pin("y"));
  auto top = src.create_io("top");
  top->add_input("a", 1);
  top->add_output("y", 2);
  auto body = top->create_graph();
  auto call = body->create_node();
  call.set_subnode(leaf);
  body->get_input_pin("a").connect_sink(call.create_sink_pin(1));
  call.create_driver_pin(2).connect_sink(body->get_output_pin("y"));
  auto check = body->create_node();
  check.set_subnode(marker);
  body->get_input_pin("a").connect_sink(check.create_sink_pin(1));

  hhds::GraphLibrary dst;
  ASSERT_TRUE(livehd::copy_with_callees(dst, src, "top"));
  ASSERT_TRUE(dst.find_io("top"));
  ASSERT_TRUE(dst.find_io("leaf"));
  EXPECT_TRUE(dst.find_io("leaf")->has_graph());
  const auto copied = dst.find_io("marker");
  ASSERT_TRUE(copied);
  EXPECT_FALSE(copied->has_graph());
  ASSERT_EQ(copied->get_input_pin_decls().size(), 1u);
  EXPECT_EQ(copied->get_bits("cond"), 1u);
  EXPECT_TRUE(copied->is_unsign("cond"));
  EXPECT_FALSE(livehd::copy_with_callees(dst, src, "missing"));
}
