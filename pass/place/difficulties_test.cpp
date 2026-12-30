// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "difficulties.hpp"

#include <algorithm>
#include <format>
#include <fstream>

#include "core/diag.hpp"
#include "core/file_utils.hpp"
#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
namespace fs = std::filesystem;
using Difficulty = Difficulties::Difficulty;
using Settings = Difficulties::Settings;
using Json = rapidjson::Document;
using Over = std::vector<Legroute_plan_report::Gcell_over>;

constexpr const char* kFloorplan = "synth.place.floorplan";
constexpr const char* kChannel = "synth.place.macro.channel_tracks";
constexpr const char* kSpread = "synth.place.spread";

Settings only(const char* name, const char* value) { return Settings(1, {name, value}); }
std::string text(const rapidjson::Value& v, const char* key) { return v.HasMember(key) && v[key].IsString() ? v[key].GetString() : ""; }

// Two memories, 20 x 40 um, side by side with a channel of 10 um between them, on a die of 100 x 100 um.
struct Record : testing::Test {
  fs::path dir = fs::path(testing::TempDir()) / testing::UnitTest::GetInstance()->current_test_info()->name();
  fs::path file = dir / "place_difficulties.json";
  physical::Technology tech;
  physical::Floorplan frame;
  Settings given{
      {        "synth.place", "true"},
      {"synth.place.density",  "0.7"}
  };
  Difficulties::Rules rules{.design = "top", .meaning = {}, .refusal = {}};
  Difficulties::Color_of color = [](size_t) { return std::string("core.alu"); };
  // One full channel between the memories, and the first two answers to it.
  const Over hot{over("route_v", 45, 51, 30, 20)};
  const Settings both{
      { kSpread, "core.alu"},
      {kChannel,   "15.000"}
  };

  void SetUp() override {
    fs::remove_all(dir);
    fs::create_directories(dir);
    diag::sink().clear();
    tech.routing_layers.push_back("signal");
    tech.layers["signal"].pitch_y = 1;
    tech.layers["signal"].direction = "HORIZONTAL";
    auto& ram = tech.macros["ram"];
    ram.klass = "BLOCK";
    ram.width = 20;
    ram.height = 40;
    frame.dbu = 1000;
    frame.die = {0, 0, 100000, 100000};
    for (const auto& [name, x] : {
             std::pair{ "left_ram", 20000},
             std::pair{"right_ram", 50000}
    }) {
      auto& c = frame.components.emplace_back();
      c.name = name;
      c.macro = "ram";
      c.place.x = x;
      c.place.y = 30000;
      c.place.status = physical::Status::FIXED;
    }
    tech.macros["cell"].klass = "CORE";
    add_cell("u1", 44500, 50500);
    add_cell("u2", 5000, 5000);
  }
  // A debug build stops at a warning with another category.
  void TearDown() override {
    for (const auto& r : diag::sink().records()) {
      EXPECT_TRUE(diag::is_known_category(r.category)) << r.code << ": " << r.category;
    }
  }
  void add_cell(const char* name, int64_t x, int64_t y) {
    auto& cell = frame.components.emplace_back();
    cell.name = name;
    cell.macro = "cell";
    cell.place.x = x;
    cell.place.y = y;
    cell.place.status = physical::Status::PLACED;
  }

  static Legroute_plan_report::Gcell_over over(const char* term, double x, double y, double need, double have) {
    return {term, int(x / 2), int(y / 2), x, y, need / have, need, have};
  }
  // Places that do not touch, with the cell u2 in the first of them.
  static Over apart(int n) {
    Over out;
    for (int i = 0; i < n; ++i) {
      out.push_back(over("density", 5 + 10 * (i % 10), 5 + 10 * (i / 10), 120, 100));
    }
    return out;
  }
  // A plan with gcells of 2 x 2 um that is over its tracks, sites or pins at some of them.
  static Legroute_plan_report plan(const Over& over) {
    Legroute_plan_report p;
    p.tile_width_dbu = p.tile_height_dbu = 2000;
    p.cols = p.rows = 50;
    p.full_gcells = over;
    return p;
  }
  void placed(Difficulties& d, const Over& found) const { d.planned(frame, tech, plan(found), !found.empty(), 1, color, nullptr); }
  // One run of the flow on the same command: what it adds to the options, and what its global route finds.
  Settings run(const Over& found) {
    Difficulties d(file, rules);
    const auto added = d.choose(given);
    placed(d, found);
    d.close();
    references();
    return added;
  }
  Settings next() const { return Difficulties(file, rules).choose(given); }

  Json read() const {
    Json doc;
    doc.Parse(file_utils::read_file(file.string()).value_or("").c_str());
    EXPECT_FALSE(doc.HasParseError());
    return doc;
  }
  // The difficulties that an adjustment answers are in the file.
  void references() const {
    std::set<int> listed;
    const auto doc = read();
    for (const auto& d : doc["difficulties"].GetArray()) {
      listed.insert(d.IsObject() ? d["id"].GetInt() : 0);
    }
    for (const auto& e : doc["adjustments"].GetArray()) {
      if (e.IsObject() && e.HasMember("for")) {
        for (const auto& id : e["for"].GetArray()) {
          EXPECT_TRUE(listed.contains(id.GetInt())) << id.GetInt();
        }
      }
    }
  }
  void write(const std::string& text) const { std::ofstream(file) << text; }
  // The first `from` in the file.
  void edit(std::string_view from, std::string_view to) const {
    auto now = file_utils::read_file(file.string()).value_or("");
    const auto at = now.find(from);
    ASSERT_NE(at, std::string::npos) << from;
    write(now.replace(at, from.size(), to));
  }
  // "STATUS VALUE" of each adjustment with this option.
  std::vector<std::string> entries(const char* option) const {
    std::vector<std::string> out;
    const auto doc = read();
    for (const auto& e : doc["adjustments"].GetArray()) {
      if (e["options"].HasMember(option)) {
        out.push_back(text(e, "status") + " " + text(e["options"], option));
      }
    }
    return out;
  }
  static size_t warnings(std::string_view code) { return size_t(std::ranges::count(diag::sink().records(), code, &diag::Diagnostic::code)); }
};
using Names = std::vector<std::string>;

