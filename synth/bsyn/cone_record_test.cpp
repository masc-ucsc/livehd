// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cone_record.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <format>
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
      changed.contains(name) ? seed->reverse.resize(10) : static_cast<void>(seed->cached_nodes = 10);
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
    EXPECT_FALSE(record.joined("reachable", mapped.seeds));
    EXPECT_EQ(record.settle("reachable", first, kWindow, kInverter)->rest->regions, first->rest->regions);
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
                kWindow, kInverter)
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

// A mapping that was refused is asked for again with the earlier request of its slow regions. That one takes its place.
TEST(Cone_record, TheLastRequestOfAMappingIsTheOneThatCounts) {
  const auto file = fresh_file("again");
  const Mapped mapped(kNames, {}, 1);
  const synth::Cone_choice budget{.budget = 80.5};
  const synth::Cone_group group{
      .definition = "top", .colors = {2, 3},
           .target = 300, .price = 2
  };
  {
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    record.settle("reachable",
                  request(
                      {
                          {"a", choice(9, 30)},
                          {"b", choice(9, 30)}
    },
                      {group}),
                  kWindow, kInverter);
    record.settle("reachable",
                  request(
                      {
                          {"a", choice(9, 30)},
                          {"b", budget}
    },
                      {group}),
                  kWindow, kInverter);
    record.save();
  }
  Cone_record record(file, "options");
  record.start(mapped.seeds);
  const auto last = record.repeat("reachable", mapped.seeds);
  ASSERT_TRUE(last);
  EXPECT_EQ(last->rest->regions.at("a"), choice(9, 30));
  EXPECT_EQ(last->rest->regions.at("b"), budget);
  EXPECT_EQ(last->rest->groups.size(), 1U);
  // Measured times are another request than a budget.
  EXPECT_EQ(record
                .settle("reachable",
                        request({
                            {"b", choice(9, 30)}
  }),
                        kWindow, kInverter)
                ->rest->regions.at("b"),
            choice(9, 30));
  EXPECT_EQ(record
                .settle("reachable",
                        request({
                            {"b", budget}
  }),
                        kWindow, kInverter)
                ->rest->regions.at("b"),
            budget);
  EXPECT_EQ(record.settled().kept, 1U);
}

