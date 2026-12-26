// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tmap_cache.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "file_utils.hpp"
#include "gtest/gtest.h"
#include "hash_util.hpp"
#include "hhds/graph.hpp"
#include "node_util.hpp"
#include "region_qor.hpp"

namespace livehd::synth {
namespace {
namespace fs = std::filesystem;
class TmapCache : public ::testing::Test {
protected:
  fs::path directory;
  void SetUp() override {
    auto path = (fs::temp_directory_path() / "tmap-cache-XXXXXX").string();
    ASSERT_NE(mkdtemp(path.data()), nullptr);
    directory = path;
  }
  void TearDown() override { fs::remove_all(directory); }
};

TEST_F(TmapCache, DisabledAndCancelledCachesDoNotCreateStorage) {
  Tmap_cache disabled("", 1, 1024);
  EXPECT_EQ(disabled.regions(), nullptr);
  EXPECT_FALSE(disabled.save());
  unsigned calls = 0;
  const auto path = directory / "cancelled";
  Tmap_cache refused(path.string(), 1, 1024, [&](std::string_view) {
    ++calls;
    return false;
  });
  EXPECT_EQ(refused.regions(), nullptr);
  EXPECT_TRUE(refused.refused());
  EXPECT_FALSE(refused.save());
  EXPECT_EQ(calls, 1U);
  EXPECT_FALSE(fs::exists(path));
}

TEST_F(TmapCache, MalformedPointerIsAColdMissWithoutChangingPublishedData) {
  for (const auto& name : {std::string("../outside"), std::string(65, 'x'), std::string("entry-../..")}) {
    std::ofstream(directory / "current") << name;
    {
      Tmap_cache cache(directory.string(), 1, 1024);
      ASSERT_NE(cache.regions(), nullptr);
      EXPECT_TRUE(cache.invalid());
      EXPECT_FALSE(cache.refused());
      EXPECT_TRUE(cache.save());  // no mapped rows to publish
    }
    std::ifstream in(directory / "current");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()), name);
    EXPECT_EQ(std::distance(fs::directory_iterator(directory), fs::directory_iterator{}), 1);
  }
}

// The published integrity record of a generation: the same file walk and
// FNV-1a fold as Tmap_cache::inventory, computed independently so each fixture
// below is rejected by exactly one admission check, not by a bad checksum.
std::string integrity_of(const fs::path& generation) {
  std::vector<fs::path> files;
  uint64_t total = 0;
  for (const auto name : {"mapped", "mapped_pre"}) {
    for (const auto& entry : fs::recursive_directory_iterator(generation / name)) {
      if (entry.is_regular_file()) {
        files.push_back(entry.path().lexically_relative(generation));
        total += entry.file_size();
      }
    }
  }
  std::sort(files.begin(), files.end());
  uint64_t hash = hash_util::fnv1a64("tmap-cache-v2");
  for (const auto& relative : files) {
    hash = hash_util::fnv1a64(relative.generic_string(), hash);
    std::ifstream in(generation / relative, std::ios::binary);
    const std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    hash = hash_util::fnv1a64_u64(body.size(), hash);
    hash = hash_util::fnv1a64_u64(hash_util::fnv1a64(body), hash);
  }
  return "tmap-cache-v2 " + std::to_string(files.size()) + " " + std::to_string(total) + " " + std::to_string(hash) + "\n";
}

TEST_F(TmapCache, OversizedAndLinkedSnapshotsAreRejectedBeforeGraphLoading) {
  const auto generation = directory / "entry-AAAAAA";
  fs::create_directories(generation / "mapped");
  fs::create_directories(generation / "mapped_pre");
  std::ofstream(directory / "current") << "entry-AAAAAA";
  std::ofstream(generation / "mapped" / "abc_cache.json") << "{}";  // a cold, well-formed manifest
  const auto body = generation / "mapped" / "body";
  std::ofstream(body) << std::string(1025, 'x');
  std::ofstream(generation / "integrity") << integrity_of(generation);
  constexpr uint64_t big = 1 << 20;
  {
    // Control: a matching integrity record within the byte limit is reused.
    Tmap_cache cache(directory.string(), 1, big);
    EXPECT_FALSE(cache.invalid());
    EXPECT_FALSE(cache.refused());
    EXPECT_NE(cache.regions(), nullptr);
  }
  {
    // Only the byte admission can reject the same, otherwise valid generation.
    Tmap_cache cache(directory.string(), 1, 1024);
    EXPECT_TRUE(cache.invalid());
    EXPECT_FALSE(cache.refused());
    EXPECT_NE(cache.regions(), nullptr);
  }
  // A symlink to byte-identical content keeps the integrity record valid, so
  // only the link check can reject it.
  const auto external = directory / "external";
  fs::copy_file(body, external);
  fs::remove(body);
  fs::create_symlink(external, body);
  ASSERT_EQ(integrity_of(generation), [&] {
    std::ifstream in(generation / "integrity");
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }());
  Tmap_cache cache(directory.string(), 1, big);
  EXPECT_TRUE(cache.invalid());
  EXPECT_NE(cache.regions(), nullptr);
}

