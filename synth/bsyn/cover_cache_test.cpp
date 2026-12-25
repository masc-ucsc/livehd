// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cover_cache.hpp"

#include <fstream>
#include <set>
#include <string>

#include "gtest/gtest.h"

namespace fs = std::filesystem;
using livehd::bsyn::copy_cover_cache;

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

TEST_F(Cover_cache, AFailedCopyDoesNotReportSuccess) {
  write("cache/record.json");
  write("next/record.json", "already here");
  std::error_code ec;
  copy_cover_cache(root / "cache", root / "next", ec);
  EXPECT_TRUE(ec);
}

}  // namespace
