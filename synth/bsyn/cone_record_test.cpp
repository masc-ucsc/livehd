// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cone_record.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

namespace livehd::bsyn {
namespace {

std::string fresh_file(const std::string& name) {
  const auto path = std::filesystem::path(testing::TempDir()) / name;
  std::filesystem::remove(path);
  return path.string();
}

// A mapping with these regions, some of them mapped again. The source pins of a run start at `pins`.
struct Mapped {
  synth::Backsynth_seeds seeds;
  Mapped(const std::vector<std::string>& names, const std::set<std::string>& changed, uint64_t pins) {
    int color = 0;
    for (const auto& name : names) {
      auto seed = std::make_unique<Backseed>();
      seed->cached_nodes = changed.contains(name) ? 0 : 10;
      seeds.regions.emplace(name, std::move(seed));
      seeds.places[name] = {
          "top", color, {{"in " + name, {pins + color, 0}}, {"out", {pins + 100 + color, 1}}}
      };
      ++color;
    }
  }
};
const std::vector<std::string> kNames{"a", "b", "c", "d"};

std::shared_ptr<synth::Cone_plan> request(std::map<std::string, synth::Cone_choice, std::less<>> regions, std::vector<synth::Cone_group> groups = {}) {
  auto rest = std::make_shared<synth::Cone_plan>();
  rest->regions = std::move(regions);
  rest->groups = std::move(groups);
  auto plan = std::make_shared<synth::Cone_plan>();
  plan->rest = std::move(rest);
  return plan;
}
synth::Cone_choice choice(uint32_t late, int32_t due, float target = 400, float price = 4) {
  synth::Cone_choice c;
  c.clean = true;
  c.late = {
      {"bus[3]", late},
      {     "x",    2}
  };
  c.target = target;
  c.due = {
      {"z", due}
  };
  c.price = price;
  return c;
}
// 10% of 400 ps are four inverter delays.
constexpr double kWindow = 0.1, kInverter = 10;

TEST(Cone_record, ARegionWithTheSameLogicKeepsItsRequest) {
  const auto file = fresh_file("requests");
  const auto first = request({
      {"a", choice(9, 30)},
      {"b", choice(9, 30)},
      {"c", choice(9, 30)},
      {"d", choice(9, 30)}
  });
  {
    const Mapped mapped(kNames, {"a", "b", "c", "d"}, 1);
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    EXPECT_FALSE(record.joined("reachable"));
    EXPECT_EQ(record.settle("reachable", first, mapped.seeds, kWindow, kInverter)->rest->regions, first->rest->regions);
    EXPECT_EQ(record.settled().all, 4U);
    EXPECT_EQ(record.settled().kept, 0U);
    record.save();
  }
  const Mapped mapped(kNames, {"d"}, 1);
  const auto next = [&](const synth::Cone_choice& a) {
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    return record
        .settle("reachable",
                request({
                    {"a", a},
                    {"d", choice(10, 30)}
    }),
                mapped.seeds, kWindow, kInverter)
        ->rest->regions;
  };
  const auto old = choice(9, 30);
  // An earlier input or a later output asks for less speed: such a move may be twice as large.
  for (const auto& moved : {choice(13, 30), choice(1, 26), choice(9, 38), choice(9, 30, 415), choice(9, 30, 400, 4.5F)}) {
    EXPECT_EQ(next(moved).at("a"), old);
  }
  auto early = old, late = old, other = old, free = old;
  early.late.erase("x");  // an input that is not listed arrives early
  late.late.emplace("y", 4);
  EXPECT_EQ(next(early).at("a"), old);
  EXPECT_EQ(next(late).at("a"), old);
  late.late["y"] = 5;
  other.form = 3;
  free.due.clear();
  for (const auto& moved :
       {choice(14, 30), choice(0, 30), choice(9, 25), choice(9, 39), choice(9, 30, 430), choice(9, 30, 400, 5), late, other, free}) {
    EXPECT_EQ(next(moved).at("a"), moved);
  }
  EXPECT_EQ(next(old).at("d"), choice(10, 30)) << "its logic is new";
}

TEST(Cone_record, AnOutputMayWaitForAboutAsLong) {
  const auto file = fresh_file("waits");
  const Mapped mapped(kNames, {}, 1);
  const auto settled = [&](std::map<std::string, float, std::less<>> spare, bool save) {
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    auto c = choice(9, 30);
    c.spare = std::move(spare);
    const auto plan = record.settle("slower", request({{"a", c}}), mapped.seeds, kWindow, kInverter);
    if (save) {
      record.save();
    }
    return plan->rest->regions.at("a").spare;
  };
  const std::map<std::string, float, std::less<>> last{{"w", 200}};
  EXPECT_EQ(settled(last, true), last);
  for (const auto& moved : std::vector{last, {{"w", 180}}, {{"w", 250}}, {{"w", 200}, {"v", 20}}}) {
    EXPECT_EQ(settled(moved, false), last);
  }
  for (const auto& moved : std::vector<std::map<std::string, float, std::less<>>>{{{"w", 179}}, {{"w", 251}}, {{"w", 200}, {"v", 21}}, {}}) {
    EXPECT_EQ(settled(moved, false), moved);
  }
}

TEST(Cone_record, AGroupKeepsItsRequestUnderNewSourcePins) {
  const auto file = fresh_file("groups");
  const auto group = [](uint64_t pins, uint32_t late, int32_t due, float wires = .5F) {
    synth::Cone_group g{
        .definition = "top", .colors = {0, 1},
             .target = 400, .price = 4, .wire_share = wires, .late = {},
             .due = {}
    };
    g.late = {
        {{{pins, 0}, 2}, late}
    };
    g.due = {
        {{{pins + 101, 1}, 0}, due}
    };
    return g;
  };
  {
    const Mapped mapped(kNames, {}, 1000);
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    record.settle("joined",
                  request(
                      {
                          {"c", choice(9, 30)}
    },
                      {group(1000, 7, 20)}),
                  mapped.seeds, kWindow, kInverter);
    record.save();
  }
  {
    const Mapped mapped(kNames, {"c"}, 5000);  // every pin has another number
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    const auto joined = record.joined("joined");
    ASSERT_TRUE(joined);
    EXPECT_EQ(joined->groups, (std::vector<std::vector<std::string>>{
                                  {"a", "b"}
    }));
    EXPECT_EQ(joined->changed, (std::set<std::string, std::less<>>{"c"}));
    const auto plan = record.settle("joined", request({}, {group(5000, 10, 23, .55F)}), mapped.seeds, kWindow, kInverter);
    EXPECT_EQ(plan->rest->groups.front().late, group(5000, 7, 20).late);
    EXPECT_EQ(plan->rest->groups.front().due, group(5000, 7, 20).due);
    EXPECT_EQ(plan->rest->groups.front().wire_share, .5F);
    EXPECT_EQ(record.settled().kept, 1U);
    const auto longer = record.settle("joined", request({}, {group(5000, 7, 20, .7F)}), mapped.seeds, kWindow, kInverter);
    EXPECT_EQ(longer->rest->groups.front().wire_share, .7F) << "the design around it is another one";
  }
  const Mapped mapped(kNames, {"b"}, 5000);  // one of its colors has new logic
  Cone_record record(file, "options");
  record.start(mapped.seeds);
  const auto plan = record.settle("joined", request({}, {group(5000, 10, 23)}), mapped.seeds, kWindow, kInverter);
  EXPECT_EQ(plan->rest->groups.front().late, group(5000, 10, 23).late);
  EXPECT_EQ(record.settled().kept, 0U);
}

TEST(Cone_record, AGroupThatSavesAreaIsNotOneOfASlowPath) {
  const auto file = fresh_file("spare");
  const auto group = [](std::vector<int> colors, bool spare, float price) {
    return synth::Cone_group{.definition = "top", .colors = std::move(colors), .target = 400, .price = price, .spare = spare, .late = {}, .due = {}};
  };
  const Mapped mapped(kNames, {}, 1000);
  {
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    record.settle("slower", request({}, {group({0, 1}, true, 4), group({2, 3}, false, 4)}), mapped.seeds, kWindow, kInverter);
    record.save();
  }
  Cone_record record(file, "options");
  record.start(mapped.seeds);
  const auto joined = record.joined("slower");
  ASSERT_TRUE(joined);
  EXPECT_EQ(joined->spare, (std::vector<std::vector<std::string>>{
                               {"a", "b"}
  }));
  EXPECT_EQ(joined->groups, (std::vector<std::vector<std::string>>{
                                {"c", "d"}
  }));
  // The price moved a little, so a group keeps its request. One that a slow path runs through now is another group.
  const auto plan = record.settle("slower", request({}, {group({0, 1}, false, 4.1F), group({2, 3}, false, 4.1F)}), mapped.seeds, kWindow, kInverter);
  EXPECT_FLOAT_EQ(plan->rest->groups[0].price, 4.1F);
  EXPECT_FLOAT_EQ(plan->rest->groups[1].price, 4);
}

TEST(Cone_record, AnAimStaysWhereTheLastRunHadIt) {
  const auto file = fresh_file("aims");
  const auto run = [&](std::vector<float> reached) {
    Cone_record record(file, "options");
    Clock_aim aim;
    std::vector<float> aims;
    for (const auto shortest : reached) {  // one stage that runs again, with its own aim each time
      record.move(aim, "the cell rounds",
                  {
                      {"clk", {1, shortest}}
      },
                  0.9, true);
      aims.push_back(aim.periods().at("clk"));
    }
    record.save();
    return aims;
  };
  const auto first = run({500, 450});
  EXPECT_LT(first[1], first[0]);
  EXPECT_EQ(run({515, 440}), first);
  EXPECT_NE(run({600, 440})[0], first[0]);
}

TEST(Cone_record, ARecordOfSomethingElseCountsAsNone) {
  const auto file = fresh_file("other");
  const Mapped mapped(kNames, {}, 1);
  const auto save = [&](const std::string& path) {
    Cone_record record(path, "options");
    record.settle("reachable",
                  request({
                      {"a \"quoted\" name", choice(9, 30)}
    }),
                  mapped.seeds, kWindow, kInverter);
    record.save();
  };
  save("");
  EXPECT_FALSE(Cone_record("", "options").joined("reachable"));
  save(file);
  EXPECT_TRUE(Cone_record(file, "options").joined("reachable"));
  EXPECT_FALSE(Cone_record(file, "other options").joined("reachable"));
  std::ofstream(file, std::ios::app) << "region\n";
  EXPECT_FALSE(Cone_record(file, "options").joined("reachable"));
}

}  // namespace
}  // namespace livehd::bsyn