TEST_F(Record, NeighborsBecomeOnePlaceWithTheWorstNeedAndHave) {
  // Three gcells in a diagonal line, one of another kind on top of them, and one far away.
  run({over("route_v", 45, 41, 30, 20), over("route_v", 47, 43, 44, 20), over("route_v", 49, 45, 25, 20), over("pins", 47, 43, 9, 8),
       over("route_v", 91, 91, 22, 20)});
  const auto doc = read();
  const auto& list = doc["difficulties"];
  ASSERT_EQ(list.Size(), 3u);
  EXPECT_EQ(text(list[0], "kind"), "route_v");
  EXPECT_EQ(list[0]["places"].GetInt(), 3);
  EXPECT_DOUBLE_EQ(list[0]["need"].GetDouble(), 44);
  EXPECT_DOUBLE_EQ(list[0]["have"].GetDouble(), 20);
  EXPECT_EQ(text(list[0], "unit"), "tracks");
  EXPECT_DOUBLE_EQ(list[0]["box_um"][0].GetDouble(), 44);
  EXPECT_DOUBLE_EQ(list[0]["box_um"][3].GetDouble(), 46);
  EXPECT_DOUBLE_EQ(list[0]["worst_um"][0].GetDouble(), 47);
  EXPECT_EQ(text(list[1], "kind"), "pins");
  EXPECT_EQ(list[2]["places"].GetInt(), 1);
}

TEST_F(Record, PlacesOfAPlanInWordsWithoutAFile) {
  auto p = plan({over("route_v", 45, 41, 30, 20), over("route_v", 47, 43, 44, 20), over("pins", 91, 91, 9, 8), over("density", 25, 35, 105, 100)});
  p.failures.resize(2);
  const auto found = Difficulties::places(frame, tech, p);
  ASSERT_EQ(found.size(), 4u);
  EXPECT_EQ(found[0].text(), "2 nets unconnected");
  EXPECT_EQ(found[1].text(), "between left_ram (left) and right_ram (right), 10.00 um apart: 44 tracks for 20");
  EXPECT_EQ(found[1].places, 2u);
  ASSERT_TRUE(found[1].box);
  EXPECT_DOUBLE_EQ(found[1].box->xl, 44);
  EXPECT_DOUBLE_EQ(found[1].box->yh, 44);
  EXPECT_EQ(found[2].text(), "upper right of the die, no macro beside it: 9 pins for 8");
  EXPECT_EQ(found[3].text(), "over left_ram: 105 sites for 100");
  EXPECT_FALSE(fs::exists(file));
}

TEST_F(Record, PlaceNamesTheMacrosAndHowMuchTheirChannelLacks) {
  run(hot);
  const auto doc = read();
  const auto& d = doc["difficulties"][0];
  EXPECT_EQ(text(d, "where"), "between left_ram (left) and right_ram (right), 10.00 um apart");
  EXPECT_DOUBLE_EQ(d["short_um"].GetDouble(), 5);
  EXPECT_EQ(entries(kChannel), Names{"proposed 15.000"});
  // Sideways wires do not need a wider channel between left and right, and a wide space is no channel.
  fs::remove(file);
  run({over("route_h", 45, 51, 30, 20)});
  EXPECT_EQ(entries(kChannel), Names{});
  auto& above = frame.components.emplace_back(frame.components[0]);
  above.name = "upper_ram";
  above.place.y = 76000;
  const Over full{over("route_h", 45, 51, 30, 20), over("route_v", 89, 51, 28, 20), over("route_h", 25, 73, 26, 20)};
  const auto found = Difficulties::places(frame, tech, plan(full));
  ASSERT_EQ(found.size(), 3u);
  EXPECT_EQ(found[0].axis, 0);
  EXPECT_EQ(found[1].where, "between right_ram (left) and right edge of the die (right), 30.00 um apart");
  EXPECT_EQ(found[1].axis, 0);
  EXPECT_EQ(found[2].where, "between left_ram (below) and upper_ram (above), 6.00 um apart");
  EXPECT_EQ(found[2].axis, 'y');
}

TEST_F(Record, NetsAndColorsAreThoseOfTheGcells) {
  // The routing grid starts at the first row, here at 1 um: this gcell has one of the cells and not u1.
  add_cell("inside", 46500, 52500);
  color = [&](size_t i) { return std::string(frame.components[i].name.view()); };
  gcell::Hints routes;
  routes.cols = routes.rows = 50;
  routes.nets["calm"].gcells = {25 * 50 + 22};
  auto& busy = routes.nets["busy"];
  busy.gcells = {25 * 50 + 22};
  busy.pressure = 1.4f;
  auto p = plan({
      {"route_v", 22, 25, 46, 52, 1.5, 30, 20},
      {   "pins", 22, 25, 46, 52, 1.1, 11, 10}
  });
  p.failures.emplace_back().net_name = "lost";
  p.failures.emplace_back().net_name = "gone";
  p.buffer_demand.starved_nets = {0};
  frame.nets.emplace_back().name = "far";
  Difficulties d(file, rules);
  d.choose(given);
  d.solved(
      std::vector<Difficulties::Sample>{
          {.5, 100},
          {.1, 120}
  },
      .1, 2);
  d.planned(frame, tech, p, true, 1, color, &routes);
  const auto doc = read();
  std::map<std::string, std::vector<std::string>> nets, colors;
  for (const auto& e : doc["difficulties"].GetArray()) {
    for (const auto& n : e["nets"].GetArray()) {
      nets[text(e, "kind")].push_back(n.GetString());
    }
    for (const auto& c : e["colors"].GetArray()) {
      colors[text(e, "kind")].push_back(c.GetString());
    }
  }
  EXPECT_EQ(nets, (std::map<std::string, Names>{
                      {     "route_v",         {"busy"}},
                      { "unconnected", {"lost", "gone"}},
                      {"no_repeaters",          {"far"}}
  }));
  EXPECT_EQ(colors, (std::map<std::string, Names>{
                        {"route_v", {"inside"}},
                        {   "pins", {"inside"}}
  }));
  EXPECT_EQ(doc["runs"][0]["places"].GetInt(), 5);
  EXPECT_EQ(doc["runs"][0]["effort"]["padded_cells"].GetInt(), 2);
  EXPECT_EQ(entries(kSpread), Names{"proposed inside"});
}