// Several threads read the files of a large generation. They find the same sum, and any changed byte.
TEST_F(TmapCache, ManyFilesAreVerifiedByManyThreads) {
  const auto generation = directory / "entry-AAAAAA";
  fs::create_directories(generation / "mapped" / "bodies");
  fs::create_directories(generation / "mapped_pre");
  std::ofstream(directory / "current") << "entry-AAAAAA";
  std::ofstream(generation / "mapped" / "abc_cache.json") << "{}";
  const auto file = [&](int i) { return generation / "mapped" / "bodies" / std::to_string(i); };
  for (int i = 0; i < 400; ++i) {
    std::ofstream(file(i)) << std::string(static_cast<size_t>(i), static_cast<char>('a' + i % 26));
  }
  std::ofstream(generation / "integrity") << integrity_of(generation);
  for (const unsigned threads : {1U, 8U}) {
    EXPECT_FALSE(Tmap_cache(directory.string(), 1, 1 << 20, {}, threads).invalid()) << threads;
  }
  {
    std::fstream damaged(file(399), std::ios::in | std::ios::out);
    damaged.seekp(200);
    damaged << '#';
  }
  for (const unsigned threads : {1U, 8U}) {
    EXPECT_TRUE(Tmap_cache(directory.string(), 1, 1 << 20, {}, threads).invalid()) << threads;
  }
}

// A region with one gate, stored under `recipe`.
void publish(const fs::path& directory, std::string_view recipe, bool invalid = false) {
  constexpr const char* name = "region";
  hhds::GraphLibrary before, after;
  const auto gate = [&](hhds::GraphLibrary& library) {
    auto io = library.create_io(name);
    io->add_input("a", 1);
    io->add_output("y", 2);
    auto graph = io->create_graph();
    auto node = graph_util::create_typed_node(*graph, Ntype_op::Not, 1);
    graph->get_input_pin("a").connect_sink(node.create_sink_pin(0));
    node.create_driver_pin(0).connect_sink(graph->get_output_pin("y"));
    graph->commit();
    return graph;
  };
  const auto logic = gate(before), mapped = gate(after);
  partition::Region_body region;
  region.body = mapped.get();
  region.src = region.pre_body = logic.get();
  region.pre_lib = &before;
  region.pre_name = region.module_name = name;
  Tmap_cache cache(directory.string(), 1, 1 << 20);
  ASSERT_NE(cache.regions(), nullptr);
  EXPECT_EQ(cache.invalid(), invalid);
  ASSERT_TRUE(cache.regions()->store(region, before, name, Region_qor{}, recipe, &after));
  EXPECT_TRUE(cache.save());
}

TEST_F(TmapCache, ANewSnapshotReplacesAnUnreadablePointer) {
  std::ofstream(directory / "current") << std::string(65, 'x');
  publish(directory, "first", true);
  EXPECT_FALSE(Tmap_cache(directory.string(), 1, 1 << 20).invalid());
}

TEST_F(TmapCache, LazyReaderSurvivesTwoPublications) {
  publish(directory, "first");
  const auto first = directory / file_utils::read_file((directory / "current").string()).value();
  {
    Tmap_cache reader(directory.string(), 1, 1 << 20);
    ASSERT_NE(reader.regions(), nullptr);
    ASSERT_FALSE(reader.invalid());
    publish(directory, "second");
    publish(directory, "third");
    EXPECT_TRUE(fs::exists(first / "mapped" / "abc_cache.json"));
  }
  publish(directory, "fourth");
  EXPECT_FALSE(fs::exists(first));
}

// With no active readers, only the last two complete snapshots stay.
TEST_F(TmapCache, OnlyTheCurrentGenerationAndTheOneItReplacedStay) {
  const auto generations = [&] {
    std::set<std::string> names;
    for (const auto& entry : fs::directory_iterator(directory)) {
      if (entry.is_directory()) {
        names.insert(entry.path().filename().string());
      }
    }
    return names;
  };
  const auto current = [&] { return file_utils::read_file((directory / "current").string()).value_or(""); };
  const auto writing = directory / "entry-AAAAAA";  // another run has not finished this one
  fs::create_directories(writing);
  std::string before;
  for (const auto* recipe : {"first", "second", "third", "fourth"}) {
    publish(directory, recipe);
    const auto now = current();
    EXPECT_NE(now, before);
    std::set<std::string> expected{now, writing.filename().string()};
    if (!before.empty()) {
      expected.insert(before);
    }
    EXPECT_EQ(generations(), expected) << recipe;
    before = now;
  }
  Tmap_cache cache(directory.string(), 1, 1 << 20);
  EXPECT_FALSE(cache.invalid());
}
}  // namespace
}  // namespace livehd::synth
