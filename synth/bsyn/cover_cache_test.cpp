// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cover_cache.hpp"

#include <fstream>
#include <map>
#include <set>
#include <string>

#include "gtest/gtest.h"

namespace fs = std::filesystem;
using livehd::bsyn::Asked;
using livehd::bsyn::copy_cover_cache;
using livehd::bsyn::switch_records;

namespace {

class Cover_cache : public ::testing::Test {
protected:
  fs::path root;

  void SetUp() override {
    root = fs::path(::testing::TempDir()) / ("cover_cache_" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
    fs::remove_all(root);
    fs::create_directories(root);
  }
  void TearDown() override { fs::remove_all(root); }

  void write(const std::string& name, const std::string& text = "x") const {
    fs::create_directories((root / name).parent_path());
    std::ofstream(root / name) << text;
  }
  [[nodiscard]] std::set<std::string> files(const std::string& below) const {
    std::set<std::string> found;
    for (const auto& entry : fs::recursive_directory_iterator(root / below)) {
      if (!entry.is_directory()) {
        found.insert(entry.path().lexically_relative(root / below).string());
      }
    }
    return found;
  }
};

TEST_F(Cover_cache, ACopyInsideItsSourceHasTheRegionsAndTheSizesOnly) {
  write("cache/record.json");
  write("cache/sizing/0123");
  write("cache/tmap/current", "entry-new\n");
  write("cache/tmap/entry-new/mapped/region");
  write("cache/tmap/entry-old/mapped/region");
  // What other mappings and the search keep in the same place, and a copy of an earlier run.
  write("cache/backsynth/requests");
  write("cache/cover_ware/tmap/current", "entry-ware\n");
  write("cache/reachable/record.json");
  std::error_code ec;
  copy_cover_cache(root / "cache", root / "cache/joined", ec);
  ASSERT_FALSE(ec) << ec.message();
  const std::set<std::string> expected{"record.json", "sizing/0123", "tmap/current", "tmap/entry-new/mapped/region"};
  EXPECT_EQ(files("cache/joined"), expected);

  // A cover made from that copy starts the same way, in the copy.
  copy_cover_cache(root / "cache/joined", root / "cache/joined/cover_cones", ec);
  ASSERT_FALSE(ec) << ec.message();
  EXPECT_EQ(files("cache/joined/cover_cones"), expected);
}

TEST_F(Cover_cache, ACacheWithoutRegionsOrSizesIsCopiedAsItIs) {
  write("cache/record.json");
  std::error_code ec;
  copy_cover_cache(root / "cache", root / "next", ec);
  ASSERT_FALSE(ec) << ec.message();
  EXPECT_EQ(files("next"), std::set<std::string>{"record.json"});
}

TEST_F(Cover_cache, AMissingSourceIsAnError) {
  std::error_code ec;
  copy_cover_cache(root / "none", root / "next", ec);
  EXPECT_TRUE(ec);
}

// What runs leave in the cache of a work directory and in the files beside it, by the run that wrote it last.
class Records : public Cover_cache {
protected:
  void run(const std::string& by) const {
    for (const auto* name :
         {"W/cache/tmap/current", "W/cache/sizing/0123", "W/cache/backsynth/requests", "W/cache/backsynth/01.edits", "W/cache/backsynth/area/02.edits",
          "W/cache/backsynth/cells1/03.netlists", "W/cache/joined/tmap/current", "W/cache/physical_record.json", "W/memo.json"}) {
      write(name, by);
    }
  }
  // True: the last run had other records.
  bool start(std::string_view policy, const Asked& asked = {}) const {
    const fs::path beside[] = {root / "W/memo.json", root / "W/plan.json"};
    std::error_code ec;
    const bool other = switch_records(root / "W/cache", beside, policy, asked, ec);
    EXPECT_FALSE(ec) << ec.message();
    return other;
  }
  // The records that a run finds, with the one that left each of them.
  [[nodiscard]] std::map<std::string, std::string> found() const {
    std::map<std::string, std::string> all;
    for (const auto& name : files("W")) {
      if (!name.starts_with("cache_others/") && name != "cache/policy") {
        std::ifstream in(root / "W" / name);
        in >> all[name];
      }
    }
    return all;
  }
  [[nodiscard]] std::map<std::string, std::string> of(const std::string& by) const {
    std::map<std::string, std::string> all;
    for (const auto* name : {"cache/tmap/current", "cache/sizing/0123", "cache/backsynth/requests", "cache/backsynth/01.edits", "cache/backsynth/area/02.edits",
                             "cache/backsynth/cells1/03.netlists", "cache/joined/tmap/current", "cache/physical_record.json", "memo.json"}) {
      all[name] = by;
    }
    return all;
  }
  const std::map<std::string, std::string> none;
};

TEST_F(Records, EachPolicyHasItsOwn) {
  EXPECT_FALSE(start("a")) << "there was no last run";
  EXPECT_FALSE(fs::exists(root / "W/cache_others")) << "no directory for nothing";
  run("a");
  EXPECT_FALSE(start("a"));
  EXPECT_EQ(found(), of("a"));

  EXPECT_TRUE(start("b"));
  EXPECT_EQ(found(), none) << "as in an empty directory";
  run("b");
  EXPECT_FALSE(start("b"));

  // Back again, as if there had been no other run.
  EXPECT_TRUE(start("a"));
  EXPECT_EQ(found(), of("a"));
  EXPECT_TRUE(start("b"));
  EXPECT_EQ(found(), of("b"));
}

TEST_F(Records, OfTheLastTwoOtherPoliciesStay) {
  for (const auto* policy : {"a", "b", "c"}) {
    start(policy);
    run(policy);
  }
  start("a");
  EXPECT_EQ(found(), of("a"));
  start("d");  // after b, c and a
  run("d");
  EXPECT_EQ(std::distance(fs::directory_iterator(root / "W/cache_others"), fs::directory_iterator{}), 2);
  start("c");
  EXPECT_EQ(found(), of("c"));
  start("b");
  EXPECT_EQ(found(), none);
}

TEST_F(Records, WithoutAPolicyAreNotUsed) {
  run("an unknown one");
  EXPECT_TRUE(start("a"));
  EXPECT_EQ(found(), none);
  EXPECT_FALSE(fs::exists(root / "W/cache_others"));

  fs::remove_all(root / "W/cache");
  write("W/memo.json", "a");
  start("a");
  EXPECT_EQ(found(), none) << "the files beside the cache go with it";
}

TEST_F(Records, ARunTakesOverWhatItAsksFor) {
  start("a");
  run("a");
  EXPECT_TRUE(start("b", {.edits = true}));
  const std::map<std::string, std::string> edits{
      {     "cache/backsynth/01.edits", "a"},
      {"cache/backsynth/area/02.edits", "a"}
  };
  EXPECT_EQ(found(), edits);
  EXPECT_FALSE(start("b", {.edits = true}));
  run("b");

  // A run that does not ask must not get what is left of the other policy.
  EXPECT_TRUE(start("b"));
  EXPECT_EQ(found(), none);

  EXPECT_TRUE(start("a"));
  EXPECT_EQ(found(), of("a")) << "copies went to the other one";
  EXPECT_TRUE(start("c", {.measured = true}));
  const std::map<std::string, std::string> measured{
      {"cache/physical_record.json", "a"}
  };
  EXPECT_EQ(found(), measured);
  EXPECT_TRUE(start("c"));
  EXPECT_EQ(found(), none);

  // One with records of its own has no need of others.
  EXPECT_TRUE(start("a", {.measured = true}));
  EXPECT_EQ(found(), of("a"));
  EXPECT_FALSE(start("a"));
}

TEST_F(Records, ARunThatSaysWhatItReplaysWorksInACopy) {
  const Asked replay{.edits = true};
  // In an empty directory: what it leaves is for the next ones like it only.
  EXPECT_FALSE(start("a", replay));
  run("replay");
  EXPECT_FALSE(start("a", replay));
  EXPECT_EQ(found(), of("replay"));
  EXPECT_TRUE(start("a"));
  EXPECT_EQ(found(), none);
  run("a");

  // It finds all that a search left, and so does the next search.
  EXPECT_FALSE(start("a", replay)) << "the last run had these records";
  EXPECT_EQ(found(), of("a"));
  run("replay");
  EXPECT_TRUE(start("a"));
  EXPECT_EQ(found(), of("a"));

  // The copy before the last search is gone.
  run("later");
  EXPECT_FALSE(start("a", replay));
  EXPECT_EQ(found(), of("later"));
  run("replay");

  // Other options between them change nothing.
  start("b");
  run("b");
  EXPECT_TRUE(start("a", replay));
  EXPECT_EQ(found(), of("replay"));
  EXPECT_TRUE(start("b"));
  EXPECT_EQ(found(), of("b"));
  EXPECT_TRUE(start("a"));
  EXPECT_EQ(found(), of("later"));
  EXPECT_TRUE(start("b"));
  EXPECT_TRUE(start("a", replay)) << "a copy of records that were aside";
  EXPECT_EQ(found(), of("later"));
  run("replay");
  EXPECT_TRUE(start("b"));
  EXPECT_EQ(found(), of("b"));
  EXPECT_TRUE(start("a"));
  EXPECT_EQ(found(), of("later"));
}

TEST_F(Records, AreCompleteOrNotThereAfterAStoppedSwitch) {
  for (const auto* policy : {"a", "b"}) {
    start(policy);
    run(policy);
  }
  // The records of b were on their way out when the run stopped.
  fs::rename(root / "W/cache", root / "W/cache_others/last");
  start("b");
  EXPECT_EQ(found(), none);
  start("a");
  EXPECT_EQ(found(), of("a"));
  // Those of a were in, but not yet the file beside them.
  fs::rename(root / "W/memo.json", root / "W/cache/memo.json");
  EXPECT_FALSE(start("a"));
  EXPECT_EQ(found(), of("a"));
  // A copy for a run that says what it replays was not complete.
  start("a", {.edits = true});
  fs::remove(root / "W/cache/policy");
  fs::remove_all(root / "W/cache/tmap");
  start("a", {.edits = true});
  EXPECT_EQ(found(), of("a"));
  fs::remove(root / "W/cache/policy");
  start("a");
  EXPECT_EQ(found(), of("a"));
  // The oldest ones, now those of a, were not all gone.
  start("c");
  start("d");
  const auto stuck = root / "W/cache_others/1/sizing";
  EXPECT_TRUE(fs::exists(stuck));
  fs::permissions(stuck, fs::perms::none);
  std::error_code ec;
  switch_records(root / "W/cache", {}, "e", {}, ec);
  fs::permissions(stuck, fs::perms::owner_all, ec);
  start("a");
  EXPECT_EQ(found(), none);
}

TEST_F(Records, AnUnusableDirectoryIsAnError) {
  write("W/cache");
  std::error_code ec;
  switch_records(root / "W/cache", {}, "a", {}, ec);
  EXPECT_TRUE(ec);
}

TEST_F(Cover_cache, AFailedCopyDoesNotReportSuccess) {
  write("cache/record.json");
  write("next/record.json", "already here");
  std::error_code ec;
  copy_cover_cache(root / "cache", root / "next", ec);
  EXPECT_TRUE(ec);
}

}  // namespace