TEST_F(Record, FailedRecipeIsNotRepeated) {
  EXPECT_TRUE(run(hot).empty());
  Names tried;
  for (int i = 0; i < 2; ++i) {
    const auto added = run(hot);
    ASSERT_EQ(added.size(), 1u);
    tried.push_back(added[0].first);
  }
  // A wider channel makes the generated core larger, so it is the last one.
  EXPECT_EQ(tried, (Names{kSpread, kChannel}));
  // Nothing is left: the run repeats, with a warning. A place that is worse now asks for nothing that failed before.
  EXPECT_TRUE(run({over("route_v", 45, 51, 40, 20)}).empty());
  EXPECT_EQ(warnings("place-difficulties-repeat"), 1u);
  const auto doc = read();
  EXPECT_EQ(doc["adjustments"].Size(), 2u);
  for (const auto& e : doc["adjustments"].GetArray()) {
    EXPECT_EQ(text(e, "status"), "off");
    EXPECT_EQ(text(e["result"], "verdict"), "failed");
    EXPECT_EQ(e["result"]["against"].GetInt(), 1);
  }
  // Another command is another recipe, and what failed before may help it.
  given.emplace_back("synth.place.iterations", "900");
  EXPECT_TRUE(run(hot).empty());
  EXPECT_EQ(run(hot).size(), 1u);
}

TEST_F(Record, TheLastRunOfARecipeDecides) {
  run(hot);
  Difficulties d(file, rules);  // the same options pass now
  d.ignore(given);
  placed(d, {});
  EXPECT_TRUE(next().empty());
}

TEST_F(Record, ACoreThatIsTooSmallIsReportedAndNothingIsTried) {
  auto full = plan({over("density", 45, 51, 120, 100), over("density", 47, 51, 130, 100), over("density", 49, 51, 110, 100)});
  full.cols = 5;
  full.rows = 1;
  full.density_full_gcells = 3;
  Difficulties d(file, rules);
  d.choose(given);
  d.planned(frame, tech, full, true, 1, {}, nullptr);
  const auto doc = read();
  EXPECT_DOUBLE_EQ(doc["runs"][0]["result"]["sites_short"].GetDouble(), .2);
  EXPECT_EQ(doc["difficulties"].Size(), 1u);
  EXPECT_TRUE(doc["adjustments"].Empty());
  EXPECT_EQ(warnings("place-difficulties-core"), 1u);
  EXPECT_FALSE(d.waiting());
}

TEST_F(Record, TheNewestFailureSaysWhatIsTriedNext) {
  run(hot);
  given.emplace_back("synth.place.iterations", "900");
  run({over("route_v", 45, 51, 24, 20)});
  EXPECT_EQ(read()["adjustments"].Size(), 2u);
  EXPECT_EQ(entries(kChannel), Names{"proposed 12.000"});
}

TEST_F(Record, AWiderChannelCostsATenthOfTheDieAtMost) {
  // 50 um would do, but every macro gets the same channel: 120 c + 2 c^2 may be 1000 um^2 more than with 10 um.
  run({over("route_v", 45, 51, 100, 20)});
  EXPECT_EQ(entries(kChannel), Names{"proposed 15.826"});
  // In a die that the macros nearly fill no step is wide enough.
  fs::remove(file);
  auto narrow = frame;
  narrow.die = {0, 0, 52000, 42000};
  narrow.components[0].place.x = narrow.components[0].place.y = narrow.components[1].place.y = 1000;
  narrow.components[1].place.x = 31000;
  std::swap(frame, narrow);
  run({over("route_v", 25, 21, 30, 20)});
  EXPECT_EQ(entries(kChannel), Names{});
  // Towards an edge of the die a macro keeps half of its channel.
  fs::remove(file);
  std::swap(frame, narrow);
  frame.components[0].place.x = 5000;
  run({over("pins", 3, 51, 12, 10)});
  EXPECT_EQ(entries(kChannel), Names{"proposed 12.000"});
}

TEST_F(Record, MacrosOfAFloorplanStayWhereTheyAre) {
  // A run stops when they are closer than the channel, so it takes that option only from a person.
  const auto entry = [](const char* source) {
    return std::format(R"({{"adjustments": [{{"id": 1, "status": "active", "source": "{}", "options": {{"{}": "15"}}}}]}})", source, kChannel);
  };
  write(entry("flow"));
  EXPECT_EQ(next().size(), 1u);
  given.emplace_back(kFloorplan, "floor.def");
  EXPECT_TRUE(next().empty());
  EXPECT_TRUE(run(hot).empty());
  EXPECT_EQ(warnings("place-difficulties-gap"), 1u);
  EXPECT_EQ(entries(kChannel), Names{"active 15"});
  EXPECT_EQ(next(), only(kSpread, "core.alu"));
  write(entry("user"));
  EXPECT_EQ(next(), only(kChannel, "15"));
}

