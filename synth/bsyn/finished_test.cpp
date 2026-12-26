// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "finished.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <map>
#include <memory>
#include <vector>

#include "graph_library_singleton.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/tmap/test_library.hpp"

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
// A module that passes `A` through a chain of cells and modules. The instances of colors have no names.
bool named_instances = true;
void chain(Library& library, const std::string& name, const std::vector<std::string>& cells, const std::string& output = "Y") {
  auto io = stage(library, name, output);
  auto graph = io->create_graph();
  auto wire = graph->get_input_pin("A");
  for (size_t i = 0; i < cells.size(); ++i) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    const auto type = stage(library, cells[i]);
    node.set_subnode(type);
    if (!type->has_graph()) {
      node.set_name(std::format("g{}", i));
    } else if (named_instances) {
      node.set_name("u_" + cells[i]);
    }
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
using Modules = Finished::Modules;

Names names_of(const std::optional<Modules>& modules) {
  Names names;
  for (const auto& [name, logic] : modules.value_or(Modules{})) {
    names.insert(name);
  }
  return names;
}

// What the mapper left, and what the later steps made of it.
struct Flow {
  Library mapped, last;
  Finished::Modules digests;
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
  EXPECT_EQ(names_of(same), (Names{"one", "top"}));
  Library design;
  chain(design, "one", {"INVx1", "INVx1"});
  chain(design, "two", {"INVx1", "INVx1", "INVx1"});
  chain(design, "top", {"one", "two"});
  EXPECT_FALSE(design.find_io("BUF"));
  EXPECT_EQ(record.restore(design, same), names_of(same));
  EXPECT_EQ(cells_of(design, "one"), (Cells{"BUF", "INVx2", "INVx4"}));
  EXPECT_EQ(cells_of(design, "two"), (Cells{"INVx1", "INVx1", "INVx1"}));
  EXPECT_EQ(cells_of(design, "top"), (Cells{"BUF", "one", "two"}));
  EXPECT_TRUE(design.find_io("BUF")) << "a cell this run has not used yet";

  // The next record replaces this one.
  record.save(design, "top", now.digests);
  EXPECT_EQ(names_of(record.unchanged(now.digests)), (Names{"one", "top", "two"}));
  EXPECT_EQ(names_of(record.unchanged(before.digests)), (Names{"one", "top"}));
}

TEST(Finished, PortsHaveToAgree) {
  const Finished record(fresh_directory("ports"), "options");
  Flow run;
  record.save(run.last, "top", run.digests);
  auto same = run.digests;
  same.erase("top");
  {
    Library design;  // `one` got another output since the mapper left it
    chain(design, "one", {"INVx1", "INVx1"}, "Z");
    chain(design, "two", {"INVx1"});
    EXPECT_EQ(record.restore(design, same), (Names{"two"}));
    EXPECT_EQ(cells_of(design, "one"), (Cells{"INVx1", "INVx1"}));
  }
  Library design;  // the recorded netlist instantiates BUF with other pins
  stage(design, "BUF", "Z");
  chain(design, "one", {"INVx1", "INVx1"});
  chain(design, "two", {"INVx1"});
  same["missing"].mapped = "digest";
  EXPECT_EQ(record.restore(design, same), (Names{"two"}));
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
  std::ofstream(index, std::ios::app) << "\"two\" \"\" 0 0\n";
  EXPECT_FALSE(record.unchanged(run.digests)) << "damaged";
  // Netlists without their index, or an index without its netlists.
  record.save(run.last, "top", run.digests);
  std::filesystem::remove(std::filesystem::path(directory) / "library.txt");
  EXPECT_TRUE(record.restore(run.mapped, *record.unchanged(run.digests)).empty());
  std::filesystem::remove(index);
  EXPECT_FALSE(record.unchanged(run.digests));
}

// An edit across two colors sent another signal through a port of `one`. The rounds after it keep that.
TEST(Finished, TheEditsAcrossColorsTellTheLogicOfTheirModules) {
  const Finished record(fresh_directory("crossed"), "options");
  const auto after = [](uint64_t edits) {
    Flow run;
    Finished::crossed(run.digests, {
                                       {"gone", {edits, 1}},
                                       { "one", {edits, 1}}
    });
    return run.digests;
  };
  Flow run;
  record.save(run.last, "top", after(7));
  EXPECT_EQ(names_of(record.unchanged(after(7))), (Names{"one", "top", "two"}));
  EXPECT_EQ(names_of(record.unchanged(after(8))), (Names{"top", "two"}));
  EXPECT_EQ(names_of(record.unchanged(run.digests)), (Names{"top", "two"})) << "no such edit this time";
}

TEST(Finished, RestoreSkipsAPartialGroup) {
  const Finished record(fresh_directory("restore_group"), "options");
  Flow run;
  Finished::crossed(run.digests, {{"one", {7, 1}}, {"two", {7, 1}}});
  record.save(run.last, "top", run.digests);
  auto current = run.digests;
  current.at("two").mapped.clear();
  const auto same = record.unchanged(current);
  ASSERT_TRUE(same);
  EXPECT_EQ(record.restore(run.mapped, *same), Names{"top"});
  EXPECT_EQ(cells_of(run.mapped, "one"), (Cells{"INV", "INV"}));
}

// Without a search there are no such edits. The modules can still come back with those of the last run, all of them together.
class Carried_modules : public testing::Test {
protected:
  const tmap::Match_library cells_ = tmap::test::library_of("library(cells) {\n" + tmap::test::cell("INV", 1, {"A"}, "!A") + tmap::test::cell("INVx1", 1, {"A"}, "!A")
                                                            + tmap::test::cell("INVx2", 2, {"A"}, "!A") + tmap::test::cell("INVx4", 4, {"A"}, "!A")
                                                            + tmap::test::cell("INVx8", 8, {"A"}, "!A") + tmap::test::cell("BUF", 1, {"A"}, "A")
                                                            + tmap::test::cell("AND2", 2, {"A", "B"}, "A&B") + "}\n");
  const std::string mapper_ = fresh_directory("carried_mapper");
  const Finished record_{fresh_directory("carried"), "options", mapper_};

  void save(const Finished::Crossings& edits, Library* last = nullptr) {
    Flow run;
    Finished::crossed(run.digests, edits);
    record_.save(last ? *last : run.last, "top", run.digests);
    Finished::save_mapper(mapper_, run.mapped, "top", run.digests);
  }
  struct Result {
    Names whole, parts;
    Modules mapped;
    std::map<std::string, Cells> cells;
    std::unique_ptr<Flow> design;
  };
  // A run whose mapper gives `two` these cells.
  Result carry(const Cells& two = {"INV"}) {
    Result result{.design = std::make_unique<Flow>(two)};
    result.mapped = result.design->digests;
    const auto carried = record_.carry(result.design->mapped, result.mapped, cells_);
    result.whole = carried.part.modules;
    for (const auto& [name, settled] : carried.part.cells) {
      result.parts.insert(name);
    }
    for (const auto* name : {"one", "two", "top"}) {
      result.cells[name] = cells_of(result.design->mapped, name);
    }
    return result;
  }
};
const Cells kEdited{"INV", "INV", "INV"};

TEST_F(Carried_modules, WithoutARecordNothingComesBack) {
  const auto none = carry();
  EXPECT_EQ(none.whole, Names{});
  EXPECT_EQ(none.cells.at("one"), (Cells{"INV", "INV"}));
}

TEST_F(Carried_modules, AnExplicitInstanceSurvivesAnOtherwiseIdenticalMapping) {
  save({});
  Flow run;
  auto graph = run.mapped.find_io("one")->get_graph();
  auto gate = graph->get_output_pin("Y").get_driver_pin().get_master_node();
  gate.attr(attrs::user_cell).set({});
  auto mapped = Finished::digests(run.mapped);
  EXPECT_FALSE(record_.unchanged(mapped)->contains("one"));
  const auto result = record_.carry(run.mapped, mapped, cells_);
  EXPECT_FALSE(result.part.modules.contains("one"));
  const auto driver = graph->get_output_pin("Y").get_driver_pin().get_master_node();
  EXPECT_TRUE(driver.attr(attrs::user_cell).has());
  EXPECT_EQ(driver.get_subnode_io()->get_name(), "INV");
}

TEST_F(Carried_modules, ARoutingExclusionSurvivesAnOtherwiseIdenticalMapping) {
  save({});
  Flow run;
  const auto graph = run.mapped.find_io("one")->get_graph();
  graph->get_output_pin("Y").get_driver_pin().attr(attrs::preroute_net_exclude).set();
  auto mapped = Finished::digests(run.mapped);
  EXPECT_FALSE(record_.unchanged(mapped)->contains("one"));
  EXPECT_FALSE(record_.carry(run.mapped, mapped, cells_).part.modules.contains("one"));
  EXPECT_TRUE(gu::preroute_net_excluded(graph->get_output_pin("Y").get_driver_pin()));
}

TEST_F(Carried_modules, AnIndexCannotAuthorizeAnotherNetlist) {
  const auto directory = fresh_directory("different_netlist");
  const Finished record(directory, "options");
  Flow before;
  record.save(before.last, "top", before.digests);
  // Keep a valid index but replace the graph files with another run's.
  // The same ports now have the opposite function.
  Library other;
  chain(other, "one", {"INV"});
  chain(other, "two", {"INVx8"});
  chain(other, "top", {"BUF", "one", "two"});
  other.save(directory);
  auto same = record.unchanged(before.digests);
  ASSERT_TRUE(same && same->contains("one"));
  EXPECT_FALSE(record.restore(before.mapped, *same).contains("one"));
  EXPECT_EQ(cells_of(before.mapped, "one"), (Cells{"INV", "INV"}));
  Flow now;
  EXPECT_FALSE(record.carry(now.mapped, now.digests, cells_).part.modules.contains("one"));
  EXPECT_EQ(cells_of(now.mapped, "one"), (Cells{"INV", "INV"}));

  // Saving the good design again should repair the record.
  record.save(before.last, "top", before.digests);
  EXPECT_TRUE(record.restore(now.mapped, *same).contains("one"));
  EXPECT_EQ(cells_of(now.mapped, "one"), (Cells{"BUF", "INVx2", "INVx4"}));
}

TEST_F(Carried_modules, AnEditedModuleKeepsItsEqualPart) {
  save({});
  const auto same = carry();
  EXPECT_EQ(same.whole, (Names{"one", "top", "two"}));
  EXPECT_EQ(same.cells.at("one"), (Cells{"BUF", "INVx2", "INVx4"}));
  // Three inverters in place of one: the one of the last run does it too.
  const auto edited = carry(kEdited);
  EXPECT_EQ(edited.whole, (Names{"one", "top"}));
  EXPECT_EQ(edited.parts, Names{"two"});
  EXPECT_EQ(edited.cells.at("top"), (Cells{"BUF", "one", "two"}));
}

TEST_F(Carried_modules, ModulesThatEditsLinkComeBackTogether) {
  save({
      {"one", {7, 1}},
      {"top", {7, 0}}
  });
  const auto same = carry();
  EXPECT_EQ(same.whole, (Names{"one", "top", "two"}));
  EXPECT_EQ(same.mapped.at("one").edits, 7U) << "what the next record has to say about it";
  EXPECT_EQ(same.mapped.at("top").edits, 7U);
  EXPECT_EQ(carry(kEdited).whole, (Names{"one", "top"})) << "no edit reaches the module that changed";

  save({
      {"one", {7, 1}},
      {"two", {7, 1}},
      {"top", {7, 0}}
  });
  EXPECT_EQ(carry().whole, (Names{"one", "top", "two"}));
  const auto edited = carry(kEdited);
  EXPECT_EQ(edited.whole, Names{}) << "the wires in the top are for the edits that did not come back";
  EXPECT_EQ(edited.parts, (Names{"one", "top", "two"})) << "their logic is judged by itself";
  EXPECT_EQ(edited.mapped.at("one").edits, 0U);
}

// The edit let `two` read the input of `one` past it, through a new port.
class Rewired_modules : public Carried_modules, public testing::WithParamInterface<bool> {
protected:
  void TearDown() override { named_instances = true; }
  void SetUp() override {
    named_instances = GetParam();
    Library last;
    chain(last, "one", {"INVx4", "BUF", "INVx2"});
    chain(last, "two", {"INVx8"});
    auto two = last.find_io("two");
    two->add_input("bsx", 3);
    two->set_bits("bsx", 1);
    auto graph = two->get_graph();
    auto cell = graph->get_output_pin("Y").get_driver_pin().get_master_node();
    cell.get_sink_pin("A").del_sink(graph->get_input_pin("A"));
    graph->get_input_pin("bsx").connect_sink(cell.get_sink_pin("A"));
    chain(last, "top", {"BUF", "one", "two"});
    auto top = last.find_io("top")->get_graph();
    for (const auto node : top->body().nodes()) {
      if (node.get_subnode_io() && node.get_subnode_io()->get_name() == "two") {
        for (const auto from : top->body().nodes()) {
          if (from.get_name() == "g0") {
            from.get_driver_pin("Y").connect_sink(node.create_sink_pin("bsx"));
          }
        }
      }
    }
    save({
             {"one", {7, 1}},
             {"two", {7, 1}},
             {"top", {7, 0}}
    }, &last);
  }
  // The driver of an input of `two` in the top, behind its trees: a port or a module.
  static std::string driver(Library& library, const std::string& port) {
    for (const auto node : library.find_io("top")->get_graph()->body().nodes()) {
      if (node.get_subnode_io() && node.get_subnode_io()->get_name() == "two") {
        auto pin = node.get_sink_pin(port).get_driver_pin();
        while (!gu::is_graph_input_pin(pin) && pin.get_master_node().get_subnode_io()->get_name() == "BUF") {
          pin = pin.get_master_node().get_sink_pin("A").get_driver_pin();
        }
        return std::string(gu::is_graph_input_pin(pin) ? pin.get_pin_name() : pin.get_master_node().get_subnode_io()->get_name());
      }
    }
    return {};
  }
};

INSTANTIATE_TEST_SUITE_P(Finished, Rewired_modules, testing::Bool(), [](const auto& test) { return test.param ? "Named" : "Unnamed"; });

TEST_P(Rewired_modules, TheModuleAroundThemGetsTheWiresAgain) {
  EXPECT_EQ(carry().whole, (Names{"one", "top", "two"}));
  // The top has more in it this time.
  Library design;
  chain(design, "one", {"INV", "INV"});
  chain(design, "two", {"INV"});
  chain(design, "top", {"one", "two", "INV", "INV"});
  auto mapped = Finished::digests(design);
  const auto carried = record_.carry(design, mapped, cells_);
  EXPECT_EQ(carried.part.modules, (Names{"one", "two"}));
  EXPECT_EQ(driver(design, "A"), "one");
  EXPECT_EQ(driver(design, "bsx"), "A");
  EXPECT_EQ(cells_of(design, "two"), Cells{"INVx8"});
  EXPECT_NE(mapped.at("top").edits, 0U);
  EXPECT_NE(mapped.at("top").edits, 7U);
}

TEST_P(Rewired_modules, NotWhereTheyReadOtherNets) {
  // `one` reads another net than before.
  Library design;
  chain(design, "one", {"INV", "INV"});
  chain(design, "two", {"INV"});
  chain(design, "top", {"INV", "one", "two"});
  auto mapped = Finished::digests(design);
  const auto carried = record_.carry(design, mapped, cells_);
  EXPECT_EQ(carried.part.modules, Names{});
  EXPECT_FALSE(design.find_io("two")->has_input("bsx"));
  EXPECT_EQ(mapped.at("two").edits, 0U);
}

TEST_P(Rewired_modules, NotForAnotherReader) {
  // The net between them has a third reader now: the edit may have sent another signal through it.
  Library design;
  chain(design, "one", {"INV", "INV"});
  chain(design, "two", {"INV"});
  chain(design, "top", {"one", "two"});
  auto io = design.find_io("top");
  io->add_output("Z", 3);
  io->set_bits("Z", 1);
  auto top = io->get_graph();
  for (const auto node : top->body().nodes()) {
    if (node.get_subnode_io() && node.get_subnode_io()->get_name() == "one") {
      node.get_driver_pin("Y").connect_sink(top->get_output_pin("Z"));
    }
  }
  auto mapped = Finished::digests(design);
  EXPECT_EQ(record_.carry(design, mapped, cells_).part.modules, Names{});
}

TEST_P(Rewired_modules, NotForAnotherInstance) {
  Library design;
  chain(design, "one", {"INV", "INV"});
  chain(design, "two", {"INV"});
  chain(design, "more", {"two"});
  chain(design, "top", {"one", "two", "more"});
  auto mapped = Finished::digests(design);
  EXPECT_EQ(record_.carry(design, mapped, cells_).part.modules, Names{});
}

// The name of a color says nothing about its logic.
TEST(Finished, TheDigestFollowsTheLogic) {
  const auto digest = [](const Cells& cells, const std::string& output = "Y") {
    Library library;
    chain(library, "color", cells, output);
    return Finished::digests(library).at("color").mapped;
  };
  const auto base = digest({"INV", "BUF"});
  EXPECT_EQ(digest({"INV", "BUF"}), base);
  EXPECT_NE(digest({"BUF", "INV"}), base);
  EXPECT_NE(digest({"INV", "INV"}), base);
  EXPECT_NE(digest({"INV", "BUF"}, "Z"), base);
}

}  // namespace
}  // namespace livehd::bsyn
