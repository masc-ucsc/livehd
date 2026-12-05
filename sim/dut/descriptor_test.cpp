// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "descriptor.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "gtest/gtest.h"

namespace livehd::sim {
namespace {

class Descriptor_test : public testing::Test {
protected:
  void SetUp() override {
    auto pattern = (std::filesystem::temp_directory_path() / "lhd-dut.XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    directory = pattern;
  }

  void TearDown() override {
    if (!directory.empty()) {
      std::filesystem::remove_all(directory);
    }
  }

  std::filesystem::path directory;
};

TEST_F(Descriptor_test, ReadsOnlyTheRequestedDut) {
  Dut first;
  first.stem   = "chosen";
  first.module = "test.chosen";
  first.words  = 5;
  first.edge   = {"chosen_rise"};
  first.commit = "chosen_commit";
  first.objects = {"chosen.llvm.o"};
  first.clocks = {"clk"};
  auto& field = first.fields.emplace_back();
  field.name = "bank";
  field.bits = 73;
  field.word = 1;
  field.kind = Dut_field::memory;
  field.entries = 1;
  field.has_init = true;
  field.init = {42, 256};
  ASSERT_TRUE(write_dut(directory, first));

  Dut second;
  second.stem = "other";
  second.module = "test.other";
  ASSERT_TRUE(write_dut(directory, second));
  std::ofstream(directory / "stale.dut.json") << "{broken";

  const auto loaded = read_dut(directory, "chosen");
  ASSERT_TRUE(loaded.has_value()) << loaded.error();
  EXPECT_EQ(loaded->module, first.module);
  EXPECT_EQ(loaded->objects, first.objects);
  EXPECT_EQ(loaded->kernel_names(), (std::vector<std::string>{"chosen_rise", "chosen_commit", "<fall_commit>"}));
  const auto* bank = loaded->find("bank");
  ASSERT_NE(bank, nullptr);
  EXPECT_EQ(bank->init, (std::vector<uint64_t>{42, 256}));
  EXPECT_EQ(bank->entries, 1);

  const auto other = read_dut(directory, "other");
  ASSERT_TRUE(other.has_value()) << other.error();
  EXPECT_EQ(other->module, second.module);
  const auto malformed = read_dut(directory, "stale");
  ASSERT_FALSE(malformed.has_value());
  EXPECT_NE(malformed.error().find("stale.dut.json: invalid DUT descriptor JSON"), std::string::npos);
}

TEST_F(Descriptor_test, OlderOptionalFieldsAndInvalidLayout) {
  const char* base = R"({"schema_version":1,"kind":"sim_dut","stem":"saved","module":"test.saved","words":1,"objects":[],)";
  const auto path = directory / "saved.dut.json";
  std::ofstream(path) << base << R"("fields":[{"name":"a","bits":5,"word":0,"kind":0}]})";
  const auto good = read_dut(directory, "saved");
  ASSERT_TRUE(good.has_value()) << good.error();
  EXPECT_EQ(good->gate_bits, 0);
  EXPECT_EQ(good->undefined_any_word, -1);
  ASSERT_EQ(good->fields.size(), 1);
  EXPECT_FALSE(good->fields.front().has_init);

  std::ofstream(path) << base << R"("fields":[{"name":"a","bits":65,"word":0,"kind":0}]})";
  const auto bad = read_dut(directory, "saved");
  ASSERT_FALSE(bad.has_value());
  EXPECT_NE(bad.error().find("saved.dut.json: invalid or missing 'fields scalar footprint'"), std::string::npos);
}

}  // namespace
}  // namespace livehd::sim