TEST_F(Record, ASecondPlacementOfARunReplacesTheFirst) {
  Difficulties d(file, rules);  // a core that grows until the design routes
  d.choose(given);
  auto small = plan({over("density", 45, 51, 120, 100)});
  small.cols = small.rows = 1;
  small.density_full_gcells = 1;
  d.planned(frame, tech, small, true, 1, {}, nullptr);
  EXPECT_TRUE(read()["runs"][0]["result"].HasMember("sites_short"));
  placed(d, {over("pins", 45, 51, 30, 20)});
  EXPECT_FALSE(read()["adjustments"].Empty());
  placed(d, {});
  EXPECT_EQ(text(read()["runs"][0], "verdict"), "unfinished");
  d.close();
  const auto doc = read();
  ASSERT_EQ(doc["runs"].Size(), 1u);
  EXPECT_EQ(text(doc["runs"][0], "verdict"), "passed");
  EXPECT_EQ(doc["runs"][0]["effort"]["placements"].GetInt(), 3);
  EXPECT_FALSE(doc["runs"][0]["result"].HasMember("sites_short"));
  EXPECT_TRUE(doc["difficulties"].Empty());
  EXPECT_TRUE(doc["adjustments"].Empty());
}

TEST_F(Record, ACoreThatStopsAtItsGateHasNoOpenNetsOfTheCoreBefore) {
  std::vector<Difficulty> open;
  for (const auto& g : apart(40)) {
    open.push_back({
        .kind = "open", .unit = "nets", .box = physical::Rect{g.x_um, g.y_um, g.x_um, g.y_um},
                .need = 1
    });
  }
  Difficulties d(file, rules);
  d.choose(given);
  placed(d, {});
  d.routed(frame, tech, open, R"({"nets_routed": 60, "nets_failed": 40})", true, color);
  EXPECT_EQ(read()["runs"][0]["not_listed"]["open"].GetInt(), 8);
  placed(d, hot);
  const auto doc = read();
  EXPECT_EQ(doc["runs"][0]["places"].GetInt(), 1);
  EXPECT_FALSE(doc["runs"][0].HasMember("not_listed"));
  EXPECT_FALSE(doc["runs"][0]["result"].HasMember("open_nets"));
  EXPECT_FALSE(doc["runs"][0]["result"].HasMember("rule_findings"));
}

TEST_F(Record, ALaterCheckOfTheSamePlacementIsRecorded) {
  Difficulties d(file, rules);
  d.choose(given);
  d.planned(frame, tech, plan({}), false, 3, color, nullptr);
  d.planned(frame, tech, plan(hot), true, 0, color, nullptr);  // after the buffers and the clock tree
  d.stopped("the router cannot connect all nets");
  const auto doc = read();
  const auto& r = doc["runs"][0];
  EXPECT_EQ(text(r, "verdict"), "failed");
  EXPECT_FALSE(r.HasMember("stopped"));
  EXPECT_EQ(r["places"].GetInt(), 1);
  EXPECT_EQ(r["effort"]["gate_rounds"].GetInt(), 3);
  EXPECT_EQ(r["effort"]["placements"].GetInt(), 1);
  EXPECT_EQ(doc["adjustments"].Size(), 2u);
}

TEST_F(Record, APlaceThatGrowsTakesInItsParts) {
  for (const auto& places : {
           std::vector{over("pins", 45, 51, 30, 20), over("pins", 45, 57, 30, 20)},
           std::vector{over("pins", 45, 51, 30, 20), over("pins", 45, 53, 30, 20), over("pins", 45, 55, 30, 20), over("pins", 45, 57, 30, 20)}
  }) {
    Difficulties d(file, rules);
    d.choose(given);
    d.planned(frame, tech, plan(places), false, 1, {}, nullptr);
  }
  const auto doc = read();
  ASSERT_EQ(doc["difficulties"].Size(), 1u);
  EXPECT_EQ(doc["difficulties"][0]["runs"].Size(), 2u);
  EXPECT_EQ(doc["difficulties"][0]["places"].GetInt(), 4);
}

TEST_F(Record, WhatHelpsStaysAndItsPlaceIsResolved) {
  run(hot);
  EXPECT_EQ(run({}).size(), 1u);
  const auto doc = read();
  EXPECT_EQ(text(doc["difficulties"][0], "status"), "resolved");
  EXPECT_EQ(text(doc["runs"][1], "verdict"), "passed");
  EXPECT_EQ(entries(kSpread), Names{"active core.alu"});
  // From now on every run uses it, and the same file gives the same decision.
  EXPECT_EQ(next(), next());
  EXPECT_EQ(next(), only(kSpread, "core.alu"));
}

TEST_F(Record, TheLastPlacementOfATrialDecides) {
  run(apart(20));
  {
    Difficulties d(file, rules);  // the densest point of the core search comes first
    ASSERT_EQ(d.choose(given).size(), 1u);
    placed(d, apart(25));
    EXPECT_EQ(entries(kSpread), Names{"off core.alu"});
    placed(d, apart(17));
    EXPECT_EQ(entries(kSpread), Names{"active core.alu"});
    auto elsewhere = apart(40);
    elsewhere.erase(elsewhere.begin(), elsewhere.begin() + 20);  // no other run has these places
    placed(d, elsewhere);
    EXPECT_EQ(entries(kSpread), Names{"off core.alu"});
    placed(d, {});
    d.close();
  }
  EXPECT_EQ(entries(kSpread), Names{"active core.alu"});
  EXPECT_EQ(run({}).size(), 1u);
  EXPECT_EQ(entries(kSpread), Names{"active core.alu"});
}