TEST(Cone_record, AnOutputMayWaitForAboutAsLong) {
  const auto file = fresh_file("waits");
  const Mapped mapped(kNames, {}, 1);
  const auto settled = [&](std::map<std::string, float, std::less<>> spare, bool save) {
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    auto c = choice(9, 30);
    c.spare = std::move(spare);
    const auto plan = record.settle("slower", request({{"a", c}}), kWindow, kInverter);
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
  const auto group = [](uint64_t pins, uint32_t late, int32_t due) {
    synth::Cone_group g{
        .definition = "top", .colors = {0, 1},
             .target = 400, .price = 4, .late = {},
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
                  kWindow, kInverter);
    record.save();
  }
  {
    const Mapped mapped(kNames, {"c"}, 5000);  // every pin has another number
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    const auto joined = record.joined("joined", mapped.seeds);
    ASSERT_TRUE(joined);
    EXPECT_EQ(joined->groups, (std::vector<std::vector<std::string>>{
                                  {"a", "b"}
    }));
    EXPECT_EQ(joined->changed, (std::set<std::string, std::less<>>{"c"}));
    const auto plan = record.settle("joined", request({}, {group(5000, 10, 23)}), kWindow, kInverter);
    EXPECT_EQ(plan->rest->groups.front().late, group(5000, 7, 20).late);
    EXPECT_EQ(plan->rest->groups.front().due, group(5000, 7, 20).due);
    EXPECT_EQ(record.settled().kept, 1U);
  }
  {
    // An early input may disappear within the timing window. Its old source pin cannot be replayed.
    Mapped edited(kNames, {}, 5000);
    edited.seeds.places.at("a").drivers.erase("in a");
    Cone_record record(file, "options");
    record.start(edited.seeds);
    auto now = group(5000, 0, 20);
    now.late.clear();
    const auto plan = record.settle("joined", request({}, {now}), kWindow, kInverter);
    EXPECT_TRUE(plan->rest->groups.front().late.empty());
    EXPECT_EQ(record.settled().kept, 0U);
  }
  const Mapped mapped(kNames, {"b"}, 5000);  // one of its colors has new logic
  Cone_record record(file, "options");
  record.start(mapped.seeds);
  const auto plan = record.settle("joined", request({}, {group(5000, 10, 23)}), kWindow, kInverter);
  EXPECT_EQ(plan->rest->groups.front().late, group(5000, 10, 23).late);
  EXPECT_EQ(record.settled().kept, 0U);
}

// A register that reads its input before the period ends is part of the request too, and it has a name of its own.
TEST(Cone_record, AGroupKeepsTheTimesOfItsRegisters) {
  const auto file = fresh_file("registers");
  const auto plan = [](int32_t due) {
    synth::Cone_group group{
        .definition = "top", .colors = {0, 1},
             .target = 400, .price = 4
    };
    group.registers.emplace("=low", due);
    return request({}, {group});
  };
  {
    const Mapped mapped(kNames, {}, 1000);
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    record.settle("joined", plan(20), kWindow, kInverter);
    record.save();
  }
  const Mapped mapped(kNames, {"c"}, 5000);
  for (const auto& [now, kept] : {
           std::pair{23, 20},
           {60, 60}
  }) {
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    EXPECT_EQ(record.settle("joined", plan(now), kWindow, kInverter)->rest->groups.front().registers.at("=low"), kept);
  }
  Cone_record record(file, "options");
  record.start(mapped.seeds);
  EXPECT_EQ(record.repeat("joined", mapped.seeds)->rest->groups.front().registers.at("=low"), 20);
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
    record.settle("slower", request({}, {group({0, 1}, true, 4), group({2, 3}, false, 4)}), kWindow, kInverter);
    record.save();
  }
  Cone_record record(file, "options");
  record.start(mapped.seeds);
  const auto joined = record.joined("slower", mapped.seeds);
  ASSERT_TRUE(joined);
  EXPECT_EQ(joined->spare, (std::vector<std::vector<std::string>>{
                               {"a", "b"}
  }));
  EXPECT_EQ(joined->groups, (std::vector<std::vector<std::string>>{
                                {"c", "d"}
  }));
  // The price moved a little, so a group keeps its request. One that a slow path runs through now is another group.
  const auto plan = record.settle("slower", request({}, {group({0, 1}, false, 4.1F), group({2, 3}, false, 4.1F)}), kWindow, kInverter);
  EXPECT_FLOAT_EQ(plan->rest->groups[0].price, 4.1F);
  EXPECT_FLOAT_EQ(plan->rest->groups[1].price, 4);
}

