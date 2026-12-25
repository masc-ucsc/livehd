// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "descriptor.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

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
  first.stem = "chosen";
  first.module = "test.chosen";
  first.words = 5;
  first.edge = {"chosen_rise"};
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
  const char* base = R"({"schema_version":2,"kind":"sim_dut","layout_version":1,"stem":"saved","module":"test.saved","words":1,"objects":[],)";
  const auto path = directory / "saved.dut.json";
  std::ofstream(path) << base << R"("fields":[{"name":"a","bits":5,"word":0,"kind":0}]})";
  const auto good = read_dut(directory, "saved");
  ASSERT_TRUE(good.has_value()) << good.error();
  EXPECT_EQ(good->gate_bits, 0);
  EXPECT_EQ(good->undefined_any_word, -1);
  EXPECT_EQ(good->checks_on_word, -1);
  ASSERT_EQ(good->fields.size(), 1);
  EXPECT_FALSE(good->fields.front().has_init);

  std::ofstream(path) << base << R"("fields":[{"name":"a","bits":65,"word":0,"kind":0}]})";
  const auto bad = read_dut(directory, "saved");
  ASSERT_FALSE(bad.has_value());
  EXPECT_NE(bad.error().find("saved.dut.json: invalid or missing 'fields scalar footprint'"), std::string::npos);

  std::ofstream(path) << base << R"("checks_on_word":1,"fields":[]})";
  EXPECT_FALSE(read_dut(directory, "saved").has_value()) << "a word past the state";
  std::ofstream(path) << base << R"("checks_on_word":0,"fields":[]})";
  auto checked = read_dut(directory, "saved");
  ASSERT_TRUE(checked.has_value()) << checked.error();
  ASSERT_TRUE(write_dut(directory, *checked));
  EXPECT_EQ(read_dut(directory, "saved")->checks_on_word, 0);
}