TEST_F(Record, ATrialThatStillFailsStaysWithATenthFewerPlaces) {
  const auto full = [&](int n) {  // the channel is one of the places
    auto places = apart(n - 1);
    places.push_back(hot.front());
    return places;
  };
  run(full(20));
  EXPECT_EQ(run(full(17)).size(), 1u);
  EXPECT_EQ(entries(kSpread), Names{"active core.alu"});
  EXPECT_EQ(read()["adjustments"][0]["result"]["places_before"].GetInt(), 20);
  // The next one comes on top of it, and is too little better.
  EXPECT_EQ(run(full(16)), both);
  EXPECT_EQ(entries(kChannel), Names{"off 15.000"});
  // What is active is not proposed once more.
  EXPECT_EQ(entries(kSpread), Names{"active core.alu"});
}

TEST_F(Record, WhatIsActiveIsNotProposedOnceMore) {
  write(std::format(R"({{"adjustments": [{{"id": 1, "status": "active", "source": "user", "options": {{"{}": "core.alu"}}}}]}})", kSpread));
  EXPECT_EQ(run(hot).size(), 1u);
  EXPECT_EQ(entries(kSpread), Names{"active core.alu"});
  EXPECT_EQ(entries(kChannel), Names{"proposed 15.000"});
}

TEST_F(Record, ATrialThatGetsFurtherStaysAndAPassOfAnEarlierStageDecidesNothing) {
  const auto detailed = [&](Difficulties& d, int open) {
    std::vector<Difficulty> places(size_t(open), Difficulty{.kind = "open", .unit = "nets", .need = 1});
    d.routed(frame, tech, std::move(places), R"({"nets_routed": 100})", open > 0, color);
  };
  run(hot);
  {  // it passes the gate and fails in the detailed route
    Difficulties d(file, rules);
    ASSERT_EQ(d.choose(given).size(), 1u);
    placed(d, {});
    detailed(d, 5);
  }
  EXPECT_EQ(entries(kSpread), Names{"active core.alu"});
  {  // the next trial stops behind the gate: it cannot tell yet
    Difficulties d(file, rules);
    ASSERT_EQ(d.choose(given).size(), 2u);
    placed(d, {});
    d.close();
  }
  EXPECT_EQ(entries(kChannel), Names{"proposed 15.000"});
  {
    Difficulties d(file, rules);
    ASSERT_EQ(d.choose(given).size(), 2u);
    placed(d, {});
    detailed(d, 5);
  }
  EXPECT_EQ(entries(kChannel), Names{"off 15.000"});
}

TEST_F(Record, ATrialThatStopsBeforeItsPlacementIsOver) {
  run(hot);
  const auto first = only(kSpread, "core.alu");
  {
    Difficulties d(file, rules);
    ASSERT_EQ(d.choose(given), first);
    d.stopped("the netlist has a port that synthesis refuses");  // nothing that the options of the placement could change
    d.close();
    EXPECT_EQ(read()["runs"].Size(), 1u);
    EXPECT_EQ(d.advice(), "");
  }
  {
    Difficulties d(file, rules);
    ASSERT_EQ(d.choose(given), first);
    d.begin();
    d.stopped("a macro does not fit in the fixed core");
    d.close();
    EXPECT_TRUE(d.waiting());
  }
  const auto doc = read();
  EXPECT_EQ(text(doc["runs"][1], "verdict"), "failed");
  EXPECT_EQ(text(doc["runs"][1], "stopped"), "a macro does not fit in the fixed core");
  EXPECT_EQ(entries(kSpread), Names{"off core.alu"});
  // The other proposals are still there.
  EXPECT_EQ(run(hot), only(kChannel, "15.000"));
}

TEST_F(Record, WhereNothingWasMeasuredThereAreNoFewerPlaces) {
  const std::vector<Difficulties::Sample> growing{
      {.5, 100},
      {.3, 105},
      {.1, 200}
  };
  {
    Difficulties d(file, rules);
    d.choose(given);
    d.solved(growing, .1);
    d.stopped("no room for the macros");
  }
  EXPECT_EQ(read()["runs"][0]["places"].GetInt(), 1);
  Difficulties d(file, rules);
  ASSERT_EQ(d.choose(given).size(), 1u);
  d.begin();
  d.stopped("no room for the macros");
  EXPECT_EQ(entries("synth.place.stop_overflow"), Names{"off 0.3"});
}

TEST_F(Record, ATrialThatIsStoppedBehindItsGateTakesNothingBack) {
  run(hot);
  Difficulties d(file, rules);
  ASSERT_EQ(d.choose(given).size(), 1u);
  placed(d, {});
  d.stopped("the clock tree leaves no room");
  // It got past the gate, and the next one comes on top of it.
  EXPECT_EQ(entries(kSpread), Names{"active core.alu"});
  EXPECT_EQ(run(hot), both);
}

TEST_F(Record, ATrialThatTouchesNoCellIsNotJudged) {
  run(apart(20));
  color = [](size_t) { return std::string("core.fpu.multiplier"); };  // the netlist has other colors now
  EXPECT_EQ(run(apart(5)), only(kSpread, "core.alu"));
  const auto doc = read();
  EXPECT_EQ(doc["runs"][1]["effort"]["spread_cells"].GetInt(), 0);
  EXPECT_EQ(entries(kSpread), (Names{"proposed core.alu", "proposed core.fpu.multiplier"}));
  EXPECT_EQ(run({}), only(kSpread, "core.fpu.multiplier"));
  EXPECT_EQ(read()["runs"][2]["effort"]["spread_cells"].GetInt(), 4);
  EXPECT_EQ(entries(kSpread), (Names{"proposed core.alu", "active core.fpu.multiplier"}));
}

TEST_F(Record, SomebodyMayTakeTheOptionsOutOfTheEntryThatIsTried) {
  run(apart(20));
  color = [](size_t) { return std::string("core.lsu"); };
  Difficulties d(file, rules);
  ASSERT_EQ(d.choose(given), only(kSpread, "core.alu"));
  edit(R"("options": {
        "synth.place.spread")",
       R"("before": {
        "synth.place.spread")");
  placed(d, apart(5));
  EXPECT_EQ(read()["runs"].Size(), 2u);
}