TEST(Cone_record, AGroupOfJoinedRegionsIsRecordedByTheOnesOfTheFirstMapping) {
  const auto file = fresh_file("twice");
  const synth::Cone_group slow{.definition = "top", .colors = {0, 1}, .target = 400, .price = 4, .late = {}, .due = {}};
  // The mapping "joined" made one region of a and b. "slower" goes on from that one, and joins it with c.
  synth::Cone_group both{.definition = "top", .colors = {0, 1, 2}, .target = 400, .price = 4, .spare = true, .late = {}, .due = {}};
  both.late = {
      {{{1001, 0}, 2}, 7}
  };
  const Mapped first(kNames, {}, 1000);
  Mapped second({"ab", "none", "c", "d"}, {}, 1000);
  second.seeds.regions.erase("none");
  second.seeds.places.erase("none");
  second.seeds.available.rest = request({}, {slow})->rest;
  {
    Cone_record record(file, "options");
    record.start(first.seeds);
    record.settle("slower", request({}, {both}), kWindow, kInverter);
    record.save();
  }
  const Mapped edited(kNames, {"b"}, 1000);
  Cone_record record(file, "options");
  record.start(edited.seeds);
  // The next run starts from the first mapping, which has no region "ab".
  const auto plan = record.repeat("slower", edited.seeds);
  ASSERT_TRUE(plan);
  ASSERT_EQ(plan->rest->groups.size(), 1U);
  EXPECT_EQ(plan->rest->groups.front().colors, both.colors);
  EXPECT_EQ(plan->rest->groups.front().late, both.late);
  // One that joins again compares with the regions it has then.
  const auto joined = record.joined("slower", second.seeds);
  ASSERT_TRUE(joined);
  EXPECT_EQ(joined->spare, (std::vector<std::vector<std::string>>{
                               {"ab", "c"}
  }));
  EXPECT_EQ(joined->changed, (std::set<std::string, std::less<>>{"ab"}));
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

// What a run leaves that published the mapping "joined" and the cover "cones_due2" on it.
Cone_record::Lead lead_of(Region_edits::Names edited = {}) {
  Cone_record::Lead lead{.setting = "setting",
                         .rest = "joined",
                         .cover = "cones_due2",
                         .delay = "431.5",
                         .at_rest = {},
                         .at_search = {},
                         .at_cover = {},
                         .forms = {},
                         .edited = std::move(edited)};
  lead.at_rest = {
      {"clk", 480.25F}
  };
  lead.at_search = {
      {"clk", 470}
  };
  lead.at_cover = {
      {       "clk",  460},
      {"slow clock", 1900}
  };
  lead.forms = {
      {"a", 5},
      {"d", 7}
  };
  return lead;
}

TEST(Cone_record, TheNextRunStartsFromTheMappingThatWasPublished) {
  const auto file = fresh_file("lead");
  std::vector<std::string> names;
  for (int i = 0; i < 40; ++i) {
    names.push_back(std::format("r{}", i));
  }
  const auto run = [&](const std::set<std::string>& changed, bool leaves) {
    const Mapped mapped(names, changed, 1);
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    EXPECT_EQ(record.edits().changed(), Region_edits::Names(changed.begin(), changed.end()));
    EXPECT_FALSE(record.lead("another setting"));
    auto lead = record.lead("setting");
    if (leaves) {
      record.lead(lead_of(lead ? lead->edited : Region_edits::Names{}));
    }
    record.save();
    return lead;
  };
  EXPECT_FALSE(run({}, true)) << "no run before it";
  const auto same = run({}, true);
  ASSERT_TRUE(same);
  const auto left = lead_of();
  EXPECT_EQ(std::tie(same->rest, same->cover, same->delay, same->at_rest, same->at_search, same->at_cover, same->forms, same->edited),
            std::tie(left.rest, left.cover, left.delay, left.at_rest, left.at_search, left.at_cover, left.forms, left.edited));
  // A module can be edited any number of times. Edits all over the design add up, and past a quarter of its logic it is searched again.
  using Names = Region_edits::Names;
  EXPECT_EQ(run({"r1", "r2"}, true)->edited, (Names{"r1", "r2"}));
  EXPECT_EQ(run({"r1", "r2"}, true)->edited, (Names{"r1", "r2"}));
  EXPECT_EQ(run({"r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10"}, true)->edited.size(), 10U);
  names[1] = "other";  // the edit renames its region
  EXPECT_EQ(run({"other"}, true)->edited.size(), 10U);
  EXPECT_FALSE(run({"r11"}, false));
  EXPECT_FALSE(run({}, true)) << "the last run left none";
}

// One large region is more of a design than many small ones.
TEST(Cone_record, AnEditCountsByTheSizeOfItsLogic) {
  Region_edits edits;
  for (int i = 0; i < 30; ++i) {
    edits.add(std::format("small{}", i), 1, i < 12);
  }
  edits.add("large", 39, false);
  EXPECT_TRUE(edits.since({}).few());
  EXPECT_EQ(edits.since({}).percent(), 24);
  EXPECT_TRUE(edits.since({"small3", "gone"}).few());
  EXPECT_FALSE(edits.since({"small12"}).few());
  EXPECT_FALSE(edits.since({"large"}).few());
}

TEST(Cone_record, AnInvalidLeadIsNotReplayable) {
  const auto file = fresh_file("invalid-lead");
  const Mapped mapped(kNames, {}, 1);
  for (const auto& [rest, cover, valid] : {
           std::tuple{   "../joined",        "cones_due", false},
           {     "joined2",        "cones_due", false},
           {      "joined",            "other", false},
           {      "joined", "cones_due2/extra", false},
           {      "_mixed",        "cones_due", false},
           {"joined_mixed",        "cones_due",  true},
           {      "slower",                 "",  true}
  }) {
    auto lead = lead_of();
    lead.rest = rest;
    lead.cover = cover;
    Cone_record record(file, "options");
    record.lead(lead);
    record.save();
    Cone_record next(file, "options");
    next.start(mapped.seeds);
    EXPECT_EQ(next.lead("setting").has_value(), valid) << rest << ' ' << cover;
  }
}

// A run without a search has to come out about as well as the last search did. What that was stays in the record.
TEST(Cone_record, AnEndHoldsWhenTheClockIsMetOrAboutAsFast) {
  using End = Cone_record::Lead::End;
  const End met{.worst = 3, .period = 1000};
  EXPECT_TRUE(met.holds(0));
  EXPECT_FALSE(met.holds(-.1F)) << "the clock was met";
  const End missed{.worst = -100, .period = 400};  // a delay of 500
  EXPECT_TRUE(missed.holds(-60)) << "faster";
  EXPECT_TRUE(missed.holds(-102));
  EXPECT_FALSE(missed.holds(-103));

  const auto file = fresh_file("end");
  const Mapped mapped(kNames, {}, 1);
  const auto run = [&](const std::optional<End>& end) {
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    const auto last = record.lead("setting");
    auto lead = lead_of();
    lead.end = last ? last->end : std::nullopt;
    record.lead(std::move(lead));
    if (end) {
      record.ended(*end);
    }
    record.save();
    return last ? last->end : std::nullopt;
  };
  EXPECT_FALSE(run({}));
  EXPECT_FALSE(run(End{
      .aims = {{"clk", 470}, {"slow clock", 1900}},
        .worst = -100.25F, .period = 400, .pass = 3, .area = true
  })) << "the run before it ended without finished netlists";
  for (int i = 0; i < 2; ++i) {
    const auto last = run({});
    ASSERT_TRUE(last) << i;
    EXPECT_EQ(last->aims, (timing::fast::Clock_periods{
                              {       "clk",  470},
                              {"slow clock", 1900}
    }));
    EXPECT_EQ(std::tie(last->worst, last->period, last->pass, last->area), std::tuple(-100.25F, 400.F, 3U, true));
  }
}

TEST(Cone_record, ALeadKeepsTheRequestsOfTheLastRun) {
  const auto file = fresh_file("repeat");
  // Regions are named by their definition and a digest of the registers and outputs.
  const std::vector<std::string> names{"top__a", "top__b", "top__c", "sub__d"};
  auto formed = choice(9, 30);
  formed.form = 3;
  {
    const Mapped mapped(names, {}, 1000);
    synth::Cone_group group{
        .definition = "top", .colors = {0, 1},
             .target = 400, .price = 4, .late = {},
             .due = {}
    };
    group.late = {
        {{{1000, 0}, 2}, 7}
    };
    group.due = {
        {{{1101, 1}, 0}, 20}
    };
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    record.settle("reachable",
                  request({
                      {"top__c", choice(9, 30)},
                      {"sub__d", choice(9, 30)}
    }),
                  kWindow, kInverter);
    record.settle("joined",
                  request(
                      {
                          {"top__c", formed},
                          {"sub__d", choice(8, 25)}
    },
                      {group}),
                  kWindow, kInverter);
    auto cover = std::make_shared<synth::Cone_plan>();
    cover->regions = {
        {"top__c", choice(5, 11)},
        {"sub__d", choice(6, 12)}
    };
    record.settle("cones_due2", cover, kWindow, kInverter);
    auto lead = lead_of();
    lead.forms = {
        {"top__c", 5},
        {"sub__d", 7}
    };
    record.lead(lead);
    record.save();
  }
  // The edit gave one region another name, and every pin another number.
  Mapped mapped({"top__a", "top__b", "top__new", "sub__d"}, {"top__new"}, 5000);
  mapped.seeds.regions.at("top__new") = [] {
    auto seed = std::make_unique<Backseed>();
    seed->form = 9;
    return seed;
  }();
  mapped.seeds.available.regions["top__new"];
  mapped.seeds.available.regions["sub__d"];
  Cone_record record(file, "options");
  record.start(mapped.seeds);
  EXPECT_FALSE(record.repeat("slower", mapped.seeds));
  const auto rest = record.repeat("joined", mapped.seeds);
  ASSERT_TRUE(rest && rest->rest);
  EXPECT_TRUE(rest->regions.empty());
  auto again = formed;
  again.form = 9;  // what the first mapping found for the new logic
  EXPECT_EQ(rest->rest->regions, (std::map<std::string, synth::Cone_choice, std::less<>>{
                                     {"top__new", again},
                                     {"sub__d", choice(8, 25)}
  }));
  ASSERT_EQ(rest->rest->groups.size(), 1U);
  const auto& group = rest->rest->groups.front();
  EXPECT_EQ(group.colors, (std::vector<int>{0, 1}));
  EXPECT_EQ(group.late, (decltype(group.late){
                            {{{5000, 0}, 2}, 7}
  }));
  EXPECT_EQ(group.due, (decltype(group.due){
                           {{{5101, 1}, 0}, 20}
  }));

  const auto cover = record.repeat_cover("cones_due2", mapped.seeds);
  ASSERT_TRUE(cover);
  EXPECT_EQ(cover->regions.at("sub__d"), choice(6, 12));
  auto pinned = choice(5, 11);
  pinned.form = 5;  // the one that won before the edit
  EXPECT_EQ(cover->regions.at("top__new"), pinned);
  // A second run without an edit still has both, under the new name. The mapping that this one skipped keeps its requests
  // for the next search, but not that of the region with new logic.
  record.settle("cones_due2", cover, kWindow, kInverter);
  record.resumed(mapped.seeds);
  record.lead(lead_of());
  record.save();
  const Mapped later({"top__a", "top__b", "top__new", "sub__d"}, {}, 9000);
  Cone_record next(file, "options");
  next.start(later.seeds);
  EXPECT_EQ(next.repeat("joined", later.seeds)->rest->regions, rest->rest->regions);
  EXPECT_EQ(next.repeat("reachable", later.seeds)->rest->regions, (std::map<std::string, synth::Cone_choice, std::less<>>{
                                                                      {"sub__d", choice(9, 30)}
  }));
}

TEST(Cone_record, AnIncompleteGroupIsNotReplayable) {
  const auto file = fresh_file("unknown-colors");
  const Mapped mapped(kNames, {}, 1000);
  {
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    synth::Cone_group group{
        .definition = "top", .colors = {6, 7}
    };
    record.settle("joined", request({}, {group}), kWindow, kInverter);
    record.save();
  }
  const auto joined = Cone_record(file, "options").joined("joined", mapped.seeds);
  EXPECT_TRUE(!joined || joined->groups.empty());
}

TEST(Cone_record, ARepeatedCoverNeedsAnAvailableRegion) {
  const auto file = fresh_file("unavailable");
  const Mapped mapped(kNames, {}, 1000);
  {
    Cone_record record(file, "options");
    record.start(mapped.seeds);
    auto cover = std::make_shared<synth::Cone_plan>();
    cover->regions.emplace("a", choice(5, 11));
    record.settle("cones_due2", cover, kWindow, kInverter);
    record.save();
  }
  Cone_record record(file, "options");
  record.start(mapped.seeds);
  EXPECT_FALSE(record.repeat_cover("cones_due2", mapped.seeds));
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
                  kWindow, kInverter);
    record.save();
  };
  save("");
  EXPECT_FALSE(Cone_record("", "options").joined("reachable", mapped.seeds));
  save(file);
  EXPECT_TRUE(Cone_record(file, "options").joined("reachable", mapped.seeds));
  EXPECT_FALSE(Cone_record(file, "other options").joined("reachable", mapped.seeds));
  std::ofstream(file, std::ios::app) << "region\n";
  EXPECT_FALSE(Cone_record(file, "options").joined("reachable", mapped.seeds));
}

}  // namespace
}  // namespace livehd::bsyn
