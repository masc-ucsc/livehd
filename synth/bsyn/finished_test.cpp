// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "finished.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <vector>

#include "graph_library_singleton.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"

namespace livehd::bsyn {
namespace {
namespace gu = graph_util;
using Library = hhds::GraphLibrary;

std::shared_ptr<hhds::GraphIO> stage(Library& library, const std::string& name, const std::string& output = "Y") {
  if (auto known = library.find_io(name)) {
    return known;
  }
  auto io = library.create_io(name);
  io->add_input("A", 1);
  io->add_output(output, 2);
  io->set_bits("A", 1);
  io->set_bits(output, 1);
  return io;
}
// A module that passes `A` through a chain of cells.
void chain(Library& library, const std::string& name, const std::vector<std::string>& cells, const std::string& output = "Y") {
  auto io = stage(library, name, output);
  auto graph = io->create_graph();
  auto wire = graph->get_input_pin("A");
  for (size_t i = 0; i < cells.size(); ++i) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(stage(library, cells[i]));
    node.attr(hhds::attrs::name).set(std::format("g{}", i));
    wire.connect_sink(node.create_sink_pin("A"));
    wire = node.create_driver_pin("Y");
    gu::set_ubits(wire, 1);
  }
  wire.connect_sink(graph->get_output_pin(output));
}
std::vector<std::string> cells_of(Library& library, const std::string& name) {
  std::vector<std::string> cells;
  for (const auto node : library.find_io(name)->get_graph()->body().nodes()) {
    if (const auto io = node.get_subnode_io()) {
      cells.emplace_back(io->get_name());
    }
  }
  std::ranges::sort(cells);
  return cells;
}
std::string fresh_directory(const std::string& name) {
  const auto path = std::filesystem::path(testing::TempDir()) / name;
  std::filesystem::remove_all(path);
  return path.string();
}
using Cells = std::vector<std::string>;
using Names = Finished::Names;

// What the mapper left, and what the later steps made of it.
struct Flow {
  Library mapped, last;
  Finished::Digests digests;
  explicit Flow(const Cells& two = {"INV"}) {
    chain(mapped, "one", {"INV", "INV"});
    chain(mapped, "two", two);
    chain(mapped, "top", {"one", "two"});
    digests = Finished::digests(mapped);
    chain(last, "one", {"INVx4", "BUF", "INVx2"});
    chain(last, "two", {"INVx8"});
    chain(last, "top", {"BUF", "one", "two"});
  }
};

TEST(Finished, AModuleWithTheSameLogicTakesBackItsNetlist) {
  const Finished record(fresh_directory("finished"), "options");
  Flow before;
  EXPECT_FALSE(record.unchanged(before.digests));
  record.save(before.last, "top", before.digests);

  // The logic of `two` changed. The later steps of this run chose other cells for `one` too.
  Flow now({"INV", "INV", "INV"});
  const auto same = *record.unchanged(now.digests);
  EXPECT_EQ(same, (Names{"one", "top"}));
  Library design;
  chain(design, "one", {"INVx1", "INVx1"});
  chain(design, "two", {"INVx1", "INVx1", "INVx1"});
  chain(design, "top", {"one", "two"});
  EXPECT_FALSE(design.find_io("BUF"));
  EXPECT_EQ(record.restore(design, same), same);
  EXPECT_EQ(cells_of(design, "one"), (Cells{"BUF", "INVx2", "INVx4"}));
  EXPECT_EQ(cells_of(design, "two"), (Cells{"INVx1", "INVx1", "INVx1"}));
  EXPECT_EQ(cells_of(design, "top"), (Cells{"BUF", "one", "two"}));
  EXPECT_TRUE(design.find_io("BUF")) << "a cell this run has not used yet";

  // The next record replaces this one.
  record.save(design, "top", now.digests);
  EXPECT_EQ(record.unchanged(now.digests), (Names{"one", "top", "two"}));
  EXPECT_EQ(record.unchanged(before.digests), (Names{"one", "top"}));
}

TEST(Finished, PortsHaveToAgree) {
  const Finished record(fresh_directory("ports"), "options");
  Flow run;
  record.save(run.last, "top", run.digests);
  {
    Library design;  // `one` got another output since the mapper left it
    chain(design, "one", {"INVx1", "INVx1"}, "Z");
    chain(design, "two", {"INVx1"});
    EXPECT_EQ(record.restore(design, {"one", "two"}), (Names{"two"}));
    EXPECT_EQ(cells_of(design, "one"), (Cells{"INVx1", "INVx1"}));
  }
  Library design;  // the recorded netlist instantiates BUF with other pins
  stage(design, "BUF", "Z");
  chain(design, "one", {"INVx1", "INVx1"});
  chain(design, "two", {"INVx1"});
  EXPECT_EQ(record.restore(design, {"one", "two", "missing"}), (Names{"two"}));
}

TEST(Finished, ARecordOfSomethingElseCountsAsNone) {
  const auto directory = fresh_directory("other");
  Flow run;
  Finished({}, "options").save(run.last, "top", run.digests);
  EXPECT_FALSE(Finished({}, "options").unchanged(run.digests));
  const Finished record(directory, "options");
  record.save(run.last, "top", run.digests);
  EXPECT_EQ(record.unchanged(run.digests)->size(), 3U);
  EXPECT_FALSE(Finished(directory, "other options").unchanged(run.digests));
  const auto index = std::filesystem::path(directory) / "modules.txt";
  std::ofstream(index, std::ios::app) << "\"two\" 0\n";
  EXPECT_FALSE(record.unchanged(run.digests)) << "damaged";
  // Netlists without their index, or an index without its netlists.
  record.save(run.last, "top", run.digests);
  std::filesystem::remove(std::filesystem::path(directory) / "library.txt");
  EXPECT_TRUE(record.restore(run.mapped, *record.unchanged(run.digests)).empty());
  std::filesystem::remove(index);
  EXPECT_FALSE(record.unchanged(run.digests));
}

// An edit across two colors sent another signal through a port of `one`. The rounds after it keep that.
TEST(Finished, TheNetlistAfterAnEditAcrossColorsTellsItsLogic) {
  const Finished record(fresh_directory("crossed"), "options");
  const auto after = [](const Cells& one) {
    Flow run;
    Library edited;
    chain(edited, "one", one);
    Finished::crossed(run.digests, {"one", "gone"}, edited);
    return run.digests;
  };
  const auto digests = after({"INV"});
  EXPECT_FALSE(digests.contains("gone"));
  Flow run;
  record.save(run.last, "top", digests);
  EXPECT_EQ(record.unchanged(after({"INV"})), (Names{"one", "top", "two"}));
  EXPECT_EQ(record.unchanged(after({"BUF"})), (Names{"top", "two"}));
  EXPECT_EQ(record.unchanged(run.digests), (Names{"top", "two"})) << "no such edit this time";
  Library lost;
  Finished::crossed(run.digests, {"one"}, lost);
  EXPECT_EQ(record.unchanged(run.digests), (Names{"top", "two"}));
}

// The name of a color says nothing about its logic.
TEST(Finished, TheDigestFollowsTheLogic) {
  const auto digest = [](const Cells& cells, const std::string& output = "Y") {
    Library library;
    chain(library, "color", cells, output);
    return Finished::digests(library).at("color");
  };
  const auto base = digest({"INV", "BUF"});
  EXPECT_EQ(digest({"INV", "BUF"}), base);
  EXPECT_NE(digest({"BUF", "INV"}), base);
  EXPECT_NE(digest({"INV", "INV"}), base);
  EXPECT_NE(digest({"INV", "BUF"}, "Z"), base);
}

}  // namespace
}  // namespace livehd::bsyn