TEST_F(Record, TheRunToBeatIsNotDropped) {
  run(hot);
  for (int i = 0; i < 7; ++i) {
    given.emplace_back("synth.place.iterations", std::to_string(900 + i));
    run({});
  }
  given.resize(2);
  EXPECT_EQ(run({}).size(), 1u);
  EXPECT_EQ(entries(kSpread), Names{"active core.alu"});
  EXPECT_EQ(read()["runs"].Size(), 8u);
}

TEST_F(Record, EditsAndUnknownFieldsSurvive) {
  write(R"({
  "schema_version": 1,
  "owner": {"team": "blue", "precision": 0.00012345},
  "runs": [],
  "difficulties": [],
  "adjustments": [
    {"id": 4, "status": "active", "source": "agent", "options": {"synth.place.halo_tracks": 3.5, "synth.place.density": "0.5"}, "note": "tried by hand"},
    {"status": "off", "source": "user", "options": {"synth.place.gp_seed": "7"}},
  ]
})");
  // The command gives a density, so only the halo is taken. What is off is not.
  EXPECT_EQ(run(hot), only("synth.place.halo_tracks", "3.5"));
  const auto doc = read();
  EXPECT_DOUBLE_EQ(doc["owner"]["precision"].GetDouble(), 0.00012345);
  const auto& hand = doc["adjustments"][0];
  EXPECT_EQ(text(hand, "note"), "tried by hand");
  EXPECT_EQ(text(hand, "status"), "active");
  EXPECT_EQ(text(hand["options"], "synth.place.density"), "0.5");
  EXPECT_EQ(text(hand["result"], "verdict"), "failed");
  EXPECT_EQ(text(doc["adjustments"][1], "status"), "off");
  EXPECT_FALSE(doc["adjustments"][1].HasMember("result"));
  EXPECT_EQ(doc["runs"][0]["applied"][0].GetInt(), 4);
  // The next run tries a proposal on top of it. That fails, and only the proposal is switched off.
  EXPECT_EQ(run(hot).size(), 2u);
  const auto after = read();
  EXPECT_EQ(text(after["adjustments"][0], "status"), "active");
  EXPECT_EQ(entries(kSpread), Names{"off core.alu"});
}

TEST_F(Record, APersonHasTheLastWord) {
  // Over the flow, in whatever order the entries come.
  const auto entry = [](int id, const char* source, const char* value) {
    return std::format(R"({{"id": {}, "status": "active", "source": "{}", "options": {{"{}": "{}"}}}})", id, source, kChannel, value);
  };
  write(R"({"adjustments": [)" + entry(1, "user", "12") + ", " + entry(2, "flow", "15.000") + "]}");
  EXPECT_EQ(run({}), only(kChannel, "12"));
  // What a person switches off before its turn does not come back with another value.
  fs::remove(file);
  run(hot);
  edit("\"proposed\"", "\"off\"");
  color = [](size_t) { return std::string("core.lsu"); };
  EXPECT_EQ(run({over("route_v", 45, 51, 40, 20)}), only(kChannel, "15.000"));
  EXPECT_EQ(entries(kSpread), Names{"off core.alu"});
  // Neither does what is switched off while the run is on its way.
  fs::remove(file);
  run(hot);
  Difficulties d(file, rules);
  ASSERT_EQ(d.choose(given).size(), 1u);
  edit("\"proposed\"", "\"off\"");
  placed(d, {});
  EXPECT_EQ(entries(kSpread), Names{"off core.lsu"});
}

TEST_F(Record, AnEntryThatNoRunCanTakeIsSkippedAsAWhole) {
  rules.refusal = [](const Settings& all) -> std::string {
    for (const auto& [name, value] : all) {
      if (name == "synth.nonsense" || value == "abc") {
        return "invalid " + name;
      }
    }
    return {};
  };
  write(R"({"adjustments": [
    {"id": 1, "status": "active", "source": "user", "options": {"synth.place.gp_seed": "7", "synth.nonsense": "1"}},
    {"id": 2, "status": "active", "source": "agent", "options": {"synth.place.halo_tracks": "abc"}},
    {"id": 3, "status": "active", "source": "agent", "options": {"lhd.jobs": 4, "synth.place.iterations": 900}},
    {"id": 4, "status": "active", "source": "agent", "options": {"synth.place.halo_tracks": 2}}
  ]})");
  EXPECT_EQ(run({}), only("synth.place.halo_tracks", "2"));
  const auto doc = read();
  ASSERT_EQ(doc["runs"][0]["applied"].Size(), 1u);
  EXPECT_EQ(doc["runs"][0]["applied"][0].GetInt(), 4);
  EXPECT_FALSE(doc["adjustments"][0].HasMember("result"));
  EXPECT_EQ(warnings("place-difficulties"), 3u);
  for (const auto& r : diag::sink().records()) {
    EXPECT_NE(r.message.find(file.string()), std::string::npos) << r.message;
  }
  // What is wrong with the command itself is not blamed on the entries.
  diag::sink().clear();
  given.emplace_back("synth.place.site", "abc");
  next();
  EXPECT_EQ(warnings("place-difficulties"), 1u);
}