std::string slurp(const std::filesystem::path& path) {
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Each memory's layout is recorded by Native_array_layout, under the rule's layout_version, and read
// back only when it is the layout this reader places entries by.
TEST_F(Descriptor_test, RecordedStateLayout) {
  Dut dut;
  dut.stem = "mems";
  dut.module = "test.mems";
  dut.words = 6;
  const auto memory = [&](const char* name, uint32_t bits, uint64_t entries, size_t word) {
    auto& f = dut.fields.emplace_back();
    f.name = name;
    f.bits = bits;
    f.entries = entries;
    f.word = word;
    f.kind = Dut_field::memory;
  };
  memory("packed5", 5, 12, 0);   // 8-bit storage, 12 * 5 <= 128 bits: packed, one word
  memory("bytes8", 8, 12, 1);    // the storage width itself: never packed, 12 bytes in two words
  memory("wide73", 73, 1, 3);    // one 73-bit entry in a 128-bit storage width: packed
  dut.fields.emplace_back().name = "r";
  dut.fields.back().bits = 3;
  dut.fields.back().word = 5;
  dut.fields.back().kind = Dut_field::reg;
  ASSERT_TRUE(write_dut(directory, dut));

  const auto text = slurp(directory / "mems.dut.json");
  EXPECT_NE(text.find(R"("schema_version":2,"kind":"sim_dut","layout_version":1,)"), std::string::npos) << text;
  EXPECT_NE(text.find(R"("entries":12,"storage_bits":8,"packed":true,"stride_bits":5,"state_words":1,)"), std::string::npos) << text;
  EXPECT_NE(text.find(R"("entries":12,"storage_bits":8,"packed":false,"stride_bits":8,"state_words":2,)"), std::string::npos) << text;
  EXPECT_NE(text.find(R"("entries":1,"storage_bits":128,"packed":true,"stride_bits":73,"state_words":2,)"), std::string::npos) << text;
  EXPECT_NE(text.find(R"("name":"r","bits":3,"word":5,"kind":2,"sign":false,"entries":0,"fill")"), std::string::npos) << text;
  const auto loaded = read_dut(directory, "mems");
  ASSERT_TRUE(loaded.has_value()) << loaded.error();
  EXPECT_EQ(loaded->fields.size(), 4);

  // refused, naming what is missing or unknown
  const auto refused = [&](std::string_view from, std::string_view to, std::string_view want) {
    auto edited = text;
    const auto at = edited.find(from);
    ASSERT_NE(at, std::string::npos) << from;
    edited.replace(at, from.size(), to);
    const std::string_view stem = R"("stem":"mems")";
    edited.replace(edited.find(stem), stem.size(), R"("stem":"edited")");
    std::ofstream(directory / "edited.dut.json") << edited;
    const auto got = read_dut(directory, "edited");
    ASSERT_FALSE(got.has_value()) << to;
    EXPECT_NE(got.error().find(want), std::string::npos) << got.error();
  };
  refused(R"("schema_version":2,)", R"("schema_version":1,)", "schema_version 1 records no state layout (no 'layout_version'");
  refused(R"("schema_version":2,)", R"("schema_version":3,)", "schema_version 3 is not one this reader knows (2)");
  refused(R"("layout_version":1,)", "", "invalid or missing 'layout_version' field");
  refused(R"("layout_version":1,)", R"("layout_version":2,)", "layout_version 2 is not a state layout this reader knows (it reads 1)");
  refused(R"("stride_bits":5,)", "", "invalid or missing 'stride_bits' field");
  refused(R"("stride_bits":5,)", R"("stride_bits":8,)", "memory 'packed5': 'stride_bits' is 8, but layout_version 1 gives 5");
  refused(R"("packed":false,)", R"("packed":true,)", "memory 'bytes8': 'packed' is true, but layout_version 1 gives false");
  refused(R"("packed":false,)", R"("packed":0,)", "invalid or missing 'packed' field");
  refused(R"("storage_bits":128,)", R"("storage_bits":96,)", "memory 'wide73': 'storage_bits' is 96, but layout_version 1 gives 128");
  refused(R"("state_words":2,"fill")", R"("state_words":3,"fill")", "memory 'bytes8': 'state_words' is 3, but layout_version 1 gives 2");
}

TEST_F(Descriptor_test, PrunedFields) {
  Dut dut;
  dut.stem = "unit";
  dut.module = "test.unit";
  dut.words = 3;
  for (const auto* name : {"in", "used", "unread"}) {
    auto& f = dut.fields.emplace_back();
    f.name = name;
    f.bits = 4;
    f.word = dut.fields.size() - 1;
    f.kind = dut.fields.size() == 1 ? Dut_field::input : Dut_field::reg;
  }
  dut.fields.back().pruned = true;
  ASSERT_TRUE(write_dut(directory, dut));
  const auto loaded = read_dut(directory, "unit");
  ASSERT_TRUE(loaded.has_value()) << loaded.error();
  EXPECT_FALSE(loaded->find("used")->pruned);
  EXPECT_TRUE(loaded->find("unread")->pruned);

  const auto text = slurp(directory / "unit.dut.json");
  const std::string_view mark = R"("marks":[],"pruned":true})";
  const auto at = text.find(mark);
  ASSERT_NE(at, std::string::npos) << text;
  EXPECT_EQ(text.find("pruned"), text.rfind("pruned"));
  const auto refused = [&](size_t from, size_t length, std::string_view to) {
    auto edited = text;
    edited.replace(from, length, to);
    std::ofstream(directory / "unit.dut.json") << edited;
    const auto got = read_dut(directory, "unit");
    ASSERT_FALSE(got.has_value()) << to;
    EXPECT_NE(got.error().find("invalid or missing 'fields.pruned' field"), std::string::npos) << got.error();
  };
  refused(at, mark.size(), R"("marks":[],"pruned":1})");
  const std::string_view plain = R"("marks":[]})";
  refused(text.find(plain), plain.size(), mark);
}

}  // namespace
}  // namespace livehd::sim