TEST_F(Record, AnotherDesignOrContentIsAnotherCommand) {
  std::map<std::string, std::string> contents{
      {  "a.sdc", "slow"},
      {  "b.sdc", "fast"},
      {"./a.sdc", "slow"}
  };
  rules.meaning = [&](const std::string& name, const std::string& value) {
    return name == "synth.output" ? std::string{} : contents.contains(value) ? contents.at(value) : value;
  };
  given.insert(given.end(), {
                                {   "synth.sdc", "a.sdc"},
                                {"synth.output",   "one"}
  });
  run(hot);
  EXPECT_EQ(next().size(), 1u);
  std::ranges::reverse(given);
  given.front().second = "two";
  EXPECT_EQ(next().size(), 1u);
  auto& sdc = given[1].second;
  sdc = "b.sdc";
  EXPECT_EQ(next().size(), 0u);
  sdc = "./a.sdc";  // another name of the same file
  EXPECT_EQ(next().size(), 1u);
  contents["./a.sdc"] = "edited";
  EXPECT_EQ(next().size(), 0u);
  sdc = "a.sdc";
  rules.design = "other";
  EXPECT_EQ(next().size(), 0u);
}

TEST_F(Record, BrokenFileIsKeptAsideAndNeverStopsARun) {
  for (const char* broken : {"{\"runs\": [", "[]", "{\"runs\": 3}", ""}) {
    write(broken);
    EXPECT_TRUE(run(hot).empty()) << broken;
    EXPECT_EQ(read()["runs"].Size(), 1u) << broken;
    EXPECT_EQ(file_utils::read_file(file.string() + ".broken"), broken);
  }
  // A list with things that are not entries is no reason to stop either.
  write(R"({"runs": [1], "difficulties": ["x"], "adjustments": [null, {"options": 3, "status": "active"}]})");
  EXPECT_TRUE(run(hot).empty());
}

TEST_F(Record, OnlyTheLastRunsAndTheWorstPlacesAreListed) {
  auto many = apart(40);
  for (int i = 0; i < 40; ++i) {
    many[size_t(i)].need += i;
  }
  for (int i = 0; i < 10; ++i) {
    run(many);
  }
  const auto doc = read();
  EXPECT_EQ(doc["runs"].Size(), 8u);
  EXPECT_EQ(doc["runs"][7]["run"].GetInt(), 10);
  EXPECT_EQ(doc["runs"][7]["not_listed"]["density"].GetInt(), 8);
  EXPECT_EQ(doc["runs"][7]["places"].GetInt(), 40);
  EXPECT_EQ(doc["difficulties"].Size(), 32u);
  EXPECT_EQ(doc["difficulties"][0]["runs"].Size(), 8u);
}

TEST_F(Record, DetailedRouteListsOpenNetsFindingsAndRipUpsAboveAShare) {
  const auto place = [](const char* kind, std::optional<physical::Rect> box, Names nets) {
    return Difficulty{.kind = kind, .unit = "nets", .box = box, .need = 1, .nets = std::move(nets)};
  };
  const physical::Rect searched{44, 50, 48, 54};  // with the cell u1 in a corner
  const Names hard{"e", "f", "g", "h", "i", "j", "k", "l", "m"};
  const std::vector open{place("open", physical::Rect{45, 51, 45, 51}, {"a"}),
                         place("open", physical::Rect{46, 52, 46, 52}, {"b"}),
                         place("open", {}, {"c"}),
                         place("open", {}, {"d"}),
                         place("rule", physical::Rect{89, 51, 89.1, 51.1}, {"n1", "n2"}),
                         place("rip_up", searched, hard)};
  Difficulties failing(file, rules);
  failing.choose(given);
  failing.routed(frame, tech, open, R"({"nets_routed": 96, "nets_failed": 4, "ripped_nets": 1})", true, color);
  auto doc = read();
  const auto& list = doc["difficulties"];
  ASSERT_EQ(list.Size(), 3u);
  EXPECT_EQ(text(list[0], "kind"), "open");
  EXPECT_EQ(text(list[0], "where"), "between left_ram (left) and right_ram (right), 10.00 um apart");
  EXPECT_EQ(list[0]["nets"].Size(), 2u);
  EXPECT_EQ(text(list[1], "kind"), "open");
  EXPECT_EQ(list[1]["places"].GetInt(), 2);
  EXPECT_FALSE(list[1].HasMember("box_um"));
  EXPECT_EQ(text(list[2], "kind"), "rule");
  EXPECT_EQ(list[2]["nets"].Size(), 2u);
  EXPECT_EQ(text(doc["runs"][0], "stage"), "detailed_route");
  EXPECT_EQ(doc["runs"][0]["places"].GetInt(), 5);
  EXPECT_EQ(doc["runs"][0]["result"]["open_nets"].GetInt(), 4);
  EXPECT_EQ(doc["runs"][0]["result"]["rule_findings"].GetInt(), 1);
  // The cells beside an open net get more room, and one open net asks for no wider channel.
  EXPECT_EQ(entries(kSpread), Names{"proposed core.alu"});
  EXPECT_EQ(entries(kChannel), Names{});
  // The next one routes with more rip-ups than usual: a difficulty that it got past.
  Difficulties passing(file, rules);
  passing.choose(given);
  passing.routed(frame, tech, {open.back()}, R"({"nets_routed": 100, "nets_failed": 0, "ripped_nets": 4})", false, color);
  doc = read();
  ASSERT_EQ(doc["difficulties"].Size(), 4u);
  EXPECT_EQ(text(doc["difficulties"][0], "status"), "resolved");
  const auto& ripped = doc["difficulties"][3];
  EXPECT_EQ(text(ripped, "kind"), "rip_up");
  EXPECT_EQ(ripped["need"].GetInt(), 4);
  EXPECT_TRUE(ripped["got_past"].GetBool());
  EXPECT_DOUBLE_EQ(ripped["worst_um"][0].GetDouble(), 46);
  EXPECT_EQ(ripped["colors"].Size(), 1u);
  EXPECT_STREQ(ripped["nets"][0].GetString(), "e");
  EXPECT_EQ(ripped["nets"].Size(), 8u);
}

TEST_F(Record, CleanRunOnlyLeavesItsRun) {
  const std::vector<Difficulties::Sample> history{
      {.95,  10},
      { .5, 100},
      { .1, 140}
  };
  Difficulties d(file, rules);
  EXPECT_TRUE(d.choose(given).empty());
  d.solved(history, .1);
  placed(d, {});
  d.close();
  EXPECT_EQ(d.advice(), "");
  const auto doc = read();
  EXPECT_EQ(doc["runs"].Size(), 1u);
  EXPECT_EQ(doc["runs"][0]["result"]["wire_length_um"].GetInt(), 140);
  EXPECT_TRUE(doc["difficulties"].Empty());
  EXPECT_TRUE(doc["adjustments"].Empty());
  EXPECT_TRUE(next().empty());
  EXPECT_TRUE(diag::sink().records().empty());
}

TEST_F(Record, WiresThatGrowAtTheEndAskForAnEarlierStop) {
  const std::vector<Difficulties::Sample> history{
      {.95,  10},
      { .5, 100},
      { .3, 105},
      { .2, 150},
      { .1, 200}
  };
  Difficulties d(file, rules);
  d.choose(given);
  d.solved(history, .1);
  placed(d, hot);
  const auto doc = read();
  ASSERT_EQ(doc["difficulties"].Size(), 2u);
  EXPECT_EQ(text(doc["difficulties"][0], "kind"), "wires");
  EXPECT_DOUBLE_EQ(doc["difficulties"][0]["need"].GetDouble(), 200);
  EXPECT_EQ(text(doc["adjustments"][0]["options"], "synth.place.stop_overflow"), "0.3");
  EXPECT_EQ(doc["adjustments"][0]["for"][0].GetInt(), doc["difficulties"][0]["id"].GetInt());
}

TEST_F(Record, ARunThatDoesNotEndHasNotPassed) {
  {
    Difficulties killed(file, rules);
    killed.choose(given);
    placed(killed, {});
  }
  EXPECT_EQ(text(read()["runs"][0], "verdict"), "unfinished");
  EXPECT_TRUE(next().empty());
  EXPECT_EQ(warnings("place-difficulties-unfinished"), 1u);
  // An error behind a clean detailed route is not one of the placement.
  Difficulties late(file, rules);
  late.choose(given);
  placed(late, {});
  late.routed(frame, tech, {}, R"({"nets_routed": 100})", false, color);
  late.stopped("the timing report failed");
  late.close();
  const auto doc = read();
  EXPECT_EQ(text(doc["runs"][1], "verdict"), "unfinished");
  EXPECT_EQ(text(doc["runs"][1], "stopped"), "the timing report failed");
  EXPECT_TRUE(doc["adjustments"].Empty());
  EXPECT_FALSE(late.waiting());
}

TEST_F(Record, StopAfterTheGateIsAFailureAndAContinuedRunKeepsItsAdjustments) {
  run(hot);
  {
    Difficulties d(file, rules);
    ASSERT_EQ(d.choose(given).size(), 1u);
    placed(d, {});
    d.stopped("the cells do not fit in the rows");
  }
  EXPECT_EQ(text(read()["runs"][1], "verdict"), "failed");
  EXPECT_EQ(text(read()["runs"][1], "stopped"), "the cells do not fit in the rows");
  // Only the detailed route runs again: same entry, same options.
  Difficulties d(file, rules);
  EXPECT_EQ(d.repeat(given), only(kSpread, "core.alu"));
  d.routed(frame, tech, {}, R"({"nets_routed": 100})", false, color);
  d.close();
  const auto doc = read();
  ASSERT_EQ(doc["runs"].Size(), 2u);
  EXPECT_EQ(text(doc["runs"][1], "verdict"), "passed");
  EXPECT_FALSE(doc["runs"][1].HasMember("stopped"));
  EXPECT_EQ(doc["runs"][1]["effort"]["placements"].GetInt(), 1);
  EXPECT_EQ(text(doc["difficulties"][0], "status"), "resolved");
  EXPECT_EQ(entries(kSpread), Names{"active core.alu"});
}

TEST_F(Record, ARestartWithOtherOptionsIsAnotherRun) {
  run(hot);
  given.emplace_back("synth.place.legroute.continue_on_failure", "true");
  Difficulties d(file, rules);
  EXPECT_TRUE(d.repeat(given).empty());
  d.routed(frame, tech, {}, R"({"nets_routed": 100})", false, color);
  d.close();
  const auto doc = read();
  ASSERT_EQ(doc["runs"].Size(), 2u);
  EXPECT_EQ(text(doc["runs"][0], "verdict"), "failed");
  EXPECT_EQ(text(doc["runs"][1]["options"], "synth.place.legroute.continue_on_failure"), "true");
  EXPECT_EQ(doc["adjustments"].Size(), 2u);
  given.pop_back();
  EXPECT_EQ(next().size(), 1u);
}

TEST_F(Record, AFailedRunSaysWhatComesNext) {
  Difficulties d(file, rules);
  EXPECT_EQ(d.advice(), "");
  d.choose(given);
  placed(d, apart(2));
  d.close();
  EXPECT_TRUE(d.waiting());
  const auto places = std::format("2 places fell short, see {}", file.string());
  EXPECT_EQ(d.advice(), places + ". The next full run of this command tries synth.place.spread=core.alu");
  // Not when the command does not follow the file, or when nothing is left.
  Difficulties free(file, rules);
  free.ignore(given);
  placed(free, apart(2));
  EXPECT_FALSE(free.waiting());
  EXPECT_EQ(free.advice(), places);
  run(apart(2));
  Difficulties last(file, rules);
  EXPECT_TRUE(last.choose(given).empty());
  placed(last, apart(2));
  EXPECT_FALSE(last.waiting());
  EXPECT_EQ(last.advice(), places + ". No adjustment is left to try");
}

}  // namespace
}  // namespace livehd::placement
